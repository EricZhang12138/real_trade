#include "tp_test.hpp"
#include "tp/l1_engine.hpp"
#include "tp/bots.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include <cstdio>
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
    constexpr std::uint64_t GOLDEN = 6125148274394895430ULL;   // captured 2026-12-21, Apple clang 17
    std::uint64_t h = 0;
    run_l1_house(42, 1000, h);
    std::printf("    [golden-L1] default_config(42)x1000 hash=%llu\n", (unsigned long long)h);
    CHECK(h == GOLDEN);
}
