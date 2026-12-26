// How much of the book a player sees (docs/data-levels-design.md): 1 = the best
// bid and ask, 2 = every price, 3 = every order. What these tests hold:
//   - the three levels are cuts of one book, and a player is shown exactly its
//     match's level, in L0 and in L1;
//   - the level changes what players see and nothing else: the same match at
//     another level has the same hash;
//   - the match core says what each message changed in the book, and asking it
//     changes nothing;
//   - on the L2 feed, a bot that applies every record holds the engine's book,
//     checked at every tick, in a scripted stream and in two live matches;
//   - the feed stays within three records for every message applied, and a
//     message cap turns that into a log that is known to be big enough.
#include "tp_test.hpp"
#include "pace.hpp"
#include "tp/bots.hpp"
#include "tp/engine.hpp"
#include "tp/heap_ring.hpp"
#include "tp/l1_engine.hpp"
#include "tp/l2_house.hpp"
#include "tp/l2_match.hpp"
#include "tp/l2a_sdk.hpp"
#include "tp/l2b_engine.hpp"
#include "tp/log.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
using namespace tp;

namespace {

bool same(const std::vector<LevelView>& a, const std::vector<LevelView>& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(),
                      [](const LevelView& x, const LevelView& y) { return x.px == y.px && x.qty == y.qty; });
}
bool same(const std::vector<OrderView>& a, const std::vector<OrderView>& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const OrderView& x, const OrderView& y) {
               return x.id == y.id && x.px == y.px && x.qty == y.qty;
           });
}

// Do the orders of one side add up to its prices, price by price, each price's
// queue in arrival order? The ids players are shown are scrambled and say
// nothing about arrival (tp/id_mask.hpp); `mask`, if given, turns them back
// into the real ones, which are handed out in arrival order.
bool adds_up(const std::vector<OrderView>& orders, const std::vector<LevelView>& levels, const IdMask* mask = nullptr) {
    std::size_t k = 0;
    for (const LevelView& l : levels) {
        Qty q = 0;
        OrderId last = 0;
        while (k < orders.size() && orders[k].px == l.px) {
            const OrderId real = mask ? mask->real(orders[k].id) : orders[k].id;
            if (orders[k].qty <= 0 || real <= last) return false;
            last = real;
            q += orders[k++].qty;
        }
        if (q != l.qty) return false;
    }
    return k == orders.size();
}

// ---- L0 and L1: what a player is shown ----------------------------------

struct Seen {
    std::vector<BookSnapshot>           books;   // one per time it was woken
    std::vector<std::vector<OpenOrder>> own;
};

// A player that reads only the top of the book it is shown, so it plays the
// same match at every data level. It joins the best bid and ask, which puts
// more than one order at a price.
class Joiner : public Agent {
public:
    Joiner(Seen* seen, int phase) : seen_(seen), phase_(phase) {}

    Action act(const Observation& o, Rng&) override {
        note(o);
        Action a;
        if (o.step % 3 != phase_) return a;
        for (const OpenOrder& x : o.own_orders) a.cancels.push_back(x.id);
        if (!o.book.bids.empty()) a.orders.push_back({Side::Buy, OrderType::Limit, o.book.bids.front().px, 2});
        if (!o.book.asks.empty()) a.orders.push_back({Side::Sell, OrderType::Limit, o.book.asks.front().px, 2});
        return a;
    }
    unsigned wake_mask() override { return kWakeTrade | kWakeFill; }      // L1: also looks between ticks
    Action on_wake(const Observation& o, const Wake&, Rng&) override { note(o); return {}; }

private:
    void note(const Observation& o) {
        seen_->books.push_back(o.book);
        seen_->own.push_back(o.own_orders);
    }
    Seen* seen_;
    int   phase_;
};

struct Run { std::uint64_t hash = 0; Seen seen[2]; };

// The house bots and two Joiners, at one data level. `l1` = on the L1 driver.
void run_at(Run& out, int level, bool l1, std::int64_t steps) {
    MatchConfig cfg = default_config(7);
    cfg.num_steps = steps;
    cfg.data_level = level;
    auto bots = make_house_agents(cfg);
    for (int p = 0; p < 2; ++p) {
        bots.first.push_back(std::make_unique<Joiner>(&out.seen[p], p));
        bots.second.push_back("joiner-" + std::to_string(p));
    }
    MatchLog log;
    if (l1) {
        // The second joiner needs longer than a tick for every answer, so each
        // tick finds it busy and is handed to it late. The level holds there too.
        L1Engine eng(cfg, L1Config{}, std::move(bots.first), std::move(bots.second));
        eng.set_latency(static_cast<AgentId>(cfg.bots.size() + 1), 1'500'000);
        eng.run(&log);
    } else {
        Engine(cfg, std::move(bots.first), std::move(bots.second)).run(&log);
    }
    out.hash = log.hash();
}

// Level 1 and level 3 of the same moment, against level 2 of it.
struct Tally { bool ok = true; std::int64_t views = 0, deep = 0, queued = 0, own_found = 0; };
void compare_views(Tally& t, const Seen& one, const Seen& two, const Seen& three) {
    const IdMask mask(7);                                    // run_at's seed
    if (one.books.size() != two.books.size() || three.books.size() != two.books.size()) { t.ok = false; return; }
    for (std::size_t i = 0; i < two.books.size(); ++i) {
        const BookSnapshot &b1 = one.books[i], &b2 = two.books[i], &b3 = three.books[i];
        ++t.views;
        // level 2: every price, no orders
        if (b2.level != 2 || !b2.bid_orders.empty() || !b2.ask_orders.empty()) t.ok = false;
        // level 1: the best price of each side, as level 2 has it, and nothing else
        if (b1.level != 1 || !b1.bid_orders.empty() || !b1.ask_orders.empty()) t.ok = false;
        if (b1.bids.size() != std::min<std::size_t>(1, b2.bids.size())) t.ok = false;
        if (b1.asks.size() != std::min<std::size_t>(1, b2.asks.size())) t.ok = false;
        if (!b1.bids.empty() && (b1.bids[0].px != b2.bids[0].px || b1.bids[0].qty != b2.bids[0].qty)) t.ok = false;
        if (!b1.asks.empty() && (b1.asks[0].px != b2.asks[0].px || b1.asks[0].qty != b2.asks[0].qty)) t.ok = false;
        // level 3: the same prices, and orders that add up to them
        if (b3.level != 3 || !same(b3.bids, b2.bids) || !same(b3.asks, b2.asks)) t.ok = false;
        if (!adds_up(b3.bid_orders, b3.bids, &mask) || !adds_up(b3.ask_orders, b3.asks, &mask)) t.ok = false;
        std::set<OrderId> ids;
        for (const OrderView& o : b3.bid_orders) ids.insert(o.id);
        for (const OrderView& o : b3.ask_orders) ids.insert(o.id);
        if (ids.size() != b3.bid_orders.size() + b3.ask_orders.size()) t.ok = false;      // no order twice
        // a player finds its own orders in there by their ids
        for (const OpenOrder& mine : three.own[i]) {
            const auto& side = mine.side == Side::Buy ? b3.bid_orders : b3.ask_orders;
            const bool found = std::any_of(side.begin(), side.end(), [&](const OrderView& o) {
                return o.id == mine.id && o.px == mine.px && o.qty == mine.qty_open;
            });
            if (!found) t.ok = false;
            else ++t.own_found;
        }
        if (b2.bids.size() > 1 || b2.asks.size() > 1) ++t.deep;
        if (b3.bid_orders.size() > b3.bids.size() || b3.ask_orders.size() > b3.asks.size()) ++t.queued;
    }
}

void check_levels(bool l1, const char* tier) {
    Run r[4];
    for (int level = 1; level <= 3; ++level) run_at(r[level], level, l1, 400);
    // What players are shown is the only thing the level changes.
    CHECK(r[1].hash == r[2].hash);
    CHECK(r[3].hash == r[2].hash);
    Tally t;
    for (int p = 0; p < 2; ++p) compare_views(t, r[1].seen[p], r[2].seen[p], r[3].seen[p]);
    CHECK(t.ok);
    // ...and the match was one where the levels differ.
    CHECK(t.views >= 600);
    CHECK(r[2].seen[0].books.size() >= 400);                               // every tick, and in L1 the wake-ups
    if (l1) CHECK(r[2].seen[1].books.size() < 400);                        // the slow one missed ticks and got them late
    CHECK(t.deep > 0);        // more than one price on a side
    CHECK(t.queued > 0);      // more than one order at a price
    CHECK(t.own_found > 0);
    std::printf("    [data level, %s] %lld views compared; %lld had more than one price, %lld more than one order "
                "at a price; a player found its own order %lld times\n",
                tier, static_cast<long long>(t.views), static_cast<long long>(t.deep),
                static_cast<long long>(t.queued), static_cast<long long>(t.own_found));
}

std::uint64_t house_only(int level, bool l1) {
    MatchConfig cfg = default_config(42);
    cfg.num_steps = 1000;
    cfg.data_level = level;
    auto bots = make_house_agents(cfg);
    MatchLog log;
    if (l1) L1Engine(cfg, L1Config{}, std::move(bots.first), std::move(bots.second)).run(&log);
    else    Engine(cfg, std::move(bots.first), std::move(bots.second)).run(&log);
    return log.hash();
}

} // namespace

TEST_CASE("book: the three data levels are three cuts of one book") {
    OrderBook b;
    CHECK(b.snapshot(1).bids.empty());
    CHECK(b.snapshot(3).ask_orders.empty());
    const auto rest = [&b](OrderId id, Side s, Price px, Qty q) {
        Order o;
        o.id = id; o.owner = static_cast<AgentId>(id % 3); o.side = s; o.px = px; o.qty_open = q; o.seq = id;
        b.post(o);
    };
    rest(1, Side::Buy, 99, 5);
    rest(2, Side::Buy, 99, 3);
    rest(3, Side::Buy, 98, 7);
    rest(4, Side::Sell, 101, 2);
    rest(5, Side::Sell, 103, 4);
    rest(6, Side::Sell, 101, 6);

    const BookSnapshot one = b.snapshot(1), two = b.snapshot(2), three = b.snapshot(3);
    CHECK(one.level == 1);
    CHECK(same(one.bids, {{99, 8}}));
    CHECK(same(one.asks, {{101, 8}}));
    CHECK(one.bid_orders.empty() && one.ask_orders.empty());

    CHECK(two.level == 2);
    CHECK(same(two.bids, {{99, 8}, {98, 7}}));
    CHECK(same(two.asks, {{101, 8}, {103, 4}}));
    CHECK(two.bid_orders.empty() && two.ask_orders.empty());

    CHECK(three.level == 3);
    CHECK(same(three.bids, two.bids) && same(three.asks, two.asks));
    CHECK(same(three.bid_orders, {{1, 99, 5}, {2, 99, 3}, {3, 98, 7}}));       // best price first, then the queue
    CHECK(same(three.ask_orders, {{4, 101, 2}, {6, 101, 6}, {5, 103, 4}}));

    // The plain snapshot is level 2, as it always was. Out of range counts as the nearest level.
    CHECK(b.snapshot().level == 2 && same(b.snapshot().bids, two.bids) && b.snapshot().bid_orders.empty());
    CHECK(b.snapshot(0).level == 1 && b.snapshot(-5).bids.size() == 1);
    CHECK(b.snapshot(9).level == 3 && b.snapshot(9).bid_orders.size() == 3);

    CHECK(b.level_qty(Side::Buy, 99) == 8);
    CHECK(b.level_qty(Side::Sell, 101) == 8);
    CHECK(b.level_qty(Side::Sell, 102) == 0);
    CHECK(b.level_qty(Side::Buy, 101) == 0);                                    // that price is on the other side
}

TEST_CASE("L0: a player is shown its match's data level, and the level changes nothing else") {
    check_levels(false, "L0");
}

TEST_CASE("L1: a player is shown its match's data level, on ticks and on wake-ups") {
    check_levels(true, "L1");
}

TEST_CASE("the house bots read only the top of the book: their match is the same at every level") {
    // The same numbers as the two golden tests (test_determinism.cpp, test_l1.cpp).
    CHECK(house_only(2, false) == 9225908678382226453ULL);
    CHECK(house_only(1, false) == house_only(2, false));
    CHECK(house_only(3, false) == house_only(2, false));
    CHECK(house_only(2, true) == 6411077076013563032ULL);
    CHECK(house_only(1, true) == house_only(2, true));
    CHECK(house_only(3, true) == house_only(2, true));
}

namespace {

// Notes the level it was told when the match began, and the level of the book it is shown.
struct Told : Agent {
    int *told, *shown;
    Told(int* t, int* s) : told(t), shown(s) {}
    void on_match_start(const MatchConfig& c, AgentId) override { *told = c.data_level; }
    Action act(const Observation& o, Rng&) override { *shown = o.book.level; return {}; }
};

} // namespace

TEST_CASE("a data level out of range counts as the nearest one, and players are told that one") {
    for (const auto& [asked, level] : {std::pair{9, 3}, std::pair{-4, 1}, std::pair{0, 1}, std::pair{2, 2}}) {
        for (const bool l1 : {false, true}) {
            MatchConfig cfg = default_config(3);
            cfg.num_steps = 3;
            cfg.data_level = asked;
            int told = 0, shown = 0;
            std::vector<std::unique_ptr<Agent>> one;
            one.push_back(std::make_unique<Told>(&told, &shown));
            if (l1) L1Engine(cfg, L1Config{}, std::move(one), {"p"}).run();
            else    Engine(cfg, std::move(one), {"p"}).run();
            CHECK(told == level);
            CHECK(shown == level);
        }
    }
}

// ---- the match core: what a message changed ------------------------------

namespace {

bool is(const std::vector<BookChange>& got, const std::vector<BookChange>& want) {
    return got.size() == want.size() &&
           std::equal(got.begin(), got.end(), want.begin(), [](const BookChange& x, const BookChange& y) {
               return x.id == y.id && x.side == y.side && x.px == y.px && x.open == y.open;
           });
}

struct Core {
    MatchCore core;
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    std::vector<BookChange> ch;

    explicit Core(const MatchConfig& cfg, int agents) : core(cfg) { core.init_agents(agents); }
    const std::vector<BookChange>& order(AgentId a, Side s, OrderType t, Price px, Qty q) {
        tr.clear(); rj.clear(); ch.clear();
        core.apply(SeqMsg{0, 0, a, false, NewOrder{s, t, px, q}, 0}, tr, rj, nullptr, &ch);
        return ch;
    }
    const std::vector<BookChange>& cancel(AgentId a, OrderId id) {
        tr.clear(); rj.clear(); ch.clear();
        core.apply(SeqMsg{0, 0, a, true, NewOrder{}, id}, tr, rj, nullptr, &ch);
        return ch;
    }
};

} // namespace

TEST_CASE("core: every message says which resting orders it touched, and how they are now") {
    MatchConfig cfg = default_config(1);
    cfg.position_limit = 1000;
    Core c(cfg, 3);
    const Side B = Side::Buy, S = Side::Sell;
    const OrderType L = OrderType::Limit;

    CHECK(is(c.order(0, S, L, 105, 5), {{1, S, 105, 5}}));                 // rests: added
    CHECK(is(c.order(1, S, L, 105, 3), {{2, S, 105, 3}}));
    CHECK(is(c.order(1, S, L, 106, 4), {{3, S, 106, 4}}));
    // Buys 6 at 105: all of order 1, one of order 2. Nothing of the buy is left to rest.
    CHECK(is(c.order(2, B, L, 105, 6), {{1, S, 105, 0}, {2, S, 105, 2}}));
    CHECK(c.tr.size() == 2);
    // Buys 10 up to 106: the rest of order 2, all of order 3, and 4 are left resting as a bid.
    CHECK(is(c.order(2, B, L, 106, 10), {{2, S, 105, 0}, {3, S, 106, 0}, {5, B, 106, 4}}));
    CHECK(is(c.cancel(2, 5), {{5, B, 106, 0}}));                           // cancelled: gone
    CHECK(c.cancel(2, 5).empty());                                         // it is not there any more
    CHECK(is(c.order(0, B, L, 100, 2), {{6, B, 100, 2}}));
    CHECK(c.cancel(1, 6).empty());                                         // not its order
    // Agent 0 sells into its own bid: that bid is dropped, and the sell rests.
    CHECK(is(c.order(0, S, L, 100, 5), {{6, B, 100, 0}, {7, S, 100, 5}}));
    CHECK(c.tr.empty());
    CHECK(is(c.order(1, B, OrderType::Ioc, 100, 3), {{7, S, 100, 2}}));    // takes 3 of the 5
    CHECK(is(c.order(1, B, OrderType::Ioc, 100, 5), {{7, S, 100, 0}}));    // takes the last 2; its own rest is dropped
    CHECK(c.order(1, B, OrderType::Market, 0, 4).empty());                 // nothing to take, and it never rests
    CHECK(c.order(1, B, L, 100, 0).empty());                               // refused: no size
    CHECK(c.rj.size() == 1);
    CHECK(c.order(1, B, L, 100, 2000).empty());                            // refused: over the position limit
    CHECK(c.rj.size() == 1);
    CHECK(c.core.book().snapshot().bids.empty() && c.core.book().snapshot().asks.empty());
}

// ---- the L2 feed -----------------------------------------------------------

namespace {

// Records everything the match says, with no clock and no threads.
struct Heard : L2Sink {
    std::vector<MdWire> mds;
    void ack(AgentId, const AckWire&) override {}
    void md(const MdWire& m) override { mds.push_back(m); }
};

struct Played { L2aTape tape; std::uint64_t hash = 0; std::vector<MdWire> mds; MatchConfig cfg; int players = 4; };

// A seeded stream of orders, cancels and ticks through the L2 match at one data
// level: limit, market and immediate-or-cancel orders around one price, cancels
// of real resting orders, of other players' and of nobody's, and messages the
// gateway refuses at the door.
void play(Played& out, std::uint64_t seed, int level, int msgs) {
    out.cfg = default_config(seed);
    out.cfg.bots.clear();
    out.cfg.position_limit = 5'000;
    out.cfg.data_level = level;
    std::vector<std::string> names;
    for (int i = 0; i < out.players; ++i) names.push_back("p" + std::to_string(i));

    // The stream is made before the match runs. Its maker keeps a core of its
    // own, to know which orders rest: a cancel should often hit one. Like a bot,
    // it names an order by the id it would have been shown for it.
    MatchCore know(out.cfg);
    know.init_agents(out.players);
    const IdMask mask(out.cfg.seed);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    Rng rng = make_stream(seed, "feed");
    HeapRing<Arrival> ring(1u << 15);
    auto in = ring.producer();
    std::int64_t ts = 1'000;
    bool queued = true;
    for (int i = 0; i < msgs; ++i) {
        Arrival a;
        a.ts = ts += 100;
        if (i % 9 == 8) {
            a.kind = Arrival::Kind::Tick;
            queued = queued && in.try_push(a);
            continue;
        }
        a.kind = Arrival::Kind::Order;
        a.agent = static_cast<std::int32_t>(rng.below(static_cast<std::uint64_t>(out.players)));
        const std::vector<OpenOrder> mine = know.book().orders_of(a.agent);
        const std::uint64_t roll = rng.below(20);
        const std::vector<OpenOrder> theirs =
            know.book().orders_of((a.agent + 1) % static_cast<std::int32_t>(out.players));
        if (roll < 5 && !mine.empty()) {
            a.w = OrderWire::cancel(mask.shown(mine[rng.below(mine.size())].id));
        } else if (roll == 5 && !theirs.empty()) {
            a.w = OrderWire::cancel(mask.shown(theirs[rng.below(theirs.size())].id));  // someone else's: refused
        } else if (roll == 5) {
            a.w = OrderWire::cancel(static_cast<OrderId>(rng.below(6'000)));          // nobody's
        } else if (roll == 6) {
            a.w = OrderWire::limit(Side::Buy, 10'000, 0, 0);                          // no size: refused at the door
        } else {
            const Side s = rng.below(2) ? Side::Buy : Side::Sell;
            const Price px = 9'990 + static_cast<Price>(rng.below(21));
            const Qty q = 1 + static_cast<Qty>(rng.below(9));
            const std::uint64_t kind = rng.below(10);
            a.w = kind == 0 ? OrderWire::market(s, q, 0) : kind == 1 ? OrderWire::ioc(s, px, q, 0)
                                                                    : OrderWire::limit(s, px, q, 0);
        }
        queued = queued && in.try_push(a);
        if (a.w.kind == 1 || a.w.qty > 0) {                                           // what the gateway lets through
            SeqMsg m;
            m.agent = a.agent;
            m.is_cancel = a.w.kind == 1;
            m.cancel_id = mask.real(a.w.cancel_id);
            m.order = NewOrder{static_cast<Side>(a.w.side), static_cast<OrderType>(a.w.type), a.w.px, a.w.qty};
            tr.clear();
            rj.clear();
            know.apply(m, tr, rj);
        }
    }
    Arrival end;
    end.kind = Arrival::Kind::End;
    end.ts = ts + 100;
    queued = queued && in.try_push(end);
    CHECK(queued);

    Heard heard;
    L2Match match(out.cfg, names, heard);
    MatchLog log;
    match.run(ring.consumer(), &log, &out.tape, false);
    out.hash = log.hash();
    out.mds = std::move(heard.mds);
}

Qty at(const std::map<Price, Qty>& side, Price px) {
    const auto it = side.find(px);
    return it == side.end() ? 0 : it->second;
}

// Is the rebuilt book the engine's? `real` is the engine's book at data level
// 3, with the real ids; the feed names each order by the id `mask` shows for it.
bool same_book(const L2Book& b, const BookSnapshot& real, bool with_orders, const IdMask& mask) {
    if (b.bids().size() != real.bids.size() || b.asks().size() != real.asks.size()) return false;
    for (const LevelView& l : real.bids) if (at(b.bids(), l.px) != l.qty) return false;
    for (const LevelView& l : real.asks) if (at(b.asks(), l.px) != l.qty) return false;
    if (!with_orders) return b.orders().empty();
    if (b.orders().size() != real.bid_orders.size() + real.ask_orders.size()) return false;
    for (const bool bid : {true, false}) {
        Price px = 0;
        Qty ahead = 0;
        for (const OrderView& o : bid ? real.bid_orders : real.ask_orders) {
            const OrderId id = mask.shown(o.id);
            const auto it = b.orders().find(id);
            if (it == b.orders().end()) return false;
            if (it->second.side != (bid ? Side::Buy : Side::Sell) || it->second.px != o.px || it->second.qty != o.qty)
                return false;
            if (o.px != px) { px = o.px; ahead = 0; }
            if (b.ahead_of(id) != ahead) return false;                    // its place in the queue
            ahead += o.qty;
        }
    }
    return true;
}

// Walks a recording and its feed side by side. At every tick, the book a bot
// would have built from the feed so far must be the engine's book at that tick.
struct FeedCheck {
    bool ok = true;            // the rebuilt book was the engine's at every tick
    bool in_order = true;      // time never ran back; the book was said before the trades of the same order
    bool said_once = true;     // data level 2: a price is said once per order, however many orders it touched there
    std::int64_t ticks = 0, levels = 0, orders = 0, trades = 0, deepest = 0, applied = 0;
};
FeedCheck check_feed(const Played& p, int level) {
    FeedCheck f;
    MatchCore real(p.cfg);
    real.init_agents(p.players);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    L2Book book;
    const IdMask mask(p.cfg.seed);
    std::int64_t last_ts = 0, trade_ts = -1, said_ts = -1;
    std::set<std::pair<std::int32_t, Price>> said;
    // One record off the feed. Every arrival in play() has a time of its own, so
    // records with the same time came from the same order.
    const auto take = [&](const MdWire& m) {
        if (m.ts < last_ts) f.in_order = false;
        last_ts = m.ts;
        if ((m.kind == 3 || m.kind == 4) && m.ts == trade_ts) f.in_order = false;
        if (m.kind == 1) { ++f.trades; trade_ts = m.ts; }
        if (m.kind == 3) {
            ++f.levels;
            if (m.ts != said_ts) { said.clear(); said_ts = m.ts; }
            if (!said.insert({m.aux, m.a}).second) f.said_once = false;
            book.apply(LevelMd{m.ts, static_cast<Side>(m.aux), m.a, m.b});
        }
        if (m.kind == 4) { ++f.orders; book.apply(OrderMd{m.ts, static_cast<Side>(m.aux), m.a, m.b, m.c}); }
    };
    std::size_t k = 0;
    for (const L2aTapeEvent& e : p.tape.events) {
        if (!e.is_tick) {
            ++f.applied;
            tr.clear();
            rj.clear();
            real.apply(e.msg, tr, rj);
            continue;
        }
        MdWire tick{};
        bool found = false;
        while (k < p.mds.size() && !found) {
            const MdWire& m = p.mds[k++];
            take(m);
            if (m.kind == 0) { tick = m; found = true; }
        }
        if (!found) { f.ok = false; break; }
        ++f.ticks;
        const BookSnapshot now = real.book().snapshot(3);
        f.deepest = std::max<std::int64_t>(f.deepest, static_cast<std::int64_t>(now.bid_orders.size() + now.ask_orders.size()));
        // the tick itself: the top of the engine's book, at every level
        const LevelView none{};
        const LevelView& bb = now.bids.empty() ? none : now.bids[0];
        const LevelView& ba = now.asks.empty() ? none : now.asks[0];
        if (tick.b != bb.px || tick.c != bb.qty || tick.d != ba.px || tick.e != ba.qty || tick.a != 0) f.ok = false;
        if (level >= 2 && !same_book(book, now, level >= 3, mask)) f.ok = false;
        if (level >= 2 && (book.best_bid() != tick.b || book.best_ask() != tick.d)) f.ok = false;
    }
    for (; k < p.mds.size(); ++k) take(p.mds[k]);      // what came after the last tick
    return f;
}

} // namespace

TEST_CASE("l2 feed: a bot that applies every record holds the engine's book, at every tick") {
    for (const std::uint64_t seed : {11ull, 2026ull}) {
        Played p[4];
        FeedCheck f[4];
        for (int level = 1; level <= 3; ++level) {
            play(p[level], seed, level, 9'000);
            f[level] = check_feed(p[level], level);
            CHECK(f[level].ok);
            CHECK(f[level].in_order);
            CHECK(f[level].said_once);
            CHECK(f[level].ticks == 1'000);
            CHECK(f[level].applied > 7'000);
            // The feed cannot grow faster than this, which is what lets a message
            // cap bound the log (L2aConfig::md_needed): one record a tick and the
            // end, and for every message applied at most three (one at level 1).
            CHECK(static_cast<std::int64_t>(p[level].mds.size()) <=
                  f[level].ticks + 1 + (level >= 2 ? 3 : 1) * f[level].applied);
        }
        // Each level sends its own kind of record and nothing of the others'.
        CHECK(f[1].levels == 0 && f[1].orders == 0);
        CHECK(f[2].levels > 1'000 && f[2].orders == 0);
        CHECK(f[3].orders > 1'000 && f[3].levels == 0);
        CHECK(f[2].levels < f[3].orders);                  // one level record where an order touched several orders at a price
        CHECK(f[1].trades > 500);
        CHECK(f[2].trades == f[1].trades && f[3].trades == f[1].trades);
        CHECK(f[3].deepest >= 10);                         // a book worth rebuilding
        // The feed is all the level changes: the match itself is the same.
        CHECK(p[1].hash == p[2].hash && p[3].hash == p[2].hash);
        CHECK(p[1].tape.events.size() == p[2].tape.events.size() && p[3].tape.events.size() == p[2].tape.events.size());
        std::printf("    [l2 feed] seed %llu: %lld ticks, %lld trades, up to %lld orders resting; "
                    "level 2 sent %lld level records, level 3 sent %lld order records\n",
                    static_cast<unsigned long long>(seed), static_cast<long long>(f[2].ticks),
                    static_cast<long long>(f[2].trades), static_cast<long long>(f[3].deepest),
                    static_cast<long long>(f[2].levels), static_cast<long long>(f[3].orders));
    }
}

TEST_CASE("l2 feed: applying a record twice, or one for an order never seen, does no harm") {
    L2Book b;
    b.apply(OrderMd{0, Side::Buy, 7, 100, 5});
    b.apply(OrderMd{0, Side::Buy, 7, 100, 5});             // said again
    b.apply(OrderMd{0, Side::Buy, 9, 100, 2});
    CHECK(at(b.bids(), 100) == 7 && b.orders().size() == 2);
    CHECK(b.ahead_of(7) == 0 && b.ahead_of(9) == 5);       // 7 was heard of first
    CHECK(b.ahead_of(8) == -1);                            // not in the book
    b.apply(OrderMd{0, Side::Buy, 7, 100, 1});             // partly filled: it keeps its place
    CHECK(at(b.bids(), 100) == 3 && b.ahead_of(9) == 1);
    b.apply(OrderMd{0, Side::Buy, 7, 100, 0});             // gone
    b.apply(OrderMd{0, Side::Buy, 7, 100, 0});             // said again
    b.apply(OrderMd{0, Side::Sell, 3, 105, 0});            // gone, and never seen: nothing happens
    CHECK(at(b.bids(), 100) == 2 && b.orders().size() == 1 && b.asks().empty());
    CHECK(b.best_bid() == 100 && b.best_ask() == 0);

    // Ids are scrambled and say nothing about who came first: the place in a
    // queue is the order the book first heard of each order.
    L2Book q;
    q.apply(OrderMd{0, Side::Sell, 900, 105, 4});          // the higher id first
    q.apply(OrderMd{0, Side::Sell, 3, 105, 6});
    q.apply(OrderMd{0, Side::Sell, 500, 106, 1});          // another price: not in this queue
    q.apply(OrderMd{0, Side::Buy, 2, 105, 9});             // the other side: never ahead of a sell
    CHECK(q.ahead_of(900) == 0 && q.ahead_of(3) == 4 && q.ahead_of(500) == 0 && q.ahead_of(2) == 0);
    q.apply(OrderMd{0, Side::Sell, 900, 105, 1});          // partly filled: it keeps its place
    CHECK(q.ahead_of(3) == 1);
    q.apply(OrderMd{0, Side::Sell, 900, 105, 0});          // gone
    CHECK(q.ahead_of(3) == 0 && q.ahead_of(900) == -1);

    L2Book c;
    c.apply(LevelMd{0, Side::Sell, 105, 8});
    c.apply(LevelMd{0, Side::Sell, 105, 8});
    c.apply(LevelMd{0, Side::Sell, 106, 1});
    c.apply(LevelMd{0, Side::Sell, 105, 0});
    c.apply(LevelMd{0, Side::Sell, 104, 0});               // a price that was never there
    CHECK(c.asks().size() == 1 && c.best_ask() == 106 && c.best_bid() == 0 && c.orders().empty());
}

// ---- the message cap -----------------------------------------------------------

TEST_CASE("l2a: what a bot sends over its message cap waits in its own ring, and with a cap the feed log is known to be big enough") {
    MatchConfig cfg = default_config(9);
    L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 20;
    l2.drain_ns = 10'000'000;
    l2.max_msgs_per_sec = 50;
    // 20 ticks and the end; then two seconds' worth of 50 messages a bot (the
    // match lasts a fiftieth of one), at up to three records each.
    CHECK(l2.md_needed(1, 2) == 21 + 3 * 50 * 2);
    CHECK(l2.md_needed(1, 3) == 21 + 3 * 50 * 2);
    CHECK(l2.md_needed(1, 1) == 21 + 1 * 50 * 2);      // at level 1 only trades are on the feed
    CHECK(l2.md_needed(4, 3) == 21 + 3 * 4 * 50 * 2);
    L2aConfig uncapped = l2;
    uncapped.max_msgs_per_sec = 0;
    CHECK(uncapped.md_needed(1, 3) == 0);              // no cap: nothing bounds it

    const std::vector<std::string> names = {"spammer"};
    l2.md_capacity = 256;                              // less than the 321 a level 2 match could need
    cfg.data_level = 2;
    CHECK(!L2aEngine(cfg, l2, names).valid());         // refused before the match, not found out during it
    cfg.data_level = 1;
    CHECK(L2aEngine(cfg, l2, names).valid());          // level 1 needs 121
    uncapped.md_capacity = 256;
    cfg.data_level = 2;
    CHECK(L2aEngine(cfg, uncapped, names).valid());    // without a cap nothing is checked, as before

    cfg.data_level = 3;
    l2.md_capacity = 321;                              // exactly what it could need
    L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());
    std::atomic<std::int64_t> refusals{0}, accepts{0}, order_records{0}, sent{0};
    std::thread bot([&] {
        auto c = L2aClient::connect(eng.handles(0));
        if (!c.valid()) return;
        // 400 orders at once, each at a price of its own far below the market:
        // every one that is applied rests, and is on the feed.
        for (int i = 0; i < 400; ++i) sent += c.send(OrderWire::limit(Side::Buy, 100 + i, 1, static_cast<std::uint64_t>(i) + 1));
        MdWire md;
        AckWire ak;
        const auto answers = [&] {
            while (c.poll_ack(ak)) {
                if (ak.kind == 1 && ak.reason == 3) ++refusals;
                if (ak.kind == 0) ++accepts;
            }
        };
        for (;;) {
            answers();
            if (!c.poll_md(md)) continue;
            if (md.kind == 4) ++order_records;
            if (md.kind == 2) break;
        }
        answers();
    });
    MatchLog log;
    L2aTape tape;
    eng.run(&log, &tape);
    bot.join();

    std::int64_t taped = 0, first = 0, last = 0;
    for (const L2aTapeEvent& e : tape.events) {
        if (first == 0) first = e.ts;
        last = e.ts;
        taped += !e.is_tick;
    }
    // One message at once, then one every fiftieth of a second for as long as
    // the match lasted: a handful, whatever was sent.
    if (taped == 0) std::printf("    [too busy] the bot did not get an order in before the 20 ms match was over: not judged\n");
    CHECK(taped <= 2 + (last - first) * 50 / 1'000'000'000);
    CHECK(refusals.load() == 0);                       // the excess is not answered: it was never read
    CHECK(static_cast<std::int64_t>(eng.left_waiting(0)) == sent.load() - taped);   // it is still in the bot's ring
    CHECK(sent.load() == 400);
    CHECK(accepts.load() == taped);                    // all that got through rest
    CHECK(order_records.load() == taped);              // and each is on the feed once
    CHECK(eng.md_dropped() == 0);                      // the log held everything
    MatchLog replay;
    l2a_replay(cfg, names, tape, &replay);
    CHECK(replay.hash() == log.hash());
    std::printf("    [message cap] 400 orders sent at once with a cap of 50 a second: %lld applied, %lld left waiting\n",
                static_cast<long long>(taped), static_cast<long long>(eng.left_waiting(0)));
}

TEST_CASE("l2a: the message cap is a steady rate for the whole match") {
    MatchConfig cfg = default_config(9);
    L2aConfig l2;
    l2.tick_interval_ns = 50'000'000;                  // 36 ticks over 1.8 seconds
    l2.num_ticks = 36;
    l2.drain_ns = 10'000'000;
    l2.max_msgs_per_sec = 6;
    const std::vector<std::string> names = {"steady"};
    L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());
    tptest::Pace pace(l2.tick_interval_ns);
    std::thread bot([&] {
        auto c = L2aClient::connect(eng.handles(0));
        if (!c.valid()) return;
        MdWire md;
        AckWire ak;
        for (;;) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) { std::this_thread::sleep_for(std::chrono::microseconds(200)); continue; }
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            pace.saw(md.ts);
            for (int i = 0; i < 4; ++i) c.send(OrderWire::cancel(1));     // four harmless messages a tick
        }
    });
    L2aTape tape;
    eng.run(nullptr, &tape);
    bot.join();
    std::int64_t taped = 0;
    for (const L2aTapeEvent& e : tape.events) taped += !e.is_tick;
    CHECK(taped <= 2 * 6);                             // 1.81 seconds at six a second, and the one at the start: 11
    // Six would be one second's worth. More than six means the allowance went
    // on coming; a bot that starts up to 0.7 s late still gets there.
    CHECK_PACED(taped > 6, tptest::kept_pace({&pace}), "the bot was not there for the ticks of the second second");
}

// ---- live: the house bots and one player who keeps the book ----------------

namespace {

// Keeps the book from the feed, checks its top against every tick, and joins
// the best bid and ask now and then, behind whoever is there already.
template <class Bot>
class BookKeeper : public Bot {
public:
    L2Book       book;
    std::int64_t ticks = 0, wrong_top = 0, records = 0, fills = 0, trades = 0;

protected:
    void on_level(const LevelMd& l) override { ++records; book.apply(l); }
    void on_order(const OrderMd& o) override { ++records; book.apply(o); }
    void on_tick(const TickMd& t) override {
        ++ticks;
        if (book.best_bid() != t.bid_px || book.best_ask() != t.ask_px ||
            at(book.bids(), t.bid_px) != t.bid_qty || at(book.asks(), t.ask_px) != t.ask_qty)
            ++wrong_top;
        if (ticks % 4 != 0) return;
        for (const OrderId id : live_) this->send_cancel(id);
        live_.clear();
        if (t.bid_px > 0) this->send_limit(Side::Buy, t.bid_px, 2);
        if (t.ask_px > 0) this->send_limit(Side::Sell, t.ask_px, 2);
    }
    void on_accept(OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_fill(const FillMd&) override { ++fills; }
    void on_trade(const TradeMd&) override { ++trades; }
    void on_idle() override { std::this_thread::sleep_for(std::chrono::microseconds(20)); }

private:
    std::vector<OrderId> live_;
};

// After the match: everything the player kept is the engine's final book, and
// (data level 3) it knows where each of its own orders stands in its queue.
template <class Bot>
void check_keeper(const BookKeeper<Bot>& p, const OrderBook& real, int seat, int level, bool kept_up,
                  const IdMask& mask) {
    CHECK(p.ticks > 0);
    CHECK(p.wrong_top == 0);
    CHECK(same_book(p.book, real.snapshot(3), level >= 3, mask));
    if (level >= 3)
        for (const OpenOrder& mine : real.orders_of(seat)) CHECK(p.book.ahead_of(mask.shown(mine.id)) >= 0);
    if (kept_up) {
        CHECK(p.records > 100);
        CHECK(p.fills > 0);
    } else {
        std::printf("    [data level, live] this machine was too busy to judge how much was traded\n");
    }
}

} // namespace

TEST_CASE("l2a live: a player rebuilds the book from the feed, at data level 2 and at 3") {
    for (const int level : {2, 3}) {
        MatchConfig cfg = default_config(42);
        cfg.data_level = level;
        std::vector<std::string> names = seat_house_bots(cfg);
        const int house = static_cast<int>(names.size());
        names.push_back("keeper");
        L2aConfig l2;
        l2.tick_interval_ns = 500'000;
        l2.num_ticks = 400;
        l2.drain_ns = 10'000'000;
        L2aEngine eng(cfg, l2, names);
        REQUIRE(eng.valid());

        std::atomic<int> clean{0};
        std::vector<std::thread> bots;
        std::vector<L2HouseStats> stats(static_cast<std::size_t>(house));
        for (int s = 0; s < house; ++s)
            bots.emplace_back([&, s] {
                if (run_house_seat<L2aBot>(cfg, s, l2.tick_interval_ns, [&](L2aBot& b) { return b.connect(eng.handles(s), s); },
                                           30'000'000'000LL, &stats[static_cast<std::size_t>(s)]))
                    ++clean;
            });
        BookKeeper<L2aBot> keeper;
        bots.emplace_back([&] {
            if (keeper.connect(eng.handles(house), house) && keeper.run(30'000'000'000LL)) ++clean;
        });
        MatchLog log;
        L2aTape tape;
        const MatchResult res = eng.run(&log, &tape);
        for (auto& t : bots) t.join();

        CHECK(clean.load() == house + 1);
        CHECK(eng.md_dropped() == 0);                      // one lost record and the rebuilt book would be wrong for good
        MatchLog replay;
        l2a_replay(cfg, names, tape, &replay);
        CHECK(replay.hash() == log.hash());
        check_keeper(keeper, eng.book(), house, level, l2_house_kept_up(stats), IdMask(cfg.seed));
        std::printf("    [data level %d, shm] %lld units traded; the player applied %lld records over %lld ticks "
                    "(the whole feed: %.1f records a tick), was filled %lld times, and its top of book was wrong "
                    "%lld times\n",
                    level, static_cast<long long>(res.total_volume), static_cast<long long>(keeper.records),
                    static_cast<long long>(keeper.ticks),
                    static_cast<double>(keeper.records + keeper.trades + keeper.ticks) /
                        static_cast<double>(std::max<std::int64_t>(1, keeper.ticks)),
                    static_cast<long long>(keeper.fills), static_cast<long long>(keeper.wrong_top));
    }
}

TEST_CASE("l2b live: the same over the network, at data level 3") {
    MatchConfig cfg = default_config(42);
    cfg.data_level = 3;
    std::vector<std::string> names = seat_house_bots(cfg);
    const int house = static_cast<int>(names.size());
    names.push_back("keeper");
    const int n = house + 1;
    L2bConfig l2;
    l2.order_port = 27681;
    l2.md_port = 27682;
    for (int i = 0; i < n; ++i) l2.tokens.push_back(700 + static_cast<std::uint64_t>(i));
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 400;
    l2.drain_ns = 8'000'000;
    L2bEngine eng(cfg, l2, names);
    REQUIRE(eng.start());

    const auto join = [&](L2bBot& b, int seat) {
        return b.connect("127.0.0.1", l2.order_port, l2.md_port, seat, l2.tokens[static_cast<std::size_t>(seat)]);
    };
    std::atomic<int> clean{0};
    std::vector<std::thread> bots;
    std::vector<L2HouseStats> stats(static_cast<std::size_t>(house));
    for (int s = 0; s < house; ++s)
        bots.emplace_back([&, s] {
            if (run_house_seat<L2bBot>(cfg, s, l2.tick_interval_ns, [&](L2bBot& b) { return join(b, s); },
                                       30'000'000'000LL, &stats[static_cast<std::size_t>(s)]))
                ++clean;
        });
    BookKeeper<L2bBot> keeper;
    bots.emplace_back([&] {
        if (join(keeper, house) && keeper.run(30'000'000'000LL)) ++clean;
    });
    const bool ready = eng.wait_ready(20'000);
    MatchLog log;
    L2aTape tape;
    MatchResult res;
    if (ready) res = eng.run(&log, &tape);
    eng.stop();
    for (auto& t : bots) t.join();
    REQUIRE(ready);

    CHECK(clean.load() == n);
    for (int s = 0; s < n; ++s) CHECK(!eng.cut_off(s));
    MatchLog replay;
    l2a_replay(cfg, names, tape, &replay);
    CHECK(replay.hash() == log.hash());
    check_keeper(keeper, eng.core().book(), house, 3, l2_house_kept_up(stats), IdMask(cfg.seed));
    std::printf("    [data level 3, tcp] %lld units traded; the player applied %lld records over %lld ticks, "
                "was filled %lld times, and its top of book was wrong %lld times\n",
                static_cast<long long>(res.total_volume), static_cast<long long>(keeper.records),
                static_cast<long long>(keeper.ticks), static_cast<long long>(keeper.fills),
                static_cast<long long>(keeper.wrong_top));
}
