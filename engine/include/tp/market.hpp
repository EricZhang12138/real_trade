#pragma once
#include "tp/types.hpp"
#include "tp/config.hpp"
#include "tp/rng.hpp"

namespace tp {

// Bounded mean-reverting fair price (fixed-point, integer-only).
//   fair += kappa*(mu - fair) + shock,  clamped to [fmin, fmax]
// Mean reversion keeps price in a band so market-making stays viable and a
// noisy signal has something to revert toward.
class Market {
public:
    Market(const MatchConfig& cfg, Rng rng)
        : cfg_(cfg), rng_(rng), fair_(cfg.mu) {}

    Price advance() {
        const Price reversion = round_div(cfg_.kappa_num * (cfg_.mu - fair_), cfg_.kappa_den);
        const std::int64_t shock = noise(rng_, cfg_.shock_sigma);
        fair_ = clamp_i(fair_ + reversion + shock, cfg_.fmin, cfg_.fmax);
        return fair_;
    }

    Price fair() const { return fair_; }
    void  set_fair(Price p) { fair_ = p; }   // test hook

private:
    MatchConfig cfg_;
    Rng         rng_;
    Price       fair_;
};

} // namespace tp
