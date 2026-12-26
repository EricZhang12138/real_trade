#include "tp_test.hpp"
#include "pace.hpp"
#include "tp/broadcast_log.hpp"
#include "tp/config.hpp"
#include "tp/heap_ring.hpp"
#include "tp/l2a_engine.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include "tp/rng.hpp"
#include "tp/shm.hpp"
#include "tp/spsc_ring.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <set>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// A bot that means harm (docs/l2a-fence-design.md, part 1). It has to be able
// to write the region its ring buffers live in, so no fence helps here: the
// engine itself must come to no harm from anything written there. And what a
// bot is handed must not let it write the feed or resize a region.
//
// Where a header field lives, as a bot finds it (docs/l2a-league-handoff.md):
// the capacity is the second 8 bytes; the two counters are at 64 and 128 in a
// ring, and the one counter is at 64 in the feed log.

namespace {

using namespace tp;

struct Slot {
    std::uint64_t a = 0, b = 0;
};
constexpr std::size_t   kCap = 8;
constexpr std::uint64_t kGuard = 0xA5A5A5A5A5A5A5A5ULL;
constexpr std::size_t   kOffCapacity = 8, kOffTail = 64, kOffHead = 128, kOffCount = 64;

// `bytes` of memory for a ring or a log, with 32 KB of guard words on each
// side. Whatever the code under test does outside its own memory shows there.
class Guarded {
public:
    explicit Guarded(std::size_t bytes)
        : bytes_((bytes + 63) & ~std::size_t{63}),
          mem_(static_cast<std::uint64_t*>(::operator new(2 * kSide + bytes_, std::align_val_t{64}))) {
        for (std::size_t i = 0; i < (2 * kSide + bytes_) / 8; ++i) mem_.get()[i] = kGuard;
        std::memset(mine(), 0, bytes_);
    }
    char* mine() { return reinterpret_cast<char*>(mem_.get()) + kSide; }
    std::size_t bytes() const { return bytes_; }
    void set(std::size_t off, std::uint64_t v) { std::memcpy(mine() + off, &v, 8); }   // what a bot does
    std::uint64_t get(std::size_t off) { std::uint64_t v; std::memcpy(&v, mine() + off, 8); return v; }
    bool guards_whole() const {
        const std::uint64_t* w = mem_.get();
        for (std::size_t i = 0; i < kSide / 8; ++i)
            if (w[i] != kGuard || w[(kSide + bytes_) / 8 + i] != kGuard) return false;
        return true;
    }

private:
    static constexpr std::size_t kSide = 32 * 1024;
    struct Free { void operator()(std::uint64_t* p) const { ::operator delete(p, std::align_val_t{64}); } };
    std::size_t bytes_;
    std::unique_ptr<std::uint64_t, Free> mem_;
};

bool is_guard(const Slot& s) { return s.a == kGuard || s.b == kGuard; }

} // namespace

TEST_CASE("ring: a capacity and counters rewritten in shared memory cannot move a handle off its ring") {
    // The engine writes answers. The bot says the ring is huge and moves both
    // counters so that the next slot would lie just past the end of the ring.
    {
        Guarded g(SpscRing<Slot>::bytes_for(kCap));
        auto engine = SpscRing<Slot>::create(g.mine(), kCap);
        g.set(kOffCapacity, std::uint64_t{1} << 40);
        g.set(kOffTail, kCap + 3);
        g.set(kOffHead, kCap + 3);
        for (std::uint64_t i = 0; i < 100; ++i) engine.try_push({i, i});
        CHECK(g.guards_whole());
        CHECK(engine.capacity() == kCap);
    }
    // The engine reads orders. The same, and what lies past the ring must never
    // come back as an "order": the engine repeats parts of an order in its answer.
    {
        Guarded g(SpscRing<Slot>::bytes_for(kCap));
        auto engine = SpscRing<Slot>::create(g.mine(), kCap);
        g.set(kOffCapacity, std::uint64_t{1} << 40);
        g.set(kOffTail, kCap + 3);
        g.set(kOffHead, kCap + 3);
        bool leaked = false;
        Slot s;
        for (int i = 0; i < 100; ++i)
            if (engine.try_pop(s)) leaked = leaked || is_guard(s);
        CHECK(!leaked);
        CHECK(g.guards_whole());
    }
    // Whatever the three fields say, for a producer and for a consumer.
    Rng rng(20261226);
    const auto wild = [&]() -> std::uint64_t {
        switch (rng.below(5)) {
        case 0:  return rng.below(4 * kCap);                       // small and plausible
        case 1:  return ~std::uint64_t{0} - rng.below(4 * kCap);   // just below wrapping
        case 2:  return std::uint64_t{1} << rng.below(64);
        case 3:  return (std::uint64_t{1} << 34) + 7;              // the handoff's own numbers
        default: return rng.next();
        }
    };
    Guarded gp(SpscRing<Slot>::bytes_for(kCap)), gc(SpscRing<Slot>::bytes_for(kCap));
    auto producer = SpscRing<Slot>::create(gp.mine(), kCap);
    auto consumer = SpscRing<Slot>::create(gc.mine(), kCap);
    bool leaked = false;
    Slot s;
    for (int i = 0; i < 20'000; ++i) {
        for (Guarded* g : {&gp, &gc}) {
            g->set(kOffCapacity, wild());
            g->set(kOffTail, wild());
            g->set(kOffHead, wild());
        }
        producer.try_push({1, 2});
        if (consumer.try_pop(s)) leaked = leaked || is_guard(s);
    }
    CHECK(!leaked);
    CHECK(gp.guards_whole());
    CHECK(gc.guards_whole());
}

TEST_CASE("ring: a counter that cannot be true reads as empty or full, is counted, and costs only its owner") {
    {   // the engine reads; the bot owns `tail`
        Guarded g(SpscRing<Slot>::bytes_for(kCap));
        auto engine = SpscRing<Slot>::create(g.mine(), kCap);
        auto bot = SpscRing<Slot>::attach(g.mine());
        Slot s;
        for (std::uint64_t i = 0; i < 3; ++i) CHECK(bot.try_push({i, i}));
        for (std::uint64_t i = 0; i < 3; ++i) { REQUIRE(engine.try_pop(s)); CHECK(s.a == i); }
        CHECK(engine.faults() == 0);

        g.set(kOffTail, 2);                         // behind what the engine has read
        CHECK(!engine.try_pop(s));
        CHECK(engine.faults() == 1);
        g.set(kOffTail, 3 + kCap + 1);              // more than a whole ring ahead
        CHECK(!engine.try_pop(s));
        CHECK(engine.faults() == 2);
        g.set(kOffHead, 77);                        // the engine's own counter: it never reads it back
        g.set(kOffTail, 3 + 2);                     // true again: two more
        CHECK(engine.try_pop(s));
        CHECK(engine.try_pop(s));
        CHECK(!engine.try_pop(s));
        CHECK(engine.faults() == 2);
        CHECK(g.get(kOffHead) == 5);                // and it publishes its own, whatever was written over it
    }
    {   // the engine writes; the bot owns `head`
        Guarded g(SpscRing<Slot>::bytes_for(kCap));
        auto engine = SpscRing<Slot>::create(g.mine(), kCap);
        for (std::uint64_t i = 0; i < kCap; ++i) CHECK(engine.try_push({i, i}));
        CHECK(!engine.try_push({9, 9}));            // full, and that is no fault
        CHECK(engine.faults() == 0);

        g.set(kOffHead, kCap + 1);                  // read more than was ever written
        CHECK(!engine.try_push({9, 9}));
        CHECK(engine.faults() == 1);
        g.set(kOffHead, ~std::uint64_t{0});         // more than a whole ring behind
        CHECK(!engine.try_push({9, 9}));
        CHECK(engine.faults() == 2);
        g.set(kOffTail, 0);                         // the engine's own counter
        g.set(kOffHead, 2);                         // true again: room for two
        CHECK(engine.try_push({9, 9}));
        CHECK(engine.try_push({9, 9}));
        CHECK(!engine.try_push({9, 9}));
        CHECK(engine.faults() == 2);
        CHECK(g.get(kOffTail) == kCap + 2);
        CHECK(g.guards_whole());
    }
    {   // a handle taken while the header's counters contradict each other
        Guarded g(SpscRing<Slot>::bytes_for(kCap));
        SpscRing<Slot>::create(g.mine(), kCap);
        g.set(kOffTail, 100);
        g.set(kOffHead, 3);
        auto late = SpscRing<Slot>::attach(g.mine(), g.bytes());
        REQUIRE(late.valid());
        Slot s;
        CHECK(!late.try_pop(s));
        CHECK(!late.try_push({1, 1}));
        CHECK(late.faults() == 2);
    }
}

TEST_CASE("ring, feed: a header that claims more than the memory holds is refused") {
    Guarded g(SpscRing<Slot>::bytes_for(kCap));
    SpscRing<Slot>::create(g.mine(), kCap);
    CHECK(SpscRing<Slot>::attach(g.mine(), g.bytes()).valid());
    g.set(kOffCapacity, 16);                                         // a power of two, but there is room for 8
    CHECK(!SpscRing<Slot>::attach(g.mine(), g.bytes()).valid());
    g.set(kOffCapacity, 0);
    CHECK(!SpscRing<Slot>::attach(g.mine(), g.bytes()).valid());
    CHECK(!SpscRing<Slot>::attach(g.mine(), 8).valid());             // not even a header

    Guarded f(BroadcastLog<Slot>::bytes_for(kCap));
    BroadcastLog<Slot>::create(f.mine(), kCap);
    CHECK(BroadcastLog<Slot>::attach(f.mine(), f.bytes()).valid());
    f.set(kOffCapacity, std::uint64_t{1} << 40);
    CHECK(!BroadcastLog<Slot>::attach(f.mine(), f.bytes()).valid());
}

TEST_CASE("feed: its writer and its readers stay inside the log whatever the header says") {
    Guarded g(BroadcastLog<Slot>::bytes_for(kCap));
    auto writer = BroadcastLog<Slot>::create(g.mine(), kCap);
    auto reader = BroadcastLog<Slot>::attach(g.mine(), g.bytes());
    REQUIRE(reader.valid());
    g.set(kOffCapacity, std::uint64_t{1} << 40);
    g.set(kOffCount, kCap + 3);
    int pushed = 0;
    for (std::uint64_t i = 0; i < 3 * kCap; ++i) pushed += writer.push({i, i});
    CHECK(pushed == static_cast<int>(kCap));                         // its own count, its own capacity
    CHECK(writer.written() == kCap);
    CHECK(g.guards_whole());

    g.set(kOffCount, std::uint64_t{1} << 40);                        // "there is far more to read"
    Slot s;
    bool leaked = false;
    int got = 0;
    for (std::uint64_t cursor = 0; cursor < 64; ++cursor)
        if (reader.read(cursor, s)) { ++got; leaked = leaked || is_guard(s); }
    CHECK(got == static_cast<int>(kCap));
    CHECK(!leaked);
}

TEST_CASE("shm: a region's handle does not pass to a new program, and cannot resize the region") {
    auto region = ShmRegion::create(1 << 16, /*others_write=*/true);
    REQUIRE(region.valid());
    CHECK((::fcntl(region.handle(), F_GETFD) & FD_CLOEXEC) != 0);
    // Shrunk to nothing, the owner's next read of it would be a bus error
    // (measured on the Jetson). Linux: sealed. The Mac never resizes one twice.
    CHECK(::ftruncate(region.handle(), 0) != 0);
    CHECK(::ftruncate(region.handle(), 1 << 17) != 0);
    auto other = ShmRegion::map(region.handle(), /*writable=*/true);
    REQUIRE(other.valid());
    static_cast<char*>(other.data())[9] = 5;                         // its holder can still write it
    CHECK(static_cast<char*>(region.data())[9] == 5);
#if defined(__linux__)
    // Nor can its holder add a seal of its own.
    CHECK(::fcntl(region.handle(), F_ADD_SEALS, F_SEAL_FUTURE_WRITE) != 0);
#endif
}

TEST_CASE("l2a: a client checks what a region's headers say against the region's real size") {
    MatchConfig cfg = default_config(1);
    L2aConfig l2;
    l2.num_ticks = 10;
    l2.order_ring_cap = 64;
    l2.ack_ring_cap = 64;
    L2aEngine eng(cfg, l2, {"only"});
    REQUIRE(eng.valid());
    CHECK(L2aClient::connect(eng.handles(0)).valid());
    ShmRegion own = ShmRegion::map(eng.handles(0).own, /*writable=*/true);
    REQUIRE(own.valid());
    const std::uint64_t huge = std::uint64_t{1} << 30;               // a power of two, far more than the region holds
    std::memcpy(static_cast<char*>(own.data()) + kOffCapacity, &huge, 8);
    CHECK(!L2aClient::connect(eng.handles(0)).valid());
}

TEST_CASE("shm: a region made for readers cannot be written through its handle") {
    auto feed = ShmRegion::create(1 << 16, /*others_write=*/false);
    REQUIRE(feed.valid());
    CHECK((::fcntl(feed.handle(), F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(!ShmRegion::map(feed.handle(), /*writable=*/true).valid());
    auto reader = ShmRegion::map(feed.handle(), /*writable=*/false);
    REQUIRE(reader.valid());
    CHECK(::mprotect(reader.data(), reader.size(), PROT_READ | PROT_WRITE) != 0);
    CHECK(::ftruncate(feed.handle(), 0) != 0);
#if defined(__linux__)
    // A read-only handle alone can be opened again for writing through /proc
    // (measured on the Jetson). The seal is what refuses the write.
    char path[64];
    std::snprintf(path, sizeof path, "/proc/self/fd/%d", feed.handle());
    const int again = ::open(path, O_RDWR);
    if (again >= 0) {
        CHECK(::mmap(nullptr, reader.size(), PROT_READ | PROT_WRITE, MAP_SHARED, again, 0) == MAP_FAILED);
        CHECK(::write(again, "x", 1) != 1);
        ::close(again);
    }
#endif
    static_cast<char*>(feed.data())[5] = 7;                          // the owner still writes,
    CHECK(static_cast<const char*>(reader.data())[5] == 7);          // and a reader sees it

    // A write through the reader's mapping stops the writer, nobody else.
    const pid_t child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        std::signal(SIGSEGV, SIG_DFL);                               // a sanitizer would catch it and exit instead
        std::signal(SIGBUS, SIG_DFL);
        static_cast<volatile char*>(reader.data())[0] = 1;
        ::_exit(0);                                                  // reached only if the write went through
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    CHECK(!(WIFEXITED(status) && WEXITSTATUS(status) == 0));
    CHECK(static_cast<const char*>(feed.data())[0] == 0);
}

TEST_CASE("seed: a fresh seed is 62 bits and not the one before") {
    const std::uint64_t a = fresh_seed(), b = fresh_seed();
    CHECK(a != b);
    CHECK(a < (std::uint64_t{1} << 62));
    CHECK(b < (std::uint64_t{1} << 62));
}

// ---- A live match with a vandal in it ----

namespace {

std::size_t align64(std::size_t x) { return (x + 63) & ~std::size_t{63}; }

// The vandal runs in a process of its own, so that it writes while the engine
// reads, as a player's bot would. It maps its region from the handle and writes
// whatever it likes, wherever it likes, for as long as the match runs, and tells
// `ready` once it has been everywhere. (It is a fork of this test, which holds
// far more than a bot is given. What this test is about is the engine and the
// other seats, not what a bot can reach: that is the fence's test.)
[[noreturn]] void vandalize(int own, std::size_t order_cap, pid_t parent, int ready) {
    ShmRegion r = ShmRegion::map(own, /*writable=*/true);
    if (!r.valid()) ::_exit(2);
    auto* mem = static_cast<unsigned char*>(r.data());
    const std::size_t ack_ring = align64(SpscRing<OrderWire>::bytes_for(order_cap));
    const std::size_t slots = kOffHead + 64;                         // where an order ring's slots start
    const auto put = [&](std::size_t off, std::uint64_t v) { std::memcpy(mem + off, &v, 8); };
    const auto get = [&](std::size_t off) { std::uint64_t v; std::memcpy(&v, mem + off, 8); return v; };
    Rng rng(4242);
    HwClock clk;
    const std::int64_t give_up = clk.now_ns() + 30'000'000'000LL;     // never outlive a test that died
    for (std::uint64_t round = 0; ::getppid() == parent && clk.now_ns() < give_up; ++round) {
        switch (round % 4) {
        case 0:                                                      // random bytes over all of it
            for (std::size_t i = 0; i + 8 <= r.size(); i += 8) put(i, rng.next());
            break;
        case 1:                                                      // the counters of both rings
            for (const std::size_t ring : {std::size_t{0}, ack_ring}) {
                put(ring + kOffTail, rng.next() >> rng.below(64));
                put(ring + kOffHead, rng.next() >> rng.below(64));
            }
            break;
        case 2: {                                                    // a full ring of orders, some of them good
            for (std::size_t i = 0; i < order_cap; ++i) {
                OrderWire w;
                w.kind = static_cast<std::int32_t>(rng.below(8) == 0 ? rng.next() : rng.below(2));
                w.side = static_cast<std::int32_t>(rng.below(8) == 0 ? rng.next() : rng.below(2));
                w.type = static_cast<std::int32_t>(rng.below(8) == 0 ? rng.next() : rng.below(3));
                w.px = rng.below(4) == 0 ? static_cast<Price>(rng.next()) : 10'000 + rng.uniform(-30, 30);
                w.qty = rng.below(4) == 0 ? static_cast<Qty>(rng.next()) : rng.uniform(1, 5);
                w.cancel_id = static_cast<OrderId>(rng.next() >> rng.below(64));
                w.tag = 0xBAD0000000000000ULL | i;
                std::memcpy(mem + slots + i * sizeof w, &w, sizeof w);
            }
            put(kOffTail, get(kOffHead) + 1 + rng.below(order_cap));    // "these are all waiting"
            break;
        }
        default:                                                     // the handoff's recipe, on both rings
            for (const std::size_t ring : {std::size_t{0}, ack_ring}) {
                put(ring + kOffCapacity, std::uint64_t{1} << 40);
                put(ring + kOffTail, (std::uint64_t{1} << 34) + 7);
                put(ring + kOffHead, (std::uint64_t{1} << 34) + 7);
            }
            if (round == 3) { const char go = 1; if (::write(ready, &go, 1) != 1) ::_exit(3); }
        }
    }
    ::_exit(0);
}

} // namespace

TEST_CASE("l2a: a seat that overwrites its own region cannot stop the match or touch the other seats") {
    MatchConfig cfg = default_config(42);
    L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 300;
    l2.drain_ns = 5'000'000;
    l2.order_ring_cap = 64;          // not the defaults: a client has to learn the sizes from its handles
    l2.ack_ring_cap = 256;
    l2.max_msgs_per_sec = 2'000;     // the vandal's good orders are a flood
    const std::vector<std::string> names = {"maker", "taker", "vandal"};
    L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    // Fork before this test starts a thread.
    int ready[2];
    REQUIRE(::pipe(ready) == 0);
    const pid_t parent = ::getpid();
    const pid_t vandal = ::fork();
    REQUIRE(vandal >= 0);
    if (vandal == 0) vandalize(eng.handles(2).own, l2.order_ring_cap, parent, ready[1]);
    ::close(ready[1]);
    char go = 0;
    REQUIRE(::read(ready[0], &go, 1) == 1);     // the region is a wreck before the match begins
    ::close(ready[0]);

    std::atomic<bool> failed{false};
    // Maker: quotes around the hidden price on every tick, as in the live test.
    std::thread maker([&] {
        auto c = L2aClient::connect(eng.handles(0));
        if (!c.valid()) { failed = true; return; }
        FairFollower follow(cfg);
        std::vector<OrderId> live;
        MdWire md;
        AckWire ak;
        for (;;) {
            while (c.poll_ack(ak))
                if (ak.kind == 0) live.push_back(ak.oid);
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            for (OrderId id : live) c.send(OrderWire::cancel(id));
            live.clear();
            const Price fair = follow.next();
            c.send(OrderWire::limit(Side::Buy, fair - 2, 2, 1));
            c.send(OrderWire::limit(Side::Sell, fair + 2, 2, 2));
        }
    });
    // Taker: one market order a tick, numbered. It notes every answer it gets.
    std::uint64_t sent = 0, not_mine = 0;
    std::int64_t ticks_seen = 0;
    std::set<std::uint64_t> answered;
    std::set<OrderId> my_orders;
    std::thread taker([&] {
        auto c = L2aClient::connect(eng.handles(1));
        if (!c.valid()) { failed = true; return; }
        MdWire md;
        AckWire ak;
        // Every answer has to be to something this seat did: an accept or a
        // refusal of an order it sent (they carry its tag), a fill of an order
        // it was told the id of. The vandal's answers are not for this seat.
        const auto note = [&] {
            while (c.poll_ack(ak)) {
                if (ak.kind == 0 || ak.kind == 1) {
                    not_mine += ak.tag == 0 || ak.tag > sent;
                    answered.insert(ak.tag);
                    if (ak.kind == 0) my_orders.insert(ak.oid);
                } else {
                    not_mine += my_orders.count(ak.oid) == 0;
                }
            }
        };
        for (;;) {
            note();
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            ++ticks_seen;
            if (c.send(OrderWire::market(sent % 2 ? Side::Sell : Side::Buy, 1, sent + 1))) ++sent;
        }
        note();
    });

    MatchLog live_log;
    L2aTape tape;
    eng.run(&live_log, &tape);
    maker.join();
    taker.join();
    ::kill(vandal, SIGKILL);                    // ours: forked above
    ::waitpid(vandal, nullptr, 0);

    REQUIRE(!failed.load());
    CHECK(eng.ring_faults(2) > 0);              // the engine saw it, and that is all that happened
    CHECK(eng.ring_faults(0) == 0);
    CHECK(eng.ring_faults(1) == 0);
    CHECK(ticks_seen == l2.num_ticks);          // the feed is whole: every tick, then the end
    CHECK(eng.md_dropped() == 0);

    // The taker's orders on the tape are its own, in order, none skipped, and
    // each was answered. Nothing of the vandal's was booked to another seat.
    std::uint64_t next = 0;
    bool own = true, all_answered = true;
    for (const L2aTapeEvent& e : tape.events) {
        if (e.is_tick || e.msg.agent != 1) continue;
        own = own && e.tag == ++next && !e.msg.is_cancel && e.msg.order.type == OrderType::Market && e.msg.order.qty == 1;
        all_answered = all_answered && answered.count(e.tag) == 1;
    }
    CHECK(own);
    CHECK(all_answered);
    CHECK(next <= sent);
    CHECK(not_mine == 0);                       // and it was sent no answer meant for another seat
    for (const L2aTapeEvent& e : tape.events)
        if (!e.is_tick && e.msg.agent == 0) CHECK((e.tag >> 56) != 0xBA);

    MatchLog replay_log;
    l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
}

// ---- A seat that floods ----

TEST_CASE("l2a: a seat that floods is read at its cap, is told nothing more, and costs the engine nothing") {
    // Before Dec 26, 2026 each message over the cap was taken, queued and
    // answered with a refusal. A bot that sent as fast as it could put the
    // whole match behind: on the Jetson an honest neighbour went from +9,000
    // to -319,000 (the independent review of the fence). Now the excess is
    // not read at all.
    MatchConfig cfg = default_config(42);
    L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 300;
    l2.drain_ns = 5'000'000;
    l2.max_msgs_per_sec = 2'000;
    const std::vector<std::string> names = {"honest", "flood"};
    L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<bool> failed{false};
    std::uint64_t sent = 0;
    std::int64_t ticks = 0;
    std::set<std::uint64_t> answered;
    tptest::Pace pace(l2.tick_interval_ns);
    // The honest seat: an order on every fourth tick, a quarter of what the cap lets through.
    std::thread honest([&] {
        auto c = L2aClient::connect(eng.handles(0));
        if (!c.valid()) { failed = true; return; }
        MdWire md;
        AckWire ak;
        const auto note = [&] {
            while (c.poll_ack(ak))
                if (ak.kind == 0 || ak.kind == 1) answered.insert(ak.tag);
        };
        for (;;) {
            note();
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            pace.saw(md.ts);
            if (ticks++ % 4 == 0 && c.send(OrderWire::limit(Side::Buy, 9'000, 1, sent + 1))) ++sent;
        }
        note();
    });
    std::atomic<std::uint64_t> refusals{0}, answers{0};
    std::thread flood([&] {
        auto c = L2aClient::connect(eng.handles(1));
        if (!c.valid()) { failed = true; return; }
        MdWire md;
        AckWire ak;
        std::uint64_t i = 0;
        for (;;) {
            // As fast as it can: orders far below the market, which rest until
            // its position limit is used up and are refused by the match after.
            for (int k = 0; k < 64; ++k) { c.send(OrderWire::limit(Side::Buy, 100 + static_cast<Price>(i % 50), 1, i + 1)); ++i; }
            while (c.poll_ack(ak)) { ++answers; refusals += ak.kind == 1 && ak.reason == 3; }
            if (c.poll_md(md) && md.kind == 2) break;
        }
        while (c.poll_ack(ak)) { ++answers; refusals += ak.kind == 1 && ak.reason == 3; }
    });
    MatchLog live_log;
    L2aTape tape;
    eng.run(&live_log, &tape);
    honest.join();
    flood.join();
    REQUIRE(!failed.load());

    std::int64_t first = 0, last = 0;
    std::uint64_t from_flood = 0, next = 0;
    bool own = true, all_answered = true;
    for (const L2aTapeEvent& e : tape.events) {
        if (first == 0) first = e.ts;
        last = e.ts;
        if (e.is_tick) continue;
        if (e.msg.agent == 1) { ++from_flood; continue; }
        own = own && e.tag == ++next;
        all_answered = all_answered && answered.count(e.tag) == 1;
    }
    // Twenty at once, then 2,000 a second for as long as the match lasted. (On a
    // machine too busy to run the two bots during the match, less gets in.)
    const bool kept = tptest::kept_pace({&pace});
    CHECK_PACED(from_flood >= 20, kept, "the flooding bot did not get to run while the match was on");
    CHECK(from_flood <= 21 + static_cast<std::uint64_t>((last - first) * 2'000 / 1'000'000'000));
    CHECK(answers.load() <= from_flood);            // an answer for each message that was read, and for no other
    CHECK(refusals.load() == 0);
    CHECK(eng.left_waiting(1) > 0);                 // the rest is where it was put: in the flooder's own ring
    CHECK(eng.stream_stalls() == 0);                // the engine was never behind
    CHECK(own);                                     // and the honest seat's orders went through, each answered
    CHECK(all_answered);
    // Nothing of the honest seat's was held back. (A bot that handles its last
    // ticks after the match is over sends orders nobody is there to read.)
    CHECK_PACED(eng.left_waiting(0) == 0, kept, "the honest bot handled ticks after the match was over");
    MatchLog replay_log;
    l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
}

// ---- Whatever bytes arrive as an order ----

namespace {
// Notes every answer. A message's tag is its number, so `sender` says whose it was.
struct Deaf : L2Sink {
    std::vector<int> sender;
    bool wrong_seat = false;
    std::uint64_t acks = 0;
    void ack(AgentId to, const AckWire& k) override {
        ++acks;
        if (k.kind == 0 || k.kind == 1)        // an accept or a refusal: to whoever sent that message, nobody else
            wrong_seat = wrong_seat || k.tag >= sender.size() || sender[k.tag] != to;
        else                                   // a fill, or an order taken out: to a seat that exists
            wrong_seat = wrong_seat || to < 0 || to >= 3;
    }
    void md(const MdWire&) override {}
};
} // namespace

TEST_CASE("l2: 20,000 orders of random bytes are answered or refused, and the match replays") {
    MatchConfig cfg = default_config(11);
    const std::vector<std::string> names = {"a", "b", "c"};
    HeapRing<Arrival> ring(1u << 15);
    auto in = ring.producer();
    Deaf sink;
    Rng rng(99);
    const auto wild = [&]() -> std::int64_t {
        switch (rng.below(6)) {
        case 0:  return 0;
        case 1:  return -1;
        case 2:  return INT64_MAX;
        case 3:  return INT64_MIN;
        default: return static_cast<std::int64_t>(rng.next());
        }
    };
    std::int64_t ts = 1'000;
    std::uint64_t not_cancels = 0;               // a cancel is not answered; everything else is
    std::size_t for_the_match = 0;               // what the door lets through: a cancel, or an order with a
                                                 // side, a type and a size (tp/l2a_wire.hpp)
    for (int i = 0; i < 20'000; ++i) {
        Arrival a;
        a.kind = Arrival::Kind::Order;
        a.agent = static_cast<int>(rng.below(3));
        a.ts = ts += 10;
        for (std::size_t b = 0; b + 8 <= sizeof a.w; b += 8) {       // every byte, padding included
            const std::uint64_t v = rng.next();
            std::memcpy(reinterpret_cast<char*>(&a.w) + b, &v, 8);
        }
        if (rng.below(4) != 0) {                                     // mostly: a real kind, so that the fields get looked at
            a.w.kind = static_cast<std::int32_t>(rng.below(8) == 0 ? rng.uniform(-2, 5) : rng.below(2));
            a.w.side = static_cast<std::int32_t>(rng.below(3));
            a.w.type = static_cast<std::int32_t>(rng.below(4));
            a.w.px = rng.below(3) == 0 ? wild() : 10'000 + rng.uniform(-50, 50);
            a.w.qty = rng.below(3) == 0 ? wild() : rng.uniform(1, 9);
        }
        a.w.tag = static_cast<std::uint64_t>(i);                      // the message's number
        sink.sender.push_back(a.agent);
        not_cancels += a.w.kind != 1;
        for_the_match += a.w.kind == 1 || (a.w.kind == 0 && a.w.qty > 0 && (a.w.side == 0 || a.w.side == 1) &&
                                           a.w.type >= 0 && a.w.type <= 2);
        REQUIRE(in.try_push(a));
    }
    Arrival end;
    end.kind = Arrival::Kind::End;
    end.ts = ts + 10;
    REQUIRE(in.try_push(end));

    L2Match match(cfg, names, sink);
    MatchLog log;
    L2aTape tape;
    const MatchResult res = match.run(ring.consumer(), &log, &tape, false);
    CHECK(sink.acks >= not_cancels);             // each was accepted or refused; some also traded
    CHECK(!sink.wrong_seat);
    CHECK(res.total_volume > 0);                 // and some of it was a real match
    CHECK(tape.events.size() == for_the_match);  // the rest was refused at the door and never reached it
    CHECK(for_the_match > 5'000);
    CHECK(for_the_match < 15'000);
    MatchLog replay;
    l2a_replay(cfg, names, tape, &replay);
    CHECK(replay.hash() == log.hash());
}
