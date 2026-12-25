#pragma once
#include <cstdint>
#include <vector>
#include "tp/agent.hpp"
#include "tp/rng.hpp"
#include "tp/types.hpp"

// What players are shown in place of an order's real id
// (docs/order-numbers-design.md).
//
// The core hands out ids 1, 2, 3, ... to every order it accepts. Shown as they
// are, the gap between two ids counts the orders accepted in between, including
// those nobody else could otherwise see: an order that neither traded nor
// rested. Nearly all of those are informed traders' orders (their quote was
// taken by someone else first), so the gaps pointed straight at them, and
// nobody is supposed to be told where the price is.
//
// So every real id is turned into another number, one to one, by a mapping
// keyed from the match seed. A shown id says nothing about how many orders came
// before it, or which of two came first; it still names exactly one order.
// real() turns it back when a cancel comes in. The core, the log and the
// recording keep the real ids, so a match and its hash are what they were.
//
// The mapping is a Feistel network over 62 bits (two halves of 31), 8 rounds,
// with SipHash as the round function. The round keys come from the match seed
// through SipHash as well: one-way, like a participant's own random seed
// (agent_seed), because whoever has the match seed has the hidden price.
// Whole numbers only, so it is the same on every machine.

namespace tp {

class IdMask {
public:
    explicit IdMask(std::uint64_t match_seed) {
        for (int i = 0; i < kRounds; ++i)
            keys_[i] = siphash24(match_seed, fnv1a64("ids"), static_cast<std::uint64_t>(i));
    }

    // The number players see for a real id. (-1: not an id the core hands out.)
    OrderId shown(OrderId real) const {
        if (real < 0 || real >= kSpan) return -1;
        std::uint64_t l = static_cast<std::uint64_t>(real) >> 31, r = static_cast<std::uint64_t>(real) & kHalf;
        for (int i = 0; i < kRounds; ++i) {
            const std::uint64_t t = l ^ round(r, i);
            l = r;
            r = t;
        }
        return static_cast<OrderId>((l << 31) | r);
    }

    // The real id behind a number a player sent. (-1: no order was ever shown as that.)
    OrderId real(OrderId shown) const {
        if (shown < 0 || shown >= kSpan) return -1;
        std::uint64_t l = static_cast<std::uint64_t>(shown) >> 31, r = static_cast<std::uint64_t>(shown) & kHalf;
        for (int i = kRounds - 1; i >= 0; --i) {
            const std::uint64_t t = r ^ round(l, i);
            r = l;
            l = t;
        }
        return static_cast<OrderId>((l << 31) | r);
    }

    // The ids in something a player is about to be shown.
    void show(std::vector<OpenOrder>& orders) const {
        for (OpenOrder& o : orders) o.id = shown(o.id);
    }
    void show(BookSnapshot& book) const {          // data level 3: every resting order
        for (OrderView& o : book.bid_orders) o.id = shown(o.id);
        for (OrderView& o : book.ask_orders) o.id = shown(o.id);
    }

    static constexpr OrderId kSpan = OrderId{1} << 62;   // shown ids are in [0, kSpan): they fit wherever an id fits

private:
    static constexpr int kRounds = 8;
    static constexpr std::uint64_t kHalf = (std::uint64_t{1} << 31) - 1;

    std::uint64_t round(std::uint64_t half, int i) const {
        return siphash24(keys_[i], 0x6F726465722D6964ULL /* "order-id" */, half) & kHalf;
    }

    std::uint64_t keys_[kRounds];
};

} // namespace tp
