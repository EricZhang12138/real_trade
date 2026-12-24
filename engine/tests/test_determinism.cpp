#include "tp_test.hpp"
#include "tp/bots.hpp"
#include "tp/engine.hpp"
#include "tp/log.hpp"
using namespace tp;

static std::uint64_t run_hash(std::uint64_t seed, std::int64_t steps) {
    auto c = default_config(seed);
    c.num_steps = steps;
    auto [ags, names] = make_house_agents(c);
    Engine eng(c, std::move(ags), std::move(names));
    MatchLog log(false);
    return eng.run(&log).log_hash;
}

TEST_CASE("same seed replays to an identical hash") {
    CHECK(run_hash(42, 1000) == run_hash(42, 1000));
    CHECK(run_hash(7, 500)   == run_hash(7, 500));
}

TEST_CASE("different seeds produce different matches") {
    CHECK(run_hash(1, 1000) != run_hash(2, 1000));
}

// Golden regression: pins a known-good hash so an accidental determinism break
// (reordered draws, container swap, FP creeping in) fails loudly. The constant
// is captured from a verified run; see GOLDEN below.
TEST_CASE("golden: default_config(42) x 1000 steps is stable") {
    // Re-pinned 2026-12-24 (was 1414540268944863594, captured 2026-12-14): nobody
    // is told the fair price any more (docs/hidden-price-design.md). That changed
    // the market on purpose: no signal draws, the fair price is a random walk,
    // the house market maker quotes from its inventory, noise traders lean back
    // to flat and refuse a silly price, two informed traders joined, and each
    // participant's random stream is seeded one-way (agent_seed). Apple clang
    // 17; must match gcc on Linux.
    constexpr std::uint64_t GOLDEN = 9225908678382226453ULL;
    const std::uint64_t h = run_hash(42, 1000);
    std::printf("    [golden] default_config(42)x1000 hash=%llu\n", (unsigned long long)h);
    CHECK(h == GOLDEN);
}
