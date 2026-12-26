#pragma once
#include <cstdint>
#include "tp/types.hpp"

// Tier L2a wire formats (tiers design section 5). Three message families:
//
//   OrderWire : participant -> sequencer, over that participant's private SPSC
//               ring. Carries intent only — the authoritative (ts, seq) is
//               stamped by the sequencer at ring-pull time.
//   AckWire   : sequencer -> participant, over the private ack ring. Order
//               accept/reject with the order's id (a quoter cannot cancel
//               without it) and fills for both counterparties.
//
// Every order id that leaves the engine, in an ack or on the feed, is the
// scrambled one (tp/id_mask.hpp): it names the order and says nothing else. A
// cancel names an order by that same number.
//   MdWire    : sequencer -> everyone, over the single shared BroadcastLog.
//               The public feed: market ticks, anonymous trades, end-of-match,
//               and, from data level 2 up, every change to the book as it
//               happens (docs/data-levels-design.md).
//               The fair price is NOT on it; like everyone else, an L2 player
//               has the book and the trades (docs/hidden-price-design.md).
//               Nor is who owns an order.
//
// All three are one 64-byte cache line, trivially copyable, integers only,
// fixed-width fields (no bare enums on the wire).

namespace tp {

struct OrderWire {
    static constexpr std::int32_t kHello = 2;
    std::int32_t  kind = 0;       // 0 = new order, 1 = cancel, 2 = hello: "I have joined" (L2a; never answered)
    std::int32_t  side = 0;       // Side (new)
    std::int32_t  type = 0;       // OrderType (new): 0 limit, 1 market, 2 immediate-or-cancel
    std::int32_t  pad0 = 0;
    Price         px = 0;         // (new; ignored for Market)
    Qty           qty = 0;        // (new)
    OrderId       cancel_id = 0;  // (cancel)
    std::uint64_t tag = 0;        // participant correlation id, echoed in acks
    char          pad1[16] = {};

    static OrderWire limit(Side s, Price px, Qty qty, std::uint64_t tag) {
        OrderWire w;
        w.side = static_cast<std::int32_t>(s);
        w.type = static_cast<std::int32_t>(OrderType::Limit);
        w.px = px;
        w.qty = qty;
        w.tag = tag;
        return w;
    }
    static OrderWire market(Side s, Qty qty, std::uint64_t tag) {
        OrderWire w;
        w.side = static_cast<std::int32_t>(s);
        w.type = static_cast<std::int32_t>(OrderType::Market);
        w.qty = qty;
        w.tag = tag;
        return w;
    }
    // A limit order that never rests: takes what it can at px or better.
    static OrderWire ioc(Side s, Price px, Qty qty, std::uint64_t tag) {
        OrderWire w = limit(s, px, qty, tag);
        w.type = static_cast<std::int32_t>(OrderType::Ioc);
        return w;
    }
    static OrderWire cancel(OrderId id) {
        OrderWire w;
        w.kind = 1;
        w.cancel_id = id;
        return w;
    }
    static OrderWire hello() {
        OrderWire w;
        w.kind = kHello;
        return w;
    }
};
static_assert(sizeof(OrderWire) == 64);

struct AckWire {
    std::int32_t  kind = 0;    // 0 = accept, 1 = reject, 2 = fill,
                               // 3 = canceled by self-trade prevention (oid set)
    std::int32_t  reason = 0;  // reject: 1 = position limit, 2 = invalid message/price
    std::int64_t  ts = 0;      // sequencer clock at the triggering apply
    OrderId       oid = 0;     // accept: your order's id (scrambled); fill: the id of the order of yours that traded
    std::uint64_t tag = 0;     // accept/reject: echoes OrderWire.tag (fill: 0)
    Price         px = 0;      // fill: trade price; reject: order price
    Qty           qty = 0;     // fill: trade qty;   reject: order qty
    std::int32_t  side = 0;    // fill: your side of the trade (Side)
    char          pad[12] = {};
};
static_assert(sizeof(AckWire) == 64);

struct MdWire {
    std::int32_t kind = 0;  // 0 = tick, 1 = trade, 2 = end, 3 = level, 4 = order
    std::int32_t aux = 0;   // trade: taker side; level, order: which side of the book (Side)
    std::int64_t ts = 0;    // sequencer clock
    std::int64_t a = 0, b = 0, c = 0, d = 0, e = 0;
    // tick : a = unused (0), b/c = best bid px/qty, d/e = best ask px/qty (0 = none)
    // trade: a = px, b = qty
    // level: a = px, b = total size now resting at that price (0 = none left)   [data level 2]
    // order: a = order id (scrambled), b = px, c = size it now has open (0 = it is gone)    [data level 3]
    char pad[8] = {};

    static MdWire tick(std::int64_t ts, Price bid_px, Qty bid_qty, Price ask_px, Qty ask_qty) {
        MdWire m;
        m.ts = ts;
        m.b = bid_px; m.c = bid_qty; m.d = ask_px; m.e = ask_qty;
        return m;
    }
    static MdWire trade(std::int64_t ts, Price px, Qty qty, Side taker) {
        MdWire m;
        m.kind = 1;
        m.aux = static_cast<std::int32_t>(taker);
        m.ts = ts;
        m.a = px; m.b = qty;
        return m;
    }
    static MdWire end(std::int64_t ts) {
        MdWire m;
        m.kind = 2;
        m.ts = ts;
        return m;
    }
    static MdWire level(std::int64_t ts, Side side, Price px, Qty total) {
        MdWire m;
        m.kind = 3;
        m.aux = static_cast<std::int32_t>(side);
        m.ts = ts;
        m.a = px; m.b = total;
        return m;
    }
    static MdWire order(std::int64_t ts, Side side, OrderId id, Price px, Qty open) {
        MdWire m;
        m.kind = 4;
        m.aux = static_cast<std::int32_t>(side);
        m.ts = ts;
        m.a = id; m.b = px; m.c = open;
        return m;
    }
};
static_assert(sizeof(MdWire) == 64);

} // namespace tp
