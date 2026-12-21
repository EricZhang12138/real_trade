#include "tp_test.hpp"
#include "tp/l2a_engine.hpp"
#include "tp/log.hpp"

#include <atomic>
#include <cstdint>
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

} // namespace

TEST_CASE("l2a: replay of a hand-built tape is deterministic and settles correctly") {
    tp::MatchConfig cfg = tp::default_config(7);
    const std::vector<std::string> names = {"alice", "bob"};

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

TEST_CASE("l2a: live shm match replays to an identical tape hash") {
    tp::MatchConfig cfg = tp::default_config(42);
    tp::L2aConfig l2;
    l2.shm_prefix = "/tp_t_l2a";
    l2.tick_interval_ns = 500'000; // 2 kHz ticks
    l2.num_ticks = 100;            // ~50 ms match
    l2.drain_ns = 5'000'000;
    const std::vector<std::string> names = {"maker", "taker"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<bool> failed{false};

    // Maker: on every tick, cancel yesterday's quotes and re-quote fair +/- 2.
    std::thread maker([&] {
        auto c = tp::L2aClient::connect(l2, 0);
        if (!c.valid()) { failed = true; return; }
        std::vector<tp::OrderId> live;
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak))
                if (ak.kind == 0) live.push_back(ak.oid);
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            for (tp::OrderId id : live) c.send(tp::OrderWire::cancel(id));
            live.clear();
            const tp::Price fair = md.a;
            c.send(tp::OrderWire::limit(tp::Side::Buy, fair - 2, 2, 1));
            c.send(tp::OrderWire::limit(tp::Side::Sell, fair + 2, 2, 2));
        }
    });

    // Taker: alternate market buy / market sell 1 each tick (stays inside the
    // position limit, crosses the maker whenever a quote rests).
    std::thread taker([&] {
        auto c = tp::L2aClient::connect(l2, 1);
        if (!c.valid()) { failed = true; return; }
        bool buy = true;
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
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
    CHECK(eng.fair_trace().size() == 100);
    CHECK(live.total_volume > 0);          // the race actually traded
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
    l2.shm_prefix = "/tp_t_l2x";
    l2.tick_interval_ns = 200'000;
    l2.num_ticks = 5;
    l2.drain_ns = 2'000'000;
    const std::vector<std::string> names = {"only"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<int> reject_reason{-1};
    std::thread bot([&] {
        auto c = tp::L2aClient::connect(l2, 0);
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
    });

    tp::MatchLog log;
    tp::L2aTape tape;
    eng.run(&log, &tape);
    bot.join();

    CHECK(reject_reason.load() == 2); // gateway-invalid
    for (const auto& e : tape.events) CHECK(e.is_tick); // nothing reached the core
}
