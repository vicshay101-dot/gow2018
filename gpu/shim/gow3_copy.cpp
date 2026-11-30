// SPDX-License-Identifier: GPL-2.0-or-later
#include "gow3_copy.h"
#include "gow3_threads.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gow3_toggles.h"
#include "common/thread.h"

namespace Gow3Copy {
namespace {

thread_local bool in_copy_thread = false;

class Pool {
public:
    Pool() {
        unsigned count = std::clamp(Gow3Threads::Available() / 4, 1u, 4u);
        if (const char* env = std::getenv("GOW3_COPY_THREADS")) {
            count = static_cast<unsigned>(std::clamp(std::atoi(env), 0, 16));
        }
        epochs.emplace_back();
        recycled_batches.reserve(MaxRecycledBatches);
        for (unsigned i = 0; i < count; ++i) {
            threads.emplace_back([this, i] { Loop(i); });
        }
    }
    ~Pool() {
        {
            std::scoped_lock lk{mutex};
            stop = true;
        }
        cv.notify_all();
        for (auto& thread : threads) {
            thread.join();
        }
    }

    bool Enabled() const {
        return !threads.empty();
    }

    bool CopyBacklog() const noexcept {
        return outstanding_batches.load(std::memory_order_relaxed) >= 2;
    }

    void Async(std::function<void()> task) {
        bool wake;
        {
            std::scoped_lock lk{mutex};
            const u64 epoch = epoch_base + epochs.size() - 1;
            ++epochs.back().pending;
            ++pending;
            async_tasks.push_back({std::move(task), epoch, {}});
            if (progress_waiters) {
                progress_cv.notify_one();
            }
            wake = sleeping_workers != 0;
        }
        if (wake) {
            cv.notify_one();
        }
    }

    void SubmitBatch(std::vector<Item>& items) {
        bool wake;
        {
            std::scoped_lock lk{mutex};
            const u64 epoch = epoch_base + epochs.size() - 1;
            ++epochs.back().pending;
            ++pending;
            outstanding_batches.fetch_add(1, std::memory_order_relaxed);
            async_tasks.push_back({{}, epoch, std::move(items)});
            if (!recycled_batches.empty()) {
                items = std::move(recycled_batches.back());
                recycled_batches.pop_back();
            } else {
                items = {};
            }
            if (progress_waiters) {
                progress_cv.notify_one();
            }
            wake = sleeping_workers != 0;
        }
        if (wake) {
            cv.notify_one();
        }
        if (items.capacity() < 256) {
            items.reserve(256);
        }
    }

    void AfterCopies(std::function<void()> callback) {
        {
            std::unique_lock lk{mutex};
            if (epochs.size() > 1 || epochs.back().pending != 0 || draining) {
                epochs.back().callbacks.push_back(std::move(callback));
                epochs.emplace_back();
                return;
            }
        }
        callback();
    }

    void WaitAll() {
        while (true) {
            Task task;
            {
                std::unique_lock lk{mutex};
                ++progress_waiters;
                progress_cv.wait(lk, [this] {
                    return !async_tasks.empty() ||
                           (pending == 0 && epochs.size() == 1 && !draining);
                });
                --progress_waiters;
                if (pending == 0 && epochs.size() == 1 && !draining) {
                    return;
                }
                task = std::move(async_tasks.front());
                async_tasks.pop_front();
            }
            RunAsync(task);
        }
    }

    void Run(std::size_t count, const std::function<void(std::size_t)>& task) {
        auto job = std::make_shared<Job>();
        job->task = &task;
        job->count = count;
        {
            std::scoped_lock lk{mutex};
            current = job;
            ++generation;
        }
        cv.notify_all();
        Work(*job);
        for (auto done = job->done.load(std::memory_order_acquire); done < count;
             done = job->done.load(std::memory_order_acquire)) {
            job->done.wait(done, std::memory_order_acquire);
        }
        std::scoped_lock lk{mutex};
        if (current == job) {
            current.reset();
        }
    }

private:
    using u64 = unsigned long long;
    static constexpr size_t MaxRecycledBatches = 32;
    struct Task {
        std::function<void()> run;
        u64 epoch{};
        std::vector<Item> items;
    };
    struct Epoch {
        std::size_t pending = 0;
        std::vector<std::function<void()>> callbacks;
    };
    struct Job {
        const std::function<void(std::size_t)>* task{};
        std::size_t count{};
        std::atomic<std::size_t> next{0};
        std::atomic<std::size_t> done{0};
    };

    void RunAsync(Task& task) {
        const bool was = in_copy_thread;
        in_copy_thread = true;
        if (task.run) {
            task.run();
        } else {
            for (const auto& item : task.items) {
                item.run(item);
            }
            outstanding_batches.fetch_sub(1, std::memory_order_relaxed);
        }
        in_copy_thread = was;
        Complete(task.epoch, std::move(task.items));
    }

    void Complete(u64 epoch, std::vector<Item> items) {
        std::unique_lock lk{mutex};
        if (items.capacity() && recycled_batches.size() < MaxRecycledBatches) {
            items.clear();
            recycled_batches.push_back(std::move(items));
        }
        --epochs[epoch - epoch_base].pending;
        --pending;
        if (draining) {
            return;
        }
        draining = true;
        while (true) {
            std::vector<std::function<void()>> ready;
            while (epochs.size() > 1 && epochs.front().pending == 0) {
                for (auto& callback : epochs.front().callbacks) {
                    ready.push_back(std::move(callback));
                }
                epochs.pop_front();
                ++epoch_base;
            }
            if (ready.empty()) {
                break;
            }
            lk.unlock();
            for (auto& callback : ready) {
                callback();
            }
            lk.lock();
        }
        draining = false;
        if (progress_waiters && pending == 0 && epochs.size() == 1) {
            progress_cv.notify_all();
        }
    }

    static void Work(Job& job) {
        const bool was = in_copy_thread;
        in_copy_thread = true;
        for (std::size_t i; (i = job.next.fetch_add(1, std::memory_order_relaxed)) < job.count;) {
            (*job.task)(i);
            if (job.done.fetch_add(1, std::memory_order_release) + 1 == job.count) {
                job.done.notify_all();
            }
        }
        in_copy_thread = was;
    }

    void Loop(unsigned index) {
        const auto name = "gow3:Copy" + std::to_string(index);
        Common::SetCurrentThreadName(name.c_str());
        u64 seen = 0;
        std::unique_lock lk{mutex};
        while (true) {
            const auto ready = [&] {
                return stop || !async_tasks.empty() || (generation != seen && current);
            };
            if (!ready()) {
                ++sleeping_workers;
                cv.wait(lk, ready);
                --sleeping_workers;
            }
            if (stop) {
                return;
            }
            if (!async_tasks.empty()) {
                Task task = std::move(async_tasks.front());
                async_tasks.pop_front();
                lk.unlock();
                RunAsync(task);
                lk.lock();
                continue;
            }
            seen = generation;
            const auto job = current;
            lk.unlock();
            Work(*job);
            lk.lock();
        }
    }

    std::vector<std::thread> threads;
    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable progress_cv;
    std::size_t progress_waiters = 0;
    std::size_t sleeping_workers = 0;
    std::shared_ptr<Job> current;
    u64 generation = 0;
    bool stop = false;
    std::deque<Task> async_tasks;
    std::vector<std::vector<Item>> recycled_batches;
    std::deque<Epoch> epochs;
    u64 epoch_base = 0;
    std::size_t pending = 0;
    std::atomic<unsigned> outstanding_batches{0};
    bool draining = false;
};

Pool& GetPool() {
    static Pool pool;
    return pool;
}

struct Batch {
    std::vector<Item> items;
    unsigned long long bytes = 0;
};
thread_local Batch batch;

} // namespace

bool Enabled() {
    return GetPool().Enabled() && !Gow3Toggle::Disabled(Gow3Toggle::ParallelCopies);
}

void Async(std::function<void()> task) {
    if (!Enabled()) {
        task();
        return;
    }
    GetPool().Async(std::move(task));
}

void FlushBatch() {
    if (batch.items.empty()) {
        return;
    }
    batch.bytes = 0;
    if (Enabled()) {
        GetPool().SubmitBatch(batch.items);
    } else {
        for (const auto& item : batch.items) {
            item.run(item);
        }
        batch.items.clear();
    }
}

void QueueCopy(const Item& item) {
    if (!Enabled()) {
        item.run(item);
        return;
    }
    bool merged = false;
    if (item.merge_contiguous && item.size && !batch.items.empty()) {
        auto& prev = batch.items.back();
        if (prev.merge_contiguous && prev.run == item.run && prev.context == item.context &&
            prev.extra == item.extra && prev.source <= item.source &&
            prev.destination <= item.destination &&
            item.source - prev.source == prev.size &&
            item.destination - prev.destination == prev.size &&
            prev.size <= 128 * 1024ULL && item.size <= 128 * 1024ULL - prev.size) {
            prev.size += item.size;
            merged = true;
        }
    }
    if (!merged) {
        batch.items.push_back(item);
    }
    batch.bytes += item.size;
    static const bool ub2_pool_small = [] {
#ifdef __ANDROID__
        const char* opt = std::getenv("GOW3_UB2_COPY_POOL");
        const char* pipe = std::getenv("GOW3_DRAW_PIPE");
        return std::getenv("BB_AOT") && !(opt && opt[0] == '0') && !(pipe && pipe[0] == '1');
#else
        return false;
#endif
    }();
    const auto max_bytes = ub2_pool_small ? 128 * 1024ULL : 512 * 1024ULL;
    const auto max_items = ub2_pool_small ? 64u : 256u;
    if (batch.bytes >= max_bytes || batch.items.size() >= max_items) {
        static const bool adaptive = [] {
            const char* opt = std::getenv("GOW3_UB2_ADAPTIVE_COPY");
            return !(opt && opt[0] == '0');
        }();
        if (ub2_pool_small && adaptive && batch.bytes < 192 * 1024ULL &&
            batch.items.size() < 96 && GetPool().CopyBacklog()) {
            return;
        }
        FlushBatch();
    }
}

void AfterCopies(std::function<void()> callback) {
    FlushBatch();
    GetPool().AfterCopies(std::move(callback));
}

void WaitAsync() {
    if (!batch.items.empty()) {
        for (const auto& item : batch.items) {
            item.run(item);
        }
        batch.items.clear();
        batch.bytes = 0;
    }
    GetPool().WaitAll();
}

void ParallelFor(std::size_t count, const std::function<void(std::size_t)>& task) {
    if (count <= 1 || in_copy_thread || !Enabled()) {
        for (std::size_t i = 0; i < count; ++i) {
            task(i);
        }
        return;
    }
    GetPool().Run(count, task);
}

} // namespace Gow3Copy
