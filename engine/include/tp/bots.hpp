#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "tp/agent.hpp"
#include "tp/config.hpp"

namespace tp {

// Two-sided quoting market maker: quotes around its own (noisy) fair estimate,
// skews the mid by inventory to pull its position back to flat, and refreshes
// every step. The baseline players try to beat.
class QuotingBot : public Agent {
public:
    explicit QuotingBot(BotSpec spec) : spec_(std::move(spec)) {}

    Action act(const Observation& o, Rng&) override {
        Action a;
        for (const auto& oo : o.own_orders) a.cancels.push_back(oo.id);   // refresh
        const Price mid = o.signal - spec_.inventory_skew * o.position;    // long -> quote lower
        a.orders.push_back(NewOrder{Side::Buy,  OrderType::Limit, mid - spec_.half_spread, spec_.quote_size});
        a.orders.push_back(NewOrder{Side::Sell, OrderType::Limit, mid + spec_.half_spread, spec_.quote_size});
        return a;
    }

private:
    BotSpec spec_;
};

// Random order flow: each step, with some probability, fires a market order of
// random side and size. Gives the MM something to trade against.
class NoiseTrader : public Agent {
public:
    explicit NoiseTrader(BotSpec spec) : spec_(std::move(spec)) {}

    Action act(const Observation&, Rng& rng) override {
        Action a;
        if (static_cast<int>(rng.below(100)) < spec_.arrival_pct) {
            const Side side = (rng.below(2) == 0) ? Side::Buy : Side::Sell;
            const Qty  size = 1 + static_cast<Qty>(rng.below(static_cast<std::uint64_t>(spec_.max_order_size)));
            a.orders.push_back(NewOrder{side, OrderType::Market, 0, size});
        }
        return a;
    }

    // In L1 the flow is spread across the tick (L0 has no time within a step).
    bool random_arrival() const override { return true; }

private:
    BotSpec spec_;
};

inline std::pair<std::vector<std::unique_ptr<Agent>>, std::vector<std::string>>
make_house_agents(const MatchConfig& cfg) {
    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    for (const auto& b : cfg.bots) {
        if (b.kind == BotSpec::Kind::Quoter) ags.push_back(std::make_unique<QuotingBot>(b));
        else                                 ags.push_back(std::make_unique<NoiseTrader>(b));
        names.push_back(b.name);
    }
    return {std::move(ags), std::move(names)};
}

} // namespace tp
