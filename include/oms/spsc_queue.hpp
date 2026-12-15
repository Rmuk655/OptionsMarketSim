// Bounded lock-free single-producer / single-consumer ring buffer.
//
// One thread calls try_push, one other thread calls try_pop. No locks, no CAS:
// each index has exactly one writer, so plain atomic loads/stores suffice.
//   - The producer writes the slot, then publishes head_ with a release store.
//     The consumer reads head_ with an acquire load, so the slot write is
//     visible before it reads the slot (and the reverse for tail_).
//   - head_ and tail_ sit on separate cache lines (Padded = true). With
//     Padded = false they share one line and every push/pop invalidates the
//     other core's copy (false sharing); bench_spsc measures the cost.
//   - Each side keeps a cached copy of the other side's index and reloads it
//     only when the ring looks full/empty, so most operations touch no shared
//     line at all.
// Capacity must be a power of two; usable slots = Capacity.
#pragma once
#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>

namespace oms {

inline constexpr std::size_t kCacheLine = 64;

template <class T, std::size_t Capacity, bool Padded = true>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "T is copied by value into slots");
    static constexpr std::size_t kMask  = Capacity - 1;
    static constexpr std::size_t kAlign = Padded ? kCacheLine : alignof(std::size_t);

public:
    // Producer only. Returns false when full.
    bool try_push(const T& v) {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        if (h - tail_cache_ == Capacity) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (h - tail_cache_ == Capacity) return false;
        }
        buf_[h & kMask] = v;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Returns false when empty.
    bool try_pop(T& out) {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_cache_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (t == head_cache_) return false;
        }
        out = buf_[t & kMask];
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Pops up to max items, publishes tail_ once. Batching keeps
    // the producer a run of slots behind instead of one, so the two cores stop
    // trading the same data line on every message. Returns the count popped.
    std::size_t try_pop_n(T* out, std::size_t max) {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        std::size_t avail = head_cache_ - t;
        if (avail < max) {
            head_cache_ = head_.load(std::memory_order_acquire);
            avail = head_cache_ - t;
        }
        const std::size_t k = avail < max ? avail : max;
        for (std::size_t i = 0; i < k; ++i) out[i] = buf_[(t + i) & kMask];
        if (k) tail_.store(t + k, std::memory_order_release);
        return k;
    }

    // Approximate when called while the other side runs.
    std::size_t size() const {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
    }
    static constexpr std::size_t capacity() { return Capacity; }

private:
    // Producer-owned line: head_ and the producer's view of tail_.
    alignas(kAlign) std::atomic<std::size_t> head_{0};
    std::size_t tail_cache_ = 0;
    // Consumer-owned line.
    alignas(kAlign) std::atomic<std::size_t> tail_{0};
    std::size_t head_cache_ = 0;
    alignas(kAlign) T buf_[Capacity];
};

}  // namespace oms
