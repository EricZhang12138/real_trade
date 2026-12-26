// A whole market on L2, with nobody told the price: the house bots (a market
// maker, noise traders, informed traders) join as programs, the way players
// do, and one example player quotes without knowing what the asset is worth.
//
//   l2_market           shared memory (L2a)
//   l2_market --tcp     over TCP on this machine (L2b)
//
// Options: [--ticks N] [--interval-ns N] [--seed S] [--no-informed] [--no-player]
//          [--order-port P] [--md-port P]
//          [--data-level 1|2|3]   how much of the book the feed carries: the best bid
//                                 and ask at ticks only, every price as it changes
//                                 (the default), or every order as it changes
//          [--max-msgs-per-sec N] the most messages one participant may send a second;
//                                 the rest wait in its own ring (shared memory) or
//                                 are refused (TCP). Default: no cap in shared
//                                 memory, 100000 over TCP
//
// Prints who earned what, how far the middle of the book was from the hidden
// price, and checks that the recording replays to the same match.

#include "tp/l2_house.hpp"
#include "tp/l2b_engine.hpp"
#include "tp/log.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

std::int64_t arg_i64(int argc, char** argv, const char* name, std::int64_t dflt) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return std::atoll(argv[i + 1]);
    return dflt;
}
bool flag(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return true;
    return false;
}

// What a player can do in L2 without being told the price: quote both sides of
// the middle of the book, leaning against its own inventory. It rests when the
// feed is quiet; a player racing for the front of the queue would not.
template <class Bot>
class ExamplePlayer : public Bot {
public:
    ExamplePlayer(tp::Price open, tp::Price half_spread, tp::Price skew, tp::Qty size)
        : mid_(open), hs_(half_spread), skew_(skew), size_(size) {}

protected:
    void on_tick(const tp::TickMd& t) override {
        // The top of the book includes its own quotes. Take the middle only when
        // someone else is at the top on both sides.
        const bool own_bid = t.bid_px == bid_px_ && bid_px_ != 0;
        const bool own_ask = t.ask_px == ask_px_ && ask_px_ != 0;
        if (t.bid_px > 0 && t.ask_px > 0 && !own_bid && !own_ask) mid_ = (t.bid_px + t.ask_px) / 2;
        for (tp::OrderId id : live_) this->send_cancel(id);
        live_.clear();
        const tp::Price ref = mid_ - skew_ * pos_;
        bid_px_ = ref - hs_;
        ask_px_ = ref + hs_;
        this->send_limit(tp::Side::Buy, bid_px_, size_);
        this->send_limit(tp::Side::Sell, ask_px_, size_);
    }
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_fill(const tp::FillMd& f) override { pos_ += f.side == tp::Side::Buy ? f.qty : -f.qty; }
    void on_idle() override { std::this_thread::sleep_for(std::chrono::microseconds(20)); }

private:
    tp::Price mid_, hs_, skew_;
    tp::Qty size_, pos_ = 0;
    tp::Price bid_px_ = 0, ask_px_ = 0;
    std::vector<tp::OrderId> live_;
};

} // namespace

int main(int argc, char** argv) {
    const bool tcp = flag(argc, argv, "--tcp");
    const std::int64_t ticks = std::max<std::int64_t>(1, arg_i64(argc, argv, "--ticks", 2'000));
    const std::int64_t interval = arg_i64(argc, argv, "--interval-ns", 1'000'000);
    // Whoever has the seed can work out the hidden price, and a command line can
    // be read by every program on the machine. So a match draws its own seed
    // unless a run has to repeat; it is printed below, when the match is over.
    bool seed_given = false;
    for (int i = 1; i + 1 < argc; ++i) seed_given = seed_given || std::strcmp(argv[i], "--seed") == 0;
    const std::uint64_t seed = seed_given ? static_cast<std::uint64_t>(arg_i64(argc, argv, "--seed", 0)) : tp::fresh_seed();
    if (seed_given)
        std::fprintf(stderr, "note    : --seed is on the command line, where every program on this machine can read it\n");

    tp::MatchConfig cfg = tp::default_config(seed);
    cfg.data_level = static_cast<int>(tp::clamp_i(arg_i64(argc, argv, "--data-level", cfg.data_level), 1, 3));
    const int msg_cap = static_cast<int>(tp::clamp_i(arg_i64(argc, argv, "--max-msgs-per-sec", 0), 0, 1'000'000'000));
    if (flag(argc, argv, "--no-informed"))
        std::erase_if(cfg.bots, [](const tp::BotSpec& b) { return b.kind == tp::BotSpec::Kind::Informed; });
    std::vector<std::string> names = tp::seat_house_bots(cfg);
    const int house = static_cast<int>(names.size());
    const bool with_player = !flag(argc, argv, "--no-player");
    if (with_player) names.push_back("player");
    const int n = static_cast<int>(names.size());

    tp::MatchLog live_log;
    tp::L2aTape tape;
    tp::MatchResult res;
    std::vector<std::thread> bots;
    std::vector<tp::L2HouseStats> stats(static_cast<std::size_t>(house));
    std::string broken;                              // why the match cannot be trusted, if it cannot

    if (!tcp) {
        tp::L2aConfig l2;
        l2.tick_interval_ns = interval;
        l2.num_ticks = ticks;
        l2.drain_ns = 10'000'000;
        // The feed is one log for the whole match: a tick and two or three
        // trades per tick here. Leave room for 16 events a tick. From data level
        // 2 the book's changes are on it too, about 15 more a tick (measured:
        // the market maker takes down and puts up six quotes whenever it
        // trades): room for 64.
        l2.md_capacity = std::max<std::size_t>(l2.md_capacity,
                                               static_cast<std::size_t>(ticks) * (cfg.data_level >= 2 ? 64 : 16));
        // With a message cap the log's size is not a guess: it is made as big as the cap allows it to get.
        l2.max_msgs_per_sec = msg_cap;
        l2.md_capacity = std::max(l2.md_capacity, l2.md_needed(n, cfg.data_level));
        tp::L2aEngine eng(cfg, l2, names);
        if (!eng.valid()) { std::fprintf(stderr, "shm setup failed\n"); return 1; }
        for (int s = 0; s < house; ++s)
            bots.emplace_back([&, s] {
                tp::run_house_seat<tp::L2aBot>(cfg, s, interval, [&](tp::L2aBot& b) { return b.connect(eng.handles(s), s); },
                                               0, &stats[static_cast<std::size_t>(s)]);
            });
        if (with_player)
            bots.emplace_back([&] {
                ExamplePlayer<tp::L2aBot> p(cfg.mu, 25, 4, 5);
                if (p.connect(eng.handles(house), house)) p.run();
            });
        res = eng.run(&live_log, &tape);
        for (auto& t : bots) t.join();
        if (eng.md_dropped() > 0)
            broken = "the feed log filled up and " + std::to_string(eng.md_dropped()) + " events were never published";
    } else {
        tp::L2bConfig l2;
        l2.tick_interval_ns = interval;
        l2.num_ticks = ticks;
        l2.drain_ns = 20'000'000;
        l2.order_port = static_cast<std::uint16_t>(arg_i64(argc, argv, "--order-port", 27641));
        l2.md_port = static_cast<std::uint16_t>(arg_i64(argc, argv, "--md-port", 27642));
        if (msg_cap > 0) l2.max_msgs_per_sec = msg_cap;
        for (int i = 0; i < n; ++i) l2.tokens.push_back(1000 + static_cast<std::uint64_t>(i));
        tp::L2bEngine eng(cfg, l2, names);
        if (!eng.start()) { std::fprintf(stderr, "could not listen on %u/%u\n", l2.order_port, l2.md_port); return 1; }
        const auto join = [&](tp::L2bBot& b, int seat) {
            return b.connect("127.0.0.1", l2.order_port, l2.md_port, seat, l2.tokens[static_cast<std::size_t>(seat)]);
        };
        for (int s = 0; s < house; ++s)
            bots.emplace_back([&, s] {
                tp::run_house_seat<tp::L2bBot>(cfg, s, interval, [&](tp::L2bBot& b) { return join(b, s); },
                                               0, &stats[static_cast<std::size_t>(s)]);
            });
        if (with_player)
            bots.emplace_back([&] {
                ExamplePlayer<tp::L2bBot> p(cfg.mu, 25, 4, 5);
                if (join(p, house)) p.run();
            });
        if (!eng.wait_ready(20'000)) {
            std::fprintf(stderr, "the bots never connected\n");
            eng.stop();
            for (auto& t : bots) t.join();
            return 1;
        }
        res = eng.run(&live_log, &tape);
        eng.stop();
        for (auto& t : bots) t.join();
        for (int s = 0; s < n; ++s)
            if (eng.cut_off(s)) broken = names[static_cast<std::size_t>(s)] + " fell behind the feed and was cut off";
    }

    std::int64_t orders = 0;
    for (const tp::L2aTapeEvent& e : tape.events) orders += !e.is_tick;
    std::printf("match   : %s, %" PRId64 " ticks x %" PRId64 " ns, seed %" PRIu64 ", data level %d\n",
                tcp ? "TCP on this machine (L2b)" : "shared memory (L2a)", ticks, interval, seed, cfg.data_level);
    std::printf("volume  : %" PRId64 " units in %" PRId64 " orders and cancels\n\n", res.total_volume, orders);
    std::printf("%-4s %-12s %8s %12s\n", "rank", "name", "position", "pnl");
    for (const auto& o : res.outcomes)
        std::printf("%-4d %-12s %8" PRId64 " %12" PRId64 "\n", o.rank, o.name.c_str(), o.position, o.pnl);

    const double gap = tp::l2_book_gap(cfg, n, tape);
    std::printf("\nbook    : its middle was %.0f ticks from the hidden price on average (the price ended at %" PRId64 ")\n",
                gap, res.final_fair);

    // A trader's order belongs to one tick. On a machine that cannot keep up,
    // the traders drop the ones they would have sent too late.
    std::int64_t wanted = 0, late = 0, strays = 0;
    for (const tp::L2HouseStats& st : stats) { wanted += st.wanted; late += st.late; strays += st.strays; }
    std::printf("timing  : the house traders sent %" PRId64 " of %" PRId64 " orders (%" PRId64
                " dropped: their tick was already over)%s\n",
                wanted - late, wanted, late, late * 5 > wanted ? "  <- this machine is not keeping up" : "");
    if (strays > 0)
        std::printf("          the market maker cancelled %" PRId64 " orders whose answers came too late\n", strays);

    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    const bool ok = replay_log.hash() == live_log.hash();
    std::printf("tape    : %zu events, replay %s\n", tape.events.size(), ok ? "IDENTICAL" : "MISMATCH");
    if (!broken.empty()) std::printf("BROKEN  : %s\n", broken.c_str());
    return ok && broken.empty() ? 0 : 1;
}
