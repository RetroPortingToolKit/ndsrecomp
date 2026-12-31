// remix_workers.h -- a few threads that split one large pixel loop.
//
// Used by the Visual Remix hook for pictures of several megabytes. The threads
// start with the first large loop and wait between frames, so a session
// without a remix never has them.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace nds_remix {

class Workers {
public:
    using Body = std::function<void(std::size_t begin, std::size_t end)>;

    ~Workers() { stop(); }

    // Runs `body` over [0, count) in blocks and returns when all of it is done.
    // `large` is the count from which waking the threads is worth it. The
    // caller works too and never waits for a thread that has not started, so a
    // busy machine only makes this as slow as one plain loop.
    void run(std::size_t count, std::size_t large, const Body& body) {
        std::lock_guard<std::mutex> one_at_a_time(run_mutex_);
        if (count < large || !start()) {
            body(0, count);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            body_ = &body;
            count_ = count;
            block_ = count / (4u * (threads_.size() + 1u)) + 1u;
            next_.store(0, std::memory_order_relaxed);
            ++round_;
        }
        wake_.notify_all();
        work(body, count, block_);
        std::unique_lock<std::mutex> lock(mutex_);
        body_ = nullptr;
        done_.wait(lock, [&] { return busy_ == 0; });
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        for (std::thread& thread : threads_) thread.join();
        threads_.clear();
        stopping_ = false;
    }

private:
    static constexpr std::size_t kHelpers = 5;

    void work(const Body& body, std::size_t count, std::size_t block) {
        for (std::size_t at; (at = next_.fetch_add(block, std::memory_order_relaxed)) < count;)
            body(at, std::min(count, at + block));
    }

    bool start() {
        if (!threads_.empty()) return true;
        const std::size_t cores = std::thread::hardware_concurrency();
        const std::size_t helpers = cores > 2 ? std::min(kHelpers, cores / 2) : 0;
        threads_.reserve(helpers);
        for (std::size_t i = 0; i < helpers; ++i)
            threads_.emplace_back([this, seen = round_] { serve(seen); });
        return !threads_.empty();
    }

    void serve(std::size_t seen) {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return stopping_ || round_ != seen; });
            if (stopping_) return;
            seen = round_;
            if (!body_) continue;  // that loop is already done
            const Body& body = *body_;
            const std::size_t count = count_, block = block_;
            ++busy_;
            lock.unlock();
            work(body, count, block);
            lock.lock();
            if (--busy_ == 0) done_.notify_one();
        }
    }

    std::mutex run_mutex_, mutex_;
    std::condition_variable wake_, done_;
    std::vector<std::thread> threads_;
    const Body* body_ = nullptr;
    std::size_t count_ = 0, block_ = 1, busy_ = 0, round_ = 0;
    std::atomic<std::size_t> next_{0};
    bool stopping_ = false;
};

}  // namespace nds_remix
