#include "tp_test.hpp"
#include "tp/l2_house.hpp"

#include <cstdint>
#include <vector>

// The L2 house bots and time. A live match cannot be made to stall on cue, so
// these drive one bot by hand: a connection that goes nowhere, and a clock the
// test sets. What they pin is what a real match got wrong before: a bot that
// was held up, then found several ticks waiting.

namespace {

struct NoWire {                       // what the bot sends is kept; nothing ever arrives
    std::vector<tp::OrderWire> sent;
    int refuse = 0;                   // the order ring has no room for the next so many messages
    bool send(const tp::OrderWire& w) {
        if (refuse > 0) { --refuse; return false; }
        sent.push_back(w);
        return true;
    }
    bool poll_md(tp::MdWire&) { return false; }
    bool poll_ack(tp::AckWire&) { return false; }
    bool closed() const { return false; }
    bool valid() const { return true; }
};
using NoBot = tp::BasicBot<NoWire>;

constexpr std::int64_t kTick = 1'000'000;      // 1 ms

template <class Base>
struct Driven : Base {
    using Base::Base;
    std::int64_t clock = 0;
    std::int64_t now_ns() override { return clock; }

    void tick_at(std::int64_t t) { clock = t; this->on_tick(tp::TickMd{}); }
    void look_at(std::int64_t t) { clock = t; this->on_idle(); }     // the feed is empty: it has caught up
    void turn(std::int64_t t) { tick_at(t); look_at(t); }           // a tick read on time
    void accept(tp::OrderId oid, std::uint64_t tag) { this->on_accept(oid, tag); }
    void fill(tp::OrderId oid, tp::Side side, tp::Qty qty) {
        tp::FillMd f;
        f.oid = oid; f.side = side; f.qty = qty;
        this->on_fill(f);
    }
    NoWire& wire() { return this->c_; }
    int orders() const { return count(0); }
    int cancels() const { return count(1); }
    int count(int kind) const {
        int n = 0;
        for (const tp::OrderWire& w : this->c_.sent) n += w.kind == kind;
        return n;
    }
    // Answers "accepted" to every order sent since `from`, with ids from `oid` up.
    void accept_all(std::size_t from, tp::OrderId oid) {
        for (std::size_t i = from; i < this->c_.sent.size(); ++i)
            if (this->c_.sent[i].kind == 0) accept(oid++, this->c_.sent[i].tag);
    }
};

using Maker = Driven<tp::L2HouseQuoter<NoBot>>;
using Noise = Driven<tp::L2HouseNoise<NoBot>>;

tp::BotSpec always_trades(const tp::MatchConfig& cfg) {
    for (tp::BotSpec b : cfg.bots)
        if (b.kind == tp::BotSpec::Kind::Noise) { b.arrival_pct = 100; return b; }
    return {};
}

} // namespace

TEST_CASE("l2 house: the market maker quotes once, however many ticks were waiting") {
    const tp::MatchConfig cfg = tp::default_config(1);
    Maker m(cfg.bots[0], cfg, 0, kTick);
    const int ladder = 2 * cfg.bots[0].levels;

    for (int k = 0; k < 5; ++k) m.tick_at(5 * kTick);            // held up: five ticks read in one go
    CHECK(m.orders() == 0);                                      // it acts on the present, not on each of them
    m.look_at(5 * kTick);
    CHECK(m.orders() == ladder);
    m.accept_all(0, 100);

    for (int k = 0; k < 5; ++k) m.tick_at(10 * kTick);
    m.look_at(10 * kTick);
    CHECK(m.orders() == ladder);                                 // nothing traded: its quotes keep their place
    CHECK(m.cancels() == 0);

    m.fill(100, m.wire().sent[0].side == 0 ? tp::Side::Buy : tp::Side::Sell, m.wire().sent[0].qty);
    for (int k = 0; k < 5; ++k) m.tick_at(15 * kTick);
    m.look_at(15 * kTick);
    CHECK(m.cancels() == ladder - 1);                            // the five quotes it still had
    CHECK(m.orders() == 2 * ladder);                             // one new ladder, not five
    CHECK(m.stats().strays == 0);
}

TEST_CASE("l2 house: an order the market maker stopped waiting for is cancelled when it turns up") {
    const tp::MatchConfig cfg = tp::default_config(1);
    Maker m(cfg.bots[0], cfg, 0, kTick);
    const int ladder = 2 * cfg.bots[0].levels;

    m.turn(0);
    CHECK(m.orders() == ladder);                                 // sent, and no answer comes
    for (int k = 1; k <= 3; ++k) m.turn(k * kTick);
    CHECK(m.orders() == ladder);                                 // it waits
    m.turn(4 * kTick);
    CHECK(m.orders() == 2 * ladder);                             // then goes on without them
    CHECK(m.cancels() == 0);

    m.accept_all(0, 200);                                        // all twelve answers arrive: six of them late
    CHECK(m.stats().strays == ladder);
    CHECK(m.cancels() == ladder);                                // the six it had given up on must not stay
    for (int i = 0; i < ladder; ++i) {
        const tp::OrderWire& c = m.wire().sent[static_cast<std::size_t>(2 * ladder + i)];
        CHECK(c.kind == 1);
        CHECK(c.cancel_id >= 200 && c.cancel_id < 200 + ladder);
    }
    m.turn(5 * kTick);
    CHECK(m.orders() == 2 * ladder);                             // and the six it kept are still its quotes
    CHECK(m.cancels() == ladder);
}

TEST_CASE("l2 house: the market maker adds no quotes on top of ones it could not take down") {
    const tp::MatchConfig cfg = tp::default_config(1);
    Maker m(cfg.bots[0], cfg, 0, kTick);
    const int ladder = 2 * cfg.bots[0].levels;

    m.turn(0);
    m.accept_all(0, 300);
    m.fill(300, m.wire().sent[0].side == 0 ? tp::Side::Buy : tp::Side::Sell, m.wire().sent[0].qty);
    m.wire().refuse = 1;                                         // no room for its first cancel, then room again
    m.turn(kTick);
    CHECK(m.orders() == ladder);                                 // so no new quotes this tick
    CHECK(m.cancels() == 0);
    m.turn(2 * kTick);
    CHECK(m.cancels() == ladder - 1);                            // the cancels go first
    CHECK(m.orders() == 2 * ladder);
    const auto first_new = static_cast<std::size_t>(ladder);
    for (std::size_t i = first_new; i < first_new + static_cast<std::size_t>(ladder - 1); ++i)
        CHECK(m.wire().sent[i].kind == 1);
}

TEST_CASE("l2 house: a trader sends its order once, at its moment in the tick") {
    const tp::MatchConfig cfg = tp::default_config(1);
    Noise t(always_trades(cfg), cfg, 1, kTick);

    t.tick_at(0);
    CHECK(t.stats().wanted == 1);
    t.look_at(kTick * 85 / 100);                                 // past any moment it could have picked
    CHECK(t.orders() == 1);
    t.look_at(kTick * 86 / 100);
    CHECK(t.orders() == 1);
    CHECK(t.wire().sent[0].type == 2);                           // immediate-or-cancel
    CHECK(t.stats().late == 0);

    // Its moment is somewhere in the first 80% of the tick: over many ticks,
    // some orders go early and some late, and none before the tick began.
    int early = 0;
    for (int k = 1; k <= 200; ++k) {
        t.tick_at(k * kTick);
        t.look_at(k * kTick + kTick * 40 / 100);
        early += t.orders() == k + 1;
        t.look_at(k * kTick + kTick * 85 / 100);
        CHECK(t.orders() == k + 1);
    }
    CHECK(early > 60);
    CHECK(early < 140);
}

TEST_CASE("l2 house: a trader does not send an order whose tick is over") {
    const tp::MatchConfig cfg = tp::default_config(1);
    Noise t(always_trades(cfg), cfg, 1, kTick);

    t.tick_at(0);
    t.look_at(kTick * 85 / 100);
    CHECK(t.orders() == 1);

    t.tick_at(kTick + kTick * 95 / 100);                         // tick 1, read when it was nearly over
    t.look_at(kTick + kTick * 96 / 100);
    CHECK(t.orders() == 1);
    CHECK(t.stats().late == 1);

    // Held up: ticks 2 to 6 are all read just after tick 6 began. Only the
    // last is still worth acting on.
    for (int k = 2; k <= 6; ++k) t.tick_at(6 * kTick + 10'000);
    CHECK(t.orders() == 1);                                      // nothing in a burst
    t.look_at(6 * kTick + kTick * 85 / 100);
    CHECK(t.orders() == 2);
    CHECK(t.stats().wanted == 7);
    CHECK(t.stats().late == 5);

    // Woken too late for the moment it had picked, and for the tick.
    t.tick_at(7 * kTick);
    t.look_at(7 * kTick + kTick * 95 / 100);
    CHECK(t.orders() == 2);
    CHECK(t.stats().late == 6);

    // The next tick arrives while it is still holding an order: that one is dropped.
    t.tick_at(8 * kTick);
    t.tick_at(9 * kTick);
    t.look_at(9 * kTick + kTick * 85 / 100);
    CHECK(t.orders() == 3);
    CHECK(t.stats().late == 7);
}

TEST_CASE("l2 house: a recording shows a market maker with two ladders, and a stale order") {
    // The audit that the live tests rely on must be able to say "no".
    tp::MatchConfig cfg = tp::default_config(7);
    const std::vector<std::string> names = tp::seat_house_bots(cfg);
    const int n = static_cast<int>(names.size());
    int informed = -1;
    for (int i = 0; i < n; ++i)
        if (cfg.bots[static_cast<std::size_t>(i)].kind == tp::BotSpec::Kind::Informed && informed < 0) informed = i;
    REQUIRE(informed > 0);
    const tp::Price edge = cfg.bots[static_cast<std::size_t>(informed)].edge;

    tp::L2aTape tape;
    tp::Seq seq = 0;
    const auto tick = [&](std::int64_t ts, tp::Price fair) {
        tp::L2aTapeEvent e;
        e.is_tick = true; e.ts = ts; e.fair = fair;
        tape.events.push_back(e);
    };
    const auto order = [&](std::int64_t ts, int seat, tp::NewOrder no) {
        tp::L2aTapeEvent e;
        e.ts = ts;
        e.msg = tp::SeqMsg{ts, ++seq, seat, false, no, 0};
        tape.events.push_back(e);
    };
    tick(0, 10'000);
    for (int i = 0; i < 6; ++i) order(1, 0, tp::NewOrder{tp::Side::Buy, tp::OrderType::Limit, 9'900 - i, 5});
    order(2, informed, tp::NewOrder{tp::Side::Buy, tp::OrderType::Ioc, 10'000 - edge, 1});   // priced off this tick
    tick(10, 10'040);
    for (int i = 0; i < 6; ++i) order(11, 0, tp::NewOrder{tp::Side::Sell, tp::OrderType::Limit, 10'100 + i, 5});
    order(12, informed, tp::NewOrder{tp::Side::Buy, tp::OrderType::Ioc, 10'000 - edge, 1});   // priced off the last one
    tick(20, 10'050);

    const tp::L2HouseAudit a = tp::l2_house_audit(cfg, n, tape);
    CHECK(a.ticks == 3);
    CHECK(a.ladder == 6);
    CHECK(a.mm_most == 12);
    CHECK(a.mm_ticks_over == 1);
    CHECK(a.mm_at_end == 12);
    CHECK(a.trader_orders == 2);
    CHECK(a.stale == 1);
}
