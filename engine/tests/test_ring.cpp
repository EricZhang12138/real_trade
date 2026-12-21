#include "tp_test.hpp"
#include "tp/shm.hpp"
#include "tp/spsc_ring.hpp"

#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

// In-process checks of the L2a transport pieces. The ring works over any
// memory, so FIFO/wraparound/full/empty run on a heap buffer; the shm test
// and the two-pinned-cores latency numbers live in apps/bench_ring.cpp.

namespace {
struct Slot {
    std::uint64_t seq = 0;
    std::uint64_t payload = 0;
};
} // namespace

TEST_CASE("ring: rejects non-power-of-two capacity on BOTH sides") {
    std::vector<char> mem(tp::SpscRing<Slot>::bytes_for(24));
    tp::SpscRing<Slot> ring = tp::SpscRing<Slot>::create(mem.data(), 24);
    CHECK(!ring.valid());   // the creator must not get a corrupting mask
    CHECK(!tp::SpscRing<Slot>::attach(mem.data()).valid());
}

TEST_CASE("ring: a handle attached mid-stream stays consistent") {
    // Reattach after a crash: fresh handles must initialize their cached
    // counters from the live header, or the emptiness check is skipped and
    // unpublished slots get read.
    constexpr std::size_t kCap = 8;
    std::vector<char> mem(tp::SpscRing<Slot>::bytes_for(kCap));
    auto prod = tp::SpscRing<Slot>::create(mem.data(), kCap);
    auto cons = tp::SpscRing<Slot>::attach(mem.data());
    REQUIRE(cons.valid());
    Slot s{};
    for (std::uint64_t i = 0; i < 5; ++i) CHECK(prod.try_push({i, i}));
    for (std::uint64_t i = 0; i < 5; ++i) REQUIRE(cons.try_pop(s));

    auto cons2 = tp::SpscRing<Slot>::attach(mem.data()); // "restarted" consumer
    REQUIRE(cons2.valid());
    CHECK(!cons2.try_pop(s));                 // ring is drained: must be empty
    CHECK(prod.try_push({99, 99}));
    REQUIRE(cons2.try_pop(s));
    CHECK(s.seq == 99);

    auto prod2 = tp::SpscRing<Slot>::attach(mem.data()); // "restarted" producer
    for (std::uint64_t i = 0; i < kCap; ++i) CHECK(prod2.try_push({i, i}));
    CHECK(!prod2.try_push({100, 100}));       // correctly reports full
}

TEST_CASE("ring: FIFO order, full and empty behavior") {
    constexpr std::size_t kCap = 8;
    std::vector<char> mem(tp::SpscRing<Slot>::bytes_for(kCap));
    auto prod = tp::SpscRing<Slot>::create(mem.data(), kCap);
    auto cons = tp::SpscRing<Slot>::attach(mem.data());
    REQUIRE(cons.valid());

    Slot s{};
    CHECK(!cons.try_pop(s)); // starts empty
    for (std::uint64_t i = 0; i < kCap; ++i) CHECK(prod.try_push({i, i * 3}));
    CHECK(!prod.try_push({99, 99})); // full
    for (std::uint64_t i = 0; i < kCap; ++i) {
        REQUIRE(cons.try_pop(s));
        CHECK(s.seq == i);
        CHECK(s.payload == i * 3);
    }
    CHECK(!cons.try_pop(s)); // drained
}

TEST_CASE("ring: wraparound keeps order across many laps") {
    constexpr std::size_t kCap = 8;
    std::vector<char> mem(tp::SpscRing<Slot>::bytes_for(kCap));
    auto prod = tp::SpscRing<Slot>::create(mem.data(), kCap);
    auto cons = tp::SpscRing<Slot>::attach(mem.data());
    REQUIRE(cons.valid());

    bool ok = true;
    std::uint64_t next_pop = 0;
    for (std::uint64_t i = 0; i < 10'000 && ok; ++i) {
        if (!prod.try_push({i, 0})) ok = false;
        if (i % 3 == 2) { // drain in bursts so head/tail wrap at different laps
            Slot s{};
            for (int k = 0; k < 3; ++k) {
                if (!cons.try_pop(s) || s.seq != next_pop++) ok = false;
            }
        }
    }
    CHECK(ok);
}

TEST_CASE("ring: cross-thread transfer preserves order and content") {
    constexpr std::size_t kCap = 1024;
    constexpr std::uint64_t kN = 1'000'000;
    std::vector<char> mem(tp::SpscRing<Slot>::bytes_for(kCap));
    auto prod = tp::SpscRing<Slot>::create(mem.data(), kCap);
    auto cons = tp::SpscRing<Slot>::attach(mem.data());
    REQUIRE(cons.valid());

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kN; ++i) {
            while (!prod.try_push({i, i ^ 0x9E3779B97F4A7C15ULL})) {}
        }
    });
    std::uint64_t popped = 0, misorder = 0, corrupt = 0;
    Slot s{};
    while (popped < kN) {
        if (!cons.try_pop(s)) continue;
        if (s.seq != popped) ++misorder;
        if (s.payload != (s.seq ^ 0x9E3779B97F4A7C15ULL)) ++corrupt;
        ++popped;
    }
    producer.join();
    CHECK(misorder == 0);
    CHECK(corrupt == 0);
    CHECK(!cons.try_pop(s));
}

TEST_CASE("shm: create/open share one region, owner cleans up") {
    const char* kName = "/tp_test_shm";
    auto owner = tp::ShmRegion::create(kName, 4096);
    REQUIRE(owner.valid());
    auto other = tp::ShmRegion::open(kName, 4096);
    REQUIRE(other.valid());

    // Writes through one mapping are visible through the other.
    static_cast<std::uint64_t*>(owner.data())[0] = 0xFEEDFACEULL;
    CHECK(static_cast<std::uint64_t*>(other.data())[0] == 0xFEEDFACEULL);

    // A ring placed in the region works across the two mappings.
    auto prod = tp::SpscRing<Slot>::create(owner.data(), 16);
    auto cons = tp::SpscRing<Slot>::attach(other.data());
    REQUIRE(cons.valid());
    CHECK(prod.try_push({7, 42}));
    Slot s{};
    REQUIRE(cons.try_pop(s));
    CHECK(s.payload == 42);
}
