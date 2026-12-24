#include "tp_test.hpp"
#include "tp/bots.hpp"
#include "tp/engine.hpp"
#include "tp/log.hpp"
#include <memory>
using namespace tp;

namespace {

// Replays a fixed action per step (index = step). Lets tests drive precise
// matching scenarios through the real engine path.
class Scripted : public Agent {
public:
    explicit Scripted(std::vector<Action> s) : s_(std::move(s)) {}
    Action act(const Observation& o, Rng&) override {
        auto i = static_cast<std::size_t>(o.step);
        return i < s_.size() ? s_[i] : Action{};
    }
private:
    std::vector<Action> s_;
};

MatchConfig flat_cfg(std::int64_t steps) {
    MatchConfig c;
    c.seed = 1; c.num_steps = steps;
    c.shock_sigma = 0;                         // fair pinned at mu
    c.mu = 10000; c.fmin = 0; c.fmax = 1000000;
    c.position_limit = 1000000;
    c.recent_trades_k = 4;
    return c;
}

NewOrder L(Side s, Price px, Qty q) { return NewOrder{s, OrderType::Limit, px, q}; }
NewOrder M(Side s, Qty q)           { return NewOrder{s, OrderType::Market, 0, q}; }
Action   ord(std::vector<NewOrder> v) { Action a; a.orders = std::move(v); return a; }

std::unique_ptr<Engine> run_scripted(MatchConfig c, std::vector<std::vector<Action>> scripts) {
    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < scripts.size(); ++i) {
        ags.push_back(std::make_unique<Scripted>(std::move(scripts[i])));
        names.push_back("a" + std::to_string(i));
    }
    auto eng = std::make_unique<Engine>(std::move(c), std::move(ags), std::move(names));
    eng->run();
    return eng;
}

} // namespace

TEST_CASE("time priority: the earlier resting order fills first") {
    // a1 posts at step 0 (lower seq), a2 at step 1; a0 buys 5 at step 2.
    auto e = run_scripted(flat_cfg(4), {
        { {}, {}, ord({L(Side::Buy, 100, 5)}) },   // a0 taker
        { ord({L(Side::Sell, 100, 5)}) },          // a1 early maker
        { {}, ord({L(Side::Sell, 100, 5)}) },      // a2 late maker
    });
    CHECK(e->state(0).position == 5);
    CHECK(e->state(1).position == -5);             // earlier maker filled
    CHECK(e->state(2).position == 0);              // later maker untouched
}

TEST_CASE("partial fill leaves the remainder resting") {
    auto e = run_scripted(flat_cfg(3), {
        { {}, ord({M(Side::Buy, 3)}) },            // a0 buys 3 at step 1
        { ord({L(Side::Sell, 100, 5)}) },          // a1 offers 5 at step 0
    });
    CHECK(e->state(0).position == 3);
    CHECK(e->state(1).position == -3);
    auto s = e->book().snapshot();
    REQUIRE(s.asks.size() == 1);
    CHECK(s.asks[0].px == 100);
    CHECK(s.asks[0].qty == 2);                     // remainder
}

TEST_CASE("market order is IOC: unfilled remainder is discarded") {
    auto e = run_scripted(flat_cfg(3), {
        { {}, ord({M(Side::Buy, 5)}) },            // wants 5
        { ord({L(Side::Sell, 100, 2)}) },          // only 2 available
    });
    CHECK(e->state(0).position == 2);
    CHECK(e->book().snapshot().asks.empty());
    CHECK(e->book().snapshot().bids.empty());      // market never rests
}

TEST_CASE("a non-crossing limit rests without trading") {
    auto e = run_scripted(flat_cfg(3), {
        { {}, ord({L(Side::Buy, 100, 5)}) },
        { ord({L(Side::Sell, 101, 5)}) },
    });
    CHECK(e->state(0).position == 0);
    CHECK(e->state(1).position == 0);
    auto s = e->book().snapshot();
    REQUIRE(s.bids.size() == 1);
    REQUIRE(s.asks.size() == 1);
    CHECK(s.bids[0].px == 100);
    CHECK(s.asks[0].px == 101);
}

TEST_CASE("self-trade prevention cancels the resting order") {
    auto e = run_scripted(flat_cfg(3), {
        { ord({L(Side::Sell, 100, 5)}), ord({L(Side::Buy, 100, 5)}) },  // a0: sell then buy own
    });
    CHECK(e->state(0).position == 0);              // no self-trade
    auto s = e->book().snapshot();
    CHECK(s.asks.empty());                         // own ask cancelled
    REQUIRE(s.bids.size() == 1);                   // incoming buy rested
    CHECK(s.bids[0].px == 100);
    CHECK(s.bids[0].qty == 5);
}

TEST_CASE("position limit rejects oversized orders but accepts allowed ones") {
    auto c = flat_cfg(2);
    c.position_limit = 10;
    auto e = run_scripted(c, { { ord({L(Side::Buy, 100, 15)}) } });
    CHECK(e->book().snapshot().bids.empty());      // 15 > 10 rejected
    CHECK(e->state(0).open_buy == 0);

    auto e2 = run_scripted(c, { { ord({L(Side::Buy, 100, 10)}) } });
    REQUIRE(e2->book().snapshot().bids.size() == 1);
    CHECK(e2->book().snapshot().bids[0].qty == 10);
}

TEST_CASE("buying below fair is profitable at settlement and zero-sum") {
    auto e = run_scripted(flat_cfg(3), {
        { {}, ord({M(Side::Buy, 5)}) },            // taker buys at step 1
        { ord({L(Side::Sell, 9900, 5)}) },         // maker offers cheap at step 0
    });
    const Cash ff = 10000;                         // fair pinned
    const Cash taker_pnl = e->state(0).cash + e->state(0).position * ff;
    const Cash maker_pnl = e->state(1).cash + e->state(1).position * ff;
    CHECK(taker_pnl == 500);                       // bought 5 @ 9900, worth 10000
    CHECK(maker_pnl == -500);
    CHECK(taker_pnl + maker_pnl == 0);
}

TEST_CASE("market-making metrics: maker volume and spread earned vs fair") {
    // Maker sells above fair, taker lifts -> positive spread for the maker.
    auto e = run_scripted(flat_cfg(3), {
        { {}, ord({M(Side::Buy, 5)}) },            // a0 taker buys at step 1
        { ord({L(Side::Sell, 10050, 5)}) },        // a1 maker offers above fair (10000)
    });
    CHECK(e->state(1).maker_volume == 5);
    CHECK(e->state(1).spread_earned == (10050 - 10000) * 5);   // +250
    CHECK(e->state(0).maker_volume == 0);                      // the taker makes no market

    // Maker buys below fair, taker hits -> positive spread too.
    auto e2 = run_scripted(flat_cfg(3), {
        { {}, ord({M(Side::Sell, 4)}) },           // a0 taker sells at step 1
        { ord({L(Side::Buy, 9950, 4)}) },          // a1 maker bids below fair
    });
    CHECK(e2->state(1).maker_volume == 4);
    CHECK(e2->state(1).spread_earned == (10000 - 9950) * 4);   // +200
}

TEST_CASE("full match conserves position/cash, keeps the book uncrossed and within limits") {
    auto c = default_config(12345);
    c.num_steps = 1500;
    auto [ags, names] = make_house_agents(c);
    Engine eng(c, std::move(ags), std::move(names));
    MatchResult r = eng.run();

    Qty pos = 0; Cash cash = 0; Cash pnl = 0;
    for (const auto& o : r.outcomes) { pos += o.position; cash += o.cash; pnl += o.pnl; }
    CHECK(pos == 0);                               // every trade has a buyer and a seller
    CHECK(cash == 0);                              // zero fees => zero-sum cash
    CHECK(pnl == 0);
    CHECK(r.total_volume > 0);                     // trading actually happened

    for (const auto& o : r.outcomes) {                 // a house bot may have its own, larger limit
        const Qty own = c.bots[static_cast<std::size_t>(o.id)].position_limit;
        const Qty limit = own > 0 ? own : c.position_limit;
        CHECK(o.position <= limit);
        CHECK(o.position >= -limit);
    }
    auto s = eng.book().snapshot();
    if (!s.bids.empty() && !s.asks.empty()) CHECK(s.bids[0].px < s.asks[0].px);
}
