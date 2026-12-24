#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

// Single-producer / single-consumer lock-free ring over a caller-provided
// memory region — typically a POSIX shm mapping shared by two processes
// (tp/shm.hpp), which is the L2a transport (tiers design section 5): one
// inbound ring per participant into the sequencer, one outbound MD ring back.
//
// Layout and protocol are the classic SPSC design: producer owns `tail`,
// consumer owns `head`, each on its own cache line so the hot counters never
// false-share; each side caches the other's counter and refreshes it only when
// the ring looks full/empty, so steady-state push/pop touches one shared line
// (the slot) plus its own counter. Indices are free-running u64 (wrap at 2^64,
// i.e. never) masked by a power-of-two capacity.

namespace tp {

inline constexpr std::size_t kCacheLine = 64; // Cortex-A78AE and Apple M*

template <typename T>
class SpscRing {
    static_assert(std::is_trivially_copyable_v<T>,
                  "ring slots are raw shared memory");

    struct Header {
        // magic is atomic and written LAST with release / read with acquire:
        // a plain store could become visible before `capacity` on ARM, and an
        // early attacher would then mask indices with (capacity-1) == ~0.
        std::atomic<std::uint64_t> magic{0};
        std::uint64_t capacity = 0; // power of two
        alignas(kCacheLine) std::atomic<std::uint64_t> tail{0}; // next write
        alignas(kCacheLine) std::atomic<std::uint64_t> head{0}; // next read
    };
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "cross-process rings need address-free lock-free atomics");
    static constexpr std::uint64_t kMagic = 0x74705F72696E6731ULL; // "tp_ring1"

public:
    SpscRing() = default;

    static std::size_t bytes_for(std::size_t capacity) {
        return sizeof(Header) + capacity * sizeof(T);
    }

    // Owner side: placement-initialize the header in `mem` (bytes_for() big).
    // A non-power-of-two capacity yields an INVALID ring on both sides (a
    // non-bijective index mask would silently corrupt slots for the creator).
    static SpscRing create(void* mem, std::size_t capacity) {
        auto* h = new (mem) Header{};
        if (capacity < 2 || (capacity & (capacity - 1)) != 0) return SpscRing();
        h->capacity = capacity;
        h->magic.store(kMagic, std::memory_order_release);
        return SpscRing(h);
    }

    // Non-owner side: adopt an already-created ring. Returns a disconnected
    // ring (valid() == false) if the header doesn't look initialized.
    static SpscRing attach(void* mem) {
        auto* h = static_cast<Header*>(mem);
        return h->magic.load(std::memory_order_acquire) == kMagic ? SpscRing(h) : SpscRing();
    }

    bool valid() const { return h_ != nullptr; }
    std::uint64_t capacity() const { return h_->capacity; }

    // Producer only.
    bool try_push(const T& v) {
        const std::uint64_t t = h_->tail.load(std::memory_order_relaxed);
        if (t - cached_head_ == h_->capacity) {
            cached_head_ = h_->head.load(std::memory_order_acquire);
            if (t - cached_head_ == h_->capacity) return false; // full
        }
        slots()[t & (h_->capacity - 1)] = v;
        h_->tail.store(t + 1, std::memory_order_release);
        return true;
    }

    // Consumer only.
    bool try_pop(T& out) {
        const std::uint64_t hd = h_->head.load(std::memory_order_relaxed);
        if (hd == cached_tail_) {
            cached_tail_ = h_->tail.load(std::memory_order_acquire);
            if (hd == cached_tail_) return false; // empty
        }
        out = slots()[hd & (h_->capacity - 1)];
        h_->head.store(hd + 1, std::memory_order_release);
        return true;
    }

private:
    // Caches start from the LIVE counters, not zero: a handle constructed
    // against a mid-stream ring (reattach after a crash) must keep the
    // invariants cached_head_ <= head and head <= cached_tail_ <= tail — a
    // zero cached_tail_ would skip the emptiness check and read unpublished
    // slots. For a fresh ring both are zero, so this costs nothing.
    // Acquire, not relaxed: the other side may already be running, and try_pop
    // reads every slot below cached_tail_ without looking at `tail` again.
    explicit SpscRing(Header* h)
        : h_(h),
          cached_head_(h->head.load(std::memory_order_acquire)),
          cached_tail_(h->tail.load(std::memory_order_acquire)) {}
    T* slots() { return reinterpret_cast<T*>(reinterpret_cast<char*>(h_) + sizeof(Header)); }

    Header* h_ = nullptr;
    std::uint64_t cached_head_ = 0; // producer's view of head
    std::uint64_t cached_tail_ = 0; // consumer's view of tail
};

} // namespace tp
