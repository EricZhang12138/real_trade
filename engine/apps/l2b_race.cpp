// Phase E acceptance harness: the L2a race, but the snipers come in over TCP.
//
//   serve  — runs the engine + gateway on this box, with the quoter local
//            (shm). Waits for the remote snipers, runs the match, prints the
//            same attempts/wins/tick-to-trade table as l2a_race, verifies the
//            tape replays bit-identically.
//   client — runs one sniper that connects to a serve instance. Run it on the
//            same box (loopback) and on a remote one: the wire IS the edge.
//
// Usage:
//   l2b_race serve  [--ticks N] [--interval-ns N] [--seed S] [--snipers K]
//                   [--order-port P] [--md-port P] [--quoter-delay-ns N]
//   l2b_race client <host> <participant> [--delay-ns N] [--core C]
//                   [--order-port P] [--md-port P] [--token T]
//
// Default tokens are 1000+participant on both sides, so a demo needs no setup.

#include "tp/l2b_gateway.hpp"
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

// Same reference bots as l2a_race — the quoter on shm, the sniper over TCP.
class Quoter : public tp::L2aBot {
public:
    explicit Quoter(std::int64_t delay_ns) : delay_(delay_ns) {}

protected:
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_tick(const tp::TickMd& t) override {
        if (delay_ > 0) busy_wait_ns(delay_);
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        send_limit(tp::Side::Buy, t.fair - 1, 1);
        send_limit(tp::Side::Sell, t.fair + 1, 1);
    }

private:
    std::int64_t delay_;
    std::vector<tp::OrderId> live_;
};

class Sniper : public tp::L2bBot {
public:
    explicit Sniper(std::int64_t delay_ns) : delay_(delay_ns) {}

protected:
    void on_tick(const tp::TickMd& t) override {
        if (delay_ > 0) busy_wait_ns(delay_);
        if (t.ask_px > 0 && t.ask_px < t.fair) send_market(tp::Side::Buy, t.ask_qty);
        if (t.bid_px > 0 && t.bid_px > t.fair) send_market(tp::Side::Sell, t.bid_qty);
    }
    void on_fill(const tp::FillMd&) override { ++fills_; }
    void on_end() override { std::printf("sniper done: %" PRId64 " fills\n", fills_); }

private:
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
    tp::L2aConfig l2;
    l2.shm_prefix = "/tp_l2b";
    l2.tick_interval_ns = interval;
    l2.num_ticks = ticks;
    l2.drain_ns = 20'000'000;
    std::vector<std::string> names = {"quoter"};
    for (int i = 1; i < n; ++i) names.push_back("net-" + std::to_string(i));

    tp::L2aEngine eng(cfg, l2, names);
    if (!eng.valid()) { std::fprintf(stderr, "shm setup failed\n"); return 1; }

    tp::L2bConfig gw;
    gw.order_port = static_cast<std::uint16_t>(arg_i64(argc, argv, "--order-port", 47601));
    gw.md_port = static_cast<std::uint16_t>(arg_i64(argc, argv, "--md-port", 47602));
    for (int i = 0; i < n; ++i) gw.tokens.push_back(1000 + static_cast<std::uint64_t>(i));
    for (int i = 1; i < n; ++i) gw.bridge.push_back(i);   // quoter stays local/shm
    tp::L2bGateway gate(l2, gw, n);
    if (!gate.valid() || !gate.start()) { std::fprintf(stderr, "gateway failed\n"); return 1; }

    std::printf("waiting for %d sniper(s) on ports %u/%u (participants 1..%d)...\n",
                snipers, gw.order_port, gw.md_port, n - 1);
    std::fflush(stdout);
    if (!gate.wait_ready(120'000)) { std::fprintf(stderr, "clients never connected\n"); return 1; }

    // Spawn the local quoter only once everyone is here: before the match
    // there is no feed traffic, so an earlier spawn would need an unbounded
    // idle wait (and an early serve exit would terminate on the joinable
    // thread). In a live match ticks arrive every interval, so 10 s of silence
    // means the engine is gone — exit rather than spin forever.
    std::thread quoter([&] {
        Quoter q(d_quoter);
        if (q.connect(l2, 0)) q.run(10'000'000'000LL);
    });
    std::printf("all connected — running %" PRId64 " ticks x %" PRId64 " ns\n", ticks, interval);
    std::fflush(stdout);

    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult res = eng.run(&live_log, &tape);
    quoter.join();
    gate.stop();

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
    std::printf("\ntape: %zu events · replay %s · md dropped %" PRIu64 "\n",
                tape.events.size(), ok ? "IDENTICAL" : "MISMATCH", eng.md_dropped());
    return ok ? 0 : 1;
}

int client(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: l2b_race client <host> <participant> ...\n"); return 1; }
    const char* host = argv[2];
    const int p = std::atoi(argv[3]);
    const std::int64_t delay = arg_i64(argc, argv, "--delay-ns", 0);
    const int core = static_cast<int>(arg_i64(argc, argv, "--core", -1));
    const auto oport = static_cast<std::uint16_t>(arg_i64(argc, argv, "--order-port", 47601));
    const auto mport = static_cast<std::uint16_t>(arg_i64(argc, argv, "--md-port", 47602));
    const auto token = static_cast<std::uint64_t>(arg_i64(argc, argv, "--token", 1000 + p));

    if (core >= 0) tp::pin_this_thread(core);
    Sniper s(delay);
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
