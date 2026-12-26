#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

// Single-writer append-only broadcast log in shared memory — the L2a market-
// data feed [D-L2a feed fairness]. The sequencer appends; every participant
// polls the same `count` cache line and reads the same slots at its own pace.
// Equal latency comes from symmetry: there is one copy of the data, published
// once, and no per-reader push order to skew who learns first.
//
// Append-only (no wrap) keeps the reader race-free without a seqlock: a slot
// is written exactly once, strictly before the release-store of `count` that
// makes it visible, and never touched again. The cost is a bounded capacity —
// the creator sizes it for the whole match; push() returns false when full,
// which the sequencer treats as a fatal config error, not backpressure.
// Readers never block the writer, and a slow reader loses nothing (the log
// retains everything).
//
// As with the rings (tp/spsc_ring.hpp), no handle works out an address from
// shared memory (docs/l2a-fence-design.md, D-F4): the writer keeps its count
// and the capacity in its own memory, and a reader takes the capacity once,
// when it joins, and never reads past it. Players are also given the region
// read-only (tp/shm.hpp); this holds even where that fails.

namespace tp {

template <typename T>
class BroadcastLog {
    static_assert(std::is_trivially_copyable_v<T>,
                  "log slots are raw shared memory");

    struct Header {
        // Written last with release / read with acquire — see spsc_ring.hpp.
        std::atomic<std::uint64_t> magic{0};
        std::uint64_t capacity = 0;                      // read once, by attach(); never after
        alignas(64) std::atomic<std::uint64_t> count{0}; // published slots
    };
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "cross-process logs need address-free lock-free atomics");
    static constexpr std::uint64_t kMagic = 0x74705F6263617374ULL; // "tp_bcast"

public:
    BroadcastLog() = default;

    static std::size_t bytes_for(std::size_t capacity) {
        return sizeof(Header) + capacity * sizeof(T);
    }
    // The writer's handle. There is one writer, so there is one of these.
    static BroadcastLog create(void* mem, std::size_t capacity) {
        auto* h = new (mem) Header{};
        if (capacity == 0) return BroadcastLog();
        h->capacity = capacity;
        h->magic.store(kMagic, std::memory_order_release);
        return BroadcastLog(h, capacity);
    }
    // A reader's handle. Refused if the header says the log is bigger than the
    // `bytes` of memory that are really there.
    static BroadcastLog attach(void* mem, std::size_t bytes = ~std::size_t{0}) {
        auto* h = static_cast<Header*>(mem);
        if (bytes < sizeof(Header) || h->magic.load(std::memory_order_acquire) != kMagic) return BroadcastLog();
        const std::uint64_t cap = h->capacity;
        if (cap == 0 || cap > (bytes - sizeof(Header)) / sizeof(T)) return BroadcastLog();
        return BroadcastLog(h, cap);
    }

    bool valid() const { return h_ != nullptr; }
    std::uint64_t capacity() const { return cap_; }
    std::uint64_t written() const { return count_; }   // the writer's own count

    // Writer only.
    bool push(const T& v) {
        if (count_ == cap_) return false;
        slots()[count_] = v;
        h_->count.store(++count_, std::memory_order_release);
        return true;
    }

    // Reader: copy slot `cursor` if it has been published. Each reader owns
    // its cursor and advances it itself.
    bool read(std::uint64_t cursor, T& out) const {
        if (cursor >= cap_ || cursor >= h_->count.load(std::memory_order_acquire)) return false;
        out = slots()[cursor];
        return true;
    }

private:
    BroadcastLog(Header* h, std::uint64_t cap) : h_(h), cap_(cap) {}
    T* slots() const { return reinterpret_cast<T*>(reinterpret_cast<char*>(h_) + sizeof(Header)); }

    Header* h_ = nullptr;
    std::uint64_t cap_ = 0;
    std::uint64_t count_ = 0;   // writer only
};

} // namespace tp
