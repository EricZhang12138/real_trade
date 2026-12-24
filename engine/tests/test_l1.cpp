#include "tp_test.hpp"
#include "tp/l1_engine.hpp"
#include "tp/bots.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
using namespace tp;

// The fair sequence produced by advancing the market directly N times — the
// ground truth the DES must reproduce exactly.
static std::vector<Price> direct_fair(std::uint64_t seed, std::int64_t n) {
    auto c = default_config(seed);
    Market m(c, make_stream(c.seed, "market"));
    std::vector<Price> v;
    v.reserve(static_cast<std::size_t>(n));
    for (std::int64_t i = 0; i < n; ++i) v.push_back(m.advance());
    return v;
}

static std::vector<Price> l1_fair(std::uint64_t seed, std::int64_t n) {
    auto c = default_config(seed);
    c.num_steps = n;
    L1Engine eng(c, L1Config{}, {}, {});   // B1: no participants yet
    eng.run();
    return eng.fair_trace();
}

TEST_CASE("L1 DES reproduces the market fair sequence exactly") {
    // The event queue must not perturb the `market` RNG stream: one MarketTick
    // per advance(), same order, same values.
    CHECK(l1_fair(42, 500) == direct_fair(42, 500));
    CHECK(l1_fair(7, 1000) == direct_fair(7, 1000));
}

TEST_CASE("L1 is seed-reproducible") {
    CHECK(l1_fair(123, 400) == l1_fair(123, 400));
}

TEST_CASE("different seeds drive different fair paths") {
    CHECK(l1_fair(1, 400) != l1_fair(2, 400));
}

TEST_CASE("tick count equals num_steps") {
    CHECK(static_cast<std::int64_t>(l1_fair(5, 321).size()) == 321);
}

// ---- B2: a full event-driven match with the house bots ----

static MatchResult run_l1_house(std::uint64_t seed, std::int64_t steps, std::uint64_t& hash) {
    auto c = default_config(seed);
    c.num_steps = steps;
    auto ags = make_house_agents(c);
    L1Engine eng(c, L1Config{}, std::move(ags.first), std::move(ags.second));
    MatchLog log(false);
    MatchResult r = eng.run(&log);
    hash = log.hash();
    return r;
}

TEST_CASE("full L1 match trades, conserves position/cash, stays uncrossed and within limits") {
    std::uint64_t h = 0;
    auto c = default_config(2024);
    c.num_steps = 1500;
    auto ags = make_house_agents(c);
    L1Engine eng(c, L1Config{}, std::move(ags.first), std::move(ags.second));
    MatchResult r = eng.run();

    Qty pos = 0; Cash cash = 0; Cash pnl = 0;
    for (const auto& o : r.outcomes) { pos += o.position; cash += o.cash; pnl += o.pnl; }
    CHECK(pos == 0);                 // every fill has a buyer and a seller
    CHECK(cash == 0);                // zero fees => zero-sum cash
    CHECK(pnl == 0);
    CHECK(r.total_volume > 0);       // trading actually happened under latency physics

    for (const auto& o : r.outcomes) {                 // a house bot may have its own, larger limit
        const Qty own = c.bots[static_cast<std::size_t>(o.id)].position_limit;
        const Qty limit = own > 0 ? own : c.position_limit;
        CHECK(o.position <= limit);
        CHECK(o.position >= -limit);
    }
    auto s = eng.book().snapshot();
    if (!s.bids.empty() && !s.asks.empty()) CHECK(s.bids[0].px < s.asks[0].px);
    (void)h;
}

TEST_CASE("L1 match replays to an identical tape hash") {
    std::uint64_t a = 0, b = 0;
    run_l1_house(2024, 800, a);
    run_l1_house(2024, 800, b);
    CHECK(a == b);
    run_l1_house(1, 800, a);
    CHECK(a != 0);
}

TEST_CASE("golden: L1 default_config(42) x 1000 ticks is stable") {
    // Re-pinned 2026-12-24 (was 15305422781939548976): nobody is told the fair
    // price any more (docs/hidden-price-design.md). Same reasons as the L0
    // golden in test_determinism.cpp: the market itself changed, on purpose.
    // (L0's did not move when noise traders got their price collar and this one
    // did, because only this tape logs the price an order carries.)
    // Before that, the same day (was 1743517881195225904): noise traders' orders now
    // land at a seeded random time within the tick (l1:arrival streams) instead
    // of all at +1 us. With that switched off, the old value still reproduces.
    // Re-pinned 2026-12-21 (was 6125148274394895430): the bug-review pass made
    // the per-tick wake order seed-shuffled ("l1:wake" stream) so equal-latency
    // ties stop resolving in agent-index order — that changes enqueue order and
    // therefore the tape. Apple clang 17; must match gcc 11 on aarch64.
    constexpr std::uint64_t GOLDEN = 6411077076013563032ULL;
    std::uint64_t h = 0;
    run_l1_house(42, 1000, h);
    std::printf("    [golden-L1] default_config(42)x1000 hash=%llu\n", (unsigned long long)h);
    CHECK(h == GOLDEN);
}

// ---- B4: does the declared-latency knob actually bite? ----

namespace {
// These two test bots both know the fair price (they follow it from the match
// seed, as house informed bots do), so that latency is the only thing between
// them. No player is ever in that position.

// Requotes around the fair price on every tick, leaning against its inventory.
// Between a tick and its refresh landing, its old quotes are stale.
class InformedQuoter : public Agent {
public:
    InformedQuoter(Price half_spread, Qty size, Price skew) : hs_(half_spread), size_(size), skew_(skew) {}
    void on_match_start(const MatchConfig& c, AgentId) override { fair_.emplace(c); }
    Action act(const Observation& o, Rng&) override {
        Action a;
        for (const auto& oo : o.own_orders) a.cancels.push_back(oo.id);
        const Price mid = fair_->at(o.step) - skew_ * o.position;
        a.orders.push_back(NewOrder{Side::Buy,  OrderType::Limit, mid - hs_, size_});
        a.orders.push_back(NewOrder{Side::Sell, OrderType::Limit, mid + hs_, size_});
        return a;
    }
private:
    Price hs_; Qty size_; Price skew_;
    std::optional<FairFollower> fair_;
};

// Reacts to the fair move: lifts a resting ask that is now cheap, or hits a
// resting bid that is now rich. Its only edge is reaching a stale quote before
// the maker can refresh it — i.e. pure latency.
class InformedTaker : public Agent {
public:
    explicit InformedTaker(Qty size) : size_(size) {}
    void on_match_start(const MatchConfig& c, AgentId) override { fair_.emplace(c); }
    Action act(const Observation& o, Rng&) override {
        Action a;
        const Price fair = fair_->at(o.step);
        if (!o.book.asks.empty() && o.book.asks.front().px < fair)
            a.orders.push_back(NewOrder{Side::Buy, OrderType::Market, 0, size_});
        else if (!o.book.bids.empty() && o.book.bids.front().px > fair)
            a.orders.push_back(NewOrder{Side::Sell, OrderType::Market, 0, size_});
        return a;
    }
private:
    Qty size_;
    std::optional<FairFollower> fair_;
};

// One quoter (id 0) vs one taker (id 1). Returns the taker's P&L. The spread is
// tight, so the taker profits iff it is fast enough to reach stale quotes
// before the maker's refresh lands.
Cash taker_pnl(std::uint64_t seed, std::int64_t taker_latency, std::int64_t quoter_latency) {
    MatchConfig c = default_config(seed);
    c.num_steps = 2000;
    c.shock_sigma  = 120;      // fair moves that exceed the spread, so picks exist
    c.position_limit = 1000;

    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    ags.push_back(std::make_unique<InformedQuoter>(10, 20, 1));   names.push_back("mm");     // id 0
    ags.push_back(std::make_unique<InformedTaker>(5));            names.push_back("taker");  // id 1

    L1Engine eng(c, L1Config{}, std::move(ags), std::move(names));
    eng.set_latency(0, quoter_latency);
    eng.set_latency(1, taker_latency);
    MatchResult r = eng.run();
    for (const auto& o : r.outcomes) if (o.id == 1) return o.pnl;
    return 0;
}
} // namespace

TEST_CASE("latency knob bites: a faster taker picks off, a slower one pays the spread") {
    const Cash fast = taker_pnl(2024, 100, 1000);    // taker reacts before the maker refreshes
    const Cash slow = taker_pnl(2024, 5000, 1000);   // maker refreshes first; taker crosses fresh quotes
    std::printf("    [latency] taker pnl  fast=%lld  slow=%lld\n",
                (long long)fast, (long long)slow);
    CHECK(fast > slow);                      // reacting sooner is worth money
    CHECK(fast > 0);                         // the fast taker genuinely picks off stale quotes
    CHECK(taker_pnl(2024, 100, 1000) == fast);   // reproducible
}

// ---- Phase C: the metered-cost seam (last_compute_ns) ----

namespace {
// An InformedTaker that reports a metered cost instead of using the declared knob.
class MeteredTaker : public InformedTaker {
public:
    MeteredTaker(Qty size, std::int64_t cost_ns) : InformedTaker(size), cost_(cost_ns) {}
    std::int64_t last_compute_ns() override { return cost_; }
private:
    std::int64_t cost_;
};

// Same market as taker_pnl, but the taker's latency comes from the metered
// path; its declared latency is set absurdly high to prove it is ignored.
Cash metered_taker_pnl(std::uint64_t seed, std::int64_t metered_ns) {
    MatchConfig c = default_config(seed);
    c.num_steps = 2000;
    c.shock_sigma  = 120;
    c.position_limit = 1000;

    std::vector<std::unique_ptr<Agent>> ags;
    std::vector<std::string> names;
    ags.push_back(std::make_unique<InformedQuoter>(10, 20, 1));       names.push_back("mm");
    ags.push_back(std::make_unique<MeteredTaker>(5, metered_ns));     names.push_back("taker");

    L1Engine eng(c, L1Config{}, std::move(ags), std::move(names));
    eng.set_latency(0, 1000);
    eng.set_latency(1, 1'000'000'000);   // declared: absurd; metered must win
    MatchResult r = eng.run();
    for (const auto& o : r.outcomes) if (o.id == 1) return o.pnl;
    return 0;
}
} // namespace

TEST_CASE("metered cost overrides declared latency and bites the same way") {
    const Cash fast = metered_taker_pnl(2024, 100);
    const Cash slow = metered_taker_pnl(2024, 5000);
    std::printf("    [metered] taker pnl  fast=%lld  slow=%lld\n",
                (long long)fast, (long long)slow);
    CHECK(fast == taker_pnl(2024, 100, 1000));   // metered path == declared path at equal ns
    CHECK(slow == taker_pnl(2024, 5000, 1000));
    CHECK(fast > slow);
    CHECK(fast > 0);
}

// ---- Wake-ups on trades and fills (docs/l1-event-wakeups-design.md) ----

namespace {
// What a Probe was told. Shared, because the match owns (and frees) the Probe.
struct Heard {
    std::vector<std::int64_t> ticks;                       // obs.step of every tick call
    std::vector<std::int64_t> wake_steps;
    std::vector<Wake>         wakes;
};
// Scriptable participant that records everything it is told.
struct Probe : Agent {
    std::shared_ptr<Heard> heard = std::make_shared<Heard>();
    unsigned     mask = 0;
    std::int64_t cost = -1;
    std::function<Action(const Observation&)>              on_tick = [](const Observation&) { return Action{}; };
    std::function<Action(const Observation&, const Wake&)> on_event = [](const Observation&, const Wake&) { return Action{}; };
    Action act(const Observation& o, Rng&) override {
        heard->ticks.push_back(o.step);
        return on_tick(o);
    }
    unsigned wake_mask() override { return mask; }
    Action on_wake(const Observation& o, const Wake& w, Rng&) override {
        heard->wake_steps.push_back(o.step); heard->wakes.push_back(w);
        return on_event(o, w);
    }
    std::int64_t last_compute_ns() override { return cost; }
};

// The best price on one side of the book that is not only this agent's own order.
bool others_best(const std::vector<LevelView>& levels, const Observation& o, Side side, Price& px) {
    for (const LevelView& l : levels) {
        Qty mine = 0;
        for (const auto& x : o.own_orders) if (x.side == side && x.px == l.px) mine += x.qty_open;
        if (l.qty > mine) { px = l.px; return true; }
    }
    return false;
}

// What a player can do without being told the price: quote both sides around
// the middle of everyone else's quotes, leaning against its own inventory.
Action quote(const Observation& o, Price hs, Price skew, Qty size) {
    Action a;
    for (const auto& x : o.own_orders) a.cancels.push_back(x.id);
    Price bid = 0, ask = 0;
    if (!others_best(o.book.bids, o, Side::Buy, bid) || !others_best(o.book.asks, o, Side::Sell, ask)) return a;
    const Price ref = (bid + ask) / 2 - skew * o.position;
    a.orders = {{Side::Buy, OrderType::Limit, ref - hs, size}, {Side::Sell, OrderType::Limit, ref + hs, size}};
    return a;
}

struct Played { MatchResult res; std::uint64_t hash = 0; std::string log; };

// House bots plus the given probes.
Played play(std::uint64_t seed, std::int64_t steps, std::vector<std::unique_ptr<Agent>> probes, L1Config l1 = {}) {
    auto c = default_config(seed);
    c.num_steps = steps;
    auto h = make_house_agents(c);
    for (auto& p : probes) { h.first.push_back(std::move(p)); h.second.push_back("probe"); }
    L1Engine eng(c, l1, std::move(h.first), std::move(h.second));
    MatchLog log(true);
    Played out;
    out.res = eng.run(&log);
    out.hash = log.hash();
    out.log = log.to_jsonl(c, "test", out.res);
    return out;
}
template <class... T> std::vector<std::unique_ptr<Agent>> list(std::unique_ptr<T>... a) {
    std::vector<std::unique_ptr<Agent>> v;
    (v.push_back(std::move(a)), ...);
    return v;
}
const AgentId kFirstProbe = static_cast<AgentId>(default_config(1).bots.size());   // after the house bots
} // namespace

TEST_CASE("L1 noise orders are spread across the tick, not bunched after it") {
    const Played m = play(5, 1000, {});
    const std::string key = "\"k\":\"ap\",\"ts\":";
    int late = 0, total = 0;
    for (std::size_t i = m.log.find(key); i != std::string::npos; i = m.log.find(key, i + 1)) {
        const long long ts = std::atoll(m.log.c_str() + i + key.size());
        const std::size_t ag = m.log.find("\"ag\":", i) + 5;
        if (m.log[ag] == '0') { CHECK(ts % 1'000'000 == 1'000); continue; }   // house MM: still +1 us
        ++total;
        if (ts % 1'000'000 >= 500'000) ++late;
    }
    CHECK(total > 1000);
    CHECK(late * 100 > total * 45);                       // about half land in the tick's second half
    CHECK(late * 100 < total * 55);
}

TEST_CASE("L1 wake-ups report your own fills completely and correctly") {
    auto p = std::make_unique<Probe>(); const auto raw = p->heard;
    p->mask = kWakeFill;
    p->on_tick = [](const Observation& o) { return quote(o, 25, 4, 5); };
    const Played m = play(11, 500, list(std::move(p)));
    Qty pos = 0; Cash cash = 0; int n = 0;
    for (const Wake& w : raw->wakes) {
        CHECK(w.trades.empty() && w.rejects.empty());     // only the kind it asked for
        for (const Fill& f : w.fills) {
            const Qty q = f.side == Side::Buy ? f.qty : -f.qty;
            pos += q; cash -= q * f.px; ++n;
            CHECK(f.oid > 0);
        }
    }
    CHECK(n > 100);
    for (const auto& o : m.res.outcomes)
        if (o.id == kFirstProbe) { CHECK(o.position == pos); CHECK(o.cash == cash); }
}

TEST_CASE("L1 wake-ups: a refused order is reported to its owner only") {
    auto a = std::make_unique<Probe>(); auto b = std::make_unique<Probe>();
    const auto ra = a->heard, rb = b->heard;
    a->mask = b->mask = kWakeReject;
    a->on_tick = [](const Observation&) { Action x; x.orders = {{Side::Buy, OrderType::Limit, 9'000, 101}}; return x; };  // over the limit of 100
    play(3, 50, list(std::move(a), std::move(b)));
    CHECK(ra->wakes.size() == 50);
    for (const Wake& w : ra->wakes) { REQUIRE(w.rejects.size() == 1); CHECK(w.rejects[0].reason == 1); CHECK(w.rejects[0].qty == 101); }
    CHECK(rb->wakes.empty());
}

TEST_CASE("L1 participants do one thing at a time: events batch while busy, slow code misses ticks") {
    auto fast = std::make_unique<Probe>(); auto slow = std::make_unique<Probe>();
    const auto rf = fast->heard, rs = slow->heard;
    fast->mask = slow->mask = kWakeTrade;
    fast->cost = 100;                                     // 0.1 us
    slow->cost = 2'500'000;                               // 2.5 ticks per call
    play(8, 400, list(std::move(fast), std::move(slow)));
    std::size_t tf = 0, ts = 0;
    for (const Wake& w : rf->wakes) tf += w.trades.size();
    for (const Wake& w : rs->wakes) ts += w.trades.size();
    CHECK(rf->ticks.size() == 400);
    CHECK(rs->ticks.size() + rs->wakes.size() <= 400 * 10 / 25 + 5);   // busy 2.5 ticks per call
    CHECK(rs->ticks.size() < 200);
    CHECK(rs->wakes.size() * 3 < rf->wakes.size());       // far fewer, bigger batches...
    CHECK(ts * 10 > tf * 9);                              // ...but nearly every trade still arrives
    CHECK(ts <= tf);
}

TEST_CASE("L1 wake-ups are capped per tick, so a feedback loop cannot run away") {
    auto p = std::make_unique<Probe>(); const auto raw = p->heard;
    p->mask = kWakeReject;
    p->cost = 1;
    const auto bad = [] { Action x; x.orders = {{Side::Buy, OrderType::Limit, 9'000, 101}}; return x; };
    p->on_tick = [bad](const Observation&) { return bad(); };
    p->on_event = [bad](const Observation&, const Wake&) { return bad(); };   // every reject causes another
    L1Config l1; l1.max_wakes_per_tick = 7;
    play(4, 100, list(std::move(p)), l1);
    std::vector<int> per(100, 0);
    for (std::int64_t s : raw->wake_steps) ++per[static_cast<std::size_t>(s)];
    for (int n : per) CHECK(n == 7);
    CHECK(raw->ticks.size() == 100);
}

TEST_CASE("L1 wake-ups: listening without acting changes nothing, and matches reproduce") {
    const auto run = [](unsigned mask, bool react) {
        auto p = std::make_unique<Probe>();
        p->mask = mask;
        p->cost = 0;                                      // listening costs time; make it free here
        p->on_tick = [](const Observation& o) { return quote(o, 25, 4, 5); };
        if (react) p->on_event = [](const Observation& o, const Wake&) { return quote(o, 25, 4, 5); };
        return play(21, 600, list(std::move(p)));
    };
    const auto same = [](const Played& a, const Played& b) {   // outcomes, not hashes: the tape logs queue
        for (std::size_t i = 0; i < a.res.outcomes.size(); ++i)  // numbers, and wake-ups use some up
            if (a.res.outcomes[i].id != b.res.outcomes[i].id || a.res.outcomes[i].cash != b.res.outcomes[i].cash ||
                a.res.outcomes[i].position != b.res.outcomes[i].position) return false;
        return true;
    };
    const Played quiet = run(0, false);
    CHECK(same(run(kWakeTrade | kWakeFill | kWakeReject, false), quiet));
    CHECK(!same(run(kWakeFill, true), quiet));
    CHECK(run(kWakeFill, true).hash == run(kWakeFill, true).hash);
}

TEST_CASE("L1 wake-ups pay: a maker that requotes on fills beats its tick-only twin") {
    Cash react = 0, wait = 0; int wins = 0;
    for (std::uint64_t seed = 1; seed <= 20; ++seed) {
        auto a = std::make_unique<Probe>(); auto b = std::make_unique<Probe>();
        a->on_tick = b->on_tick = [](const Observation& o) { return quote(o, 25, 4, 5); };
        a->mask = kWakeFill;
        a->on_event = [](const Observation& o, const Wake&) { return quote(o, 25, 4, 5); };
        const bool first = seed & 1;                      // alternate seats
        const Played m = first ? play(seed, 500, list(std::move(a), std::move(b)))
                               : play(seed, 500, list(std::move(b), std::move(a)));
        Cash pa = 0, pb = 0;
        for (const auto& o : m.res.outcomes) {
            if (o.id == kFirstProbe + (first ? 0 : 1)) pa = o.pnl;
            if (o.id == kFirstProbe + (first ? 1 : 0)) pb = o.pnl;
        }
        react += pa; wait += pb; wins += pa > pb;
    }
    std::printf("    [wake-ups] mean pnl  requote-on-fill=%lld  tick-only=%lld  wins=%d/20\n",
                (long long)(react / 20), (long long)(wait / 20), wins);
    CHECK(react > wait);
    CHECK(wins >= 15);
}
