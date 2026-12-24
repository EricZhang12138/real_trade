#pragma once
#include <cstdint>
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
            }
        }
        drain_acks();
        on_end();
        return true;
    }

protected:
    virtual void on_tick(const TickMd&) {}
    virtual void on_trade(const TradeMd&) {}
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
