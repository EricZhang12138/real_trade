#include "tp_test.hpp"
#include "pace.hpp"
#include "tp/heap_ring.hpp"
#include "tp/l2_match.hpp"
#include "tp/l2a_engine.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include "tp/rng.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

// D3: the L2a driver. Real timing is not reproducible, so what IS testable:
// (1) replay of a tape is deterministic (hand-built tape, no clock at all),
// (2) a live match over real shm transport produces a tape whose replay
//     re-records a bit-identical log hash — whatever the timing happened to be.

namespace {

tp::L2aTapeEvent tick_ev(std::int64_t ts, tp::Price fair) {
    tp::L2aTapeEvent e;
    e.is_tick = true;
    e.ts = ts;
    e.fair = fair;
    return e;
}

tp::L2aTapeEvent msg_ev(std::int64_t ts, tp::Seq seq, tp::AgentId a, tp::NewOrder no) {
    tp::L2aTapeEvent e;
    e.ts = ts;
    e.msg = tp::SeqMsg{ts, seq, a, false, no, 0};
    return e;
}

// Five events written by hand: alice bids, bob sells into her, the price moves,
// alice cancels what is left.
tp::L2aTape hand_built_tape() {
    tp::L2aTape tape;
    tape.events.push_back(tick_ev(1'000, 10'000));
    tape.events.push_back(msg_ev(1'500, 1, 0, {tp::Side::Buy, tp::OrderType::Limit, 9'999, 5}));
    tape.events.push_back(msg_ev(1'600, 2, 1, {tp::Side::Sell, tp::OrderType::Limit, 9'999, 3}));
    tape.events.push_back(tick_ev(2'000, 10'010));
    {   // cancel the resting remainder of order 1
        tp::L2aTapeEvent e;
        e.ts = 2'100;
        e.msg = tp::SeqMsg{2'100, 3, 0, true, tp::NewOrder{}, 1};
        tape.events.push_back(e);
    }
    return tape;
}

// A long recording of a match that nobody played: every event comes from one
// seeded stream, with no clock and no thread. It holds only what a real match
// can record. Sequence numbers go up and times never go back (two events may
// carry one time stamp), every message is from a real seat with a side and a
// type that exist and a size above zero (the door of a real match lets nothing
// else through), a cancel names -1 or a number from 0 up (all the door can
// write), and the price moves as the match's own seeded market moves it. Past
// the door the players are rough: prices and sizes on both sides of every
// limit, and cancels of orders that are gone, someone else's, or never there.
//
// It is made when the test runs, and a MatchCore stands in for the engine while
// it is made: a player cancels orders it was told are resting, so something has
// to know which ones are. A change to the core therefore changes the recording
// as well as its replay. The counts below are what is in it; the test pins
// every one, so a recording in which little happens cannot pass for a net.
struct MadeUpRecording {
    tp::L2aTape tape;
    int price_moves = 0;
    int moves_in_a_row = 0;      // a price move right after another
    int two_sided = 0;           // price moves that found both a bid and an ask in the book
    int same_stamp = 0;          // events with the time stamp of the one before
    int limit = 0, market = 0, ioc = 0;          // orders sent, by type
    int at_lowest_price = 0, at_highest_price = 0, at_largest_size = 0;   // sent exactly at a limit
    int refused_position = 0;    // refused for the position limit
    int refused_invalid = 0;     // refused as not a valid order
    int trades = 0;
    int several_trades = 0;      // messages that made two trades or more
    int dropped_own = 0;         // resting orders removed so that a seat does not trade with itself
    int cancels = 0;
    int cancels_that_hit = 0;    // removed a resting order of the sender
    int cancels_of_others = 0;   // aimed at another seat's resting order
    int others_removed = 0;      // cancels, aimed or not, that removed another seat's order: must stay 0
};

// `seats` seats in all; the last `idle` of them send nothing. At least two must send.
MadeUpRecording made_up_recording(const tp::MatchConfig& cfg, int seats, int idle, int events) {
    MadeUpRecording out;
    tp::Rng rng = tp::make_stream(cfg.seed, "made-up-recording");
    tp::Market market = tp::Market::of(cfg);
    tp::MatchCore core(cfg);
    core.init_agents(seats);
    const std::uint64_t active = static_cast<std::uint64_t>(seats - idle);
    std::vector<tp::Trade> trades;
    std::vector<tp::RejectRecord> rejects;
    std::vector<tp::OrderId> dropped;

    std::int64_t ts = 1'000;
    tp::Seq seq = 1;
    bool last_was_move = false;
    for (int i = 0; i < events; ++i) {
        const std::int64_t gap = static_cast<std::int64_t>(rng.below(2'000));
        if (gap == 0 && i > 0) ++out.same_stamp;
        ts += gap;

        if (rng.below(20) == 0) {   // a price move: two may follow each other, and messages may come before the first
            const tp::Price fair = market.advance();
            core.set_fair(fair);
            const tp::BookSnapshot snap = core.book().snapshot();
            if (!snap.bids.empty() && !snap.asks.empty()) ++out.two_sided;
            if (last_was_move) ++out.moves_in_a_row;
            last_was_move = true;
            ++out.price_moves;
            out.tape.events.push_back(tick_ev(ts, fair));
            continue;
        }
        last_was_move = false;

        tp::SeqMsg m;
        m.ts = ts;
        m.seq = seq++;
        m.agent = static_cast<tp::AgentId>(rng.below(active));
        const std::vector<tp::OpenOrder> mine = core.book().orders_of(m.agent);
        const auto resting_of_others = [&] {   // how many orders the other sending seats have in the book
            std::size_t n = 0;
            for (tp::AgentId s = 0; s < static_cast<tp::AgentId>(active); ++s)
                if (s != m.agent) n += core.book().orders_of(s).size();
            return n;
        };
        std::size_t others_before = 0;
        if (rng.below(5) == 0) {
            m.is_cancel = true;
            ++out.cancels;
            const std::uint64_t aim = rng.below(10);
            const std::uint64_t hop = 1 + rng.below(active - 1);
            const tp::AgentId someone = static_cast<tp::AgentId>((static_cast<std::uint64_t>(m.agent) + hop) % active);
            const std::vector<tp::OpenOrder> theirs = core.book().orders_of(someone);
            if (aim < 6 && !mine.empty()) {            // one of its own resting orders
                m.cancel_id = mine[static_cast<std::size_t>(rng.below(mine.size()))].id;
            } else if (aim < 8 && !theirs.empty()) {   // another seat's resting order: nothing may happen
                m.cancel_id = theirs[static_cast<std::size_t>(rng.below(theirs.size()))].id;
                ++out.cancels_of_others;
            } else if (aim == 8) {                     // what the door writes for a number that names no order
                m.cancel_id = -1;
            } else {                                   // gone, someone else's, or not handed out yet
                m.cancel_id = static_cast<tp::OrderId>(
                    rng.below(static_cast<std::uint64_t>(core.next_oid()) + 10));
            }
            others_before = resting_of_others();
        } else {
            m.order.side = rng.below(2) ? tp::Side::Buy : tp::Side::Sell;
            const std::uint64_t type = rng.below(10);
            m.order.type = type == 0 ? tp::OrderType::Market
                         : type == 1 ? tp::OrderType::Ioc : tp::OrderType::Limit;
            const std::uint64_t px_case = rng.below(16);
            if (px_case == 0)        // both sides of the lowest price
                m.order.px = cfg.px_min - 2 + static_cast<tp::Price>(rng.below(5));
            else if (px_case == 1)   // far below it
                m.order.px = -static_cast<tp::Price>(rng.below(1'000'000));
            else if (px_case == 2)   // both sides of the highest price
                m.order.px = cfg.px_max - 2 + static_cast<tp::Price>(rng.below(5));
            else                     // around the price
                m.order.px = market.fair() - 6 + static_cast<tp::Price>(rng.below(13));
            const std::uint64_t qty_case = rng.below(16);
            if (qty_case == 0)       // both sides of the largest size
                m.order.qty = cfg.qty_max - 2 + static_cast<tp::Qty>(rng.below(5));
            else if (qty_case == 1)  // both sides of this seat's position limit
                m.order.qty = core.position_limit(m.agent) - 10 + static_cast<tp::Qty>(rng.below(20));
            else
                m.order.qty = 1 + static_cast<tp::Qty>(rng.below(10));

            if (m.order.type == tp::OrderType::Limit) ++out.limit;
            else if (m.order.type == tp::OrderType::Market) ++out.market;
            else ++out.ioc;
            if (m.order.type != tp::OrderType::Market) {   // a market order has no price
                if (m.order.px == cfg.px_min) ++out.at_lowest_price;
                if (m.order.px == cfg.px_max) ++out.at_highest_price;
            }
            if (m.order.qty == cfg.qty_max) ++out.at_largest_size;
        }

        trades.clear();
        rejects.clear();
        dropped.clear();
        core.apply(m, trades, rejects, &dropped);
        out.trades += static_cast<int>(trades.size());
        if (trades.size() >= 2) ++out.several_trades;
        for (const tp::RejectRecord& r : rejects) ++(r.reason == 1 ? out.refused_position : out.refused_invalid);
        out.dropped_own += static_cast<int>(dropped.size());
        if (m.is_cancel && core.book().orders_of(m.agent).size() < mine.size()) ++out.cancels_that_hit;
        if (m.is_cancel && resting_of_others() < others_before) ++out.others_removed;

        tp::L2aTapeEvent e;
        e.ts = ts;
        e.msg = m;
        out.tape.events.push_back(e);
    }
    return out;
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t nl = text.find('\n', at);
        lines.push_back(text.substr(at, nl - at));
        at = nl == std::string::npos ? text.size() : nl + 1;
    }
    return lines;
}

// Two texts, line by line. Prints each line that differs, so that a pin that
// fails says which field moved.
bool same_lines(const std::string& got, const std::string& want) {
    const std::vector<std::string> g = lines_of(got), w = lines_of(want);
    bool same = g.size() == w.size();
    for (std::size_t i = 0; i < g.size() || i < w.size(); ++i) {
        const char* gl = i < g.size() ? g[i].c_str() : "(no line)";
        const char* wl = i < w.size() ? w[i].c_str() : "(no line)";
        if (i < g.size() && i < w.size() && g[i] == w[i]) continue;
        same = false;
        std::printf("    line %zu\n      want: %s\n      got:  %s\n", i + 1, wl, gl);
    }
    return same;
}

// The hash a MatchLog keeps: FNV-1a over the bytes of its records.
std::uint64_t hash_of_records(const std::vector<std::string>& lines, std::size_t first) {
    std::uint64_t h = 0xCBF29CE484222325ULL;
    for (std::size_t i = first; i < lines.size(); ++i)
        for (unsigned char c : lines[i]) { h ^= c; h *= 0x100000001B3ULL; }
    return h;
}

const tp::AgentOutcome* seat_of(const tp::MatchResult& r, tp::AgentId id) {
    for (const tp::AgentOutcome& o : r.outcomes)
        if (o.id == id) return &o;
    return nullptr;
}

// A place for a match's answers and feed that keeps none of them.
struct NoSink : tp::L2Sink {
    void ack(tp::AgentId, const tp::AckWire&) override {}
    void md(const tp::MdWire&) override {}
};

} // namespace

TEST_CASE("l2a: replay of a hand-built tape is deterministic and settles correctly") {
    tp::MatchConfig cfg = tp::default_config(7);
    const std::vector<std::string> names = {"alice", "bob"};
    const tp::L2aTape tape = hand_built_tape();

    tp::MatchLog log1, log2;
    const tp::MatchResult r1 = tp::l2a_replay(cfg, names, tape, &log1);
    const tp::MatchResult r2 = tp::l2a_replay(cfg, names, tape, &log2);

    CHECK(log1.hash() == log2.hash());
    CHECK(r1.total_volume == 3);
    CHECK(r1.final_fair == 10'010);
    // alice bought 3 @ 9999 (fees default 0 at this config? settle check via identity)
    bool found_alice = false;
    for (const auto& o : r1.outcomes)
        if (o.name == "alice") {
            found_alice = true;
            CHECK(o.position == 3);
        }
    CHECK(found_alice);

    // The market-making board of a real-time match is built from these two
    // numbers (apps/l2a_match.cpp -> arena/l2a.py -> the board). They are not
    // in the log, so no pinned hash can see them.
    const tp::AgentOutcome* alice = seat_of(r1, 0);
    const tp::AgentOutcome* bob = seat_of(r1, 1);
    REQUIRE(alice && bob);
    CHECK(alice->maker_volume == 3);                       // her bid was resting; bob sold 3 into it
    CHECK(alice->spread_earned == (10'000 - 9'999) * 3);   // she bought 1 below the price of the last price move
    CHECK(bob->maker_volume == 0);
    CHECK(bob->spread_earned == 0);
}

// Golden regression for real time (docs/real-time-only-design.md, D-R4). A
// real-time match cannot be played again from its seed, so what is pinned is
// the replay of a recording: what the log says for it, on every machine and
// after every change. Before Jan 2, 2027 the hash of a replay was only ever
// compared with the live run's or with a second replay's. A change to what the
// log says, or to what the core does with a message, changes both sides alike,
// and no test noticed.
//
// Re-pin only on purpose, and write down why, as for the L0 golden in
// test_determinism.cpp. Pinned Jan 2, 2027 with Apple clang 17 on the Mac; gcc
// on Linux (x86 on GitHub, ARM on the Jetson) gives the same numbers.
TEST_CASE("golden: the log of the hand-built recording is pinned, line by line") {
    const tp::MatchConfig cfg = tp::default_config(7);
    tp::MatchLog log(/*keep_records=*/true);
    const tp::MatchResult r = tp::l2a_replay(cfg, {"alice", "bob"}, hand_built_tape(), &log);
    std::printf("    [golden-L2] hand-built recording hash=%llu\n", (unsigned long long)log.hash());
    constexpr std::uint64_t GOLDEN = 16927473116291581158ULL;
    CHECK(log.hash() == GOLDEN);

    // The file a player downloads: a header, one line an event, the result.
    // Written out, so that a failure shows which field moved.
    //   t2, a price move: time, hidden price, bids, asks.
    //   a2, a message: time, sequence number, seat, op (1 order, 0 cancel),
    //       side (0 buy, 1 sell), type (0 limit), price, size, cancelled id,
    //       trades [place in the core's order of events, price, size, buyer,
    //       seller], refusals.
    //   result: [seat, position, cash, profit, rank] from the best down.
    // alice bids for 5 at 9999, bob sells her 3, the price moves to 10010 and
    // she cancels the other 2: she holds 3 for 29997 paid, worth 30030, so she
    // is 33 up and bob 33 down. (The header's num_steps is a field of the
    // round-based simulator; a real-time match does not use it.)
    const std::string want =
        R"({"engine":"test","seed":7,"num_steps":2000,"mu":10000,"position_limit":100,"data_level":2,"final_fair":10010,"log_hash":16927473116291581158})" "\n"
        R"({"k":"t2","ts":1000,"fair":10000,"b":[],"a":[]})" "\n"
        R"({"k":"a2","ts":1500,"sq":1,"ag":0,"op":1,"sd":0,"ot":0,"px":9999,"q":5,"cid":0,"x":[],"r":[]})" "\n"
        R"({"k":"a2","ts":1600,"sq":2,"ag":1,"op":1,"sd":1,"ot":0,"px":9999,"q":3,"cid":0,"x":[[3,9999,3,0,1]],"r":[]})" "\n"
        R"({"k":"t2","ts":2000,"fair":10010,"b":[[9999,2]],"a":[]})" "\n"
        R"({"k":"a2","ts":2100,"sq":3,"ag":0,"op":0,"sd":0,"ot":0,"px":0,"q":0,"cid":1,"x":[],"r":[]})" "\n"
        R"({"result":[[0,3,-29997,33,1],[1,-3,29997,-33,2]],"final_fair":10010,"volume":3})" "\n";
    CHECK(same_lines(log.to_jsonl(cfg, "test", r), want));
}

// The hand-built recording has five events: no refused order, no market order,
// nothing on the ask side. This one has 20,000.
TEST_CASE("golden: the replay of a long made-up recording is pinned") {
    tp::MatchConfig cfg = tp::default_config(42);
    cfg.seat_limits = {0, 0, 0, 30};   // the fourth seat has a position limit of its own, as the house bots of a league match have
    const std::vector<std::string> names = {"ann", "ben", "cat", "dan", "eve", "fay"};   // eve and fay send nothing
    const MadeUpRecording m = made_up_recording(cfg, 6, 2, 20'000);
    std::printf("    [golden-L2] made-up recording: %d price moves (%d in a row, %d two-sided), %d same stamp, "
                "%d limit + %d market + %d ioc orders (%d at the lowest price, %d at the highest, %d at the largest size), "
                "%d refused for the position limit + %d as invalid, %d trades (%d messages with several), %d dropped own, "
                "%d cancels (%d hit, %d of others)\n",
                m.price_moves, m.moves_in_a_row, m.two_sided, m.same_stamp, m.limit, m.market, m.ioc,
                m.at_lowest_price, m.at_highest_price, m.at_largest_size, m.refused_position, m.refused_invalid,
                m.trades, m.several_trades, m.dropped_own, m.cancels, m.cancels_that_hit, m.cancels_of_others);

    // What is in it, exactly. If one of these moves, the recording itself has
    // changed, not only what the log says about it: look at why before any re-pin.
    CHECK(m.tape.events.size() == 20'000);
    CHECK(m.price_moves == 976);
    CHECK(m.moves_in_a_row == 50);
    CHECK(m.two_sided == 710);
    CHECK(m.same_stamp == 15);
    CHECK(m.limit == 12'102);
    CHECK(m.market == 1'465);
    CHECK(m.ioc == 1'543);
    CHECK(m.at_lowest_price == 177);
    CHECK(m.at_highest_price == 158);
    CHECK(m.at_largest_size == 215);
    CHECK(m.refused_position == 1'399);
    CHECK(m.refused_invalid == 1'879);
    CHECK(m.trades == 6'144);
    CHECK(m.several_trades == 1'265);
    CHECK(m.dropped_own == 2'104);
    CHECK(m.cancels == 3'914);
    CHECK(m.cancels_that_hit == 1'724);
    CHECK(m.cancels_of_others == 1'016);
    CHECK(m.others_removed == 0);   // a rule, not a count: nobody cancels someone else's order

    tp::MatchLog log(/*keep_records=*/true);
    const tp::MatchResult r = tp::l2a_replay(cfg, names, m.tape, &log);
    std::printf("    [golden-L2] made-up recording: volume %lld, hash=%llu\n",
                (long long)r.total_volume, (unsigned long long)log.hash());
    constexpr std::uint64_t GOLDEN = 3159807493385755207ULL;
    CHECK(log.hash() == GOLDEN);

    // The file: the lines that are kept are the lines that were hashed, and the
    // header carries their hash.
    const std::vector<std::string> lines = lines_of(log.to_jsonl(cfg, "test", r));
    REQUIRE(lines.size() == m.tape.events.size() + 2);   // the header, one line an event, the result
    CHECK(hash_of_records(lines, 1) == log.hash());
    CHECK(lines[0].ends_with("\"log_hash\":" + std::to_string(log.hash()) + "}"));

    // The two seats that sent nothing end on a profit of 0, in seat order.
    const tp::AgentOutcome* eve = seat_of(r, 4);
    const tp::AgentOutcome* fay = seat_of(r, 5);
    REQUIRE(eve && fay);
    CHECK(eve->pnl == 0);
    CHECK(fay->pnl == 0);
    CHECK(fay->rank == eve->rank + 1);
}

// Players who did not trade all end on a profit of 0, and the ranks feed the
// ratings pair by pair (arena/scoring.py). So who comes first of two equal
// profits is a rule of the game. 200 seats, because a sort of a few equal
// entries leaves them in seat order whatever the rule says: with three seats
// this test passed with the rule taken out.
TEST_CASE("l2: seats with the same profit are ranked by seat number, lowest first") {
    std::vector<std::string> names;
    for (int i = 0; i < 200; ++i) names.push_back("seat" + std::to_string(i));
    const tp::MatchResult r = tp::l2a_replay(tp::default_config(1), names, tp::L2aTape{});
    REQUIRE(r.outcomes.size() == 200);
    bool in_seat_order = true;
    for (int i = 0; i < 200; ++i) {
        const tp::AgentOutcome& o = r.outcomes[static_cast<std::size_t>(i)];
        if (o.id != i || o.rank != i + 1 || o.pnl != 0) in_seat_order = false;
    }
    CHECK(in_seat_order);
}

// The live half of a match, fed by hand: no clock, no thread, no shared memory.
// What a maker earned is measured against the hidden price of the last price
// move, so the match has to tell the core that price at every move, live and in
// the replay. Nothing else checked this for real time. Two price moves come
// before the trade: with one, the last move cannot be told from the first.
TEST_CASE("l2 live: what a maker earned is measured against the last price move, and the replay agrees") {
    const tp::MatchConfig cfg = tp::default_config(7);
    const std::vector<std::string> names = {"alice", "bob"};
    tp::HeapRing<tp::Arrival> ring(64);
    tp::SpscRing<tp::Arrival> in = ring.producer();
    REQUIRE(in.valid());
    tp::Arrival x;
    x.kind = tp::Arrival::Kind::Tick;
    x.ts = 1'000;
    REQUIRE(in.try_push(x));
    x.ts = 1'200;
    REQUIRE(in.try_push(x));
    x.kind = tp::Arrival::Kind::Order;
    x.agent = 0;
    x.ts = 1'500;
    x.w = tp::OrderWire::limit(tp::Side::Buy, 9'999, 5, 1);
    REQUIRE(in.try_push(x));
    x.agent = 1;
    x.ts = 1'600;
    x.w = tp::OrderWire::limit(tp::Side::Sell, 9'999, 3, 2);
    REQUIRE(in.try_push(x));
    x.kind = tp::Arrival::Kind::End;
    x.ts = 1'700;
    REQUIRE(in.try_push(x));

    NoSink sink;
    tp::L2Match match(cfg, names, sink);
    tp::L2aTape tape;
    const tp::MatchResult live = match.run(ring.consumer(), nullptr, &tape, false);
    tp::FairFollower follow(cfg);
    const tp::Price first = follow.at(0);
    const tp::Price fair = follow.at(1);   // where this seed's price is after its second move
    CHECK(first != fair);
    CHECK(fair - 9'999 > 1);               // an edge of 1 could not tell "3 units" from "3 units at 1 each"
    const tp::AgentOutcome* alice = seat_of(live, 0);
    const tp::AgentOutcome* bob = seat_of(live, 1);
    REQUIRE(alice && bob);
    CHECK(alice->maker_volume == 3);
    CHECK(alice->spread_earned == (fair - 9'999) * 3);
    CHECK(bob->maker_volume == 0);
    CHECK(bob->spread_earned == 0);

    const tp::MatchResult again = tp::l2a_replay(cfg, names, tape);
    REQUIRE(again.outcomes.size() == live.outcomes.size());
    for (std::size_t i = 0; i < live.outcomes.size(); ++i) {
        CHECK(again.outcomes[i].id == live.outcomes[i].id);
        CHECK(again.outcomes[i].maker_volume == live.outcomes[i].maker_volume);
        CHECK(again.outcomes[i].spread_earned == live.outcomes[i].spread_earned);
    }
}

TEST_CASE("l2a: live shm match replays to an identical tape hash") {
    tp::MatchConfig cfg = tp::default_config(42);
    tp::L2aConfig l2;
    l2.tick_interval_ns = 500'000; // 2 kHz ticks
    l2.num_ticks = 300;            // ~150 ms match: time to trade even on a crowded machine
    l2.drain_ns = 5'000'000;
    const std::vector<std::string> names = {"maker", "taker"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<bool> failed{false};
    tptest::Pace maker_pace(l2.tick_interval_ns), taker_pace(l2.tick_interval_ns);

    // Maker: on every tick, cancel yesterday's quotes and re-quote fair +/- 2.
    // The feed does not carry the fair price; this is one of our own bots, so
    // it follows it from the match seed.
    std::thread maker([&] {
        auto c = tp::L2aClient::connect(eng.handles(0));
        if (!c.valid()) { failed = true; return; }
        tp::FairFollower follow(cfg);
        std::vector<tp::OrderId> live;
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak))
                if (ak.kind == 0) live.push_back(ak.oid);
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            maker_pace.saw(md.ts);
            for (tp::OrderId id : live) c.send(tp::OrderWire::cancel(id));
            live.clear();
            if (md.a != 0) failed = true;         // nothing about the fair price is on the feed
            const tp::Price fair = follow.next();
            c.send(tp::OrderWire::limit(tp::Side::Buy, fair - 2, 2, 1));
            c.send(tp::OrderWire::limit(tp::Side::Sell, fair + 2, 2, 2));
        }
    });

    // Taker: alternate market buy / market sell 1 each tick (stays inside the
    // position limit, crosses the maker whenever a quote rests).
    std::thread taker([&] {
        auto c = tp::L2aClient::connect(eng.handles(1));
        if (!c.valid()) { failed = true; return; }
        bool buy = true;
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            taker_pace.saw(md.ts);
            c.send(tp::OrderWire::market(buy ? tp::Side::Buy : tp::Side::Sell, 1, 3));
            buy = !buy;
        }
    });

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    maker.join();
    taker.join();

    REQUIRE(!failed.load());
    CHECK(eng.fair_trace().size() == 300);
    CHECK_PACED(live.total_volume > 0, tptest::kept_pace({&maker_pace, &taker_pace}),   // the race actually traded
                "the maker and the taker did not get to act in time");
    CHECK(!tape.events.empty());

    // The acceptance gate: the recorded tape re-feeds MatchCore bit-identically.
    tp::MatchLog replay_log;
    const tp::MatchResult replayed = tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
    CHECK(replayed.total_volume == live.total_volume);
    CHECK(replayed.final_fair == live.final_fair);
    CHECK(replayed.outcomes.size() == live.outcomes.size());
    for (std::size_t i = 0; i < live.outcomes.size(); ++i) {
        CHECK(replayed.outcomes[i].id == live.outcomes[i].id);
        CHECK(replayed.outcomes[i].pnl == live.outcomes[i].pnl);
    }
}

TEST_CASE("l2a: gateway rejects invalid messages without touching the tape") {
    tp::MatchConfig cfg = tp::default_config(9);
    tp::L2aConfig l2;
    l2.tick_interval_ns = 200'000;
    l2.num_ticks = 400;                      // ~80 ms: the bot may start late on a crowded machine
    l2.drain_ns = 2'000'000;
    const std::vector<std::string> names = {"only"};

    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<int> reject_reason{-1};
    std::thread bot([&] {
        auto c = tp::L2aClient::connect(eng.handles(0));
        if (!c.valid()) return;
        tp::OrderWire bad;
        bad.kind = 0;
        bad.qty = 0; // invalid: must be > 0
        bad.tag = 77;
        c.send(bad);
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            if (c.poll_ack(ak) && ak.kind == 1 && ak.tag == 77) reject_reason = ak.reason;
            if (c.poll_md(md) && md.kind == 2) break;
        }
        while (c.poll_ack(ak)) if (ak.kind == 1 && ak.tag == 77) reject_reason = ak.reason;
    });

    tp::MatchLog log;
    tp::L2aTape tape;
    eng.run(&log, &tape);
    bot.join();

    CHECK(reject_reason.load() == 2); // gateway-invalid
    for (const auto& e : tape.events) CHECK(e.is_tick); // nothing reached the core
}

// ---- bug-review 2026-12-21: adversarial input + STP reporting ----

TEST_CASE("core: adversarial px/qty/agent are rejected (no overflow, no OOB)") {
    tp::MatchConfig cfg = tp::default_config(1);
    tp::MatchCore core(cfg);
    core.init_agents(2);
    std::vector<tp::Trade> tr;
    std::vector<tp::RejectRecord> rj;
    // qty = INT64_MAX used to wrap the passes_limit sum (UB) and BYPASS the
    // position limit entirely; it must be a reason-2 reject before that sum.
    core.apply(tp::SeqMsg{1, 1, 0, false,
                          {tp::Side::Buy, tp::OrderType::Limit, 10'000, INT64_MAX}, 0},
               tr, rj);
    REQUIRE(rj.size() == 1);
    CHECK(rj[0].reason == 2);
    // Limit px outside [px_min, px_max]: px <= 0 would mint cash via fees on a
    // negative notional; huge px overflows notional/fees downstream.
    core.apply(tp::SeqMsg{2, 2, 0, false,
                          {tp::Side::Sell, tp::OrderType::Limit, 0, 5}, 0}, tr, rj);
    core.apply(tp::SeqMsg{3, 3, 0, false,
                          {tp::Side::Sell, tp::OrderType::Limit, 2'000'000, 5}, 0}, tr, rj);
    REQUIRE(rj.size() == 3);
    CHECK(rj[1].reason == 2);
    CHECK(rj[2].reason == 2);
    // Forged agent ids (the replay path feeds external tapes): ignored, no OOB.
    core.apply(tp::SeqMsg{4, 4, 99, false,
                          {tp::Side::Buy, tp::OrderType::Limit, 10'000, 1}, 0}, tr, rj);
    core.apply(tp::SeqMsg{5, 5, -1, true, tp::NewOrder{}, 7}, tr, rj);
    CHECK(rj.size() == 3);                     // nothing new, and no crash
    CHECK(core.book().snapshot().bids.empty()); // nothing ever rested
}

TEST_CASE("core: self-trade prevention reports the dropped resting order") {
    tp::MatchConfig cfg = tp::default_config(1);
    tp::MatchCore core(cfg);
    core.init_agents(1);
    std::vector<tp::Trade> tr;
    std::vector<tp::RejectRecord> rj;
    std::vector<tp::OrderId> stp;
    core.apply(tp::SeqMsg{1, 1, 0, false,
                          {tp::Side::Buy, tp::OrderType::Limit, 10'000, 5}, 0},
               tr, rj, &stp);
    CHECK(stp.empty());
    // Crossing its own bid: STP drops the resting order and reports its id —
    // no trade, exposure released, and the incoming sell rests.
    core.apply(tp::SeqMsg{2, 2, 0, false,
                          {tp::Side::Sell, tp::OrderType::Limit, 10'000, 5}, 0},
               tr, rj, &stp);
    REQUIRE(stp.size() == 1);
    CHECK(stp[0] == 1);                        // the first oid assigned
    CHECK(tr.empty());
    CHECK(core.state(0).open_buy == 0);
    CHECK(core.state(0).open_sell == 5);
    CHECK(core.book().snapshot().asks.size() == 1);
}

// ---- Watcher / matcher split (docs/l2a-watcher-design.md) ----

namespace {
struct Flood {
    bool valid = false; bool in_order = true; bool replay_ok = false; std::size_t msgs = 0; std::uint64_t stalls = 0;
    bool paced = false;   // both bots handled their ticks in time
};

// Two bots send `per_tick` messages each on every tick; returns what the tape says.
Flood flood(std::size_t stream_cap, int per_tick) {
    tp::MatchConfig cfg = tp::default_config(5);
    tp::L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 200;
    l2.drain_ns = 20'000'000;
    l2.stream_cap = stream_cap;
    const std::vector<std::string> names = {"a", "b"};
    tp::L2aEngine eng(cfg, l2, names);
    Flood out;
    out.valid = eng.valid();
    if (!out.valid) return out;
    std::vector<std::thread> bots;
    tptest::Pace pace[2] = {tptest::Pace(l2.tick_interval_ns), tptest::Pace(l2.tick_interval_ns)};
    for (int i = 0; i < 2; ++i) bots.emplace_back([&, i] {
        auto c = tp::L2aClient::connect(eng.handles(i));
        tp::MdWire md; tp::AckWire ak;
        std::uint64_t n = 0;
        for (;;) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            pace[i].saw(md.ts);
            for (int k = 0; k < per_tick; ++k)          // tag = this bot's own message number
                if (c.send(tp::OrderWire::market(tp::Side::Buy, 1, n + 1))) ++n;
            // never retry a full ring forever: on a slow machine (sanitizers, CI)
            // the match can end with the ring still full
        }
    });
    tp::MatchLog log; tp::L2aTape tape;
    eng.run(&log, &tape);
    for (auto& t : bots) t.join();
    std::int64_t ts = 0, seq = 0; std::uint64_t last[2] = {0, 0};
    for (const auto& e : tape.events) {
        if (e.ts < ts) out.in_order = false;             // one stream, never back in time
        ts = e.ts;
        if (e.is_tick) continue;
        ++out.msgs;
        if (e.msg.seq != ++seq) out.in_order = false;    // no gaps
        if (e.tag != ++last[e.msg.agent]) out.in_order = false;   // each bot's own messages, in order, none skipped
    }
    tp::MatchLog re;
    tp::l2a_replay(cfg, names, tape, &re);
    out.replay_ok = re.hash() == log.hash();
    out.stalls = eng.stream_stalls();
    out.paced = tptest::kept_pace({&pace[0], &pace[1]});
    return out;
}
} // namespace

TEST_CASE("l2a: orders and ticks form one stream in time order, with nothing skipped") {
    const Flood f = flood(1u << 16, 20);
    REQUIRE(f.valid);
    CHECK(f.in_order);
    CHECK(f.replay_ok);
    CHECK_PACED(f.msgs > 100, f.paced, "the two bots sent too little in time");
    CHECK(f.stalls == 0);
}

TEST_CASE("l2a: a full stream makes the watcher wait, not drop or reorder") {
    const Flood f = flood(2, 50);                        // room for two messages only
    REQUIRE(f.valid);
    CHECK(f.stalls > 0);
    CHECK(f.in_order);
    CHECK(f.replay_ok);
    CHECK_PACED(f.msgs > 0, f.paced, "the two bots sent nothing in time");
    CHECK(!flood(1000, 1).valid);                        // not a power of two: refused up front
}

// ---- L2 without a price on the feed (docs/l2-house-bots-design.md) ----

#include "tp/heap_ring.hpp"
#include "tp/l2_house.hpp"

namespace {

// Records everything the match says, with no clock and no threads.
struct Heard : tp::L2Sink {
    std::vector<std::pair<int, tp::AckWire>> acks;
    std::vector<tp::MdWire> mds;
    void ack(tp::AgentId to, const tp::AckWire& k) override { acks.emplace_back(to, k); }
    void md(const tp::MdWire& m) override { mds.push_back(m); }
};

// Feeds the given orders through the L2 match, one after another.
struct Played { tp::MatchResult res; tp::L2aTape tape; std::uint64_t hash = 0; Heard heard; };
void play(Played& out, const tp::MatchConfig& cfg, const std::vector<std::string>& names,
          const std::vector<std::pair<int, tp::OrderWire>>& orders) {
    tp::HeapRing<tp::Arrival> ring(64);
    auto in = ring.producer();
    std::int64_t ts = 1'000;
    for (const auto& [agent, w] : orders) {
        tp::Arrival a;
        a.kind = tp::Arrival::Kind::Order;
        a.agent = agent;
        a.ts = ts += 100;
        a.w = w;
        in.try_push(a);
    }
    tp::Arrival end;
    end.kind = tp::Arrival::Kind::End;
    end.ts = ts + 100;
    in.try_push(end);
    tp::L2Match match(cfg, names, out.heard);
    tp::MatchLog log;
    out.res = match.run(ring.consumer(), &log, &out.tape, false);
    out.hash = log.hash();
}

} // namespace

TEST_CASE("l2: an immediate-or-cancel order on the wire takes what it can and never rests") {
    tp::MatchConfig cfg = tp::default_config(3);
    const std::vector<std::string> names = {"taker", "maker"};
    Played m;
    play(m, cfg, names, {
        {1, tp::OrderWire::limit(tp::Side::Sell, 10'000, 4, 1)},
        {1, tp::OrderWire::limit(tp::Side::Sell, 10'001, 4, 2)},
        {0, tp::OrderWire::ioc(tp::Side::Buy, 10'000, 10, 3)},      // wants 10, only 4 are at its price
    });
    tp::Qty filled = 0;
    int accepts = 0, rejects = 0;
    for (const auto& [to, k] : m.heard.acks)
        if (to == 0) {
            accepts += k.kind == 0;
            rejects += k.kind == 1;
            if (k.kind == 2) { filled += k.qty; CHECK(k.px == 10'000); }
        }
    CHECK(accepts == 1);
    CHECK(rejects == 0);
    CHECK(filled == 4);
    // Replaying the tape: the 4 at 10,001 still rest, and nothing of the buyer's does.
    tp::MatchCore core(cfg);
    core.init_agents(2);
    std::vector<tp::Trade> tr;
    std::vector<tp::RejectRecord> rj;
    for (const auto& e : m.tape.events) core.apply(e.msg, tr, rj);
    const tp::BookSnapshot s = core.book().snapshot();
    CHECK(s.bids.empty());
    REQUIRE(s.asks.size() == 1);
    CHECK(s.asks[0].px == 10'001);
    CHECK(core.state(0).position == 4);

    // An order type that does not exist is still refused at the door.
    tp::OrderWire bad = tp::OrderWire::limit(tp::Side::Buy, 10'000, 1, 9);
    bad.type = 3;
    Played n;
    play(n, cfg, names, {{0, bad}});
    REQUIRE(n.heard.acks.size() == 1);
    CHECK(n.heard.acks[0].second.kind == 1);
    CHECK(n.heard.acks[0].second.reason == 2);
    CHECK(n.tape.events.empty());
}

TEST_CASE("l2: a seat may have its own position limit, and the replay honours it") {
    tp::MatchConfig cfg = tp::default_config(3);                    // players: 100
    cfg.seat_limits = {1'000};                                      // seat 0 is a house bot
    const std::vector<std::string> names = {"house", "player"};
    Played m;
    play(m, cfg, names, {
        {0, tp::OrderWire::limit(tp::Side::Buy, 9'000, 500, 1)},
        {1, tp::OrderWire::limit(tp::Side::Buy, 9'001, 500, 2)},
    });
    REQUIRE(m.heard.acks.size() == 2);
    CHECK(m.heard.acks[0].first == 0);
    CHECK(m.heard.acks[0].second.kind == 0);                        // accepted: its own limit is 1000
    CHECK(m.heard.acks[1].first == 1);
    CHECK(m.heard.acks[1].second.kind == 1);                        // refused: the match limit is 100
    CHECK(m.heard.acks[1].second.reason == 1);
    tp::MatchLog replay;
    tp::l2a_replay(cfg, names, m.tape, &replay);
    CHECK(replay.hash() == m.hash);
    tp::MatchConfig plain = cfg;
    plain.seat_limits.clear();
    tp::MatchLog other;
    tp::l2a_replay(plain, names, m.tape, &other);
    CHECK(other.hash() != m.hash);                                  // the limits are part of the match
}

TEST_CASE("l2a: the house bots join as programs, and the book follows the hidden price") {
    tp::MatchConfig cfg = tp::default_config(42);
    const std::vector<std::string> names = tp::seat_house_bots(cfg);
    const int n = static_cast<int>(names.size());
    tp::L2aConfig l2;
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = 600;
    l2.drain_ns = 10'000'000;
    tp::L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    std::atomic<int> clean{0};
    std::vector<std::thread> bots;
    std::vector<tp::L2HouseStats> stats(static_cast<std::size_t>(n));
    for (int s = 0; s < n; ++s)
        bots.emplace_back([&, s] {
            if (tp::run_house_seat<tp::L2aBot>(cfg, s, l2.tick_interval_ns,
                                               [&](tp::L2aBot& b) { return b.connect(eng.handles(s), s); },
                                               30'000'000'000LL, &stats[static_cast<std::size_t>(s)]))
                ++clean;
        });
    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    for (auto& t : bots) t.join();

    CHECK(clean.load() == n);                                       // every bot joined and was told End
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());

    // Nothing about the price is on the feed, yet the book finds it: about 39
    // ticks away on average here, against 160 without the informed traders.
    const double gap = tp::l2_book_gap(cfg, n, tape);
    const tp::L2HouseAudit seen = tp::l2_house_audit(cfg, n, tape);
    std::int64_t wanted = 0, late = 0, strays = 0;
    for (const tp::L2HouseStats& st : stats) { wanted += st.wanted; late += st.late; strays += st.strays; }
    std::printf("    [l2 house] %lld units traded; the middle of the book was %.0f ticks from the hidden price; "
                "%lld of %lld trader orders dropped as late, %lld arrived a tick late; "
                "the market maker never had more than %d orders resting\n",
                static_cast<long long>(live.total_volume), gap, static_cast<long long>(late),
                static_cast<long long>(wanted), static_cast<long long>(seen.stale), seen.mm_most);
    CHECK(gap >= 0);
    CHECK(seen.ticks == l2.num_ticks);
    CHECK(wanted > 0);
    // Whatever the machine was doing: the market maker does not pile up quotes.
    // (More than one ladder is possible only while answers it gave up on are
    // still on their way: `strays`.)
    CHECK(seen.mm_most <= seen.ladder * (strays > 0 ? 3 : 1));
    CHECK(seen.mm_at_end <= seen.ladder * (strays > 0 ? 3 : 1));
    // How much is traded, how close the book gets and how many orders cross a
    // tick all depend on the traders getting their orders out in time.
    if (tp::l2_house_kept_up(stats)) {
        CHECK(live.total_volume > 500);
        CHECK(gap < 110);
        CHECK(seen.stale * 20 <= seen.trader_orders);              // at most 1 in 20 crossed into the next tick
    } else {
        std::printf("    [l2 house] this machine was too busy to judge the timing; only the rest was checked\n");
    }
}
