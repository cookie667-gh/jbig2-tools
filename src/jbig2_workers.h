#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <thread>
#include <vector>

namespace jbig2::detail {

inline size_t HardwareThreads() {
    const unsigned count = std::thread::hardware_concurrency();
    return count ? count : 4;
}

// The caller runs worker zero. Report failures only after all started threads join.
template <typename Worker>
void RunWorkers(size_t count, Worker&& worker) {
    if (count == 0) return;
    if (count == 1) {
        worker(0);
        return;
    }
    std::vector<std::exception_ptr> errors(count);
    auto run = [&](size_t index) {
        try {
            worker(index);
        } catch (...) {
            errors[index] = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> threads;
        threads.reserve(count - 1);
        for (size_t i = 1; i < count; ++i) threads.emplace_back(run, i);
        run(0);
    }
    for (const auto& error : errors)
        if (error) std::rethrow_exception(error);
}

template <typename Factory>
void ParallelForWithScratch(size_t count, size_t budget, Factory&& make_work) {
    if (count == 0) return;
    const size_t workers = std::min(count, budget);
    if (workers == 1) {
        auto work = make_work();
        for (size_t i = 0; i < count; ++i) work(i);
        return;
    }
    std::atomic<size_t> next{0};
    RunWorkers(workers, [&](size_t) {
        auto work = make_work();
        for (;;) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= count) break;
            work(i);
        }
    });
}

template <typename Work>
void ParallelFor(size_t count, size_t budget, Work&& work) {
    ParallelForWithScratch(count, budget, [&] { return std::ref(work); });
}

} // namespace jbig2::detail
