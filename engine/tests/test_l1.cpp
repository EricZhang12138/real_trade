#include "tp_test.hpp"
#include "tp/l1_engine.hpp"
#include "tp/market.hpp"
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
