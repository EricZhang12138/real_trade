#include "tp_test.hpp"
#include "pace.hpp"
#include "tp/arrival_sorter.hpp"
#include "tp/l2_house.hpp"
#include "tp/l2b_engine.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

// Tier L2b over real localhost TCP. Testable claims: a match works end to end
// and its tape replays bit-identically; bad tokens are refused; floods are
// refused at the door and never reach the tape; messages are put back in arrival
// order; a slow player is cut off without holding up anyone else; everyone
// connected is told the match is over.

namespace {

// One of our own bots: the feed does not carry the fair price, so it follows
// it from the match seed.
class NetMaker : public tp::L2bBot {
public:
    explicit NetMaker(const tp::MatchConfig& cfg) : fair_(cfg) {}

protected:
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_tick(const tp::TickMd&) override {
        const tp::Price fair = fair_.next();
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        send_limit(tp::Side::Buy, fair - 2, 2, 1);
        send_limit(tp::Side::Sell, fair + 2, 2, 2);
    }

private:
    tp::FairFollower fair_;
    std::vector<tp::OrderId> live_;
};

class NetTaker : public tp::L2bBot {
protected:
    void on_tick(const tp::TickMd&) override {
        send_market(buy_ ? tp::Side::Buy : tp::Side::Sell, 1);
        buy_ = !buy_;
    }

private:
    bool buy_ = true;
};

tp::L2bConfig l2_cfg(std::uint16_t port, std::int64_t ticks, std::vector<std::uint64_t> tokens) {
    tp::L2bConfig l2;
    l2.order_port = port;
    l2.md_port = static_cast<std::uint16_t>(port + 1);
    l2.tokens = std::move(tokens);
    l2.tick_interval_ns = 500'000;
    l2.num_ticks = ticks;
    l2.drain_ns = 8'000'000;
    return l2;
}

// A bare connection that asks for the smallest receive buffer it can get.
int tiny_socket(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const int bytes = 2'048;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes));   // before connecting, or it is ignored
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
        tp::net::nodelay(fd);
        return fd;
    }
    ::close(fd);
    return -1;
}

// A bare session on such a connection.
int tiny_session(std::uint16_t port, int kind, int participant, std::uint64_t token) {
    const int fd = tiny_socket(port);
    if (fd < 0) return -1;
    tp::HelloWire h, yes{};
    h.kind = kind; h.participant = participant; h.token = token;
    if (tp::net::write_full(fd, &h, 64) && tp::net::read_full(fd, &yes, 64) && yes.kind == 2) return fd;
    ::close(fd);
    return -1;
}

// How many 64-byte records the system can take for such a connection while
// nobody reads from it: the far side's receive buffer, then our own send buffer.
// The sender sees a player fall behind only after that. Asking for a tiny
// receive buffer does not make it small. Sent one record at a time, which is
// what makes the system take the most: about 29,000 records on Linux and 7,400
// on a Mac. A match usually fills it sooner (Linux: about 18,000).
long system_holds(std::uint16_t port) {
#if defined(MSG_NOSIGNAL)
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;                               // macOS: nodelay() sets SO_NOSIGPIPE
#endif
    const int door = tp::net::listen_on(port);
    if (door < 0) return -1;
    const int far = tiny_socket(port);
    const int near = far < 0 ? -1 : ::accept(door, nullptr, nullptr);
    long records = -1;                                      // could not measure
    if (near >= 0) {
        tp::net::nodelay(near);                             // as the gateway's side of a session has
        ::fcntl(near, F_SETFL, ::fcntl(near, F_GETFL, 0) | O_NONBLOCK);
        const char rec[64] = {};
        long bytes = 0;
        for (int quiet = 0; quiet < 200;) {                 // 200 ms without taking a byte: it is full
            const ssize_t k = ::send(near, rec, 64, kFlags);
            if (k > 0) { bytes += k; quiet = 0; continue; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ++quiet;
        }
        records = bytes / 64;
        ::close(near);
    }
    if (far >= 0) ::close(far);
    ::close(door);
    return records;
}

} // namespace

TEST_CASE("l2b: a localhost match through the gateway replays bit-identically") {
    tp::MatchConfig cfg = tp::default_config(42);
    const std::vector<std::string> names = {"maker", "taker"};
    tp::L2bEngine eng(cfg, l2_cfg(27611, 400, {11, 22}), names);
    REQUIRE(eng.valid());
    REQUIRE(eng.start());

    std::atomic<bool> failed{false};
    std::thread maker([&] {
        NetMaker b(cfg);
        if (!b.connect("127.0.0.1", 27611, 27612, 0, 11)) { failed = true; return; }
        if (!b.run(5'000'000'000)) failed = true;   // must end with a clean End, not a timeout
    });
    std::thread taker([&] {
        NetTaker b;
        if (!b.connect("127.0.0.1", 27611, 27612, 1, 22)) { failed = true; return; }
        if (!b.run(5'000'000'000)) failed = true;
    });
    REQUIRE(eng.wait_ready(5'000));

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    maker.join();
    taker.join();

    REQUIRE(!failed.load());
    CHECK(live.total_volume > 0);          // real trades crossed the wire
    CHECK(!eng.cut_off(0) && !eng.cut_off(1));

    tp::MatchLog replay_log;
    const tp::MatchResult replayed = tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
    CHECK(replayed.total_volume == live.total_volume);
}

TEST_CASE("l2b: a wrong token is refused at hello; the right one is accepted") {
    tp::MatchConfig cfg = tp::default_config(7);
    tp::L2bEngine eng(cfg, l2_cfg(27621, 1, {777}), {"only"});
    REQUIRE(eng.start());

    tp::L2bClient bad = tp::L2bClient::connect("127.0.0.1", 27621, 27622, 0, 999);
    CHECK(!bad.valid());
    tp::L2bClient good = tp::L2bClient::connect("127.0.0.1", 27621, 27622, 0, 777);
    CHECK(good.valid());
    tp::L2bClient twice = tp::L2bClient::connect("127.0.0.1", 27621, 27622, 0, 777);
    CHECK(!twice.valid());                    // the seat is taken
    CHECK(!tp::L2bEngine(cfg, l2_cfg(27621, 1, {1, 2}), {"only"}).valid());   // one token per player
}

TEST_CASE("l2b: floods drop at the gateway with reason-3 acks, tape unaffected") {
    tp::MatchConfig cfg = tp::default_config(9);
    tp::L2bConfig l2 = l2_cfg(27631, 20, {5});
    l2.max_msgs_per_sec = 50;
    tp::L2bEngine eng(cfg, l2, {"spammer"});
    REQUIRE(eng.start());

    std::atomic<std::int64_t> rate_rejects{0};
    std::thread bot([&] {
        auto c = tp::L2bClient::connect("127.0.0.1", 27631, 27632, 0, 5);
        if (!c.valid()) return;
        for (int i = 0; i < 400; ++i) c.send(tp::OrderWire::cancel(1)); // harmless no-ops
        tp::MdWire md;
        tp::AckWire ak;
        for (;;) {
            while (c.poll_ack(ak))
                if (ak.kind == 1 && ak.reason == 3) ++rate_rejects;
            if (c.poll_md(md) && md.kind == 2) break;
            if (c.closed()) break;
        }
        while (c.poll_ack(ak))
            if (ak.kind == 1 && ak.reason == 3) ++rate_rejects;
    });
    REQUIRE(eng.wait_ready(5'000));

    tp::MatchLog log;
    tp::L2aTape tape;
    eng.run(&log, &tape);
    bot.join();

    const std::uint64_t dropped = eng.rate_dropped(0);
    CHECK(dropped > 0);                       // the limiter actually bit
    CHECK(rate_rejects.load() > 0);           // and the sender was told why
    std::uint64_t taped_msgs = 0;
    for (const auto& e : tape.events)
        if (!e.is_tick) ++taped_msgs;
    CHECK(taped_msgs + dropped <= 400);       // dropped messages never reach the tape
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, {"spammer"}, tape, &replay_log);
    CHECK(replay_log.hash() == log.hash());
}

// A participant that drops its sockets mid-match must not disturb anyone else:
// the survivor keeps trading, run() returns, and the tape of what actually
// happened still replays bit-identically. (Coming back mid-match is refused, not
// resumed: TODO item 1, L2b as a league needs a reconnect protocol.)
TEST_CASE("l2b: a participant dropping mid-match leaves the engine and its peer intact") {
    tp::MatchConfig cfg = tp::default_config(13);
    const std::vector<std::string> names = {"maker", "dropper"};
    tp::L2bEngine eng(cfg, l2_cfg(27641, 400, {11, 22}), names);
    REQUIRE(eng.start());

    std::atomic<bool> failed{false};
    std::thread maker([&] {
        NetMaker b(cfg);
        if (!b.connect("127.0.0.1", 27641, 27642, 0, 11)) { failed = true; return; }
        if (!b.run(5'000'000'000)) failed = true;
    });
    // Dropper: take against the maker until it really has traded a few times,
    // however slow this machine is, then let the client fall out of scope —
    // ~L2bClient closes both sockets ABRUPTLY, mid-match.
    std::atomic<int> fills{0};
    std::thread dropper([&] {
        tp::L2bClient c = tp::L2bClient::connect("127.0.0.1", 27641, 27642, 1, 22);
        if (!c.valid()) { failed = true; return; }
        tp::MdWire md;
        tp::AckWire ak;
        while (fills < 5) {
            while (c.poll_ack(ak)) if (ak.kind == 2) ++fills;
            if (!c.poll_md(md)) { if (c.closed()) break; continue; }
            if (md.kind == 2) break;                 // match ended before we dropped
            if (md.kind == 0) c.send(tp::OrderWire::market(tp::Side::Buy, 1, 100));
        }
    });
    REQUIRE(eng.wait_ready(5'000));

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult live = eng.run(&live_log, &tape);
    maker.join();
    dropper.join();                              // already gone mid-match

    REQUIRE(!failed.load());
    CHECK(fills.load() >= 5);                    // it traded before it left...
    CHECK(live.total_volume >= fills.load());
    CHECK(!eng.cut_off(1));                      // ...and left on its own, not because we cut it off
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash()); // the tape stays coherent across the drop
}

TEST_CASE("l2b: the sorter releases messages in arrival order, and only once nothing earlier can come") {
    tp::ArrivalSorter q;
    std::vector<std::int64_t> got;
    const auto out = [&](std::int64_t arrived, tp::Arrival&) { got.push_back(arrived); };
    const tp::Arrival x{};
    // Pass that started at 100: read in socket order, not arrival order.
    q.add(90, x); q.add(40, x); q.add(130, x); q.add(70, x);
    q.release(100, out);
    CHECK((got == std::vector<std::int64_t>{40, 70, 90}));   // 130 is newer than the pass: something at 120 may be unread
    q.add(120, x);
    q.release(200, out);
    CHECK((got == std::vector<std::int64_t>{40, 70, 90, 120, 130}));
    CHECK(q.late() == 0);
    q.add(50, x);                                            // older than what has already gone out
    q.release(300, out);
    CHECK(q.late() == 1);
    CHECK(q.held() == 0);
    // Equal times keep the order they were read in.
    std::vector<int> who;
    for (int i = 0; i < 5; ++i) { tp::Arrival a; a.agent = 4 - i; q.add(400, a); }
    q.release(400, [&](std::int64_t, tp::Arrival& a) { who.push_back(a.agent); });
    CHECK((who == std::vector<int>{4, 3, 2, 1, 0}));
}

TEST_CASE("l2b: every connected player is told the match is over, every time") {
    // The old gateway could shut down with End still unsent, leaving a player
    // waiting for its idle timeout.
    std::atomic<int> clean{0};
    std::chrono::steady_clock::duration slowest{};           // one match: from its start to its last bot being done
    for (int r = 0; r < 15; ++r) {
        tp::L2bConfig l2 = l2_cfg(static_cast<std::uint16_t>(27700 + 2 * r), 4, {1, 2, 3});
        l2.drain_ns = 0;                                     // stop right after the last tick: the hard case
        tp::L2bEngine eng(tp::default_config(3), l2, {"a", "b", "c"});
        REQUIRE(eng.start());
        std::vector<std::thread> bots;
        for (int i = 0; i < 3; ++i) bots.emplace_back([&, i] {
            NetTaker b;
            if (b.connect("127.0.0.1", l2.order_port, l2.md_port, i, static_cast<std::uint64_t>(i + 1)) &&
                b.run(10'000'000'000)) ++clean;
        });
        const bool ready = eng.wait_ready(5'000);
        const auto began = std::chrono::steady_clock::now();
        eng.run();
        eng.stop();
        for (auto& t : bots) t.join();
        slowest = std::max(slowest, std::chrono::steady_clock::now() - began);
        REQUIRE(ready);
    }
    CHECK(clean.load() == 45);
    // Nobody was told late, or sat out its 10 s idle timeout: a match is 2 ms of
    // ticks. Timed per match, because fifteen matches in a row take as long as
    // the machine makes them take (over 9 s under the thread checker on one
    // crowded core, with every bot told at once).
    CHECK(slowest < std::chrono::seconds(5));
}

TEST_CASE("l2b: a player who stops reading is cut off; the others are not held up") {
    tp::MatchConfig cfg = tp::default_config(17);
    tp::L2bConfig l2 = l2_cfg(27651, 400, {1, 2});
    l2.max_backlog = 4'096;
    const std::vector<std::string> names = {"maker", "asleep"};
    tp::L2bEngine eng(cfg, l2, names);
    REQUIRE(eng.start());
    std::atomic<bool> maker_ok{false};
    std::thread maker([&] {
        NetMaker b(cfg);
        maker_ok = b.connect("127.0.0.1", 27651, 27652, 0, 1) && b.run(10'000'000'000);
    });
    // Floods the exchange with orders and never reads an answer, so every answer
    // made for it piles up.
    std::thread asleep([&] {
        const int orders = tiny_session(27651, 0, 1, 2), feed = tiny_session(27652, 1, 1, 2);
        const tp::OrderWire w = tp::OrderWire::limit(tp::Side::Buy, 0, 1, 7);   // price 0: always refused
        if (orders >= 0 && feed >= 0) while (tp::net::write_full(orders, &w, 64)) {}
        if (orders >= 0) ::close(orders);
        if (feed >= 0) ::close(feed);
    });
    REQUIRE(eng.wait_ready(5'000));
    tp::MatchLog live;
    tp::L2aTape tape;
    eng.run(&live, &tape);
    const bool cut = eng.cut_off(1);
    long owed = static_cast<long>(eng.rate_dropped(1));      // answers made for the sleeper: one per order taken in
    eng.stop();                                              // also frees the flooder if it wasn't cut off
    maker.join();
    asleep.join();
    for (const tp::L2aTapeEvent& e : tape.events) if (!e.is_tick && e.msg.agent == 1) ++owed;
    // The sleeper counts as behind only once the system has taken all it will
    // for it, and that is a lot (system_holds). A machine too slow to get that
    // many answers out within the match has nothing to judge: say so instead.
    // Still connected with a quarter more than that owed to it: the rule is broken.
    const long holds = cut ? 0 : system_holds(27655);
    if (cut || holds < 0 || owed > holds + holds / 4 + static_cast<long>(l2.max_backlog / 64)) CHECK(cut);
    else std::printf("    [l2b cut-off] this machine was too slow to judge: %ld answers were made for the sleeper, "
                     "and the system can take up to about %ld before any count as a backlog\n", owed, holds);
    CHECK(!eng.cut_off(0));
    CHECK(maker_ok.load());
    tp::MatchLog again;
    tp::l2a_replay(cfg, names, tape, &again);
    CHECK(again.hash() == live.hash());
}

TEST_CASE("l2b: the tape is in time order and keeps each player's own order") {
    tp::MatchConfig cfg = tp::default_config(23);
    const std::vector<std::string> names = {"a", "b", "c"};
    const tp::L2bConfig l2 = l2_cfg(27661, 60, {1, 2, 3});
    tp::L2bEngine eng(cfg, l2, names);
    REQUIRE(eng.start());
    std::vector<std::thread> bots;
    std::vector<tptest::Pace> pace(3, tptest::Pace(l2.tick_interval_ns));
    for (int i = 0; i < 3; ++i) bots.emplace_back([&, i] {
        auto c = tp::L2bClient::connect("127.0.0.1", 27661, 27662, i, static_cast<std::uint64_t>(i + 1));
        tp::MdWire md; tp::AckWire ak;
        std::uint64_t n = 0;
        while (c.valid() && !c.closed()) {
            while (c.poll_ack(ak)) {}
            if (!c.poll_md(md)) continue;
            if (md.kind == 2) break;
            if (md.kind != 0) continue;
            pace[static_cast<std::size_t>(i)].saw(md.ts);
            for (int k = 0; k < 5; ++k) if (c.send(tp::OrderWire::market(tp::Side::Buy, 1, n + 1))) ++n;
        }
    });
    const bool ready = eng.wait_ready(5'000);
    tp::MatchLog log;
    tp::L2aTape tape;
    eng.run(&log, &tape);
    eng.stop();
    for (auto& t : bots) t.join();
    REQUIRE(ready);
    std::int64_t ts = 0;
    std::uint64_t last[3] = {0, 0, 0};
    int ticks = 0, msgs = 0;
    for (const auto& e : tape.events) {
        CHECK(e.ts >= ts);
        ts = e.ts;
        if (e.is_tick) { ++ticks; continue; }
        ++msgs;
        CHECK(e.tag == ++last[e.msg.agent]);
    }
    CHECK(ticks == 60);
    CHECK_PACED(msgs > 100, tptest::kept_pace({&pace[0], &pace[1], &pace[2]}), "the three bots sent too little in time");
}

TEST_CASE("l2b: the house bots join over the network like everyone else") {
    tp::MatchConfig cfg = tp::default_config(42);
    const std::vector<std::string> names = tp::seat_house_bots(cfg);
    const int n = static_cast<int>(names.size());
    std::vector<std::uint64_t> tokens;
    for (int i = 0; i < n; ++i) tokens.push_back(500 + static_cast<std::uint64_t>(i));
    tp::L2bConfig l2 = l2_cfg(27671, 600, tokens);
    tp::L2bEngine eng(cfg, l2, names);
    REQUIRE(eng.start());

    std::atomic<int> clean{0};
    std::vector<std::thread> bots;
    std::vector<tp::L2HouseStats> stats(static_cast<std::size_t>(n));
    for (int s = 0; s < n; ++s)
        bots.emplace_back([&, s] {
            const auto join = [&](tp::L2bBot& b) {
                return b.connect("127.0.0.1", l2.order_port, l2.md_port, s, l2.tokens[static_cast<std::size_t>(s)]);
            };
            if (tp::run_house_seat<tp::L2bBot>(cfg, s, l2.tick_interval_ns, join, 30'000'000'000LL,
                                               &stats[static_cast<std::size_t>(s)]))
                ++clean;
        });
    const bool ready = eng.wait_ready(20'000);
    tp::MatchLog live_log;
    tp::L2aTape tape;
    tp::MatchResult live;
    if (ready) live = eng.run(&live_log, &tape);
    eng.stop();
    for (auto& t : bots) t.join();
    REQUIRE(ready);

    CHECK(clean.load() == n);
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
    const double gap = tp::l2_book_gap(cfg, n, tape);
    const tp::L2HouseAudit seen = tp::l2_house_audit(cfg, n, tape);
    std::int64_t wanted = 0, late = 0, strays = 0;
    for (const tp::L2HouseStats& st : stats) { wanted += st.wanted; late += st.late; strays += st.strays; }
    std::printf("    [l2 house, tcp] %lld units traded; the middle of the book was %.0f ticks from the hidden price; "
                "%lld of %lld trader orders dropped as late, %lld arrived a tick late; "
                "the market maker never had more than %d orders resting\n",
                static_cast<long long>(live.total_volume), gap, static_cast<long long>(late),
                static_cast<long long>(wanted), static_cast<long long>(seen.stale), seen.mm_most);
    CHECK(gap >= 0);
    CHECK(wanted > 0);
    for (int s = 0; s < n; ++s) CHECK(!eng.cut_off(s));
    CHECK(seen.mm_most <= seen.ladder * (strays > 0 ? 3 : 1));     // see the L2a twin of this test
    CHECK(seen.mm_at_end <= seen.ladder * (strays > 0 ? 3 : 1));
    // How much is traded, how close the book gets and how many orders cross a
    // tick all depend on the traders getting their orders out in time.
    if (tp::l2_house_kept_up(stats)) {
        CHECK(live.total_volume > 500);
        CHECK(gap < 110);
        CHECK(seen.stale * 10 <= seen.trader_orders);              // the network adds its own delay: 1 in 10
    } else {
        std::printf("    [l2 house, tcp] this machine was too busy to judge the timing; only the rest was checked\n");
    }
}
