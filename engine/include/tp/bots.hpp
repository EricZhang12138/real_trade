#pragma once
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "tp/agent.hpp"
#include "tp/config.hpp"
#include "tp/market.hpp"

// The house bots. Nobody in a match is told the fair price except the informed
// traders; everyone else, players included, has to read it off the order book
// and the trades (docs/hidden-price-design.md).

namespace tp {

// Market maker that does NOT know the fair price. It keeps a ladder of quotes
// around a centre that starts at the opening price and moves against its own
// inventory: each unit it sells lifts the centre by inventory_skew, each unit it
// buys lowers it. So it follows the price only by being traded against, and
// because only its own fills move it, pushing its quotes always costs the spread.
// The baseline market maker that players try to beat.
class QuotingBot : public Agent {
public:
    explicit QuotingBot(BotSpec spec) : spec_(std::move(spec)) {}

    void on_match_start(const MatchConfig& c, AgentId) override {
        open_ = c.mu;
        limit_ = spec_.position_limit > 0 ? spec_.position_limit : c.position_limit;
    }
    Qty position_limit() const override { return spec_.position_limit; }

    Action act(const Observation& o, Rng&) override {
        // The ladder it wants now. It never asks for more than its position limit allows.
        std::vector<NewOrder> want;
        const Price centre = open_ - spec_.inventory_skew * o.position;
        const Price gap = std::max<Price>(1, spec_.inventory_skew * spec_.quote_size);
        Qty buy_room = limit_ - o.position, sell_room = limit_ + o.position;
        for (int i = 0; i < spec_.levels; ++i) {
            const Price off = spec_.half_spread + i * gap;
            const Qty b = std::min(spec_.quote_size, buy_room);
            const Qty s = std::min(spec_.quote_size, sell_room);
            if (b > 0) { want.push_back(NewOrder{Side::Buy,  OrderType::Limit, centre - off, b}); buy_room -= b; }
            if (s > 0) { want.push_back(NewOrder{Side::Sell, OrderType::Limit, centre + off, s}); sell_room -= s; }
        }
        if (same(want, o.own_orders)) return {};      // nothing traded: its quotes keep their place in the queue
        Action a;
        for (const auto& oo : o.own_orders) a.cancels.push_back(oo.id);
        a.orders = std::move(want);
        return a;
    }

private:
    static bool same(const std::vector<NewOrder>& want, const std::vector<OpenOrder>& have) {
        if (want.size() != have.size()) return false;
        for (const NewOrder& w : want)
            if (std::none_of(have.begin(), have.end(), [&](const OpenOrder& h) {
                    return h.side == w.side && h.px == w.px && h.qty_open == w.qty; }))
                return false;
        return true;
    }

    BotSpec spec_;
    Price   open_ = 0;
    Qty     limit_ = 0;
};

// Random order flow: each step, with some probability, fires a market order of
// random size. The side is random too, leaning back toward flat (the longer it
// is, the likelier it sells), so its position never piles up. Gives market
// makers something to earn from, and hides the informed traders.
class NoiseTrader : public Agent {
public:
    explicit NoiseTrader(BotSpec spec) : spec_(std::move(spec)) {}

    void on_match_start(const MatchConfig& c, AgentId) override {
        limit_ = std::max<Qty>(1, c.position_limit);
    }

    Action act(const Observation& o, Rng& rng) override {
        Action a;
        if (static_cast<int>(rng.below(100)) < spec_.arrival_pct) {
            const Qty room = std::clamp<Qty>(limit_ - o.position, 0, 2 * limit_);   // buys when the draw is below it
            const Side side = static_cast<Qty>(rng.below(static_cast<std::uint64_t>(2 * limit_))) < room
                                  ? Side::Buy : Side::Sell;
            const Qty  size = 1 + static_cast<Qty>(rng.below(static_cast<std::uint64_t>(spec_.max_order_size)));
            a.orders.push_back(NewOrder{side, OrderType::Market, 0, size});
        }
        return a;
    }

    // In L1 the flow is spread across the tick (L0 has no time within a step).
    bool random_arrival() const override { return true; }

private:
    BotSpec spec_;
    Qty     limit_ = 1;
};

// The only bot that knows the fair price: it has the match seed and re-runs the
// price process (FairFollower). It lifts asks that are at least `edge` below
// fair and hits bids at least `edge` above, and nothing else. Its orders look
// like a noise trader's (same sizes, same random timing, nothing left resting),
// so only the direction of the flow gives it away. This is how the fair price
// gets into the book.
class InformedTrader : public Agent {
public:
    explicit InformedTrader(BotSpec spec) : spec_(std::move(spec)) {}

    void on_match_start(const MatchConfig& c, AgentId) override {
        fair_.emplace(c);
        limit_ = spec_.position_limit > 0 ? spec_.position_limit : c.position_limit;
    }
    Qty position_limit() const override { return spec_.position_limit; }

    Action act(const Observation& o, Rng& rng) override {
        Action a;
        const Price fair = fair_->at(o.step);
        if (static_cast<int>(rng.below(100)) >= spec_.arrival_pct) return a;
        const Qty size = 1 + static_cast<Qty>(rng.below(static_cast<std::uint64_t>(spec_.max_order_size)));

        // Immediate-or-cancel at fair -/+ edge: if someone else gets there first it
        // simply takes less, it never chases the price.
        const bool cheap = !o.book.asks.empty() && o.book.asks.front().px + spec_.edge <= fair;
        const bool rich  = !o.book.bids.empty() && o.book.bids.front().px - spec_.edge >= fair;
        if (cheap) {
            const Qty q = std::min(size, limit_ - o.position);
            if (q > 0) a.orders.push_back(NewOrder{Side::Buy, OrderType::Ioc, fair - spec_.edge, q});
        } else if (rich) {
            const Qty q = std::min(size, limit_ + o.position);
            if (q > 0) a.orders.push_back(NewOrder{Side::Sell, OrderType::Ioc, fair + spec_.edge, q});
        }
        return a;
    }

    bool random_arrival() const override { return true; }   // L1: lands at a random time in the tick, like noise

private:
    BotSpec                     spec_;
    std::optional<FairFollower> fair_;
    Qty                         limit_ = 0;
};

inline std::pair<std::vector<std::unique_ptr<Agent>>, std::vector<std::string>>
make_house_agents(const MatchConfig& cfg) {
    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    for (const auto& b : cfg.bots) {
        switch (b.kind) {
        case BotSpec::Kind::Quoter:   ags.push_back(std::make_unique<QuotingBot>(b)); break;
        case BotSpec::Kind::Noise:    ags.push_back(std::make_unique<NoiseTrader>(b)); break;
        case BotSpec::Kind::Informed: ags.push_back(std::make_unique<InformedTrader>(b)); break;
        }
        names.push_back(b.name);
    }
    return {std::move(ags), std::move(names)};
}

} // namespace tp
