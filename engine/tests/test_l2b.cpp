#include "tp_test.hpp"
#include "tp/l2b_gateway.hpp"
#include "tp/log.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

// Phase E: the network doorway in front of the unchanged L2a engine. Testable
// claims: a match works end-to-end over real localhost TCP and its tape
// replays bit-identically; hellos with bad tokens are refused; floods are
// dropped at the gateway (reason-3 reject) and never pollute the tape.

namespace {

class NetMaker : public tp::L2bBot {
protected:
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_tick(const tp::TickMd& t) override {
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        send_limit(tp::Side::Buy, t.fair - 2, 2, 1);
        send_limit(tp::Side::Sell, t.fair + 2, 2, 2);
    }

private:
    std::vector<tp::OrderId> live_;
};

class NetTaker : public tp::L2bBot {
protected:
    void on_tick(const tp::TickMd&) override {
        send_market(buy_ ? tp::Side::Buy : tp::Side::Sell, 1);
        buy_ = !buy_;
    }

private:
    bool buy_ = true;
};

tp::L2aConfig l2_cfg(const char* prefix, std::int64_t ticks) {
    tp::L2aConfig l2;
    l2.shm_prefix = prefix;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = ticks;
    l2.drain_ns = 8'000'000;
    return l2;
}

} // namespace

TEST_CASE("l2b: a localhost match through the gateway replays bit-identically") {
    tp::MatchConfig cfg = tp::default_config(42);
    tp::L2aConfig l2 = l2_cfg("/tp_t_l2b", 80);
    const std::vector<std::string> names = {"maker", "taker"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());
    tp::L2bConfig gw;
    gw.order_port = 47611;
    gw.md_port = 47612;
    gw.tokens = {11, 22};
    tp::L2bGateway gate(l2, gw, 2);
    REQUIRE(gate.valid());
    REQUIRE(gate.start());

    std::atomic<bool> failed{false};
    std::thread maker([&] {
        NetMaker b;
        if (!b.connect("127.0.0.1", 47611, 47612, 0, 11)) { failed = true; return; }
        b.run(2'000'000'000); // 2 s liveness escape keeps a broken test finite
    });
    std::thread taker([&] {
        NetTaker b;
        if (!b.connect("127.0.0.1", 47611, 47612, 1, 22)) { failed = true; return; }
        b.run(2'000'000'000);
    });
    REQUIRE(gate.wait_ready(5'000));

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    maker.join();
    taker.join();
    gate.stop();

    REQUIRE(!failed.load());
    CHECK(live.total_volume > 0);          // real trades crossed the wire
    CHECK(eng.md_dropped() == 0);

    tp::MatchLog replay_log;
    const tp::MatchResult replayed = tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
    CHECK(replayed.total_volume == live.total_volume);
}

TEST_CASE("l2b: a wrong token is refused at hello; the right one is accepted") {
    tp::MatchConfig cfg = tp::default_config(7);
    tp::L2aConfig l2 = l2_cfg("/tp_t_l2bA", 1);
    tp::L2aEngine eng(cfg, l2, {"only"});
    REQUIRE(eng.valid());
    tp::L2bConfig gw;
    gw.order_port = 47621;
    gw.md_port = 47622;
    gw.tokens = {777};
    tp::L2bGateway gate(l2, gw, 1);
    REQUIRE(gate.start());

    tp::L2bClient bad = tp::L2bClient::connect("127.0.0.1", 47621, 47622, 0, 999);
    CHECK(!bad.valid());
    tp::L2bClient good = tp::L2bClient::connect("127.0.0.1", 47621, 47622, 0, 777);
    CHECK(good.valid());
    gate.stop();
}

TEST_CASE("l2b: floods drop at the gateway with reason-3 acks, tape unaffected") {
    tp::MatchConfig cfg = tp::default_config(9);
    tp::L2aConfig l2 = l2_cfg("/tp_t_l2bB", 20);
    tp::L2aEngine eng(cfg, l2, {"spammer"});
    REQUIRE(eng.valid());
    tp::L2bConfig gw;
    gw.order_port = 47631;
    gw.md_port = 47632;
    gw.max_msgs_per_sec = 50;
    gw.tokens = {5};
    tp::L2bGateway gate(l2, gw, 1);
    REQUIRE(gate.start());

    std::atomic<std::int64_t> rate_rejects{0};
    std::thread bot([&] {
        auto c = tp::L2bClient::connect("127.0.0.1", 47631, 47632, 0, 5);
        if (!c.valid()) return;
        for (int i = 0; i < 400; ++i) c.send(tp::OrderWire::cancel(1)); // harmless no-ops
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak))
                if (ak.kind == 1 && ak.reason == 3) ++rate_rejects;
            if (c.poll_md(md) && md.kind == 2) break;
        }
        while (c.poll_ack(ak))
            if (ak.kind == 1 && ak.reason == 3) ++rate_rejects;
    });
    REQUIRE(gate.wait_ready(5'000));

    tp::MatchLog log;
    tp::L2aTape tape;
    eng.run(&log, &tape);
    bot.join();
    gate.stop();

    const std::uint64_t dropped = gate.rate_dropped(0);
    CHECK(dropped > 0);                       // the limiter actually bit
    CHECK(rate_rejects.load() > 0);           // and the sender was told why
    std::uint64_t taped_msgs = 0;
    for (const auto& e : tape.events)
        if (!e.is_tick) ++taped_msgs;
    CHECK(taped_msgs + dropped <= 400);       // dropped messages never reach the tape
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, {"spammer"}, tape, &replay_log);
    CHECK(replay_log.hash() == log.hash());
}

// A participant that drops its sockets mid-match must not wedge the gateway:
// its session loops see the broken fd and return (SIGPIPE-guarded), stop()
// still joins cleanly, the surviving participant keeps trading, and the tape
// of what actually happened still replays bit-identically. (Session RECOVERY —
// re-accepting the same slot — is deliberately out of scope here; the gateway
// currently refuses a reconnect rather than resuming, which is safe but not yet
// recoverable. See TODO item 1: L2b-as-a-league needs the reconnect protocol.)
TEST_CASE("l2b: a participant dropping mid-match leaves the gateway and its peer intact") {
    tp::MatchConfig cfg = tp::default_config(13);
    tp::L2aConfig l2 = l2_cfg("/tp_t_l2bD", 80);
    const std::vector<std::string> names = {"maker", "dropper"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());
    tp::L2bConfig gw;
    gw.order_port = 47641;
    gw.md_port = 47642;
    gw.tokens = {11, 22};
    tp::L2bGateway gate(l2, gw, 2);
    REQUIRE(gate.valid());
    REQUIRE(gate.start());

    std::atomic<bool> failed{false};
    std::thread maker([&] {
        NetMaker b;
        if (!b.connect("127.0.0.1", 47641, 47642, 0, 11)) { failed = true; return; }
        b.run(2'000'000'000);
    });
    // Dropper: take against the maker for the first ~20 ticks (real volume
    // crosses), then let the client fall out of scope — ~L2bClient closes both
    // sockets ABRUPTLY with ~60 ticks of the match still to run.
    std::thread dropper([&] {
        tp::L2bClient c = tp::L2bClient::connect("127.0.0.1", 47641, 47642, 1, 22);
        if (!c.valid()) { failed = true; return; }
        tp::MdWire md;
        int taken = 0;
        while (taken < 20) {
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;                 // match ended before we dropped
            c.send(tp::OrderWire::market(tp::Side::Buy, 1, 100 + taken));
            ++taken;
        }
        // scope exit -> sockets close mid-match
    });
    REQUIRE(gate.wait_ready(5'000));

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    maker.join();
    dropper.join();                              // already gone mid-match
    gate.stop();                                 // must not hang/crash despite the dead session

    REQUIRE(!failed.load());
    CHECK(live.total_volume > 0);                // the dropper's takes crossed the maker's quotes before it left
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash()); // the tape stays coherent across the drop
}
