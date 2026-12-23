// 吞吐用的有界 work-stealing 池。GraphRunner 与 LetExecutor 仍是单线程。
// 队列满时拒绝入队并计数，不无限增长。

#pragma once

#include "keel/deployment.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace keel {

class WorkPool {
public:
    using Task = std::function<void()>;

    WorkPool(size_t workers, size_t queue_limit)
        : limit_(queue_limit == 0 ? 1 : queue_limit), queues_(workers == 0 ? 1 : workers) {
        const size_t n = queues_.size();
        for (size_t i = 0; i < n; ++i) {
            threads_.emplace_back([this, i] { Loop(i); });
        }
    }

    ~WorkPool() { Stop(); }

    WorkPool(const WorkPool&) = delete;
    WorkPool& operator=(const WorkPool&) = delete;

    bool Submit(Task task) {
        if (!task || stop_.load()) {
            return false;
        }
        const size_t index = next_.fetch_add(1) % queues_.size();
        std::lock_guard<std::mutex> lock(queues_[index].mu);
        if (queues_[index].tasks.size() >= limit_) {
            ++rejected_;
            return false;
        }
        queues_[index].tasks.push_back(std::move(task));
        queues_[index].cv.notify_one();
        return true;
    }

    void Stop() {
        bool expected = false;
        if (!stop_.compare_exchange_strong(expected, true)) {
            return;
        }
        for (Lane& lane : queues_) {
            lane.cv.notify_all();
        }
        for (std::thread& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    uint64_t rejected() const { return rejected_; }

private:
    struct Lane {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<Task> tasks;
    };

    bool Steal(size_t self, Task* task) {
        for (size_t n = 1; n < queues_.size(); ++n) {
            Lane& lane = queues_[(self + n) % queues_.size()];
            std::lock_guard<std::mutex> lock(lane.mu);
            if (!lane.tasks.empty()) {
                *task = std::move(lane.tasks.front());
                lane.tasks.pop_front();
                return true;
            }
        }
        return false;
    }

    void Loop(size_t index) {
        Lane& mine = queues_[index];
        while (!stop_.load()) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mine.mu);
                mine.cv.wait(lock, [&] { return stop_.load() || !mine.tasks.empty(); });
                if (!mine.tasks.empty()) {
                    task = std::move(mine.tasks.front());
                    mine.tasks.pop_front();
                }
            }
            if (!task && !Steal(index, &task)) {
                continue;
            }
            if (task) {
                task();
            }
        }
    }

    size_t limit_;
    std::vector<Lane> queues_;
    std::vector<std::thread> threads_;
    std::atomic<size_t> next_{0};
    std::atomic<bool> stop_{false};
    uint64_t rejected_ = 0;
};

inline bool GraphUsesPool(const deploy::GraphSpec& graph) {
    for (const deploy::ExecutorSpec& executor : graph.executors) {
        if (executor.type == "pool") return true;
    }
    return false;
}

}  // namespace keel
