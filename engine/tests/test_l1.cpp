#include "tp_test.hpp"
#include "tp/l1_engine.hpp"
#include "tp/bots.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>
using namespace tp;

// The fair sequence produced by advancing the market directly N times — the
// ground truth the DES must reproduce exactly.
static std::vector<Price> direct_fair(std::uint64_t seed, std::int64_t n) {
    auto c = default_config(seed);
    Market m(c, make_stream(c.seed, "market"));
    std::vector<Price> v;
    v.reserve(static_cast<std::size_t>(n));
    for (std::int64_t i = 0; i < n; ++i) v.push_back(m.advance());
    return v;
}

static std::vector<Price> l1_fair(std::uint64_t seed, std::int64_t n) {
    auto c = default_config(seed);
    c.num_steps = n;
    L1Engine eng(c, L1Config{}, {}, {});   // B1: no participants yet
    eng.run();
    return eng.fair_trace();
}

TEST_CASE("L1 DES reproduces the market fair sequence exactly") {
    // The event queue must not perturb the `market` RNG stream: one MarketTick
    // per advance(), same order, same values.
    CHECK(l1_fair(42, 500) == direct_fair(42, 500));
    CHECK(l1_fair(7, 1000) == direct_fair(7, 1000));
}

TEST_CASE("L1 is seed-reproducible") {
    CHECK(l1_fair(123, 400) == l1_fair(123, 400));
}

TEST_CASE("different seeds drive different fair paths") {
    CHECK(l1_fair(1, 400) != l1_fair(2, 400));
}

TEST_CASE("tick count equals num_steps") {
    CHECK(static_cast<std::int64_t>(l1_fair(5, 321).size()) == 321);
}

// ---- B2: a full event-driven match with the house bots ----

static MatchResult run_l1_house(std::uint64_t seed, std::int64_t steps, std::uint64_t& hash) {
    auto c = default_config(seed);
    c.num_steps = steps;
    auto ags = make_house_agents(c);
    L1Engine eng(c, L1Config{}, std::move(ags.first), std::move(ags.second));
    MatchLog log(false);
    MatchResult r = eng.run(&log);
    hash = log.hash();
    return r;
}

TEST_CASE("full L1 match trades, conserves position/cash, stays uncrossed and within limits") {
    std::uint64_t h = 0;
    auto c = default_config(2024);
    c.num_steps = 1500;
    auto ags = make_house_agents(c);
    L1Engine eng(c, L1Config{}, std::move(ags.first), std::move(ags.second));
    MatchResult r = eng.run();

    Qty pos = 0; Cash cash = 0; Cash pnl = 0;
    for (const auto& o : r.outcomes) { pos += o.position; cash += o.cash; pnl += o.pnl; }
    CHECK(pos == 0);                 // every fill has a buyer and a seller
    CHECK(cash == 0);                // zero fees => zero-sum cash
    CHECK(pnl == 0);
    CHECK(r.total_volume > 0);       // trading actually happened under latency physics

    for (const auto& o : r.outcomes) {
        CHECK(o.position <= c.position_limit);
        CHECK(o.position >= -c.position_limit);
    }
    auto s = eng.book().snapshot();
    if (!s.bids.empty() && !s.asks.empty()) CHECK(s.bids[0].px < s.asks[0].px);
    (void)h;
}

TEST_CASE("L1 match replays to an identical tape hash") {
    std::uint64_t a = 0, b = 0;
    run_l1_house(2024, 800, a);
    run_l1_house(2024, 800, b);
    CHECK(a == b);
    run_l1_house(1, 800, a);
    CHECK(a != 0);
}

TEST_CASE("golden: L1 default_config(42) x 1000 ticks is stable") {
    // Re-pinned 2026-12-21 (was 6125148274394895430): the bug-review pass made
    // the per-tick wake order seed-shuffled ("l1:wake" stream) so equal-latency
    // ties stop resolving in agent-index order — that changes enqueue order and
    // therefore the tape. Apple clang 17; must match gcc 11 on aarch64.
    constexpr std::uint64_t GOLDEN = 1743517881195225904ULL;
    std::uint64_t h = 0;
    run_l1_house(42, 1000, h);
    std::printf("    [golden-L1] default_config(42)x1000 hash=%llu\n", (unsigned long long)h);
    CHECK(h == GOLDEN);
}

// ---- B4: does the declared-latency knob actually bite? ----

namespace {
// Reacts to the fair move: lifts a resting ask that is now cheap vs its signal,
// or hits a resting bid that is now rich. With signal noise off, its only edge is
// reaching a stale quote before the maker can refresh it — i.e. pure latency.
class SignalTaker : public Agent {
public:
    explicit SignalTaker(Qty size) : size_(size) {}
    Action act(const Observation& o, Rng&) override {
        Action a;
        if (!o.book.asks.empty() && o.book.asks.front().px < o.signal)
            a.orders.push_back(NewOrder{Side::Buy, OrderType::Market, 0, size_});
        else if (!o.book.bids.empty() && o.book.bids.front().px > o.signal)
            a.orders.push_back(NewOrder{Side::Sell, OrderType::Market, 0, size_});
        return a;
    }
private:
    Qty size_;
};

// One quoter (id 0) vs one signal-taker (id 1). Returns the taker's P&L. Signal
// noise is off and the spread is tight, so the taker profits iff it is fast
// enough to reach stale quotes before the maker's refresh lands.
Cash taker_pnl(std::uint64_t seed, std::int64_t taker_latency, std::int64_t quoter_latency) {
    MatchConfig c = default_config(seed);
    c.num_steps = 2000;
    c.signal_sigma = 0;        // isolate latency as the only edge
    c.shock_sigma  = 120;      // fair moves that exceed the spread, so picks exist
    c.position_limit = 1000;

    BotSpec qs; qs.kind = BotSpec::Kind::Quoter; qs.name = "mm";
    qs.half_spread = 10; qs.quote_size = 20; qs.inventory_skew = 1;

    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    ags.push_back(std::make_unique<QuotingBot>(qs));   names.push_back("mm");     // id 0
    ags.push_back(std::make_unique<SignalTaker>(5));   names.push_back("taker");  // id 1

    L1Engine eng(c, L1Config{}, std::move(ags), std::move(names));
    eng.set_latency(0, quoter_latency);
    eng.set_latency(1, taker_latency);
    MatchResult r = eng.run();
    for (const auto& o : r.outcomes) if (o.id == 1) return o.pnl;
    return 0;
}
} // namespace

TEST_CASE("latency knob bites: a faster taker picks off, a slower one pays the spread") {
    const Cash fast = taker_pnl(2024, 100, 1000);    // taker reacts before the maker refreshes
    const Cash slow = taker_pnl(2024, 5000, 1000);   // maker refreshes first; taker crosses fresh quotes
    std::printf("    [latency] taker pnl  fast=%lld  slow=%lld\n",
                (long long)fast, (long long)slow);
    CHECK(fast > slow);                      // reacting sooner is worth money
    CHECK(fast > 0);                         // the fast taker genuinely picks off stale quotes
    CHECK(taker_pnl(2024, 100, 1000) == fast);   // reproducible
}

// ---- Phase C: the metered-cost seam (last_compute_ns) ----

namespace {
// A SignalTaker that reports a metered cost instead of using the declared knob.
class MeteredTaker : public SignalTaker {
public:
    MeteredTaker(Qty size, std::int64_t cost_ns) : SignalTaker(size), cost_(cost_ns) {}
    std::int64_t last_compute_ns() override { return cost_; }
private:
    std::int64_t cost_;
};

// Same market as taker_pnl, but the taker's latency comes from the metered
// path; its declared latency is set absurdly high to prove it is ignored.
Cash metered_taker_pnl(std::uint64_t seed, std::int64_t metered_ns) {
    MatchConfig c = default_config(seed);
    c.num_steps = 2000;
    c.signal_sigma = 0;
    c.shock_sigma  = 120;
    c.position_limit = 1000;

    BotSpec qs; qs.kind = BotSpec::Kind::Quoter; qs.name = "mm";
    qs.half_spread = 10; qs.quote_size = 20; qs.inventory_skew = 1;

    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    ags.push_back(std::make_unique<QuotingBot>(qs));                  names.push_back("mm");
    ags.push_back(std::make_unique<MeteredTaker>(5, metered_ns));     names.push_back("taker");

    L1Engine eng(c, L1Config{}, std::move(ags), std::move(names));
    eng.set_latency(0, 1000);
    eng.set_latency(1, 1'000'000'000);   // declared: absurd; metered must win
    MatchResult r = eng.run();
    for (const auto& o : r.outcomes) if (o.id == 1) return o.pnl;
    return 0;
}
} // namespace

TEST_CASE("metered cost overrides declared latency and bites the same way") {
    const Cash fast = metered_taker_pnl(2024, 100);
    const Cash slow = metered_taker_pnl(2024, 5000);
    std::printf("    [metered] taker pnl  fast=%lld  slow=%lld\n",
                (long long)fast, (long long)slow);
    CHECK(fast == taker_pnl(2024, 100, 1000));   // metered path == declared path at equal ns
    CHECK(slow == taker_pnl(2024, 5000, 1000));
    CHECK(fast > slow);
    CHECK(fast > 0);
}
