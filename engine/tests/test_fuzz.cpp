#include "tp_test.hpp"
#include "tp/match_core.hpp"
#include "tp/rng.hpp"

#include <cstdint>
#include <vector>

// Adversarial fuzz for the shared core: thousands of seeded-random messages —
// valid, borderline and hostile (overflowing px/qty, forged agents, bogus
// cancels) — straight into MatchCore::apply. Three claims:
//   1. nothing crashes or overflows (CI runs this under ASan/UBSan/TSan);
//   2. the accounting invariants hold after any input whatsoever;
//   3. the core is deterministic even under garbage (same seed -> same state).

namespace {

using namespace tp;

// One hostile-but-seeded message. The generators deliberately straddle every
// validation boundary: px/qty at 0, negative, sane, just-off-limits, INT64 max.
SeqMsg gen_msg(Rng& rng, int i, int agents) {
    SeqMsg m;
    m.ts = i;
    m.seq = i;
    m.agent = static_cast<AgentId>(rng.below(static_cast<std::uint64_t>(agents) + 2)) - 1;
    if (rng.below(4) == 0) {
        m.is_cancel = true;
        m.cancel_id = static_cast<OrderId>(rng.below(4'000)) - 100; // unknown / others' / negative
        return m;
    }
    m.order.side = rng.below(2) ? Side::Buy : Side::Sell;
    m.order.type = rng.below(5) == 0 ? OrderType::Market : OrderType::Limit;
    switch (rng.below(8)) {
    case 0: m.order.px = 0; break;
    case 1: m.order.px = -static_cast<Price>(rng.below(1ull << 40)); break;
    case 2: m.order.px = static_cast<Price>(rng.below(2'000'000)); break;        // straddles px_max
    case 3: m.order.px = INT64_MAX - static_cast<Price>(rng.below(1'000)); break;
    default: m.order.px = 9'000 + static_cast<Price>(rng.below(2'000));          // sane band
    }
    switch (rng.below(8)) {
    case 0: m.order.qty = 0; break;
    case 1: m.order.qty = -static_cast<Qty>(rng.below(1'000)); break;
    case 2: m.order.qty = static_cast<Qty>(rng.below(2'000'000)); break;         // straddles qty_max
    case 3: m.order.qty = INT64_MAX - static_cast<Qty>(rng.below(1'000)); break; // the limit-bypass shape
    default: m.order.qty = 1 + static_cast<Qty>(rng.below(20));
    }
    return m;
}

std::uint64_t mix64(std::uint64_t h, std::int64_t v) {
    h ^= static_cast<std::uint64_t>(v);
    h *= 0x100000001B3ULL;
    return h;
}

// Run the gauntlet, assert every invariant, return a state fingerprint.
std::uint64_t run_gauntlet(std::uint64_t seed, int msgs, bool* ok_out) {
    MatchConfig cfg = default_config(seed);
    cfg.position_limit = 500;
    const int n = 4;
    MatchCore core(cfg);
    core.init_agents(n);
    core.set_fair(10'000);
    Rng rng = make_stream(seed, "fuzz");

    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    std::vector<OrderId> stp;
    bool ok = true;
    for (int i = 0; i < msgs && ok; ++i) {
        tr.clear();
        rj.clear();
        stp.clear();
        core.apply(gen_msg(rng, i, n), tr, rj, &stp);
        for (const Trade& t : tr) {   // every trade names two distinct, real agents
            if (t.buyer == t.seller || t.buyer < 0 || t.seller < 0 ||
                t.buyer >= n || t.seller >= n || t.qty <= 0 || t.px <= 0)
                ok = false;
        }
    }

    // Invariant 1 — conservation: zero-sum position, zero-sum cash (fees are 0).
    Cash cash_sum = 0;
    Qty pos_sum = 0;
    for (int a = 0; a < n; ++a) {
        pos_sum += core.state(a).position;
        cash_sum += core.state(a).cash;
        if (core.state(a).position > cfg.position_limit ||
            core.state(a).position < -cfg.position_limit)
            ok = false;               // invariant 2: the limit held under attack
    }
    if (pos_sum != 0 || cash_sum != 0) ok = false;

    // Invariant 3 — exposure counters exactly equal resting qty in the book.
    for (int a = 0; a < n; ++a) {
        Qty open_buy = 0, open_sell = 0;
        for (const OpenOrder& o : core.book().orders_of(a)) {
            if (o.side == Side::Buy) open_buy += o.qty_open;
            else open_sell += o.qty_open;
        }
        if (open_buy != core.state(a).open_buy || open_sell != core.state(a).open_sell)
            ok = false;
    }

    // Invariant 4 — the book is never crossed.
    const BookSnapshot snap = core.book().snapshot();
    if (!snap.bids.empty() && !snap.asks.empty() && snap.bids[0].px >= snap.asks[0].px)
        ok = false;

    // Fingerprint of the final state (for determinism-under-garbage).
    std::uint64_t h = 0xCBF29CE484222325ULL;
    for (int a = 0; a < n; ++a) {
        h = mix64(h, core.state(a).position);
        h = mix64(h, core.state(a).cash);
        h = mix64(h, core.state(a).open_buy);
        h = mix64(h, core.state(a).open_sell);
    }
    for (const auto& l : snap.bids) { h = mix64(h, l.px); h = mix64(h, l.qty); }
    for (const auto& l : snap.asks) { h = mix64(h, l.px); h = mix64(h, l.qty); }
    h = mix64(h, core.total_volume());
    h = mix64(h, core.next_oid());

    *ok_out = ok;
    return h;
}

} // namespace

TEST_CASE("fuzz: 20k adversarial messages hold every invariant, deterministically") {
    bool ok1 = false, ok2 = false;
    const std::uint64_t f1 = run_gauntlet(1234, 20'000, &ok1);
    const std::uint64_t f2 = run_gauntlet(1234, 20'000, &ok2);
    CHECK(ok1);
    CHECK(ok2);
    CHECK(f1 == f2);                    // garbage in, same garbage state out
    std::printf("    [fuzz] seed 1234 fingerprint=%llu\n", (unsigned long long)f1);

    for (std::uint64_t seed : {7ull, 99ull, 2026ull}) {   // a few more worlds
        bool ok = false;
        run_gauntlet(seed, 10'000, &ok);
        CHECK(ok);
    }
}

// Golden regression for the match core under rough input
// (docs/real-time-only-design.md, D-R4). The test above only compares this
// fingerprint with a second run of itself, so a change to what the core does
// with a message changed both runs alike and no test noticed. The L0 golden
// does notice such a change, but only along the paths the house bots walk, and
// they send nothing that is refused at the limits.
//
// Re-pin only on purpose, and write down why, as for the L0 golden in
// test_determinism.cpp. Pinned Jan 2, 2027: Apple clang 17 on the Mac and gcc
// on GitHub's Linux (x86) printed this same number before it was pinned.
TEST_CASE("golden: the match core after 20,000 made-up messages is pinned") {
    bool ok = false;
    const std::uint64_t f = run_gauntlet(1234, 20'000, &ok);
    CHECK(ok);
    std::printf("    [golden-core] seed 1234 fingerprint=%llu\n", (unsigned long long)f);
    constexpr std::uint64_t GOLDEN = 3487144187601357933ULL;
    CHECK(f == GOLDEN);
}

// Two rules of the core, each said by name. The long recording in test_l2a.cpp
// walks both sides of the lowest price as well; the fee rates had no test.
TEST_CASE("core: a limit order at the lowest price is accepted, and one below it is refused") {
    const MatchConfig cfg = default_config(1);
    MatchCore core(cfg);
    core.init_agents(1);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    core.apply(SeqMsg{1, 1, 0, false, {Side::Buy, OrderType::Limit, cfg.px_min, 1}, 0}, tr, rj);
    CHECK(rj.empty());
    CHECK(core.state(0).open_buy == 1);
    core.apply(SeqMsg{2, 2, 0, false, {Side::Buy, OrderType::Limit, cfg.px_min - 1, 1}, 0}, tr, rj);
    REQUIRE(rj.size() == 1);
    CHECK(rj[0].reason == 2);
}

// Fees are 0 in every match today. If they are ever switched on:
TEST_CASE("core: the taker and the maker each pay their own fee rate") {
    MatchConfig cfg = default_config(1);
    cfg.taker_fee_bps = 10;
    cfg.maker_fee_bps = 3;
    cfg.position_limit = 1'000;
    MatchCore core(cfg);
    core.init_agents(2);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    core.apply(SeqMsg{1, 1, 0, false, {Side::Sell, OrderType::Limit, 10'000, 100}, 0}, tr, rj);
    core.apply(SeqMsg{2, 2, 1, false, {Side::Buy, OrderType::Limit, 10'000, 100}, 0}, tr, rj);
    CHECK(core.state(0).cash == 1'000'000 - 300);      // the maker sold 100 at 10,000 and pays 3 basis points of 1,000,000
    CHECK(core.state(1).cash == -1'000'000 - 1'000);   // the taker bought them and pays 10 basis points

    // The other way round, so that "the taker" cannot be taken for "the buyer".
    MatchCore other(cfg);
    other.init_agents(2);
    other.apply(SeqMsg{1, 1, 0, false, {Side::Buy, OrderType::Limit, 10'000, 100}, 0}, tr, rj);
    other.apply(SeqMsg{2, 2, 1, false, {Side::Sell, OrderType::Limit, 10'000, 100}, 0}, tr, rj);
    CHECK(other.state(0).cash == -1'000'000 - 300);    // the maker bought
    CHECK(other.state(1).cash == 1'000'000 - 1'000);   // the taker sold
}

// clamp_config guards the two int64 outcome factors that are mutable from the
// Python binding but outside the px/qty reject envelope. Without the clamp,
// notional*fee_bps with fee_bps=INT64_MAX is signed overflow (UB — CI runs this
// under UBSan). With it, fee_bps is capped at 100%, so the fee is at most the
// notional and cash stays finite.
TEST_CASE("config: out-of-range fee_bps / position_limit are clamped, not overflowing") {
    MatchConfig cfg = default_config(1);
    cfg.maker_fee_bps  = INT64_MAX;      // would overflow notional*fee_bps
    cfg.taker_fee_bps  = INT64_MAX;
    cfg.position_limit = INT64_MAX;      // would wrap the passes_limit sum
    MatchCore core(cfg);                 // clamp_config runs in the constructor
    core.init_agents(2);
    core.set_fair(10'000);

    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    SeqMsg rest;                          // agent 0 rests a sell (maker)
    rest.agent = 0; rest.order.side = Side::Sell; rest.order.type = OrderType::Limit;
    rest.order.px = 10'000; rest.order.qty = 100;
    core.apply(rest, tr, rj);
    SeqMsg cross;                         // agent 1 buys through it (taker)
    cross.ts = 1; cross.seq = 1; cross.agent = 1;
    cross.order.side = Side::Buy; cross.order.type = OrderType::Limit;
    cross.order.px = 10'000; cross.order.qty = 100;
    core.apply(cross, tr, rj);

    bool filled = false;
    for (const Trade& t : tr) if (t.qty > 0) filled = true;
    CHECK(filled);                        // the order crossed (position_limit didn't wrap-reject it)
    // notional = 10000*100 = 1e6; buyer pays notional + a taker fee capped at
    // the notional. A finite, sane cash — not an overflowed garbage value.
    const Cash taker_cash = core.state(1).cash;
    CHECK(taker_cash <= -1'000'000);
    CHECK(taker_cash >= -2'000'000);
}
