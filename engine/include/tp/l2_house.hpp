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
// Real time is the one thing L0 and L1 never had to deal with. A bot can be
// held up (a busy machine, a suspended process) and then find several ticks
// waiting. The rule for all three: act on the present. A trader does not send
// an order whose tick is over, and the market maker requotes once, for the
// latest tick, and never loses track of an order it has in the book.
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

// What a house bot can say about its own match. A real-time match depends on
// the machine: these tell a slow machine apart from a bug.
struct L2HouseStats {
    std::int64_t ticks  = 0;    // ticks it read
    std::int64_t wanted = 0;    // orders a trader decided to send
    std::int64_t late   = 0;    // of those, dropped because their tick was already over
    std::int64_t strays = 0;    // market maker: orders it had stopped waiting for, cancelled when they turned up
};

// What the three have in common: they rest instead of spinning, they know their
// own position from their fills, and they know where in the tick they are.
template <class Bot>
class L2HouseBot : public Bot {
public:
    L2HouseBot(BotSpec spec, const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns)
        : spec_(std::move(spec)),
          rng_(agent_stream(cfg.seed, static_cast<std::uint64_t>(seat))),
          limit_(house_limit(spec_, cfg)),
          px_min_(cfg.px_min), px_max_(cfg.px_max),
          tick_ns_(std::max<std::int64_t>(1, tick_interval_ns)) {}

    const L2HouseStats& stats() const { return stats_; }

protected:
    // Every tick, in order, however late it is read.
    virtual void tick(const TickMd& t) = 0;
    // Nothing more on the feed for now: the bot is looking at the present.
    virtual void caught_up() {}
    virtual void filled(const FillMd&) {}
    virtual std::int64_t now_ns() { return clk_.now_ns(); }   // a test sets the time

    void on_tick(const TickMd& t) override {
        // When did this tick begin, by this bot's own clock? Ticks are one
        // interval apart, so the earliest any of them was seen places them all.
        // The guess may slip later by a thousandth of a tick per tick, so that
        // two clocks drifting apart cannot leave it behind.
        const std::int64_t now = now_ns();
        const std::int64_t seen = now - stats_.ticks * tick_ns_;
        origin_ = stats_.ticks == 0 ? seen : std::min(seen, origin_ + tick_ns_ / 1024 + 1);
        began_ = origin_ + stats_.ticks * tick_ns_;
        ++stats_.ticks;
        tick(t);
    }
    void on_fill(const FillMd& f) override {
        pos_ += f.side == Side::Buy ? f.qty : -f.qty;
        filled(f);
    }
    void on_idle() override {
        caught_up();
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }

    BotSpec      spec_;
    Rng          rng_;
    Qty          limit_;
    Price        px_min_, px_max_;
    std::int64_t tick_ns_;
    Qty          pos_ = 0;
    HwClock      clk_;
    std::int64_t origin_ = 0;             // when tick 0 began, as far as this bot can tell
    std::int64_t began_ = 0;              // when the tick being handled began
    L2HouseStats stats_;
};

// The market maker. Same ladder as QuotingBot; here it has to keep track of its
// own resting orders from the answers it gets.
//
// It requotes once per tick, and only once it has caught up with the feed: a
// bot that was held up and finds five ticks waiting acts on the last, not five
// times. And it never forgets an order: one whose answer it stopped waiting for
// is cancelled the moment the answer does arrive.
template <class Bot>
class L2HouseQuoter : public L2HouseBot<Bot> {
    using B = L2HouseBot<Bot>;

public:
    L2HouseQuoter(BotSpec spec, const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns)
        : B(std::move(spec), cfg, seat, tick_interval_ns), open_(cfg.mu) {}

protected:
    void tick(const TickMd&) override { fresh_ = true; }
    void caught_up() override {
        if (!fresh_) return;
        fresh_ = false;
        requote();
    }
    void on_accept(OrderId oid, std::uint64_t tag) override {
        const auto it = pending_.find(tag);
        if (it != pending_.end()) {
            live_[oid] = it->second;
            pending_.erase(it);
            return;
        }
        // Not one it is waiting for: it gave up on this order, and the order
        // went in after all. It must not stay in the book.
        ++this->stats_.strays;
        cancel_.push_back(oid);
        send_cancels();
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
    static constexpr int kPatience = 4;           // ticks to wait for answers before going on without them

    void requote() {
        if (!send_cancels()) return;              // the order ring was full last time: finish that first
        if (!pending_.empty()) {
            if (++waited_ < kPatience) return;    // answers still on their way: decide next tick
            pending_.clear();                     // stop waiting. If one turns up, on_accept cancels it.
        }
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
        for (const auto& kv : live_) cancel_.push_back(kv.first);
        live_.clear();
        if (!send_cancels()) return;              // nothing new on top of quotes it could not take down
        for (const NewOrder& w : want) {
            const std::uint64_t tag = ++next_tag_;
            if (this->send_limit(w.side, w.px, w.qty, tag)) pending_[tag] = w;
        }
    }
    // Sends the cancels it owes. False if the order ring is full; the rest wait.
    bool send_cancels() {
        while (!cancel_.empty()) {
            if (!this->send_cancel(cancel_.back())) return false;
            cancel_.pop_back();
        }
        return true;
    }
    bool same(const std::vector<NewOrder>& want) const {
        if (want.size() != live_.size()) return false;
        for (const NewOrder& w : want)
            if (std::none_of(live_.begin(), live_.end(), [&](const auto& kv) {
                    return kv.second.side == w.side && kv.second.px == w.px && kv.second.qty == w.qty; }))
                return false;
        return true;
    }

    Price open_;
    bool fresh_ = false;                          // a tick has come since it last looked at its quotes
    int waited_ = 0;                              // ticks spent waiting for answers
    std::uint64_t next_tag_ = 0;
    std::map<std::uint64_t, NewOrder> pending_;   // sent, not yet answered (by tag)
    std::map<OrderId, NewOrder>       live_;      // resting, with what is left of each
    std::vector<OrderId>              cancel_;    // cancels still to send
};

// What the two traders share: one order per tick at most, sent at a random
// moment within the tick, or not at all. An order is priced from its own tick's
// fair price, so once that tick is over it is stale, and a bot that reads its
// ticks late (a busy machine, a backlog) drops it instead of sending it. The
// tenth of a tick between the last planned moment and the cut-off is for the
// bot waking a little late from its rest, and for the order's own journey.
template <class Bot>
class L2HouseTrader : public L2HouseBot<Bot> {
    using B = L2HouseBot<Bot>;

public:
    L2HouseTrader(BotSpec spec, const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns)
        : B(std::move(spec), cfg, seat, tick_interval_ns), fair_(cfg),
          when_(make_stream(cfg.seed, "l2:send", static_cast<std::uint64_t>(seat))),
          spread_(std::max<std::int64_t>(1, this->tick_ns_ * 8 / 10)),
          window_(std::max<std::int64_t>(1, this->tick_ns_ * 9 / 10)) {}

protected:
    // What to send this tick, if anything. `fair` is the hidden price as of this tick.
    virtual bool decide(const TickMd& t, Price fair, OrderWire& out) = 0;

    void tick(const TickMd& t) override {
        drop();                                   // still holding last tick's order: its tick is over
        const Price fair = fair_.next();          // every tick, or the price it follows falls behind
        if (!decide(t, fair, order_)) return;
        ++this->stats_.wanted;
        send_at_ = this->began_ + static_cast<std::int64_t>(when_.below(static_cast<std::uint64_t>(spread_)));
        waiting_ = true;
    }
    void caught_up() override {
        if (!waiting_) return;
        const std::int64_t now = this->now_ns();
        if (now - this->began_ >= window_) { drop(); return; }   // read, or woken, too late for its own tick
        if (now < send_at_) return;
        waiting_ = false;
        if (!this->c_.send(order_)) ++this->stats_.late;
    }
    void on_end() override { waiting_ = false; }

private:
    void drop() {
        if (!waiting_) return;
        waiting_ = false;
        ++this->stats_.late;
    }

    FairFollower fair_;
    Rng          when_;                           // its own stream, so the decisions match the L0/L1 twin's
    std::int64_t spread_;                         // an order is timed for a random moment in the first 80% of its tick
    std::int64_t window_;                         // and goes out in the first 90%, or not at all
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
        if (!e.is_tick) { tr.clear(); rj.clear(); core.apply(e.msg, tr, rj); continue; }
        const BookSnapshot s = core.book().snapshot();
        if (s.bids.empty() || s.asks.empty()) continue;
        const Price mid = (s.bids[0].px + s.asks[0].px) / 2;
        sum += static_cast<double>(mid > e.fair ? mid - e.fair : e.fair - mid);
        ++n;
    }
    return n ? sum / static_cast<double>(n) : -1.0;
}

// From a recorded match: did the house bots behave? What a test or a tool can
// check afterwards, whatever the timing happened to be.
struct L2HouseAudit {
    std::int64_t ticks = 0;
    int          ladder = 0;            // orders in one full set of the market maker's quotes
    int          mm_most = 0;           // most market-maker orders resting when a tick came
    std::int64_t mm_ticks_over = 0;     // ticks that found more than one ladder resting
    int          mm_at_end = 0;         // resting when the match ended
    std::int64_t trader_orders = 0;     // orders from the noise and informed traders
    std::int64_t stale = 0;             // of those, priced from an earlier tick than the one they arrived in
};
inline L2HouseAudit l2_house_audit(const MatchConfig& cfg, int participants, const L2aTape& tape) {
    L2HouseAudit a;
    MatchCore core(cfg);
    core.init_agents(participants);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    int mm = -1;
    for (std::size_t i = 0; i < cfg.bots.size(); ++i)
        if (cfg.bots[i].kind == BotSpec::Kind::Quoter && mm < 0) mm = static_cast<int>(i);
    if (mm >= 0) a.ladder = 2 * cfg.bots[static_cast<std::size_t>(mm)].levels;
    Price fair = cfg.mu;
    for (const L2aTapeEvent& e : tape.events) {
        if (e.is_tick) {
            ++a.ticks;
            fair = e.fair;
            core.set_fair(e.fair);
            if (mm >= 0) {
                const int k = static_cast<int>(core.book().orders_of(mm).size());
                a.mm_most = std::max(a.mm_most, k);
                if (k > a.ladder) ++a.mm_ticks_over;
            }
            continue;
        }
        const auto seat = static_cast<std::size_t>(e.msg.agent);
        if (!e.msg.is_cancel && seat < cfg.bots.size() && cfg.bots[seat].kind != BotSpec::Kind::Quoter) {
            // A trader prices each order off the fair price of its own tick.
            const BotSpec& b = cfg.bots[seat];
            const bool buy = e.msg.order.side == Side::Buy;
            const Price off = b.kind == BotSpec::Kind::Informed ? (buy ? -b.edge : b.edge) : (buy ? b.collar : -b.collar);
            ++a.trader_orders;
            if (e.msg.order.px != clamp_i(fair + off, cfg.px_min, cfg.px_max)) ++a.stale;
        }
        tr.clear();
        rj.clear();
        core.apply(e.msg, tr, rj);
    }
    if (mm >= 0) a.mm_at_end = static_cast<int>(core.book().orders_of(mm).size());
    return a;
}

// Did the machine give the bots their turn? A trader drops an order when it is
// read or woken too late for its tick; when that is more than one order in ten,
// what the match shows about timing says more about the machine than the bots.
inline bool l2_house_kept_up(const std::vector<L2HouseStats>& stats) {
    std::int64_t wanted = 0, late = 0;
    for (const L2HouseStats& s : stats) { wanted += s.wanted; late += s.late; }
    return late * 10 <= wanted;
}

// Runs the house bot for one seat until the match ends. `connect(bot)` joins
// the match over whichever transport `Bot` is. Returns false if it could not
// join or lost the feed. `stats`, if given, is filled in either way.
template <class Bot, class Connect>
bool run_house_seat(const MatchConfig& cfg, int seat, std::int64_t tick_interval_ns, Connect connect,
                    std::int64_t idle_timeout_ns = 0, L2HouseStats* stats = nullptr) {
    const BotSpec& spec = cfg.bots[static_cast<std::size_t>(seat)];
    const auto go = [&](auto& b) {
        const bool ok = connect(b) && b.run(idle_timeout_ns);
        if (stats) *stats = b.stats();
        return ok;
    };
    switch (spec.kind) {
    case BotSpec::Kind::Quoter:   { L2HouseQuoter<Bot>   b(spec, cfg, seat, tick_interval_ns); return go(b); }
    case BotSpec::Kind::Noise:    { L2HouseNoise<Bot>    b(spec, cfg, seat, tick_interval_ns); return go(b); }
    case BotSpec::Kind::Informed: { L2HouseInformed<Bot> b(spec, cfg, seat, tick_interval_ns); return go(b); }
    }
    return false;
}

} // namespace tp
