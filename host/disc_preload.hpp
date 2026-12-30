#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace vcs {
// Only the worker writes a snapshot. The emulated IO thread never waits for
// disk or a lock to *check* it, and retains its own stream until publication.
class DiscPreload {
public:
    struct Snapshot {
        std::atomic<bool> ready{false};
        std::vector<std::uint8_t> bytes;
    };

    explicit DiscPreload(std::uint64_t budget) : remaining_(budget) {}

    std::shared_ptr<Snapshot> request(const std::filesystem::path &path, std::uint64_t size) {
        if (!size || size > remaining_) return {};
        const auto ext = path.extension();
        const bool priority = ext == ".IMG" || ext == ".RAW";
        if (!priority && ext != ".AT3" && ext != ".LVZ") return {};
        auto result = std::make_shared<Snapshot>();
        if (!worker_.joinable())
            worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
        {
            std::lock_guard lock(mutex_);
            Job job{path, static_cast<std::size_t>(size), result};
            if (priority) queue_.push_front(std::move(job));
            else queue_.push_back(std::move(job));
            remaining_ -= size;
        }
        wake_.notify_one();
        return result;
    }

private:
    struct Job {
        std::filesystem::path path;
        std::size_t size;
        std::shared_ptr<Snapshot> result;
    };

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, stop, [this] { return !queue_.empty(); });
            if (stop.stop_requested()) return;
            Job job = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            try {
                std::ifstream input(job.path, std::ios::binary);
                if (!input) continue;
                std::vector<std::uint8_t> data(job.size);
                std::size_t offset = 0;
                while (offset < data.size()) {
                    if (stop.stop_requested()) return;
                    const auto chunk = std::min<std::size_t>(data.size() - offset, 1024 * 1024);
                    if (!input.read(reinterpret_cast<char *>(data.data() + offset), chunk)) break;
                    offset += chunk;
                }
                if (offset != data.size()) continue;
                job.result->bytes = std::move(data);
                job.result->ready.store(true, std::memory_order_release);
            } catch (...) {
                // The registered file is still readable through the normal path.
            }
        }
    }

    std::uint64_t remaining_;
    std::deque<Job> queue_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::jthread worker_; // Stop and join before destroying the queue.
};
} // namespace vcs
