// Order numbers say nothing (docs/order-numbers-design.md).
//
// The core numbers every accepted order and counts orders and trades on one
// clock. Players used to see both, and an order that neither traded nor rested
// left a hole in them: nearly always an informed trader's order. Now a trade
// shows a count of trades only, and order ids are scrambled for each match.
// What these tests hold:
//   - the scramble is one to one, turns back, and has no order in it;
//   - orders that neither trade nor rest change nothing that anyone else is
//     shown, in L0, in L1 and on the L2 wire (ids apart, which have no order);
//   - the attack that found the informed traders finds nothing;
//   - a player still finds, cancels and follows its own orders by the ids it is
//     shown, in every tier.
#include "tp_test.hpp"
#include "tp/bots.hpp"
#include "tp/engine.hpp"
#include "tp/heap_ring.hpp"
#include "tp/id_mask.hpp"
#include "tp/l1_engine.hpp"
#include "tp/l2_match.hpp"
#include "tp/l2a_sdk.hpp"
#include "tp/log.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>
using namespace tp;

// ---- the scramble ------------------------------------------------------------

TEST_CASE("order ids: the scramble is one to one, turns back, and fits wherever an id fits") {
    const IdMask m(42);
    std::set<OrderId> shown;
    bool back = true, fits = true;
    for (OrderId id = 0; id <= 200'000; ++id) {
        const OrderId s = m.shown(id);
        fits = fits && s >= 0 && s < IdMask::kSpan;
        back = back && m.real(s) == id;
        shown.insert(s);
    }
    CHECK(fits);                                   // below 2^62: the sandbox takes no larger number for an id
    CHECK(back);
    CHECK(shown.size() == 200'001);                // no two orders are shown as the same number

    // And the other way: whatever number a player sends names at most one order.
    Rng rng(7);
    bool forth = true;
    for (int i = 0; i < 20'000; ++i) {
        const auto x = static_cast<OrderId>(rng.next() >> 2);          // anything below 2^62
        forth = forth && m.shown(m.real(x)) == x;
    }
    CHECK(forth);
    // Numbers no order could be shown as name nothing.
    CHECK(m.real(-1) == -1 && m.real(INT64_MIN) == -1 && m.real(IdMask::kSpan) == -1 && m.real(INT64_MAX) == -1);
    CHECK(m.shown(-1) == -1 && m.shown(IdMask::kSpan) == -1);
}

TEST_CASE("order ids: a shown id says nothing about when its order came") {
    const IdMask m(42);
    const int n = 50'000;
    std::int64_t ups = 0, near = 0, ones = 0, odd = 0;
    std::vector<std::pair<OrderId, int>> by_shown;
    OrderId before = m.shown(1);
    by_shown.push_back({before, 1});
    for (int id = 2; id <= n; ++id) {
        const OrderId s = m.shown(id);
        ups += s > before;
        near += std::llabs(s - before) < (OrderId{1} << 30);
        ones += std::popcount(static_cast<std::uint64_t>(s));
        odd += s & 1;
        by_shown.push_back({s, id});
        before = s;
    }
    CHECK(ups > n * 48 / 100 && ups < n * 52 / 100);          // the next order's id is as often smaller as larger
    CHECK(near == 0);                                         // and nowhere near: no counting from one to the next
    CHECK(ones > n * 30 && ones < n * 32);                    // about half of the 62 bits are set
    CHECK(odd > n * 48 / 100 && odd < n * 52 / 100);

    // Put the orders in the order of their shown ids: the real order is gone.
    // (How far each order is from its real place, summed: 1/3 of n*n for a
    // random order, 0 if the shown ids kept the real order.)
    std::sort(by_shown.begin(), by_shown.end());
    double moved = 0;
    for (int rank = 0; rank < n; ++rank) moved += std::abs(by_shown[static_cast<std::size_t>(rank)].second - 1 - rank);
    const double random_order = static_cast<double>(n) * n / 3;
    CHECK(moved > 0.97 * random_order && moved < 1.03 * random_order);
}

TEST_CASE("order ids: every match has its own scramble") {
    const IdMask a(42), again(42), next(43), far(42 ^ (1ull << 40));
    int same_again = 0, same_next = 0, same_far = 0;
    for (OrderId id = 1; id <= 5'000; ++id) {
        same_again += a.shown(id) == again.shown(id);
        same_next += a.shown(id) == next.shown(id);
        same_far += a.shown(id) == far.shown(id);
    }
    CHECK(same_again == 5'000);                    // the same match shows the same ids: it replays
    CHECK(same_next == 0 && same_far == 0);        // another seed, another scramble
}

TEST_CASE("order ids: the scramble for a seed is pinned, like a golden hash") {
    // A strategy may act on the value of an id it is shown, so a match with
    // players replays only if the scramble is the same on every machine and
    // stays the same. Anything that changes it (the rounds, the keys, the round
    // function) moves these numbers. Re-pin on purpose only, and say why.
    // Pinned 2026-12-25 with Apple clang 17; must match gcc on Linux.
    const IdMask m(42);
    CHECK(m.shown(1) == 4311429374220246807LL);
    CHECK(m.shown(2) == 3470331364491360012LL);
    CHECK(m.shown(3) == 2079250979845041720LL);
    CHECK(m.shown(1'000'000) == 1538680838615162311LL);
    CHECK(m.real(12345) == 3539429004888793800LL);
    CHECK(IdMask(0).shown(1) == 3907367432391277250LL);
}

// ---- L0 and L1: what a player is shown -----------------------------------------

namespace {

constexpr std::int64_t kMark = INT64_MIN + 100;    // separators that no price, size or id can be

// Everything a player is handed, as numbers in the order it is handed over: the
// fields the kit's binding and the arena's protocol give a strategy, and no
// others. Order ids are written as "the 1st, 2nd, 3rd id this player has seen",
// because their values are scrambled and meant to differ; the ids themselves
// are kept on the side.
struct Viewer {
    std::vector<std::int64_t> seen;
    std::map<OrderId, std::int64_t> names;
    std::vector<OrderId> ids;                      // every id, in the order it first appeared
    std::int64_t trades = 0, fills = 0, most_own = 0, own_missing = 0, follow_up = 0, wrong_fill_id = 0;
    const IdMask* mask = nullptr;                  // the match's scramble, to check an id against the real one
    Seq last_number = 0;
    bool numbers_in_step = true;                   // every trade number is the one before it plus one

    std::int64_t name(OrderId id) {
        const auto [it, fresh] = names.emplace(id, static_cast<std::int64_t>(names.size()) + 1);
        if (fresh) ids.push_back(id);
        return it->second;
    }
    void trade(const Trade& t) {
        seen.insert(seen.end(), {t.number, t.px, t.qty, static_cast<std::int64_t>(t.taker_side)});
        if (t.number > last_number) {              // one it has not been shown before
            numbers_in_step = numbers_in_step && t.number == last_number + 1;
            last_number = t.number;
            ++trades;
        }
    }
    void note(const Observation& o) {
        seen.insert(seen.end(), {kMark, o.step, o.steps_remaining, o.position, o.cash, o.book.level});
        for (const auto* side : {&o.book.bids, &o.book.asks}) {
            seen.push_back(kMark + 1);
            for (const LevelView& l : *side) seen.insert(seen.end(), {l.px, l.qty});
        }
        for (const auto* side : {&o.book.bid_orders, &o.book.ask_orders}) {
            seen.push_back(kMark + 2);
            for (const OrderView& x : *side) seen.insert(seen.end(), {name(x.id), x.px, x.qty});
        }
        seen.push_back(kMark + 3);
        for (const OpenOrder& x : o.own_orders) {
            seen.insert(seen.end(), {name(x.id), static_cast<std::int64_t>(x.side), x.px, x.qty_open});
            // Its own order is in the list of every order, under the same id.
            const auto& side = x.side == Side::Buy ? o.book.bid_orders : o.book.ask_orders;
            own_missing += std::none_of(side.begin(), side.end(), [&](const OrderView& v) {
                return v.id == x.id && v.px == x.px && v.qty == x.qty_open;
            });
        }
        most_own = std::max<std::int64_t>(most_own, static_cast<std::int64_t>(o.own_orders.size()));
        seen.push_back(kMark + 4);
        for (const Trade& t : o.recent_trades) trade(t);
    }
    void note(const Observation& o, const Wake& w) {
        note(o);
        seen.push_back(kMark + 5);
        for (const Trade& t : w.trades) trade(t);
        seen.push_back(kMark + 6);
        for (const Fill& f : w.fills) {
            seen.insert(seen.end(), {name(f.oid), static_cast<std::int64_t>(f.side), f.px, f.qty});
            ++fills;
            // A fill names an order by its shown id: turned back, it is one of
            // the first orders of the match, not a number from nowhere.
            const OrderId real = mask ? mask->real(f.oid) : 1;
            wrong_fill_id += !(real >= 1 && real < 1'000'000);
            // And where what is left of that order still rests, it is this
            // player's own order, on the side and at the price of the fill.
            for (const OpenOrder& x : o.own_orders)
                if (x.id == f.oid) {
                    ++follow_up;
                    wrong_fill_id += x.side != f.side || x.px != f.px;
                }
        }
        seen.push_back(kMark + 7);
        for (const RejectRecord& r : w.rejects)
            seen.insert(seen.end(), {r.reason, static_cast<std::int64_t>(r.side), r.px, r.qty});
    }
};

// Joins the best bid and ask, and takes its old quotes down by the ids it was shown.
class Watcher : public Agent {
public:
    Watcher(Viewer* v, int phase) : v_(v), phase_(phase) {}
    Action act(const Observation& o, Rng&) override {
        v_->note(o);
        Action a;
        if (o.step % 3 != phase_) return a;
        for (const OpenOrder& x : o.own_orders) a.cancels.push_back(x.id);
        if (!o.book.bids.empty()) a.orders.push_back({Side::Buy, OrderType::Limit, o.book.bids.front().px, 2});
        if (!o.book.asks.empty()) a.orders.push_back({Side::Sell, OrderType::Limit, o.book.asks.front().px, 2});
        return a;
    }
    unsigned wake_mask() override { return kWakeTrade | kWakeFill | kWakeReject; }
    Action on_wake(const Observation& o, const Wake& w, Rng&) override { v_->note(o, w); return {}; }

private:
    Viewer* v_;
    int     phase_;
};

// Sends orders that leave no trace: a buy that may pay 1 at most, far below
// every offer, and never rests. Each is accepted, takes the next order id and
// moves the core's clock on, and that is all. `most` = 0: sends nothing.
class Ghost : public Agent {
public:
    explicit Ghost(int most) : most_(most) {}
    Action act(const Observation& o, Rng&) override {
        Action a;
        for (int i = 0; most_ > 0 && i < 1 + o.step % most_; ++i)
            a.orders.push_back({Side::Buy, OrderType::Ioc, 1, 1});
        return a;
    }

private:
    int most_;
};

struct Scene {
    Viewer viewer[2];
    std::vector<std::pair<Qty, Cash>> ends;        // every seat's position and cash at the end
    std::uint64_t hash = 0;
    std::int64_t volume = 0;
};

// The house bots, two watchers, and a ghost that sends up to `ghosts` unseen
// orders a step. Data level 3: the watchers are shown every order.
void play_scene(Scene& out, bool l1, int ghosts) {
    MatchConfig cfg = default_config(11);
    cfg.num_steps = 400;
    cfg.data_level = 3;
    static const IdMask mask(default_config(11).seed);
    auto bots = make_house_agents(cfg);
    for (int p = 0; p < 2; ++p) {
        out.viewer[p].mask = &mask;
        bots.first.push_back(std::make_unique<Watcher>(&out.viewer[p], p));
        bots.second.push_back("watcher-" + std::to_string(p));
    }
    bots.first.push_back(std::make_unique<Ghost>(ghosts));
    bots.second.push_back("ghost");
    MatchLog log;
    MatchResult res;
    if (l1) res = L1Engine(cfg, L1Config{}, std::move(bots.first), std::move(bots.second)).run(&log);
    else    res = Engine(cfg, std::move(bots.first), std::move(bots.second)).run(&log);
    out.hash = log.hash();
    out.volume = res.total_volume;
    out.ends.assign(res.outcomes.size(), {0, 0});
    for (const AgentOutcome& o : res.outcomes) out.ends[static_cast<std::size_t>(o.id)] = {o.position, o.cash};
}

// How often the next new id a player meets is larger than the one before.
double ups(const std::vector<OrderId>& ids) {
    std::int64_t n = 0;
    for (std::size_t i = 1; i < ids.size(); ++i) n += ids[i] > ids[i - 1];
    return ids.size() < 2 ? 0.0 : static_cast<double>(n) / static_cast<double>(ids.size() - 1);
}

void check_unseen_orders(bool l1, const char* tier) {
    Scene without, with;
    play_scene(without, l1, 0);
    play_scene(with, l1, 3);

    // The ghost's orders were there: the core's own record of the match, which
    // keeps the real numbers, is another one.
    CHECK(with.hash != without.hash);
    // And nobody could tell. Every number every watcher was handed is the same.
    CHECK(with.viewer[0].seen == without.viewer[0].seen);
    CHECK(with.viewer[1].seen == without.viewer[1].seen);
    CHECK(with.ends == without.ends);
    CHECK(with.volume == without.volume);

    for (const Scene* s : {&without, &with})
        for (const Viewer& v : s->viewer) {
            CHECK(v.numbers_in_step);                          // trades are numbered 1, 2, 3, ... with nothing between
            CHECK(v.trades > 300);
            CHECK(v.own_missing == 0);                         // it finds its own orders among everyone's
            CHECK(v.most_own <= 2);                            // and its cancels, by the ids it was shown, take them down
            CHECK(v.ids.size() > 300);
            CHECK(ups(v.ids) > 0.40 && ups(v.ids) < 0.60);     // the ids it meets are in no order
            if (l1) {
                CHECK(v.fills > 20);
                CHECK(v.wrong_fill_id == 0);                   // a fill names its order by the shown id,
                CHECK(v.follow_up > 0);                        // the one that order has among its own orders
            }
        }
    const Viewer& v = with.viewer[0];
    std::printf("    [order numbers, %s] with up to 3 unseen orders a step: every one of the %zu numbers a player was "
                "handed is the same as without them; it saw %lld trades numbered without a gap and %zu order ids, "
                "%.0f%% of them larger than the one before\n",
                tier, v.seen.size(), static_cast<long long>(v.trades), v.ids.size(), 100 * ups(v.ids));
}

} // namespace

TEST_CASE("L0: orders that neither trade nor rest change nothing anyone is shown") {
    check_unseen_orders(false, "L0");
}

TEST_CASE("L1: orders that neither trade nor rest change nothing anyone is shown, wake-ups included") {
    check_unseen_orders(true, "L1");
}

// ---- the attack that found the informed traders --------------------------------

namespace {

// A player who only watches, and keeps every trade's two numbers: the count it
// is shown as `.seq`, and the core's own clock, which it used to be shown.
class Counter : public Agent {
public:
    std::set<Seq> shown, clock;
    Action act(const Observation& o, Rng&) override {
        for (const Trade& t : o.recent_trades) { shown.insert(t.number); clock.insert(t.seq); }
        return {};
    }
    unsigned wake_mask() override { return kWakeTrade; }
    Action on_wake(const Observation&, const Wake& w, Rng&) override {
        for (const Trade& t : w.trades) { shown.insert(t.number); clock.insert(t.seq); }
        return {};
    }
};

// The attack: an order takes the next id and the next tick of the clock, and
// each of its trades one more tick. So a trade's taker has id (its number on
// the clock) - (trades before it) - 1, and ids between two takers that are not
// the market maker's six quotes are orders that left no other trace.
std::int64_t holes(const std::set<Seq>& numbers) {
    std::vector<OrderId> takers;
    std::int64_t g = 0;
    for (const Seq n : numbers) takers.push_back(n - g++ - 1);
    takers.erase(std::unique(takers.begin(), takers.end()), takers.end());
    std::int64_t found = 0;
    for (std::size_t i = 1; i < takers.size(); ++i) found += (takers[i] - takers[i - 1] - 1) % 6;
    return found;
}

// From the core's own record: orders of the informed traders (seats 4 and 5 of
// the house) that were accepted, traded nothing and rested nothing.
std::int64_t silent_informed(const std::string& log) {
    std::int64_t n = 0;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t end = log.find('\n', pos);
        if (end == std::string::npos) break;
        const std::string line = log.substr(pos, end - pos);
        pos = end + 1;
        if (line.find("\"k\":\"ap\"") == std::string::npos) continue;
        const bool informed = line.find("\"ag\":4,") != std::string::npos || line.find("\"ag\":5,") != std::string::npos;
        if (informed && line.find("\"op\":1,") != std::string::npos && line.find("\"x\":[]") != std::string::npos &&
            line.find("\"r\":[]") != std::string::npos)
            ++n;
    }
    return n;
}

} // namespace

TEST_CASE("the trade numbers players are shown no longer point at the informed traders") {
    MatchConfig cfg = default_config(7001);
    cfg.num_steps = 2000;
    auto bots = make_house_agents(cfg);
    auto watcher = std::make_unique<Counter>();
    Counter* seen = watcher.get();
    bots.first.push_back(std::move(watcher));
    bots.second.push_back("watcher");
    L1Engine eng(cfg, L1Config{}, std::move(bots.first), std::move(bots.second));
    MatchLog log(true);
    const MatchResult res = eng.run(&log);
    const std::int64_t truth = silent_informed(log.to_jsonl(eng.config(), "test", res));

    const std::int64_t before = holes(seen->clock);    // from what `.seq` used to be
    const std::int64_t now = holes(seen->shown);       // from what it is
    std::printf("    [order numbers] informed orders that left no trace: %lld. Found by counting holes: %lld from "
                "the core's clock (what players used to be shown), %lld from the trade count they are shown now\n",
                static_cast<long long>(truth), static_cast<long long>(before), static_cast<long long>(now));
    CHECK(truth > 100);                                // the match has plenty to find
    CHECK(before > truth * 9 / 10 && before < truth * 11 / 10);   // and the old numbers found them
    CHECK(now == 0);
    CHECK(!seen->shown.empty() && *seen->shown.begin() == 1 &&
          *seen->shown.rbegin() == static_cast<Seq>(seen->shown.size()));     // 1, 2, 3, ... and nothing else
}

// ---- the L2 wire ------------------------------------------------------------------

namespace {

struct Wire : L2Sink {
    std::vector<std::pair<int, AckWire>> acks;
    std::vector<MdWire> mds;
    void ack(AgentId to, const AckWire& k) override { acks.emplace_back(to, k); }
    void md(const MdWire& m) override { mds.push_back(m); }
};

// Feeds a list of (seat, message) through the L2 match. `at`: when each arrives
// (every 100 ns if not given). `end_at`: when the match ends (after the last one
// if not given).
struct Run2 { Wire wire; L2aTape tape; MatchResult res; std::uint64_t hash = 0; };
void run_l2(Run2& out, const MatchConfig& cfg, const std::vector<std::string>& names,
            const std::vector<std::pair<int, OrderWire>>& msgs, const std::vector<std::int64_t>& at = {},
            std::int64_t end_at = 0) {
    HeapRing<Arrival> ring(1u << 14);
    auto in = ring.producer();
    std::int64_t ts = 1'000;
    bool queued = true;
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        Arrival a;
        a.kind = Arrival::Kind::Order;
        a.agent = msgs[i].first;
        a.ts = ts = at.empty() ? ts + 100 : at[i];
        a.w = msgs[i].second;
        queued = queued && in.try_push(a);
    }
    Arrival end;
    end.kind = Arrival::Kind::End;
    end.ts = end_at ? end_at : ts + 100;
    queued = queued && in.try_push(end);
    CHECK(queued);
    L2Match match(cfg, names, out.wire);
    MatchLog log;
    out.res = match.run(ring.consumer(), &log, &out.tape, false);
    out.hash = log.hash();
}

} // namespace

TEST_CASE("l2: answers and the feed name an order by its shown id, and a cancel by that id finds it") {
    MatchConfig cfg = default_config(5);
    cfg.bots.clear();
    cfg.position_limit = 1'000;
    cfg.data_level = 3;
    const IdMask mask(cfg.seed);
    const std::vector<std::string> names = {"a", "b"};
    const Side B = Side::Buy, S = Side::Sell;

    Run2 r;
    run_l2(r, cfg, names, {
        {0, OrderWire::limit(S, 105, 5, 11)},            // real id 1: rests
        {1, OrderWire::limit(B, 105, 2, 21)},            // real id 2: takes 2 of it
        {0, OrderWire::cancel(1)},                       // the real id is not what a was told: nothing happens
        {1, OrderWire::cancel(mask.shown(1))},           // b names a's order: not its own, nothing happens
        {0, OrderWire::cancel(mask.shown(1))},           // a names it: gone
        {0, OrderWire::limit(B, 100, 4, 12)},            // real id 3: rests
        {0, OrderWire::limit(S, 100, 1, 13)},            // real id 4: would trade with its own bid, which is dropped
        {0, OrderWire::ioc(B, 1, 1, 14)},                // real id 5: takes nothing, rests nothing
        {0, OrderWire::limit(B, 99, 1, 15)},             // real id 6
    });

    // What a was told, in order: its ids are the shown ones.
    std::vector<OrderId> accepted, filled, dropped;
    for (const auto& [to, k] : r.wire.acks) {
        if (to != 0) continue;
        if (k.kind == 0) accepted.push_back(k.oid);
        if (k.kind == 2) filled.push_back(k.oid);
        if (k.kind == 3) dropped.push_back(k.oid);
    }
    CHECK((accepted == std::vector<OrderId>{mask.shown(1), mask.shown(3), mask.shown(4), mask.shown(5), mask.shown(6)}));
    CHECK((filled == std::vector<OrderId>{mask.shown(1)}));                 // as the maker of the one trade
    CHECK((dropped == std::vector<OrderId>{mask.shown(3)}));
    std::vector<OrderId> b_filled;
    for (const auto& [to, k] : r.wire.acks)
        if (to == 1 && k.kind == 2) b_filled.push_back(k.oid);
    CHECK((b_filled == std::vector<OrderId>{mask.shown(2)}));               // as the taker

    // The feed: (id, price, size now) of every order record, in order.
    std::vector<std::vector<std::int64_t>> orders;
    for (const MdWire& m : r.wire.mds)
        if (m.kind == 4) orders.push_back({m.a, m.b, m.c});
    const std::vector<std::vector<std::int64_t>> want = {
        {mask.shown(1), 105, 5},      // rests
        {mask.shown(1), 105, 3},      // 2 taken. The two cancels that named it wrongly did nothing:
        {mask.shown(1), 105, 0},      //   it is gone only when its owner names it by its shown id
        {mask.shown(3), 100, 4},
        {mask.shown(3), 100, 0},      // dropped: its owner sold into it
        {mask.shown(4), 100, 1},
        {mask.shown(6), 99, 1},       // order 5 took nothing and rested nothing: it is not on the feed at all
    };
    CHECK(orders == want);
    for (const auto& o : orders) CHECK(o[0] > 1'000'000);                   // not one of 1..6

    // The recording keeps the real ids: it replays, and a replay needs no scramble.
    std::vector<OrderId> cancels;
    for (const L2aTapeEvent& e : r.tape.events)
        if (!e.is_tick && e.msg.is_cancel) cancels.push_back(e.msg.cancel_id);
    REQUIRE(cancels.size() == 3);
    CHECK(cancels[0] != 1 && cancels[1] == 1 && cancels[2] == 1);           // "1" as sent named no order
    MatchLog replay;
    l2a_replay(cfg, names, r.tape, &replay);
    CHECK(replay.hash() == r.hash);
}

TEST_CASE("l2: orders that neither trade nor rest change nothing on the feed or in anyone's answers") {
    MatchConfig cfg = default_config(21);
    cfg.bots.clear();
    cfg.position_limit = 5'000;
    cfg.data_level = 3;
    const IdMask mask(cfg.seed);
    const std::vector<std::string> names = {"p0", "p1", "p2", "ghost"};

    // One stream of orders and cancels from three players, made twice: once
    // alone, once with a fourth player's unseen orders mixed in. A player names
    // the order it cancels by the id it was shown, which is another number in
    // the two runs, because the unseen orders took real ids in between.
    Run2 run[2];
    std::int64_t unseen = 0;
    for (int with = 0; with < 2; ++with) {
        MatchCore know(cfg);                               // the stream's maker knows which orders rest
        know.init_agents(4);
        std::vector<Trade> tr;
        std::vector<RejectRecord> rj;
        Rng rng = make_stream(99, "stream");
        Rng ghost = make_stream(99, "ghost");
        std::vector<std::pair<int, OrderWire>> msgs;
        std::vector<std::int64_t> at;
        const auto put = [&](int seat, const OrderWire& w, std::int64_t ts) {
            msgs.emplace_back(seat, w);
            at.push_back(ts);
            SeqMsg m;
            m.agent = seat;
            m.is_cancel = w.kind == 1;
            m.cancel_id = mask.real(w.cancel_id);
            m.order = NewOrder{static_cast<Side>(w.side), static_cast<OrderType>(w.type), w.px, w.qty};
            tr.clear();
            rj.clear();
            know.apply(m, tr, rj);
        };
        for (int i = 0; i < 3'000; ++i) {
            const std::int64_t ts = 10'000 + 100 * static_cast<std::int64_t>(i);
            const int seat = static_cast<int>(rng.below(3));
            const std::vector<OpenOrder> mine = know.book().orders_of(seat);
            const std::uint64_t roll = rng.below(10);
            const std::uint64_t pick = rng.below(1'000'000);
            const Side s = rng.below(2) ? Side::Buy : Side::Sell;
            const Price px = 9'990 + static_cast<Price>(rng.below(21));
            const Qty q = 1 + static_cast<Qty>(rng.below(9));
            if (roll < 3 && !mine.empty()) put(seat, OrderWire::cancel(mask.shown(mine[pick % mine.size()].id)), ts);
            else if (roll == 3)            put(seat, OrderWire::ioc(s, px, q, static_cast<std::uint64_t>(i)), ts);
            else                           put(seat, OrderWire::limit(s, px, q, static_cast<std::uint64_t>(i)), ts);
            // Between two of those, up to three orders nobody can see.
            for (std::uint64_t k = ghost.below(4); with && k > 0; --k) {
                put(3, OrderWire::ioc(Side::Buy, 1, 1, 0), ts + 10 * static_cast<std::int64_t>(k));
                ++unseen;
            }
        }
        // Earliest first: the ghost's orders were added after the order they follow.
        std::vector<std::size_t> order(msgs.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) { return at[x] < at[y]; });
        std::vector<std::pair<int, OrderWire>> sorted_msgs;
        std::vector<std::int64_t> sorted_at;
        for (const std::size_t i : order) { sorted_msgs.push_back(msgs[i]); sorted_at.push_back(at[i]); }
        run_l2(run[with], cfg, names, sorted_msgs, sorted_at, 10'000 + 100 * 3'000 + 1'000);
    }
    CHECK(unseen > 3'000);

    // Everything said, with each order id written as "the n-th id on this channel".
    const auto said = [](const Run2& r, int seat) {
        std::vector<std::int64_t> v;
        std::map<OrderId, std::int64_t> names;
        const auto name = [&](OrderId id) { return names.emplace(id, static_cast<std::int64_t>(names.size()) + 1).first->second; };
        if (seat < 0) {
            for (const MdWire& m : r.wire.mds)
                v.insert(v.end(), {m.kind, m.aux, m.ts, m.kind == 4 ? name(m.a) : m.a, m.b, m.c, m.d, m.e});
        } else {
            for (const auto& [to, k] : r.wire.acks)
                if (to == seat)
                    v.insert(v.end(), {k.kind, k.reason, k.ts, k.kind == 1 ? 0 : name(k.oid),
                                       static_cast<std::int64_t>(k.tag), k.px, k.qty, k.side});
        }
        return v;
    };
    CHECK(said(run[1], -1) == said(run[0], -1));           // the feed: every record, and its time
    for (int seat = 0; seat < 3; ++seat) CHECK(said(run[1], seat) == said(run[0], seat));
    CHECK(said(run[0], -1).size() > 8 * 3'000);
    CHECK(run[1].tape.events.size() == run[0].tape.events.size() + static_cast<std::size_t>(unseen));
    for (std::size_t a = 0; a < 3; ++a) {
        const AgentOutcome *x = nullptr, *y = nullptr;
        for (const AgentOutcome& o : run[0].res.outcomes) if (o.id == static_cast<AgentId>(a)) x = &o;
        for (const AgentOutcome& o : run[1].res.outcomes) if (o.id == static_cast<AgentId>(a)) y = &o;
        REQUIRE(x && y);
        CHECK(x->position == y->position && x->cash == y->cash);
    }

    // The ids on the feed are in no order, though the orders behind them came one after another.
    std::vector<OrderId> fresh;
    std::set<OrderId> met;
    for (const MdWire& m : run[1].wire.mds)
        if (m.kind == 4 && met.insert(m.a).second) fresh.push_back(m.a);
    CHECK(fresh.size() > 1'000);
    CHECK(ups(fresh) > 0.45 && ups(fresh) < 0.55);
    std::printf("    [order numbers, L2] %lld unseen orders among 3000: the feed (%zu records) and every player's "
                "answers are the same with and without them; %zu order ids on the feed, %.0f%% larger than the one before\n",
                static_cast<long long>(unseen), run[1].wire.mds.size(), fresh.size(), 100 * ups(fresh));
}
