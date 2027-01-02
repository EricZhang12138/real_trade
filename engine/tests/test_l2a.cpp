#include "tp_test.hpp"
#include "pace.hpp"
#include "tp/l2a_engine.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include "tp/rng.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

// D3: the L2a driver. Real timing is not reproducible, so what IS testable:
// (1) replay of a tape is deterministic (hand-built tape, no clock at all),
// (2) a live match over real shm transport produces a tape whose replay
//     re-records a bit-identical log hash — whatever the timing happened to be.

namespace {

tp::L2aTapeEvent tick_ev(std::int64_t ts, tp::Price fair) {
    tp::L2aTapeEvent e;
    e.is_tick = true;
    e.ts = ts;
    e.fair = fair;
    return e;
}

tp::L2aTapeEvent msg_ev(std::int64_t ts, tp::Seq seq, tp::AgentId a, tp::NewOrder no) {
    tp::L2aTapeEvent e;
    e.ts = ts;
    e.msg = tp::SeqMsg{ts, seq, a, false, no, 0};
    return e;
}

// Five events written by hand: alice bids, bob sells into her, the price moves,
// alice cancels what is left.
tp::L2aTape hand_built_tape() {
    tp::L2aTape tape;
    tape.events.push_back(tick_ev(1'000, 10'000));
    tape.events.push_back(msg_ev(1'500, 1, 0, {tp::Side::Buy, tp::OrderType::Limit, 9'999, 5}));
    tape.events.push_back(msg_ev(1'600, 2, 1, {tp::Side::Sell, tp::OrderType::Limit, 9'999, 3}));
    tape.events.push_back(tick_ev(2'000, 10'010));
    {   // cancel the resting remainder of order 1
        tp::L2aTapeEvent e;
        e.ts = 2'100;
        e.msg = tp::SeqMsg{2'100, 3, 0, true, tp::NewOrder{}, 1};
        tape.events.push_back(e);
    }
    return tape;
}

// A long recording of a match that nobody played: every event comes from one
// seeded stream, with no clock and no thread. It is what a real match could
// have recorded. Times and sequence numbers go up, every message is from a
// real seat with a side and a type that exist and a size above zero (the door
// of a real match lets nothing else through), and the price moves as the
// match's own seeded market moves it. Past the door the players are rough:
// prices and sizes on both sides of every limit, and cancels of orders that
// are gone, someone else's, or were never there.
struct MadeUpRecording {
    tp::L2aTape tape;
    int price_moves = 0;
    int orders = 0, cancels = 0;
    int trades = 0;          // fills
    int refused = 0;         // orders the core turned down
    int cancels_that_hit = 0;
    int dropped_own = 0;     // resting orders removed so that a seat does not trade with itself
    int two_sided = 0;       // price moves that found both a bid and an ask in the book
};

MadeUpRecording made_up_recording(const tp::MatchConfig& cfg, int seats, int events) {
    MadeUpRecording out;
    tp::Rng rng = tp::make_stream(cfg.seed, "made-up-recording");
    tp::Market market = tp::Market::of(cfg);
    // Stands in for the engine while the recording is made: a player cancels
    // orders it was told are resting, so something has to know which ones are.
    tp::MatchCore core(cfg);
    core.init_agents(seats);
    std::vector<tp::Trade> trades;
    std::vector<tp::RejectRecord> rejects;
    std::vector<tp::OrderId> dropped;

    std::int64_t ts = 0;
    tp::Seq seq = 1;
    for (int i = 0; i < events; ++i) {
        ts += 1 + static_cast<std::int64_t>(rng.below(2'000));
        if (i % 20 == 0) {   // a price move
            const tp::Price fair = market.advance();
            core.set_fair(fair);
            const tp::BookSnapshot snap = core.book().snapshot();
            if (!snap.bids.empty() && !snap.asks.empty()) ++out.two_sided;
            out.tape.events.push_back(tick_ev(ts, fair));
            ++out.price_moves;
            continue;
        }

        tp::SeqMsg m;
        m.ts = ts;
        m.seq = seq++;
        m.agent = static_cast<tp::AgentId>(rng.below(static_cast<std::uint64_t>(seats)));
        const std::vector<tp::OpenOrder> mine = core.book().orders_of(m.agent);
        if (rng.below(5) == 0) {
            m.is_cancel = true;
            if (!mine.empty() && rng.below(4) != 0)   // one of its own resting orders
                m.cancel_id = mine[static_cast<std::size_t>(rng.below(mine.size()))].id;
            else                                      // gone, someone else's, or never there
                m.cancel_id = static_cast<tp::OrderId>(
                                  rng.below(static_cast<std::uint64_t>(core.next_oid()) + 10)) - 5;
            ++out.cancels;
        } else {
            m.order.side = rng.below(2) ? tp::Side::Buy : tp::Side::Sell;
            const std::uint64_t type = rng.below(10);
            m.order.type = type == 0 ? tp::OrderType::Market
                         : type == 1 ? tp::OrderType::Ioc : tp::OrderType::Limit;
            switch (rng.below(16)) {
            case 0: m.order.px = 0; break;
            case 1: m.order.px = -static_cast<tp::Price>(rng.below(1'000)); break;
            case 2: m.order.px = cfg.px_max - 10 + static_cast<tp::Price>(rng.below(20)); break;   // both sides of the highest price
            default: m.order.px = market.fair() - 6 + static_cast<tp::Price>(rng.below(13));       // around the price
            }
            switch (rng.below(16)) {
            case 0: m.order.qty = cfg.qty_max - 10 + static_cast<tp::Qty>(rng.below(20)); break;          // both sides of the largest size
            case 1: m.order.qty = cfg.position_limit - 10 + static_cast<tp::Qty>(rng.below(20)); break;  // both sides of the position limit
            default: m.order.qty = 1 + static_cast<tp::Qty>(rng.below(10));
            }
            ++out.orders;
        }

        trades.clear();
        rejects.clear();
        dropped.clear();
        core.apply(m, trades, rejects, &dropped);
        out.trades += static_cast<int>(trades.size());
        out.refused += static_cast<int>(rejects.size());
        out.dropped_own += static_cast<int>(dropped.size());
        if (m.is_cancel && core.book().orders_of(m.agent).size() < mine.size()) ++out.cancels_that_hit;

        tp::L2aTapeEvent e;
        e.ts = ts;
        e.msg = m;
        out.tape.events.push_back(e);
    }
    return out;
}

} // namespace

TEST_CASE("l2a: replay of a hand-built tape is deterministic and settles correctly") {
    tp::MatchConfig cfg = tp::default_config(7);
    const std::vector<std::string> names = {"alice", "bob"};
    const tp::L2aTape tape = hand_built_tape();

    tp::MatchLog log1, log2;
    const tp::MatchResult r1 = tp::l2a_replay(cfg, names, tape, &log1);
    const tp::MatchResult r2 = tp::l2a_replay(cfg, names, tape, &log2);

    CHECK(log1.hash() == log2.hash());
    CHECK(r1.total_volume == 3);
    CHECK(r1.final_fair == 10'010);
    // alice bought 3 @ 9999 (fees default 0 at this config? settle check via identity)
    bool found_alice = false;
    for (const auto& o : r1.outcomes)
        if (o.name == "alice") {
            found_alice = true;
            CHECK(o.position == 3);
        }
    CHECK(found_alice);
}

// Golden regression for real time (docs/real-time-only-design.md, D-R4). A
// real-time match cannot be played again from its seed, so what is pinned is
// the replay of a recording: the same recording must give the same log, byte
// for byte, on every machine and after every change. Before Jan 2, 2027 a
// replay was only ever compared with the live run or with a second replay. A
// change to what the log says, or to what the core does with a message,
// changes both sides alike, and no test noticed.
//
// Re-pin only on purpose, and write down why, as for the L0 golden in
// test_determinism.cpp. Pinned Jan 2, 2027 with Apple clang 17; gcc on Linux
// (x86 and ARM) must give the same numbers.
TEST_CASE("golden: the replay of the hand-built recording is pinned") {
    tp::MatchLog log;
    tp::l2a_replay(tp::default_config(7), {"alice", "bob"}, hand_built_tape(), &log);
    std::printf("    [golden-L2] hand-built recording hash=%llu\n", (unsigned long long)log.hash());
    constexpr std::uint64_t GOLDEN = 16927473116291581158ULL;
    CHECK(log.hash() == GOLDEN);
}

// The hand-built recording has five events: no refused order, no market order,
// nothing on the ask side. This one has 20,000, and the checks before the hash
// say what is in it, so that a pin of a recording in which nothing happens
// cannot pass for a net.
TEST_CASE("golden: the replay of a long made-up recording is pinned") {
    const tp::MatchConfig cfg = tp::default_config(42);
    const std::vector<std::string> names = {"ann", "ben", "cat", "dan"};
    const MadeUpRecording m = made_up_recording(cfg, 4, 20'000);
    CHECK(m.tape.events.size() == 20'000);
    CHECK(m.price_moves == 1'000);
    CHECK(m.trades > 0);
    CHECK(m.refused > 0);
    CHECK(m.cancels_that_hit > 0);
    CHECK(m.dropped_own > 0);
    CHECK(m.two_sided > 0);

    tp::MatchLog log, again;
    const tp::MatchResult r = tp::l2a_replay(cfg, names, m.tape, &log);
    tp::l2a_replay(cfg, names, m.tape, &again);
    CHECK(again.hash() == log.hash());
    std::printf("    [golden-L2] made-up recording: %d orders, %d cancels (%d hit), %d trades, "
                "%d refused, %d dropped own, %d of %d price moves two-sided, volume %lld, hash=%llu\n",
                m.orders, m.cancels, m.cancels_that_hit, m.trades, m.refused, m.dropped_own,
                m.two_sided, m.price_moves, (long long)r.total_volume, (unsigned long long)log.hash());
    constexpr std::uint64_t GOLDEN = 17372707520340870119ULL;
    CHECK(log.hash() == GOLDEN);
}

TEST_CASE("l2a: live shm match replays to an identical tape hash") {
    tp::MatchConfig cfg = tp::default_config(42);
    tp::L2aConfig l2;
    l2.tick_interval_ns = 500'000; // 2 kHz ticks
    l2.num_ticks = 300;            // ~150 ms match: time to trade even on a crowded machine
    l2.drain_ns = 5'000'000;
    const std::vector<std::string> names = {"maker", "taker"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<bool> failed{false};
    tptest::Pace maker_pace(l2.tick_interval_ns), taker_pace(l2.tick_interval_ns);

    // Maker: on every tick, cancel yesterday's quotes and re-quote fair +/- 2.
    // The feed does not carry the fair price; this is one of our own bots, so
    // it follows it from the match seed.
    std::thread maker([&] {
        auto c = tp::L2aClient::connect(eng.handles(0));
        if (!c.valid()) { failed = true; return; }
        tp::FairFollower follow(cfg);
        std::vector<tp::OrderId> live;
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak))
                if (ak.kind == 0) live.push_back(ak.oid);
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            maker_pace.saw(md.ts);
            for (tp::OrderId id : live) c.send(tp::OrderWire::cancel(id));
            live.clear();
            if (md.a != 0) failed = true;         // nothing about the fair price is on the feed
            const tp::Price fair = follow.next();
            c.send(tp::OrderWire::limit(tp::Side::Buy, fair - 2, 2, 1));
            c.send(tp::OrderWire::limit(tp::Side::Sell, fair + 2, 2, 2));
        }
    });

    // Taker: alternate market buy / market sell 1 each tick (stays inside the
    // position limit, crosses the maker whenever a quote rests).
    std::thread taker([&] {
        auto c = tp::L2aClient::connect(eng.handles(1));
        if (!c.valid()) { failed = true; return; }
        bool buy = true;
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            taker_pace.saw(md.ts);
            c.send(tp::OrderWire::market(buy ? tp::Side::Buy : tp::Side::Sell, 1, 3));
            buy = !buy;
        }
    });

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    maker.join();
    taker.join();

    REQUIRE(!failed.load());
    CHECK(eng.fair_trace().size() == 300);
    CHECK_PACED(live.total_volume > 0, tptest::kept_pace({&maker_pace, &taker_pace}),   // the race actually traded
                "the maker and the taker did not get to act in time");
    CHECK(!tape.events.empty());

    // The acceptance gate: the recorded tape re-feeds MatchCore bit-identically.
    tp::MatchLog replay_log;
    const tp::MatchResult replayed = tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
    CHECK(replayed.total_volume == live.total_volume);
    CHECK(replayed.final_fair == live.final_fair);
    CHECK(replayed.outcomes.size() == live.outcomes.size());
    for (std::size_t i = 0; i < live.outcomes.size(); ++i) {
        CHECK(replayed.outcomes[i].id == live.outcomes[i].id);
        CHECK(replayed.outcomes[i].pnl == live.outcomes[i].pnl);
    }
}

TEST_CASE("l2a: gateway rejects invalid messages without touching the tape") {
    tp::MatchConfig cfg = tp::default_config(9);
    tp::L2aConfig l2;
    l2.tick_interval_ns = 200'000;
    l2.num_ticks = 400;                      // ~80 ms: the bot may start late on a crowded machine
    l2.drain_ns = 2'000'000;
    const std::vector<std::string> names = {"only"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<int> reject_reason{-1};
    std::thread bot([&] {
        auto c = tp::L2aClient::connect(eng.handles(0));
        if (!c.valid()) return;
        tp::OrderWire bad;
        bad.kind = 0;
        bad.qty = 0; // invalid: must be > 0
        bad.tag = 77;
        c.send(bad);
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            if (c.poll_ack(ak) && ak.kind == 1 && ak.tag == 77) reject_reason = ak.reason;
            if (c.poll_md(md) && md.kind == 2) break;
        }
        while (c.poll_ack(ak)) if (ak.kind == 1 && ak.tag == 77) reject_reason = ak.reason;
    });

    tp::MatchLog log;
    tp::L2aTape tape;
    eng.run(&log, &tape);
    bot.join();

    CHECK(reject_reason.load() == 2); // gateway-invalid
    for (const auto& e : tape.events) CHECK(e.is_tick); // nothing reached the core
}

// ---- bug-review 2026-12-21: adversarial input + STP reporting ----

TEST_CASE("core: adversarial px/qty/agent are rejected (no overflow, no OOB)") {
    tp::MatchConfig cfg = tp::default_config(1);
    tp::MatchCore core(cfg);
    core.init_agents(2);
    std::vector<tp::Trade> tr;
    std::vector<tp::RejectRecord> rj;
    // qty = INT64_MAX used to wrap the passes_limit sum (UB) and BYPASS the
    // position limit entirely; it must be a reason-2 reject before that sum.
    core.apply(tp::SeqMsg{1, 1, 0, false,
                          {tp::Side::Buy, tp::OrderType::Limit, 10'000, INT64_MAX}, 0},
               tr, rj);
    REQUIRE(rj.size() == 1);
    CHECK(rj[0].reason == 2);
    // Limit px outside [px_min, px_max]: px <= 0 would mint cash via fees on a
    // negative notional; huge px overflows notional/fees downstream.
    core.apply(tp::SeqMsg{2, 2, 0, false,
                          {tp::Side::Sell, tp::OrderType::Limit, 0, 5}, 0}, tr, rj);
    core.apply(tp::SeqMsg{3, 3, 0, false,
                          {tp::Side::Sell, tp::OrderType::Limit, 2'000'000, 5}, 0}, tr, rj);
    REQUIRE(rj.size() == 3);
    CHECK(rj[1].reason == 2);
    CHECK(rj[2].reason == 2);
    // Forged agent ids (the replay path feeds external tapes): ignored, no OOB.
    core.apply(tp::SeqMsg{4, 4, 99, false,
                          {tp::Side::Buy, tp::OrderType::Limit, 10'000, 1}, 0}, tr, rj);
    core.apply(tp::SeqMsg{5, 5, -1, true, tp::NewOrder{}, 7}, tr, rj);
    CHECK(rj.size() == 3);                     // nothing new, and no crash
    CHECK(core.book().snapshot().bids.empty()); // nothing ever rested
}

TEST_CASE("core: self-trade prevention reports the dropped resting order") {
    tp::MatchConfig cfg = tp::default_config(1);
    tp::MatchCore core(cfg);
    core.init_agents(1);
    std::vector<tp::Trade> tr;
    std::vector<tp::RejectRecord> rj;
    std::vector<tp::OrderId> stp;
    core.apply(tp::SeqMsg{1, 1, 0, false,
                          {tp::Side::Buy, tp::OrderType::Limit, 10'000, 5}, 0},
               tr, rj, &stp);
    CHECK(stp.empty());
    // Crossing its own bid: STP drops the resting order and reports its id —
    // no trade, exposure released, and the incoming sell rests.
    core.apply(tp::SeqMsg{2, 2, 0, false,
                          {tp::Side::Sell, tp::OrderType::Limit, 10'000, 5}, 0},
               tr, rj, &stp);
    REQUIRE(stp.size() == 1);
    CHECK(stp[0] == 1);                        // the first oid assigned
    CHECK(tr.empty());
    CHECK(core.state(0).open_buy == 0);
    CHECK(core.state(0).open_sell == 5);
    CHECK(core.book().snapshot().asks.size() == 1);
}

// ---- Watcher / matcher split (docs/l2a-watcher-design.md) ----

namespace {
struct Flood {
    bool valid = false; bool in_order = true; bool replay_ok = false; std::size_t msgs = 0; std::uint64_t stalls = 0;
    bool paced = false;   // both bots handled their ticks in time
};

// Two bots send `per_tick` messages each on every tick; returns what the tape says.
Flood flood(std::size_t stream_cap, int per_tick) {
    tp::MatchConfig cfg = tp::default_config(5);
    tp::L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 200;
    l2.drain_ns = 20'000'000;
    l2.stream_cap = stream_cap;
    const std::vector<std::string> names = {"a", "b"};
    tp::L2aEngine eng(cfg, l2, names);
    Flood out;
    out.valid = eng.valid();
    if (!out.valid) return out;
    std::vector<std::thread> bots;
    tptest::Pace pace[2] = {tptest::Pace(l2.tick_interval_ns), tptest::Pace(l2.tick_interval_ns)};
    for (int i = 0; i < 2; ++i) bots.emplace_back([&, i] {
        auto c = tp::L2aClient::connect(eng.handles(i));
        tp::MdWire md; tp::AckWire ak;
        std::uint64_t n = 0;
        for (;;) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            pace[i].saw(md.ts);
            for (int k = 0; k < per_tick; ++k)          // tag = this bot's own message number
                if (c.send(tp::OrderWire::market(tp::Side::Buy, 1, n + 1))) ++n;
            // never retry a full ring forever: on a slow machine (sanitizers, CI)
            // the match can end with the ring still full
        }
    });
    tp::MatchLog log; tp::L2aTape tape;
    eng.run(&log, &tape);
    for (auto& t : bots) t.join();
    std::int64_t ts = 0, seq = 0; std::uint64_t last[2] = {0, 0};
    for (const auto& e : tape.events) {
        if (e.ts < ts) out.in_order = false;             // one stream, never back in time
        ts = e.ts;
        if (e.is_tick) continue;
        ++out.msgs;
        if (e.msg.seq != ++seq) out.in_order = false;    // no gaps
        if (e.tag != ++last[e.msg.agent]) out.in_order = false;   // each bot's own messages, in order, none skipped
    }
    tp::MatchLog re;
    tp::l2a_replay(cfg, names, tape, &re);
    out.replay_ok = re.hash() == log.hash();
    out.stalls = eng.stream_stalls();
    out.paced = tptest::kept_pace({&pace[0], &pace[1]});
    return out;
}
} // namespace

TEST_CASE("l2a: orders and ticks form one stream in time order, with nothing skipped") {
    const Flood f = flood(1u << 16, 20);
    REQUIRE(f.valid);
    CHECK(f.in_order);
    CHECK(f.replay_ok);
    CHECK_PACED(f.msgs > 100, f.paced, "the two bots sent too little in time");
    CHECK(f.stalls == 0);
}

TEST_CASE("l2a: a full stream makes the watcher wait, not drop or reorder") {
    const Flood f = flood(2, 50);                        // room for two messages only
    REQUIRE(f.valid);
    CHECK(f.stalls > 0);
    CHECK(f.in_order);
    CHECK(f.replay_ok);
    CHECK_PACED(f.msgs > 0, f.paced, "the two bots sent nothing in time");
    CHECK(!flood(1000, 1).valid);                        // not a power of two: refused up front
}

// ---- L2 without a price on the feed (docs/l2-house-bots-design.md) ----

#include "tp/heap_ring.hpp"
#include "tp/l2_house.hpp"

namespace {

// Records everything the match says, with no clock and no threads.
struct Heard : tp::L2Sink {
    std::vector<std::pair<int, tp::AckWire>> acks;
    std::vector<tp::MdWire> mds;
    void ack(tp::AgentId to, const tp::AckWire& k) override { acks.emplace_back(to, k); }
    void md(const tp::MdWire& m) override { mds.push_back(m); }
};

// Feeds the given orders through the L2 match, one after another.
struct Played { tp::MatchResult res; tp::L2aTape tape; std::uint64_t hash = 0; Heard heard; };
void play(Played& out, const tp::MatchConfig& cfg, const std::vector<std::string>& names,
          const std::vector<std::pair<int, tp::OrderWire>>& orders) {
    tp::HeapRing<tp::Arrival> ring(64);
    auto in = ring.producer();
    std::int64_t ts = 1'000;
    for (const auto& [agent, w] : orders) {
        tp::Arrival a;
        a.kind = tp::Arrival::Kind::Order;
        a.agent = agent;
        a.ts = ts += 100;
        a.w = w;
        in.try_push(a);
    }
    tp::Arrival end;
    end.kind = tp::Arrival::Kind::End;
    end.ts = ts + 100;
    in.try_push(end);
    tp::L2Match match(cfg, names, out.heard);
    tp::MatchLog log;
    out.res = match.run(ring.consumer(), &log, &out.tape, false);
    out.hash = log.hash();
}

} // namespace

TEST_CASE("l2: an immediate-or-cancel order on the wire takes what it can and never rests") {
    tp::MatchConfig cfg = tp::default_config(3);
    const std::vector<std::string> names = {"taker", "maker"};
    Played m;
    play(m, cfg, names, {
        {1, tp::OrderWire::limit(tp::Side::Sell, 10'000, 4, 1)},
        {1, tp::OrderWire::limit(tp::Side::Sell, 10'001, 4, 2)},
        {0, tp::OrderWire::ioc(tp::Side::Buy, 10'000, 10, 3)},      // wants 10, only 4 are at its price
    });
    tp::Qty filled = 0;
    int accepts = 0, rejects = 0;
    for (const auto& [to, k] : m.heard.acks)
        if (to == 0) {
            accepts += k.kind == 0;
            rejects += k.kind == 1;
            if (k.kind == 2) { filled += k.qty; CHECK(k.px == 10'000); }
        }
    CHECK(accepts == 1);
    CHECK(rejects == 0);
    CHECK(filled == 4);
    // Replaying the tape: the 4 at 10,001 still rest, and nothing of the buyer's does.
    tp::MatchCore core(cfg);
    core.init_agents(2);
    std::vector<tp::Trade> tr;
    std::vector<tp::RejectRecord> rj;
    for (const auto& e : m.tape.events) core.apply(e.msg, tr, rj);
    const tp::BookSnapshot s = core.book().snapshot();
    CHECK(s.bids.empty());
    REQUIRE(s.asks.size() == 1);
    CHECK(s.asks[0].px == 10'001);
    CHECK(core.state(0).position == 4);

    // An order type that does not exist is still refused at the door.
    tp::OrderWire bad = tp::OrderWire::limit(tp::Side::Buy, 10'000, 1, 9);
    bad.type = 3;
    Played n;
    play(n, cfg, names, {{0, bad}});
    REQUIRE(n.heard.acks.size() == 1);
    CHECK(n.heard.acks[0].second.kind == 1);
    CHECK(n.heard.acks[0].second.reason == 2);
    CHECK(n.tape.events.empty());
}

TEST_CASE("l2: a seat may have its own position limit, and the replay honours it") {
    tp::MatchConfig cfg = tp::default_config(3);                    // players: 100
    cfg.seat_limits = {1'000};                                      // seat 0 is a house bot
    const std::vector<std::string> names = {"house", "player"};
    Played m;
    play(m, cfg, names, {
        {0, tp::OrderWire::limit(tp::Side::Buy, 9'000, 500, 1)},
        {1, tp::OrderWire::limit(tp::Side::Buy, 9'001, 500, 2)},
    });
    REQUIRE(m.heard.acks.size() == 2);
    CHECK(m.heard.acks[0].first == 0);
    CHECK(m.heard.acks[0].second.kind == 0);                        // accepted: its own limit is 1000
    CHECK(m.heard.acks[1].first == 1);
    CHECK(m.heard.acks[1].second.kind == 1);                        // refused: the match limit is 100
    CHECK(m.heard.acks[1].second.reason == 1);
    tp::MatchLog replay;
    tp::l2a_replay(cfg, names, m.tape, &replay);
    CHECK(replay.hash() == m.hash);
    tp::MatchConfig plain = cfg;
    plain.seat_limits.clear();
    tp::MatchLog other;
    tp::l2a_replay(plain, names, m.tape, &other);
    CHECK(other.hash() != m.hash);                                  // the limits are part of the match
}

TEST_CASE("l2a: the house bots join as programs, and the book follows the hidden price") {
    tp::MatchConfig cfg = tp::default_config(42);
    const std::vector<std::string> names = tp::seat_house_bots(cfg);
    const int n = static_cast<int>(names.size());
    tp::L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 600;
    l2.drain_ns = 10'000'000;
    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<int> clean{0};
    std::vector<std::thread> bots;
    std::vector<tp::L2HouseStats> stats(static_cast<std::size_t>(n));
    for (int s = 0; s < n; ++s)
        bots.emplace_back([&, s] {
            if (tp::run_house_seat<tp::L2aBot>(cfg, s, l2.tick_interval_ns,
                                               [&](tp::L2aBot& b) { return b.connect(eng.handles(s), s); },
                                               30'000'000'000LL, &stats[static_cast<std::size_t>(s)]))
                ++clean;
        });
    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    for (auto& t : bots) t.join();

    CHECK(clean.load() == n);                                       // every bot joined and was told End
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());

    // Nothing about the price is on the feed, yet the book finds it: about 39
    // ticks away on average here, against 160 without the informed traders.
    const double gap = tp::l2_book_gap(cfg, n, tape);
    const tp::L2HouseAudit seen = tp::l2_house_audit(cfg, n, tape);
    std::int64_t wanted = 0, late = 0, strays = 0;
    for (const tp::L2HouseStats& st : stats) { wanted += st.wanted; late += st.late; strays += st.strays; }
    std::printf("    [l2 house] %lld units traded; the middle of the book was %.0f ticks from the hidden price; "
                "%lld of %lld trader orders dropped as late, %lld arrived a tick late; "
                "the market maker never had more than %d orders resting\n",
                static_cast<long long>(live.total_volume), gap, static_cast<long long>(late),
                static_cast<long long>(wanted), static_cast<long long>(seen.stale), seen.mm_most);
    CHECK(gap >= 0);
    CHECK(seen.ticks == l2.num_ticks);
    CHECK(wanted > 0);
    // Whatever the machine was doing: the market maker does not pile up quotes.
    // (More than one ladder is possible only while answers it gave up on are
    // still on their way: `strays`.)
    CHECK(seen.mm_most <= seen.ladder * (strays > 0 ? 3 : 1));
    CHECK(seen.mm_at_end <= seen.ladder * (strays > 0 ? 3 : 1));
    // How much is traded, how close the book gets and how many orders cross a
    // tick all depend on the traders getting their orders out in time.
    if (tp::l2_house_kept_up(stats)) {
        CHECK(live.total_volume > 500);
        CHECK(gap < 110);
        CHECK(seen.stale * 20 <= seen.trader_orders);              // at most 1 in 20 crossed into the next tick
    } else {
        std::printf("    [l2 house] this machine was too busy to judge the timing; only the rest was checked\n");
    }
}
