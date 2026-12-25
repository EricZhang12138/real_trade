#pragma once
#include <cstdint>
#include <map>
#include "tp/clock.hpp"
#include "tp/l2a_engine.hpp"
#include "tp/pin.hpp"

// Participant-side SDK for Tier L2a (Phase D4). A bot is a process: pin it,
// connect it, run it — the loop busy-polls the public feed and the private ack
// ring and dispatches to the overrides below. This is the reference C++ SDK
// the tiers design promises (section 5: C++/Rust clients; Python allowed but
// uncompetitive); the wire structs underneath (tp/l2a_wire.hpp) are the
// protocol a Rust client would speak too.

namespace tp {

// A market tick. It does not carry the fair price: nobody is sent that. Our own
// informed bots follow it from the match seed (tp/market.hpp, FairFollower).
struct TickMd {
    std::int64_t ts = 0;
    Price bid_px = 0;  // best levels as of the tick (0 = empty side)
    Qty   bid_qty = 0;
    Price ask_px = 0;
    Qty   ask_qty = 0;
};
struct TradeMd {
    std::int64_t ts = 0;
    Price px = 0;
    Qty qty = 0;
    Side taker = Side::Buy;
};
struct FillMd {
    std::int64_t ts = 0;
    OrderId oid = 0;  // your order
    Price px = 0;
    Qty qty = 0;
    Side side = Side::Buy;  // your side of the trade
};
// A change to the book, sent as it happens (docs/data-levels-design.md). Each
// says what something is now, so the latest one for a price or an order is all
// that matters.
struct LevelMd {              // data level 2
    std::int64_t ts = 0;
    Side side = Side::Buy;    // which side of the book
    Price px = 0;
    Qty qty = 0;              // total resting at px now (0 = none left)
};
struct OrderMd {              // data level 3
    std::int64_t ts = 0;
    Side side = Side::Buy;
    OrderId id = 0;           // the id its owner was given when it was accepted. Not who that is,
                              // and not when: ids are scrambled for each match (tp/id_mask.hpp).
    Price px = 0;
    Qty qty = 0;              // what it has open now (0 = it is gone: filled or cancelled)
};

// The book as a bot can know it from the feed: give it every level record (data
// level 2) or every order record (data level 3) and it holds what the engine
// holds. With order records it also knows each order, so a bot can ask how much
// is ahead of its own. It has to hear the records from the start of the match
// and in the order they were sent: an order's place in its queue is when its
// first record came, since ids say nothing about that. A bot that wants one
// keeps one and feeds it:
//
//     void on_level(const LevelMd& l) override { book_.apply(l); }
//     void on_order(const OrderMd& o) override { book_.apply(o); }
class L2Book {
public:
    struct Resting {
        Side side = Side::Buy;
        Price px = 0;
        Qty qty = 0;
        std::uint64_t arrived = 0;    // 1, 2, 3, ... in the order this book first heard of each order
    };

    void apply(const LevelMd& l) { set(l.side, l.px, l.qty); }
    void apply(const OrderMd& o) {
        const auto it = orders_.find(o.id);
        const Qty had = it == orders_.end() ? 0 : it->second.qty;
        const auto& lv = levels(o.side);
        const auto at = lv.find(o.px);
        set(o.side, o.px, (at == lv.end() ? 0 : at->second) + o.qty - had);
        if (o.qty <= 0) {
            if (it != orders_.end()) orders_.erase(it);
        } else if (it == orders_.end()) {
            orders_[o.id] = Resting{o.side, o.px, o.qty, ++arrivals_};
        } else {
            it->second.qty = o.qty;       // partly filled: it keeps its place
        }
    }

    // price -> total size resting there. The best bid is the last of bids(),
    // the best ask the first of asks().
    const std::map<Price, Qty>& bids() const { return bids_; }
    const std::map<Price, Qty>& asks() const { return asks_; }
    Price best_bid() const { return bids_.empty() ? 0 : bids_.rbegin()->first; }   // 0 = none, as on a tick
    Price best_ask() const { return asks_.empty() ? 0 : asks_.begin()->first; }

    // Data level 3 only: every resting order, by id. An id says nothing about
    // when an order came; `arrived` does, and an order never moves, so at one
    // price whoever arrived earlier is ahead in the queue.
    const std::map<OrderId, Resting>& orders() const { return orders_; }
    // The size resting ahead of this order at its price, or -1 if it is not in the book.
    Qty ahead_of(OrderId id) const {
        const auto me = orders_.find(id);
        if (me == orders_.end()) return -1;
        Qty q = 0;
        for (const auto& [other, o] : orders_)
            if (o.arrived < me->second.arrived && o.side == me->second.side && o.px == me->second.px) q += o.qty;
        return q;
    }

private:
    std::map<Price, Qty>&       levels(Side s)       { return s == Side::Buy ? bids_ : asks_; }
    const std::map<Price, Qty>& levels(Side s) const { return s == Side::Buy ? bids_ : asks_; }
    void set(Side s, Price px, Qty qty) {
        if (qty > 0) levels(s)[px] = qty;
        else         levels(s).erase(px);
    }

    std::map<Price, Qty>       bids_, asks_;
    std::map<OrderId, Resting> orders_;
    std::uint64_t              arrivals_ = 0;
};

// Transport-generic bot loop: the same strategy code runs over shm (L2a,
// ClientT = L2aClient) or TCP (L2b, ClientT = L2bClient) — both clients expose
// send / poll_md / poll_ack. Tier-specific connect lives in the subclasses.
template <class ClientT>
class BasicBot {
public:
    virtual ~BasicBot() = default;

    // Busy-poll until the end-of-match MD. Acks drain before each feed event,
    // so on_tick always sees the freshest private state. Returns true on a
    // clean End; false if the connection was lost (L2b: also when the exchange cut
    // you off for falling behind) or idle_timeout_ns (> 0) passed with no feed —
    // the liveness escape for a crashed sequencer, without which a bot would
    // busy-burn its pinned core forever (End can never arrive).
    bool run(std::int64_t idle_timeout_ns = 0) {
        MdWire md;
        HwClock clk;
        std::int64_t last_progress = clk.now_ns();
        for (;;) {
            drain_acks();
            if (!c_.poll_md(md)) {
                if (c_.closed()) return false;
                if (idle_timeout_ns > 0 && clk.now_ns() - last_progress > idle_timeout_ns)
                    return false;
                on_idle();
                continue;
            }
            last_progress = clk.now_ns();
            if (md.kind == 2) break;
            if (md.kind == 0) {
                TickMd t;
                t.ts = md.ts;
                t.bid_px = md.b; t.bid_qty = md.c;
                t.ask_px = md.d; t.ask_qty = md.e;
                on_tick(t);
            } else if (md.kind == 1) {
                TradeMd t;
                t.ts = md.ts;
                t.px = md.a; t.qty = md.b;
                t.taker = static_cast<Side>(md.aux);
                on_trade(t);
            } else if (md.kind == 3) {
                LevelMd l;
                l.ts = md.ts;
                l.side = static_cast<Side>(md.aux);
                l.px = md.a; l.qty = md.b;
                on_level(l);
            } else if (md.kind == 4) {
                OrderMd o;
                o.ts = md.ts;
                o.side = static_cast<Side>(md.aux);
                o.id = md.a; o.px = md.b; o.qty = md.c;
                on_order(o);
            }
        }
        drain_acks();
        on_end();
        return true;
    }

protected:
    virtual void on_tick(const TickMd&) {}
    virtual void on_trade(const TradeMd&) {}
    // The book changed. on_level comes at data level 2, on_order at data level
    // 3, each just before the trades (if any) that the same order caused.
    virtual void on_level(const LevelMd&) {}
    virtual void on_order(const OrderMd&) {}
    virtual void on_accept(OrderId /*oid*/, std::uint64_t /*tag*/) {}
    virtual void on_reject(int /*reason*/, std::uint64_t /*tag*/) {}
    virtual void on_fill(const FillMd&) {}
    // Your resting order was removed by self-trade prevention (no fill, no
    // cancel of yours) — drop it from any live-order tracking.
    virtual void on_canceled(std::int64_t /*ts*/, OrderId /*oid*/) {}
    virtual void on_end() {}
    // Called each time there is nothing new on the feed. A bot racing for
    // nanoseconds leaves it empty and spins. One that is in no hurry (the house
    // bots) sleeps here, and sends what it meant to send later.
    virtual void on_idle() {}

    bool send_limit(Side s, Price px, Qty qty, std::uint64_t tag = 0) {
        return c_.send(OrderWire::limit(s, px, qty, tag));
    }
    // A limit order that never rests: takes what it can at px or better.
    bool send_ioc(Side s, Price px, Qty qty, std::uint64_t tag = 0) {
        return c_.send(OrderWire::ioc(s, px, qty, tag));
    }
    bool send_market(Side s, Qty qty, std::uint64_t tag = 0) {
        return c_.send(OrderWire::market(s, qty, tag));
    }
    bool send_cancel(OrderId id) { return c_.send(OrderWire::cancel(id)); }

    int id() const { return id_; }

    void adopt(ClientT c, int id) {
        c_ = std::move(c);
        id_ = id;
    }

    // Spin for a declared handicap (experiments / fairness tests). Real bots
    // simply have no reason to call this.
    static void busy_wait_ns(std::int64_t ns) {
        HwClock clk;
        const std::int64_t until = clk.now_ns() + ns;
        while (clk.now_ns() < until) {}
    }

    ClientT c_;

private:
    void drain_acks() {
        AckWire a;
        while (c_.poll_ack(a)) {
            if (a.kind == 0) on_accept(a.oid, a.tag);
            else if (a.kind == 1) on_reject(a.reason, a.tag);
            else if (a.kind == 3) on_canceled(a.ts, a.oid);
            else {
                FillMd f;
                f.ts = a.ts;
                f.oid = a.oid;
                f.px = a.px; f.qty = a.qty;
                f.side = static_cast<Side>(a.side);
                on_fill(f);
            }
        }
    }

    int id_ = -1;
};

// Tier L2a: the shm transport.
class L2aBot : public BasicBot<L2aClient> {
public:
    bool connect(const L2aConfig& l2, int participant) {
        adopt(L2aClient::connect(l2, participant), participant);
        return c_.valid();
    }
};

} // namespace tp
