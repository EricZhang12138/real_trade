// Phase E acceptance harness: the L2a race, but the snipers come in over TCP.
//
//   serve  — runs the engine on this box, plus our own quoter, which connects
//            over TCP like everyone else. Waits for the snipers, runs the match, prints the
//            same attempts/wins/tick-to-trade table as l2a_race, verifies the
//            tape replays bit-identically.
//   client — runs one sniper that connects to a serve instance. Run it on the
//            same box (loopback) and on a remote one: the wire IS the edge.
//
// Usage:
//   l2b_race serve  [--ticks N] [--interval-ns N] [--seed S] [--snipers K]
//                   [--order-port P] [--md-port P] [--quoter-delay-ns N]
//                   [--cores receiver,matcher,sender,quoter]
//                   [--data-level 1|2|3]   what of the book is on the feed (default 2)
//   l2b_race client <host> <participant> [--delay-ns N] [--core C] [--seed S]
//                   [--order-port P] [--md-port P] [--token T]
//
// Default tokens are 1000+participant on both sides, so a demo needs no setup.
//
// The fair price is not on the feed. The quoter and the snipers are our own
// informed bots: they are given the match seed (--seed, the same on both sides)
// and follow the price themselves (FairFollower).

#include "tp/l2b_engine.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"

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

// Same reference bots as l2a_race, over TCP.
class Quoter : public tp::L2bBot {
public:
    Quoter(const tp::MatchConfig& cfg, std::int64_t delay_ns) : fair_(cfg), delay_(delay_ns) {}

protected:
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_tick(const tp::TickMd&) override {
        const tp::Price fair = fair_.next();
        if (delay_ > 0) busy_wait_ns(delay_);
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        send_limit(tp::Side::Buy, fair - 1, 1);
        send_limit(tp::Side::Sell, fair + 1, 1);
    }

private:
    tp::FairFollower fair_;
    std::int64_t delay_;
    std::vector<tp::OrderId> live_;
};

class Sniper : public tp::L2bBot {
public:
    Sniper(const tp::MatchConfig& cfg, std::int64_t delay_ns) : fair_(cfg), delay_(delay_ns) {}

protected:
    void on_tick(const tp::TickMd& t) override {
        const tp::Price fair = fair_.next();
        if (delay_ > 0) busy_wait_ns(delay_);
        if (t.ask_px > 0 && t.ask_px < fair) send_market(tp::Side::Buy, t.ask_qty);
        if (t.bid_px > 0 && t.bid_px > fair) send_market(tp::Side::Sell, t.bid_qty);
    }
    void on_fill(const tp::FillMd&) override { ++fills_; }
    void on_end() override { std::printf("sniper done: %" PRId64 " fills\n", fills_); }

private:
    tp::FairFollower fair_;
    std::int64_t delay_;
    std::int64_t fills_ = 0;
};

std::int64_t pct(std::vector<std::int64_t>& v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(q * (v.size() - 1))];
}

int serve(int argc, char** argv) {
    const std::int64_t ticks = std::max<std::int64_t>(1, arg_i64(argc, argv, "--ticks", 2'000));
    const std::int64_t interval = arg_i64(argc, argv, "--interval-ns", 1'000'000);
    const std::uint64_t seed = static_cast<std::uint64_t>(arg_i64(argc, argv, "--seed", 42));
    const int snipers = static_cast<int>(arg_i64(argc, argv, "--snipers", 2));
    const std::int64_t d_quoter = arg_i64(argc, argv, "--quoter-delay-ns", 100'000);
    const int n = snipers + 1;

    tp::MatchConfig cfg = tp::default_config(seed);
    cfg.position_limit = 1'000'000;
    cfg.data_level = static_cast<int>(tp::clamp_i(arg_i64(argc, argv, "--data-level", cfg.data_level), 1, 3));
    int cores[4] = {-1, -1, -1, -1};
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--cores") == 0)
            std::sscanf(argv[i + 1], "%d,%d,%d,%d", &cores[0], &cores[1], &cores[2], &cores[3]);

    tp::L2bConfig l2;
    l2.tick_interval_ns = interval;
    l2.num_ticks = ticks;
    l2.drain_ns = 20'000'000;
    l2.order_port = static_cast<std::uint16_t>(arg_i64(argc, argv, "--order-port", 27601));
    l2.md_port = static_cast<std::uint16_t>(arg_i64(argc, argv, "--md-port", 27602));
    l2.receive_core = cores[0];
    l2.send_core = cores[2];
    for (int i = 0; i < n; ++i) l2.tokens.push_back(1000 + static_cast<std::uint64_t>(i));
    std::vector<std::string> names = {"quoter"};
    for (int i = 1; i < n; ++i) names.push_back("net-" + std::to_string(i));

    tp::L2bEngine eng(cfg, l2, names);
    if (!eng.start()) { std::fprintf(stderr, "could not listen on %u/%u\n", l2.order_port, l2.md_port); return 1; }
    std::thread quoter([&] {
        if (cores[3] >= 0) tp::pin_this_thread(cores[3]);
        Quoter q(cfg, d_quoter);
        if (q.connect("127.0.0.1", l2.order_port, l2.md_port, 0, l2.tokens[0])) q.run();
    });

    std::printf("waiting for %d sniper(s) on ports %u/%u (participants 1..%d)...\n",
                snipers, l2.order_port, l2.md_port, n - 1);
    std::fflush(stdout);
    if (!eng.wait_ready(120'000)) {
        std::fprintf(stderr, "clients never connected\n");
        eng.stop();                 // closes the quoter's connection, so its run() returns
        quoter.join();
        return 1;
    }
    std::printf("all connected — running %" PRId64 " ticks x %" PRId64 " ns\n", ticks, interval);
    std::fflush(stdout);

    if (cores[1] >= 0) tp::pin_this_thread(cores[1]);
    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult res = eng.run(&live_log, &tape);
    eng.stop();
    quoter.join();

    // Instrumented tape re-run: attribute post-tick market orders per agent.
    struct St { std::int64_t attempts = 0, wins = 0; std::vector<std::int64_t> t2t; };
    std::vector<St> stats(static_cast<std::size_t>(n));
    {
        tp::MatchCore core(cfg);
        core.init_agents(n);
        std::int64_t last_tick = -1;
        std::vector<tp::Trade> tr;
        std::vector<tp::RejectRecord> rj;
        for (const tp::L2aTapeEvent& e : tape.events) {
            if (e.is_tick) { core.set_fair(e.fair); last_tick = e.ts; continue; }
            tr.clear(); rj.clear();
            core.apply(e.msg, tr, rj);
            if (!e.msg.is_cancel && e.msg.order.type == tp::OrderType::Market && last_tick >= 0) {
                St& s = stats[static_cast<std::size_t>(e.msg.agent)];
                ++s.attempts;
                s.t2t.push_back(e.msg.ts - last_tick);
                if (!tr.empty()) ++s.wins;
            }
        }
    }

    std::printf("\n%-10s %9s %7s %14s %14s %14s\n", "agent", "attempts", "wins",
                "t2t p50 ns", "t2t p99 ns", "pnl");
    for (int a = 1; a < n; ++a) {
        tp::Cash pnl = 0;
        for (const auto& o : res.outcomes) if (o.id == a) pnl = o.pnl;
        St& s = stats[static_cast<std::size_t>(a)];
        std::printf("%-10s %9" PRId64 " %7" PRId64 " %14" PRId64 " %14" PRId64 " %14" PRId64 "\n",
                    names[static_cast<std::size_t>(a)].c_str(), s.attempts, s.wins,
                    pct(s.t2t, 0.5), pct(s.t2t, 0.99), pnl);
    }
    for (const auto& o : res.outcomes)
        if (o.id == 0) std::printf("%-10s  (maker vol %" PRId64 ")%36s%14" PRId64 "\n",
                                   "quoter", o.maker_volume, "", o.pnl);

    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    const bool ok = replay_log.hash() == live_log.hash();
    std::printf("\ntape: %zu events · replay %s · %" PRIu64 " messages read too late to sort\n",
                tape.events.size(), ok ? "IDENTICAL" : "MISMATCH", eng.late());
    for (int a = 0; a < n; ++a)
        if (eng.cut_off(a)) std::printf("%s was cut off for falling behind\n", names[static_cast<std::size_t>(a)].c_str());
    return ok ? 0 : 1;
}

int client(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: l2b_race client <host> <participant> ...\n"); return 1; }
    const char* host = argv[2];
    const int p = std::atoi(argv[3]);
    const std::int64_t delay = arg_i64(argc, argv, "--delay-ns", 0);
    const int core = static_cast<int>(arg_i64(argc, argv, "--core", -1));
    const auto oport = static_cast<std::uint16_t>(arg_i64(argc, argv, "--order-port", 27601));
    const auto mport = static_cast<std::uint16_t>(arg_i64(argc, argv, "--md-port", 27602));
    const auto token = static_cast<std::uint64_t>(arg_i64(argc, argv, "--token", 1000 + p));
    // The match seed, as given to serve: it is what lets this bot follow the price.
    const auto seed = static_cast<std::uint64_t>(arg_i64(argc, argv, "--seed", 42));

    if (core >= 0) tp::pin_this_thread(core);
    Sniper s(tp::default_config(seed), delay);
    if (!s.connect(host, oport, mport, p, token)) {
        std::fprintf(stderr, "connect/auth failed (%s:%u participant %d)\n", host, oport, p);
        return 1;
    }
    std::printf("connected as participant %d — racing\n", p);
    return s.run(300'000'000'000LL) ? 0 : 2;   // 5 min liveness escape
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "serve") == 0) return serve(argc, argv);
    if (argc >= 2 && std::strcmp(argv[1], "client") == 0) return client(argc, argv);
    std::fprintf(stderr, "usage: l2b_race serve|client ...\n");
    return 1;
}
