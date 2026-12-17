#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace impulse::vm {

inline constexpr uint32_t kMaxParallelWorkers = 64u;

inline uint32_t vm_effective_dop(uint16_t state_dop, uint32_t geom_dop) noexcept {
    uint32_t req = (static_cast<uint32_t>(state_dop) > geom_dop) ? static_cast<uint32_t>(state_dop) : geom_dop;
    if (req <= 1u) return 1u;
    static const uint32_t hw = []() noexcept -> uint32_t {
        uint32_t c = std::thread::hardware_concurrency();
        if (c == 0u) c = 1u;
        return (c < kMaxParallelWorkers) ? c : kMaxParallelWorkers;
    }();
    return (req < hw) ? req : hw;
}

inline uint32_t vm_atomic_load_u32(const uint32_t* p) noexcept {
#ifdef _MSC_VER
    return static_cast<uint32_t>(_InterlockedOr(reinterpret_cast<volatile long*>(const_cast<uint32_t*>(p)), 0L));
#else
    return __atomic_load_n(p, __ATOMIC_RELAXED);
#endif
}

inline void vm_atomic_store_u32(uint32_t* p, uint32_t v) noexcept {
#ifdef _MSC_VER
    _InterlockedExchange(reinterpret_cast<volatile long*>(p), static_cast<long>(v));
#else
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
#endif
}

inline bool vm_atomic_cas_u32(uint32_t* p, uint32_t& expected, uint32_t desired) noexcept {
#ifdef _MSC_VER
    long prev = _InterlockedCompareExchange(
        reinterpret_cast<volatile long*>(p),
        static_cast<long>(desired),
        static_cast<long>(expected));
    if (static_cast<uint32_t>(prev) == expected) return true;
    expected = static_cast<uint32_t>(prev);
    return false;
#else
    return __atomic_compare_exchange_n(p, &expected, desired, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
#endif
}

inline void vm_atomic_add_u64(uint64_t* p, uint64_t delta) noexcept {
#ifdef _MSC_VER
    _InterlockedExchangeAdd64(reinterpret_cast<volatile long long*>(p), static_cast<long long>(delta));
#else
    __atomic_fetch_add(p, delta, __ATOMIC_RELAXED);
#endif
}

// Persistent, zero-dependency, zero-heap-alloc C++20 worker pool for intra-instruction
// parallelism (OP_SET_MAX_DOP). If another concurrent query already holds the pool,
// try_lock() fails cleanly and the caller runs inline without oversubscribing threads.
class VmParallelPool {
public:
    static VmParallelPool& instance() noexcept {
        static VmParallelPool pool;
        return pool;
    }

    template <typename Fn>
    void parallel_for_chunks(uint32_t eff_dop, uint32_t total_items, uint32_t chunk_size, Fn&& fn) noexcept {
        if (total_items == 0u) return;
        if (eff_dop <= 1u || total_items <= chunk_size) {
            fn(0u, 0u, total_items);
            return;
        }
        std::unique_lock<std::mutex> exec_lock(exec_mtx_, std::try_to_lock);
        if (!exec_lock.owns_lock()) {
            fn(0u, 0u, total_items);
            return;
        }
        uint32_t helpers = eff_dop - 1u;
        if (helpers > kMaxParallelWorkers - 1u) helpers = kMaxParallelWorkers - 1u;
        ensure_workers(helpers);

        struct State {
            std::atomic<uint32_t> cursor{0u};
            uint32_t total;
            uint32_t chunk;
            Fn* fn_ptr;
            void run(uint32_t tid) noexcept {
                while (true) {
                    const uint32_t lo = cursor.fetch_add(chunk, std::memory_order_relaxed);
                    if (lo >= total) break;
                    const uint32_t hi = (total - lo < chunk) ? total : (lo + chunk);
                    (*fn_ptr)(tid, lo, hi);
                }
            }
        } st{{0u}, total_items, chunk_size, &fn};

        auto trampoline = [](void* ctx, uint32_t tid) noexcept {
            static_cast<State*>(ctx)->run(tid);
        };

        {
            std::lock_guard<std::mutex> lk(wake_mtx_);
            active_trampoline_ = trampoline;
            active_ctx_ = &st;
            active_helpers_ = helpers;
            remaining_.store(helpers, std::memory_order_release);
            ++epoch_;
        }
        wake_cv_.notify_all();

        // Calling thread participates immediately as worker 0
        st.run(0u);

        {
            std::unique_lock<std::mutex> lk(done_mtx_);
            done_cv_.wait(lk, [&]() noexcept { return remaining_.load(std::memory_order_acquire) == 0u; });
        }
        active_trampoline_ = nullptr;
        active_ctx_ = nullptr;
    }

private:
    VmParallelPool() = default;

    ~VmParallelPool() {
        {
            std::lock_guard<std::mutex> lk(wake_mtx_);
            stopping_ = true;
            ++epoch_;
        }
        wake_cv_.notify_all();
        for (uint32_t i = 0; i < worker_count_; ++i) {
            if (workers_[i].joinable()) workers_[i].join();
        }
    }

    void ensure_workers(uint32_t needed) noexcept {
        if (worker_count_ >= needed) return;
        for (uint32_t i = worker_count_; i < needed; ++i) {
            const uint32_t tid = i + 1u;
            workers_[i] = std::thread([this, tid]() noexcept { worker_loop(tid); });
        }
        worker_count_ = needed;
    }

    void worker_loop(uint32_t tid) noexcept {
        uint64_t seen_epoch = 0ULL;
        while (true) {
            void (*tramp)(void*, uint32_t) = nullptr;
            void* ctx = nullptr;
            {
                std::unique_lock<std::mutex> lk(wake_mtx_);
                wake_cv_.wait(lk, [&]() noexcept { return epoch_ != seen_epoch; });
                seen_epoch = epoch_;
                if (stopping_) return;
                if (tid <= active_helpers_) {
                    tramp = active_trampoline_;
                    ctx = active_ctx_;
                }
            }
            if (tramp) {
                tramp(ctx, tid);
                if (remaining_.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                    std::lock_guard<std::mutex> dlk(done_mtx_);
                    done_cv_.notify_one();
                }
            }
        }
    }

    std::mutex exec_mtx_;
    std::mutex wake_mtx_;
    std::condition_variable wake_cv_;
    std::mutex done_mtx_;
    std::condition_variable done_cv_;
    std::thread workers_[kMaxParallelWorkers];
    uint32_t worker_count_ = 0u;
    void (*active_trampoline_)(void*, uint32_t) = nullptr;
    void* active_ctx_ = nullptr;
    uint64_t epoch_ = 0ULL;
    uint32_t active_helpers_ = 0u;
    std::atomic<uint32_t> remaining_{0u};
    bool stopping_ = false;
};

template <typename Fn>
inline void vm_parallel_for_chunks(uint32_t eff_dop, uint32_t total_items, uint32_t chunk_size, Fn&& fn) noexcept {
    VmParallelPool::instance().parallel_for_chunks(eff_dop, total_items, chunk_size, std::forward<Fn>(fn));
}

} // namespace impulse::vm
