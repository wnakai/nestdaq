#pragma once

/** @brief Forward controller requests to the Run1c helper on a separate worker. */

#include <boost/process.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

// Isolate readout and short job admission from the state-transition wait worker.
// The helper reads Redis/TrgText directly. No intermediate files are produced.
class ControllerBridge {
public:
    using Tree = boost::property_tree::ptree;
    using Send = std::function<void(unsigned int, const std::string&)>;
    ControllerBridge(Send send, std::string helper)
        : fSend(std::move(send)), fHelper(std::move(helper)), fWorker([this] { work(); }) {}
    ~ControllerBridge() {
        {
            std::lock_guard<std::mutex> lock(fMutex);
            fStopping = true;
            fJobs.clear();
        }
        fChanged.notify_one();
        fWorker.join();
    }
    void queue(unsigned int id, Tree request) {
        std::lock_guard<std::mutex> lock(fMutex);
        const auto action = request.get<std::string>("action", "");
        if (action == "view") {
            for (const auto& job : fJobs) {
                if (job.first == id && job.second.get<std::string>("action", "") == "view") {
                    return;
                }
            }
        }
        if (fJobs.size() >= 32) {
            fSend(id, "{\"type\":\"controller-result\",\"ok\":false,\"error\":\"Controller queue is full\"}");
            return;
        }
        if (action == "stop") {
            fJobs.emplace_front(id, std::move(request));
        } else {
            fJobs.emplace_back(id, std::move(request));
        }
        fChanged.notify_one();
    }
private:
    std::string invoke(const Tree& request) {
        std::ostringstream json;
        boost::property_tree::write_json(json, request, false);
        const auto bytes = json.str();
        if (bytes.size() > 16384) {
            throw std::runtime_error("Controller request too large");
        }
        std::string hex;
        for (unsigned char c : bytes) {
            hex += "0123456789abcdef"[c >> 4];
            hex += "0123456789abcdef"[c & 15];
        }
        boost::process::ipstream output;
        boost::process::child child("/usr/bin/python3", fHelper, hex,
                                   boost::process::std_in < boost::process::null,
                                   boost::process::std_out > output);
        std::string reply;
        bool too_large = false;
        std::thread reader([&] {
            char buffer[4096];
            while (output.read(buffer, sizeof(buffer)) || output.gcount()) {
                if (reply.size() + static_cast<size_t>(output.gcount()) <= 1024 * 1024) {
                    reply.append(buffer, static_cast<size_t>(output.gcount()));
                } else {
                    too_large = true;
                }
            }
        });
        const bool finished = child.wait_for(std::chrono::seconds(8));
        if (!finished) {
            child.terminate();
            child.wait();
        }
        reader.join();
        if (!finished || child.exit_code() != 0 || too_large || reply.empty()) {
            throw std::runtime_error("Controller helper failed or timed out; inspect controller-boot.log");
        }
        return reply;
    }
    void work() {
        while (true) {
            std::pair<unsigned int, Tree> job;
            {
                std::unique_lock<std::mutex> lock(fMutex);
                fChanged.wait(lock, [this] { return fStopping || !fJobs.empty(); });
                if (fStopping) {
                    return;
                }
                job = std::move(fJobs.front());
                fJobs.pop_front();
            }
            try {
                fSend(job.first, invoke(job.second));
            } catch (const std::exception& e) {
                Tree response;
                response.put("type", "controller-result");
                response.put("ok", false);
                response.put("request", job.second.get<std::string>("request", ""));
                response.put("error", e.what());
                std::ostringstream text;
                boost::property_tree::write_json(text, response, false);
                fSend(job.first, text.str());
            }
        }
    }
    Send fSend;
    std::string fHelper;
    std::mutex fMutex;
    std::condition_variable fChanged;
    std::deque<std::pair<unsigned int, Tree>> fJobs;
    bool fStopping{false};
    std::thread fWorker;
};
