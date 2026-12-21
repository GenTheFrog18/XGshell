#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace xgshell::common {

// Shared dynamic work-stealing pool that never stalls on slow or preempted workers.
class WorkPool {
public:
    explicit WorkPool(unsigned max_lanes = 4) noexcept {
        const unsigned hw = std::thread::hardware_concurrency();
        max_lanes_ = std::clamp(hw ? hw : 1U, 1U, std::max(1U, max_lanes));
    }

    ~WorkPool() {
        if (threads_.empty()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            active_job_.reset();
            ++gen_;
        }
        cv_.notify_all();
        for (auto& t : threads_) {
            if (t.joinable()) t.join();
        }
    }

    WorkPool(const WorkPool&) = delete;
    WorkPool& operator=(const WorkPool&) = delete;

    static WorkPool& shared() noexcept {
        static WorkPool pool(4);
        return pool;
    }

    [[nodiscard]] unsigned max_lanes() const noexcept { return max_lanes_; }

    template <typename Fn>
    void run(unsigned lanes, std::size_t count, Fn&& fn) {
        if (lanes <= 1U || count <= 1U || max_lanes_ <= 1U) {
            for (std::size_t i = 0; i < count; ++i) fn(0U, i);
            return;
        }
        std::unique_lock<std::mutex> call_lock(call_mutex_, std::try_to_lock);
        if (!call_lock.owns_lock()) {
            for (std::size_t i = 0; i < count; ++i) fn(0U, i);
            return;
        }
        const unsigned need = std::min(lanes, max_lanes_) - 1U;
        while (threads_.size() < need) {
            const unsigned worker_id = static_cast<unsigned>(threads_.size()) + 1U;
            threads_.emplace_back([this, worker_id] { worker_loop(worker_id); });
        }
        auto job = std::make_shared<WorkItem>();
        job->total = count;
        job->pending.store(count, std::memory_order_relaxed);
        job->exec = [](void* ctx, unsigned lane, std::size_t idx) {
            (*static_cast<Fn*>(ctx))(lane, idx);
        };
        job->ctx = &fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_job_ = job;
            active_workers_ = need;
            ++gen_;
        }
        cv_.notify_all();
        drain(*job, 0U);
        if (job->pending.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lock(done_mutex_);
            done_cv_.wait(lock, [&] { return job->pending.load(std::memory_order_acquire) == 0; });
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_job_.reset();
        }
    }

private:
    struct WorkItem {
        std::atomic<std::size_t> next{0};
        std::atomic<std::size_t> pending{0};
        std::size_t total = 0;
        void (*exec)(void*, unsigned, std::size_t) = nullptr;
        void* ctx = nullptr;
    };

    void drain(WorkItem& job, unsigned lane) {
        for (;;) {
            const std::size_t idx = job.next.fetch_add(1U, std::memory_order_acq_rel);
            if (idx >= job.total) return;
            job.exec(job.ctx, lane, idx);
            if (job.pending.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
    }

    void worker_loop(unsigned lane) {
        std::size_t seen = 0;
        for (;;) {
            std::shared_ptr<WorkItem> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&] { return gen_ != seen; });
                seen = gen_;
                if (stop_) return;
                if (lane <= active_workers_) job = active_job_;
            }
            if (job) drain(*job, lane);
        }
    }

    unsigned max_lanes_ = 1;
    std::mutex call_mutex_;
    std::mutex mutex_;
    std::mutex done_mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::vector<std::thread> threads_;
    std::shared_ptr<WorkItem> active_job_;
    unsigned active_workers_ = 0;
    std::size_t gen_ = 0;
    bool stop_ = false;
};

}  // namespace xgshell::common
