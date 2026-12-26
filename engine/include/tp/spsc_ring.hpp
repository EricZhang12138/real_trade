#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

// Single-producer / single-consumer lock-free ring over a caller-provided
// memory region — typically a POSIX shm mapping shared by two processes
// (tp/shm.hpp), which is the L2a transport (tiers design section 5): one
// inbound ring per participant into the sequencer, one ring of answers back.
//
// Layout and protocol are the classic SPSC design: producer owns `tail`,
// consumer owns `head`, each on its own cache line so the hot counters never
// false-share; each side caches the other's counter and refreshes it only when
// the ring looks full/empty. Indices are free-running u64 (wrap at 2^64, i.e.
// never) masked by a power-of-two capacity.
//
// The other side may be hostile (docs/l2a-fence-design.md, D-F1, D-F2): a bot
// has to be able to write the region its rings live in. So a handle works out
// addresses only from what it keeps in its own memory: the capacity and its own
// counter. From shared memory it takes the other side's counter, which it
// checks, and the slots. A counter that cannot be true makes the ring read as
// empty (to a consumer) or full (to a producer) and is counted in faults().
// Whoever lies about its counter loses its own messages and nothing else.
//
// Because a handle carries its own counter, one side of a ring is one handle:
// two copies used in turn would each be behind the other.

namespace tp {

inline constexpr std::size_t kCacheLine = 64; // Cortex-A78AE and Apple M*

template <typename T>
class SpscRing {
    static_assert(std::is_trivially_copyable_v<T>,
                  "ring slots are raw shared memory");

    struct Header {
        // magic is atomic and written LAST with release / read with acquire:
        // a plain store could become visible before `capacity` on ARM, and an
        // early attacher would then read a capacity of 0.
        std::atomic<std::uint64_t> magic{0};
        std::uint64_t capacity = 0; // power of two. Read once, by attach(); never after.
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
    static bool valid_capacity(std::size_t c) { return c >= 2 && (c & (c - 1)) == 0; }

    // Owner side: placement-initialize the header in `mem` (bytes_for() big).
    // A non-power-of-two capacity yields an INVALID ring on both sides (a
    // non-bijective index mask would silently corrupt slots for the creator).
    static SpscRing create(void* mem, std::size_t capacity) {
        auto* h = new (mem) Header{};
        if (!valid_capacity(capacity)) return SpscRing();
        h->capacity = capacity;
        h->magic.store(kMagic, std::memory_order_release);
        return SpscRing(h, capacity);
    }

    // Non-owner side: adopt an already-created ring. Returns a disconnected
    // ring (valid() == false) if the header doesn't look initialized, or says
    // the ring is bigger than the `bytes` of memory that are really there.
    static SpscRing attach(void* mem, std::size_t bytes = ~std::size_t{0}) {
        auto* h = static_cast<Header*>(mem);
        if (bytes < sizeof(Header) || h->magic.load(std::memory_order_acquire) != kMagic) return SpscRing();
        const std::uint64_t cap = h->capacity;
        if (!valid_capacity(cap) || cap > (bytes - sizeof(Header)) / sizeof(T)) return SpscRing();
        return SpscRing(h, cap);
    }

    bool valid() const { return h_ != nullptr; }
    std::uint64_t capacity() const { return cap_; }
    // Times the other side's counter could not be true.
    std::uint64_t faults() const { return faults_; }

    // Producer only.
    bool try_push(const T& v) {
        if (tail_ - head_seen_ >= cap_) {
            const std::uint64_t hd = h_->head.load(std::memory_order_acquire);
            if (tail_ - hd > cap_) { ++faults_; return false; }   // ahead of what we wrote, or more than a ring behind
            head_seen_ = hd;
            if (tail_ - hd == cap_) return false; // full
        }
        slots()[tail_ & (cap_ - 1)] = v;
        h_->tail.store(++tail_, std::memory_order_release);
        return true;
    }

    // Consumer only: how many messages are waiting to be read, by the producer's
    // word. A count that cannot be true is 0.
    std::uint64_t waiting() const {
        const std::uint64_t n = h_->tail.load(std::memory_order_acquire) - head_;
        return n > cap_ ? 0 : n;
    }

    // Consumer only. `out` is a copy: check it, never the slot it came from,
    // which the producer can rewrite at any moment.
    bool try_pop(T& out) {
        if (head_ == tail_seen_) {
            const std::uint64_t t = h_->tail.load(std::memory_order_acquire);
            if (t - head_ > cap_) { ++faults_; return false; }    // behind what we read, or more than a ring ahead
            tail_seen_ = t;
            if (t == head_) return false; // empty
        }
        out = slots()[head_ & (cap_ - 1)];
        h_->head.store(++head_, std::memory_order_release);
        return true;
    }

private:
    // Counters start from the LIVE header, not zero: a handle taken against a
    // mid-stream ring (reattach after a crash) carries on where the last one
    // stopped. For a fresh ring both are zero, so this costs nothing.
    // Acquire, not relaxed: the other side may already be running, and try_pop
    // reads every slot below tail_seen_ without looking at `tail` again.
    SpscRing(Header* h, std::uint64_t cap)
        : h_(h), cap_(cap),
          tail_(h->tail.load(std::memory_order_acquire)),
          head_(h->head.load(std::memory_order_acquire)),
          head_seen_(head_), tail_seen_(tail_) {
        // A header whose counters cannot both be true: look full and empty, so
        // the first push or pop reads the other side's counter and checks it.
        if (tail_ - head_ > cap_) { head_seen_ = tail_ - cap_; tail_seen_ = head_; }
    }
    T* slots() { return reinterpret_cast<T*>(reinterpret_cast<char*>(h_) + sizeof(Header)); }

    Header* h_ = nullptr;
    std::uint64_t cap_ = 0;
    std::uint64_t tail_ = 0;       // producer: its own counter
    std::uint64_t head_ = 0;       // consumer: its own counter
    std::uint64_t head_seen_ = 0;  // producer: the consumer's counter, as last read and checked
    std::uint64_t tail_seen_ = 0;  // consumer: the producer's counter, as last read and checked
    std::uint64_t faults_ = 0;
};

} // namespace tp
