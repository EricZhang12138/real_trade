#pragma once
#include <cstdint>

#include "tp/config.hpp"

// What the race harness tells each of its three bots, through handle 5. These
// bots are ours: they are given the match seed and follow the hidden price
// from it, which is how the race is staged. A player's bot has no handle 5.
struct RaceBotSetup {
    std::uint64_t seed = 0;
    std::int32_t  sniper = 0;       // 0: the quoter
    std::int32_t  data_level = 2;
    std::int64_t  delay_ns = 0;
};

// The match the race is run on. The harness and its bots build it the same way.
inline tp::MatchConfig race_config(std::uint64_t seed, int data_level) {
    tp::MatchConfig cfg = tp::default_config(seed);
    cfg.position_limit = 1'000'000;  // the race, not risk management, is under test
    cfg.data_level = data_level;
    return cfg;
}
