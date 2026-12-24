#pragma once
#include "tp/types.hpp"
#include "tp/config.hpp"
#include "tp/rng.hpp"

namespace tp {

// The hidden fair price (fixed-point, integer-only).
//   fair += kappa*(mu - fair) + shock,  clamped to [fmin, fmax]
// With the default kappa of 0 this is a random walk inside the band.
//
// The fair price is hidden: no player is sent it or any estimate of it, in any
// tier (docs/hidden-price-design.md). It moves the informed house traders,
// values what everyone holds at the end, and is written to the recording.
class Market {
public:
    Market(const MatchConfig& cfg, Rng rng)
        : cfg_(cfg), rng_(rng), fair_(cfg.mu) {}

    // The market of a match. Every driver and FairFollower builds it this way,
    // so they all walk the same path.
    static Market of(const MatchConfig& cfg) { return Market(cfg, make_stream(cfg.seed, "market")); }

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

// What our own informed bots know and players do not: the match seed. With it
// they re-run the price process and follow the hidden fair price tick by tick,
// the same way in every tier, with nothing extra sent to them.
class FairFollower {
public:
    explicit FairFollower(const MatchConfig& cfg) : m_(Market::of(cfg)) {}

    // The fair price at tick k (0-based: the first tick is 0). Ticks only go forward.
    Price at(std::int64_t k) {
        while (seen_ <= k) { m_.advance(); ++seen_; }
        return m_.fair();
    }
    Price next() { return at(seen_); }   // for bots that are told every tick but not its number

private:
    Market       m_;
    std::int64_t seen_ = 0;              // ticks walked so far
};

} // namespace tp
