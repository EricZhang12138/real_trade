#include "tp/l2a_engine.hpp"
#include "tp/pin.hpp"
#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace tp {

namespace {

std::size_t align64(std::size_t x) { return (x + 63) & ~static_cast<std::size_t>(63); }

} // namespace

L2aEngine::L2aEngine(MatchConfig cfg, L2aConfig l2, std::vector<std::string> names)
    : l2_(std::move(l2)),
      n_(static_cast<int>(names.size())),
      level_(cfg.data_level),
      match_(std::move(cfg), std::move(names), *this),
      refused_(static_cast<std::size_t>(n_), 0),      // n_, not names: match_ has taken those by now
      joined_(static_cast<std::size_t>(n_), false) {
    md_region_ = ShmRegion::create(BroadcastLog<MdWire>::bytes_for(l2_.md_capacity), /*others_write=*/false);
    if (!md_region_.valid()) return;
    md_ = BroadcastLog<MdWire>::create(md_region_.data(), l2_.md_capacity);

    const std::size_t ord_bytes = align64(SpscRing<OrderWire>::bytes_for(l2_.order_ring_cap));
    const std::size_t ack_bytes = align64(SpscRing<AckWire>::bytes_for(l2_.ack_ring_cap));
    for (int i = 0; i < n_; ++i) {
        ShmRegion r = ShmRegion::create(ord_bytes + ack_bytes, /*others_write=*/true);
        if (!r.valid()) return;
        in_.push_back(SpscRing<OrderWire>::create(r.data(), l2_.order_ring_cap));
        ack_.push_back(SpscRing<AckWire>::create(static_cast<char*>(r.data()) + ord_bytes,
                                                 l2_.ack_ring_cap));
        if (!in_.back().valid() || !ack_.back().valid()) return; // bad ring capacity
        p_regions_.push_back(std::move(r));
    }
    if (!HeapRing<Arrival>::valid_capacity(l2_.stream_cap)) return;
    // Every tick broadcasts one MD event and the final slot is reserved for
    // End — an md_capacity that cannot even hold the ticks is a config error.
    if (static_cast<std::int64_t>(l2_.md_capacity) < l2_.num_ticks + 1) return;
    // With a message cap, the log can be shown to hold the whole match: a
    // smaller one is refused here, before anyone has joined.
    if (l2_.md_capacity < l2_.md_needed(n_, level_)) return;
    valid_ = true;
}

// Full ack rings drop acks: the engine never waits for a participant.
void L2aEngine::ack(AgentId to, const AckWire& k) {
    ack_[static_cast<std::size_t>(to)].try_push(k);
}

// Reserve the last slot for End-of-match: if the log fills mid-match the feed
// degrades (md_dropped_ counts it, the tape is unaffected), but End always
// lands — otherwise every participant would busy-spin forever waiting for it.
void L2aEngine::md(const MdWire& m) {
    if (m.kind == 2 || md_.written() + 1 < md_.capacity()) {
        md_.push(m);
    } else {
        ++md_dropped_;
    }
}

int L2aEngine::wait_joined(std::int64_t timeout_ns) {
    const std::int64_t until = clk_.now_ns() + timeout_ns;
    for (;;) {
        int n = 0;
        for (int a = 0; a < n_; ++a) {
            const auto i = static_cast<std::size_t>(a);
            // One look a seat a round. What a seat sends before it has said
            // hello is not an order, whatever it is: it is dropped.
            OrderWire w;
            if (!joined_[i] && in_[i].try_pop(w)) joined_[i] = w.kind == OrderWire::kHello;
            n += joined_[i];
        }
        if (n == n_ || clk_.now_ns() >= until) return n;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

// The watcher: the one place arrival order is decided. It does nothing but peek
// at the rings, read the clock and append to the stream, so a pass stays short
// no matter how busy the matcher is.
void L2aEngine::watch(SpscRing<Arrival> out, std::int64_t t0) {
    if (l2_.watch_core >= 0) pin_this_thread(l2_.watch_core);
    const auto put = [&](const Arrival& x) {
        if (out.try_push(x)) return;
        ++stream_stalls_;
        while (!out.try_push(x)) {}
    };
    TickTimer timer(t0, l2_.tick_interval_ns, l2_.num_ticks, l2_.drain_ns);
    // The message cap: how many each ring has handed in during this second.
    const int cap = l2_.max_msgs_per_sec;
    std::vector<int> used(static_cast<std::size_t>(n_), 0);
    std::int64_t second_ends = t0 + 1'000'000'000;
    Arrival x;
    // Tie arbitration. Plain rotation is NOT pairwise fair: with n rings, ring i
    // precedes ring j in (n-(j-i)) of the n phases, so when two messages are
    // present in the same pass, the lower index wins 2:1 at n=3 — measured
    // exactly that on the nano. A uniform random start AND direction makes every
    // pair's precedence (n-(j-i))/n forward and (j-i)/n backward: exactly 1/2 on
    // average. xorshift64 seeded off the clock; this arbitration is live-only
    // (the tape records the resulting order, replay never re-draws it).
    std::uint64_t arb = static_cast<std::uint64_t>(t0) | 1u;

    while (true) {
        const std::int64_t now = clk_.now_ns();
        if (timer.due(now)) {
            x.kind = Arrival::Kind::Tick;
            x.ts = now;
            put(x);
            continue; // catch up owed ticks before the next pass
        }
        if (timer.over(now)) break;
        if (cap > 0 && now >= second_ends) {    // a new second: everyone starts from nothing again
            second_ends = now + 1'000'000'000;
            std::fill(used.begin(), used.end(), 0);
        }
        // One message per ring per pass (a flooder gains nothing), randomized
        // start + direction per pass (see above).
        arb ^= arb << 13; arb ^= arb >> 7; arb ^= arb << 17;
        const int start = n_ > 0 ? static_cast<int>(arb % static_cast<std::uint64_t>(n_)) : 0;
        // Second draw for direction: a bit of the same word is not independent
        // of (word % n) for non-power-of-2 n, so pairwise 1/2 would be off by
        // ~2^-32. Immaterial, but a second step makes the proof exact.
        arb ^= arb << 13; arb ^= arb >> 7; arb ^= arb << 17;
        const int dir = (arb & 1) ? 1 : n_ - 1; // +1 or -1 mod n
        int found = 0;
        for (int k = 0; k < n_; ++k) {
            const int a = (start + k * dir) % n_;
            if (!in_[static_cast<std::size_t>(a)].try_pop(x.w)) continue;
            if (x.w.kind == OrderWire::kHello) continue;      // "I have joined": nothing to stamp or to answer
            x.kind = Arrival::Kind::Order;
            if (cap > 0 && ++used[static_cast<std::size_t>(a)] > cap) {
                x.kind = Arrival::Kind::Refuse;           // answered with reject reason 3; never applied, taped or published
                ++refused_[static_cast<std::size_t>(a)];
            }
            x.agent = a;
            x.ts = clk_.now_ns();
            put(x);
            ++found;
        }
        if (found > 1) ++tied_passes_;
    }
    x.kind = Arrival::Kind::End;
    x.ts = clk_.now_ns();
    put(x);
}

MatchResult L2aEngine::run(MatchLog* log, L2aTape* tape) {
    if (!valid_) return match_.result(log);
    const HeapRing<Arrival> stream(l2_.stream_cap);
    const SpscRing<Arrival> from_watcher = stream.consumer();
    std::thread watcher(&L2aEngine::watch, this, stream.producer(), clk_.now_ns());
    const MatchResult res = match_.run(from_watcher, log, tape, /*yield_idle=*/false);
    watcher.join();
    return res;
}

// Everything a participant needs to know is in the two regions: how big they
// are (from the handles), and how big each ring and the log is (from their
// headers, which the engine wrote and which are checked against those sizes).
L2aClient L2aClient::connect(L2aHandles h) {
    L2aClient c;
    c.md_region_ = ShmRegion::map(h.feed, /*writable=*/false);
    c.p_region_ = ShmRegion::map(h.own, /*writable=*/true);
    if (!c.md_region_.valid() || !c.p_region_.valid()) return c;
    c.md_ = BroadcastLog<MdWire>::attach(c.md_region_.data(), c.md_region_.size());
    c.orders_ = SpscRing<OrderWire>::attach(c.p_region_.data(), c.p_region_.size());
    if (!c.md_.valid() || !c.orders_.valid()) return c;
    const std::size_t ord_bytes = align64(SpscRing<OrderWire>::bytes_for(c.orders_.capacity()));
    if (ord_bytes >= c.p_region_.size()) return c;
    c.acks_ = SpscRing<AckWire>::attach(static_cast<char*>(c.p_region_.data()) + ord_bytes,
                                        c.p_region_.size() - ord_bytes);
    c.valid_ = c.acks_.valid();
    if (c.valid_) c.orders_.try_push(OrderWire::hello());
    return c;
}

} // namespace tp
