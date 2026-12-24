#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "tp/bots.hpp"
#include "tp/clock.hpp"
#include "tp/config.hpp"
#include "tp/l2_match.hpp"
#include "tp/l2a_sdk.hpp"
#include "tp/market.hpp"
#include "tp/match_core.hpp"
#include "tp/rng.hpp"

// The house bots as L2 programs (docs/l2-house-bots-design.md).
//
// In L0 and L1 the house bots live inside the engine (tp/bots.hpp). In L2
// nothing lives inside the engine: every participant is a program that joins
// the match, over shared memory (L2a) or the network (L2b), and so do these.
// They follow the same rules as their L0/L1 twins:
//
//   market maker   - a ladder of quotes around a centre that moves against its
//                    own inventory. It is not told the fair price.
//   noise trader   - buys or sells at random, at any price within its collar of
//                    the fair price.
//   informed trader- takes whatever is offered at least `edge` on the wrong
//                    side of the fair price.
//
// The last two know the fair price the way every house bot does: they are
// given the match config, seed included, and follow the price themselves
// (FairFollower). Nothing about it is on the feed.
//
// None of them is racing anyone, so they sleep when the feed is quiet instead
// of spinning a core, and the two traders send each order at a random moment
// within the tick, as in L1.
//
// `Bot` is the transport: L2aBot (shared memory) or L2bBot (TCP).

namespace tp {

// Seats the house bots first, in the order of cfg.bots, and gives each seat its
// position limit. Returns their names; the caller adds the players' after.
inline std::vector<std::string> seat_house_bots(MatchConfig& cfg) {
    std::vector<std::string> names;
    cfg.seat_limits.assign(cfg.bots.size(), 0);
    for (std::size_t i = 0; i < cfg.bots.size(); ++i) {
        cfg.seat_limits[i] = cfg.bots[i].position_limit;
        names.push_back(cfg.bots[i].name);
    }
    return names;
}

// What the three have in common: they rest instead of spinning, and they know
// their own position from their fills.
template <class Bot>
class L2HouseBot : public Bot {
public:
    L2HouseBot(BotSpec spec, const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns)
        : spec_(std::move(spec)),
          rng_(agent_stream(cfg.seed, static_cast<std::uint64_t>(seat))),
          limit_(house_limit(spec_, cfg)),
          px_min_(cfg.px_min), px_max_(cfg.px_max),
          tick_ns_(tick_interval_ns) {}

protected:
    void on_fill(const FillMd& f) override {
        pos_ += f.side == Side::Buy ? f.qty : -f.qty;
        filled(f);
    }
    void on_idle() override {
        due();
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    virtual void filled(const FillMd&) {}
    virtual void due() {}                 // anything waiting for its moment?

    BotSpec      spec_;
    Rng          rng_;
    Qty          limit_;
    Price        px_min_, px_max_;
    std::int64_t tick_ns_;
    Qty          pos_ = 0;
    HwClock      clk_;
};

// The market maker. Same ladder as QuotingBot; here it has to keep track of its
// own resting orders from the answers it gets.
template <class Bot>
class L2HouseQuoter : public L2HouseBot<Bot> {
    using B = L2HouseBot<Bot>;

public:
    L2HouseQuoter(BotSpec spec, const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns)
        : B(std::move(spec), cfg, seat, tick_interval_ns), open_(cfg.mu) {}

protected:
    void on_tick(const TickMd&) override {
        // Answers still on their way: decide next tick. If they never come (an
        // answer can be dropped when a bot stops reading), stop waiting.
        if (!pending_.empty() && ++waited_ < 4) return;
        pending_.clear();
        waited_ = 0;
        std::vector<NewOrder> want;
        const Price centre = open_ - this->spec_.inventory_skew * this->pos_;
        const Price gap = std::max<Price>(1, this->spec_.inventory_skew * this->spec_.quote_size);
        Qty buy_room = this->limit_ - this->pos_, sell_room = this->limit_ + this->pos_;
        for (int i = 0; i < this->spec_.levels; ++i) {
            const Price off = this->spec_.half_spread + i * gap;
            const Qty b = std::min(this->spec_.quote_size, buy_room);
            const Qty s = std::min(this->spec_.quote_size, sell_room);
            if (b > 0) { want.push_back(NewOrder{Side::Buy,  OrderType::Limit, centre - off, b}); buy_room -= b; }
            if (s > 0) { want.push_back(NewOrder{Side::Sell, OrderType::Limit, centre + off, s}); sell_room -= s; }
        }
        if (same(want)) return;                   // nothing traded: its quotes keep their place in the queue
        for (const auto& kv : live_) this->send_cancel(kv.first);
        live_.clear();
        for (const NewOrder& w : want) {
            const std::uint64_t tag = ++next_tag_;
            if (this->send_limit(w.side, w.px, w.qty, tag)) pending_[tag] = w;
        }
    }
    void on_accept(OrderId oid, std::uint64_t tag) override {
        const auto it = pending_.find(tag);
        if (it == pending_.end()) return;
        live_[oid] = it->second;
        pending_.erase(it);
    }
    void on_reject(int, std::uint64_t tag) override { pending_.erase(tag); }
    void on_canceled(std::int64_t, OrderId oid) override { live_.erase(oid); }
    void filled(const FillMd& f) override {
        const auto it = live_.find(f.oid);
        if (it == live_.end()) return;
        it->second.qty -= f.qty;
        if (it->second.qty <= 0) live_.erase(it);
    }

private:
    bool same(const std::vector<NewOrder>& want) const {
        if (want.size() != live_.size()) return false;
        for (const NewOrder& w : want)
            if (std::none_of(live_.begin(), live_.end(), [&](const auto& kv) {
                    return kv.second.side == w.side && kv.second.px == w.px && kv.second.qty == w.qty; }))
                return false;
        return true;
    }

    Price open_;
    int waited_ = 0;                              // ticks spent waiting for answers
    std::uint64_t next_tag_ = 0;
    std::map<std::uint64_t, NewOrder> pending_;   // sent, not yet answered (by tag)
    std::map<OrderId, NewOrder>       live_;      // resting, with what is left of each
};

// What the two traders share: one order per tick at most, sent at a random
// moment within the tick.
template <class Bot>
class L2HouseTrader : public L2HouseBot<Bot> {
    using B = L2HouseBot<Bot>;

public:
    L2HouseTrader(BotSpec spec, const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns)
        : B(std::move(spec), cfg, seat, tick_interval_ns), fair_(cfg) {}

protected:
    // What to send this tick, if anything. `fair` is the hidden price as of this tick.
    virtual bool decide(const TickMd& t, Price fair, OrderWire& out) = 0;

    void on_tick(const TickMd& t) override {
        due_now();                                // a tick late is still better than never
        const Price fair = fair_.next();
        if (!decide(t, fair, order_)) return;
        waiting_ = true;
        const auto span = static_cast<std::uint64_t>(std::max<std::int64_t>(1, this->tick_ns_ * 9 / 10));
        send_at_ = this->clk_.now_ns() + static_cast<std::int64_t>(this->rng_.below(span));
    }
    void due() override {
        if (waiting_ && this->clk_.now_ns() >= send_at_) due_now();
    }
    void on_end() override { waiting_ = false; }

private:
    void due_now() {
        if (!waiting_) return;
        waiting_ = false;
        this->c_.send(order_);
    }

    FairFollower fair_;
    OrderWire    order_{};
    bool         waiting_ = false;
    std::int64_t send_at_ = 0;
};

template <class Bot>
class L2HouseNoise : public L2HouseTrader<Bot> {
public:
    using L2HouseTrader<Bot>::L2HouseTrader;

protected:
    bool decide(const TickMd&, Price fair, OrderWire& out) override {
        if (static_cast<int>(this->rng_.below(100)) >= this->spec_.arrival_pct) return false;
        const Qty room = std::clamp<Qty>(this->limit_ - this->pos_, 0, 2 * this->limit_);
        const Side side = static_cast<Qty>(this->rng_.below(static_cast<std::uint64_t>(2 * this->limit_))) < room
                              ? Side::Buy : Side::Sell;
        const Qty size = 1 + static_cast<Qty>(this->rng_.below(static_cast<std::uint64_t>(this->spec_.max_order_size)));
        const Price worst = side == Side::Buy ? fair + this->spec_.collar : fair - this->spec_.collar;
        out = OrderWire::ioc(side, clamp_i(worst, this->px_min_, this->px_max_), size, 0);
        return true;
    }
};

template <class Bot>
class L2HouseInformed : public L2HouseTrader<Bot> {
public:
    using L2HouseTrader<Bot>::L2HouseTrader;

protected:
    bool decide(const TickMd& t, Price fair, OrderWire& out) override {
        if (static_cast<int>(this->rng_.below(100)) >= this->spec_.arrival_pct) return false;
        const Qty size = 1 + static_cast<Qty>(this->rng_.below(static_cast<std::uint64_t>(this->spec_.max_order_size)));
        const bool cheap = t.ask_px > 0 && t.ask_px + this->spec_.edge <= fair;
        const bool rich  = t.bid_px > 0 && t.bid_px - this->spec_.edge >= fair;
        if (cheap) {
            const Qty q = std::min(size, this->limit_ - this->pos_);
            if (q <= 0) return false;
            out = OrderWire::ioc(Side::Buy, fair - this->spec_.edge, q, 0);
            return true;
        }
        if (rich) {
            const Qty q = std::min(size, this->limit_ + this->pos_);
            if (q <= 0) return false;
            out = OrderWire::ioc(Side::Sell, fair + this->spec_.edge, q, 0);
            return true;
        }
        return false;
    }
};

// From a recorded match: how far the middle of the book was from the hidden
// fair price, on average over the ticks where both sides had a quote. Returns
// -1 if there was no such tick.
inline double l2_book_gap(const MatchConfig& cfg, int participants, const L2aTape& tape) {
    MatchCore core(cfg);
    core.init_agents(participants);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    double sum = 0;
    std::int64_t n = 0;
    for (const L2aTapeEvent& e : tape.events) {
        if (!e.is_tick) { core.apply(e.msg, tr, rj); continue; }
        const BookSnapshot s = core.book().snapshot();
        if (s.bids.empty() || s.asks.empty()) continue;
        const Price mid = (s.bids[0].px + s.asks[0].px) / 2;
        sum += static_cast<double>(mid > e.fair ? mid - e.fair : e.fair - mid);
        ++n;
    }
    return n ? sum / static_cast<double>(n) : -1.0;
}

// Runs the house bot for one seat until the match ends. `connect(bot)` joins
// the match over whichever transport `Bot` is. Returns false if it could not
// join or lost the feed.
template <class Bot, class Connect>
bool run_house_seat(const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns, Connect connect,
                    std::int64_t idle_timeout_ns = 0) {
    const BotSpec& spec = cfg.bots[static_cast<std::size_t>(seat)];
    switch (spec.kind) {
    case BotSpec::Kind::Quoter: {
        L2HouseQuoter<Bot> b(spec, cfg, seat, tick_interval_ns);
        return connect(b) && b.run(idle_timeout_ns);
    }
    case BotSpec::Kind::Noise: {
        L2HouseNoise<Bot> b(spec, cfg, seat, tick_interval_ns);
        return connect(b) && b.run(idle_timeout_ns);
    }
    case BotSpec::Kind::Informed: {
        L2HouseInformed<Bot> b(spec, cfg, seat, tick_interval_ns);
        return connect(b) && b.run(idle_timeout_ns);
    }
    }
    return false;
}

} // namespace tp
