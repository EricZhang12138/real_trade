// D4/D5 acceptance harness: a slow quoter + two snipers race over real shm on
// pinned cores. Every market tick moves the fair (sigma >> spread), so the
// quoter's resting quotes go stale; both snipers fire at the stale side and
// the sequencer's receipt order decides who gets the qty.
//
// The fair price is not on the feed. These three are our own informed bots:
// they are given the match seed and follow the price themselves (FairFollower),
// which is how any house bot in L2 knows it. One sniper carries a
// declared delay — the acceptance gate is that the faster tick-to-trade wins
// the pick-offs, and that the recorded tape replays bit-identical.
//
// Each bot is a program of its own (apps/l2a_race_bot.cpp), started the way a
// player's bot is. With --fence it runs inside the fence, so the same race
// shows what the fence costs (docs/l2a-fence-design.md, D-F18).
//
// Usage: l2a_race [--ticks N] [--interval-ns N]
//                 [--seed S]             for a run that has to repeat; otherwise a fresh one is drawn
//                 [--quoter-delay-ns N] [--s1-delay-ns N] [--s2-delay-ns N]
//                 [--cores watcher,quoter,s1,s2[,matcher]]
//                 [--fence]              start the three bots inside the fence (Linux)
//                 [--data-level 1|2|3]   what of the book is on the feed (default 2);
//                                        1 is the feed these races were first measured on
//
// On the Orin Nano use --cores 0,1,2,3,4: the watcher (which decides arrival
// order) and the bots share the fast cluster 0; the matcher goes on cluster 1,
// where being slower cannot affect who was first.

#include "l2a_race_bot.hpp"
#include "tp/l2a_launch.hpp"
#include "tp/l2a_sdk.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <utility>
#include <unistd.h>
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
const char* arg_str(int argc, char** argv, const char* name, const char* dflt) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return dflt;
}

struct AgentStats {
    std::int64_t attempts = 0;  // market orders sent after a tick
    std::int64_t wins = 0;      // ...that actually traded
    tp::Qty qty = 0;
    std::vector<std::int64_t> t2t;  // tick-to-trade: receipt ts - tick ts
};

std::int64_t pct(std::vector<std::int64_t>& v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(q * (v.size() - 1))];
}

} // namespace

int main(int argc, char** argv) {
    const std::int64_t ticks =
        std::max<std::int64_t>(1, arg_i64(argc, argv, "--ticks", 2'000));
    const std::int64_t interval = arg_i64(argc, argv, "--interval-ns", 500'000);
    // Whoever has the seed can work out the hidden price, and a command line can
    // be read by every program on the machine. So a match draws its own seed
    // unless a run has to repeat; it is printed below, when the match is over.
    bool seed_given = false;
    for (int i = 1; i + 1 < argc; ++i) seed_given = seed_given || std::strcmp(argv[i], "--seed") == 0;
    const std::uint64_t seed = seed_given ? static_cast<std::uint64_t>(arg_i64(argc, argv, "--seed", 0)) : tp::fresh_seed();
    if (seed_given)
        std::fprintf(stderr, "note    : --seed is on the command line, where every program on this machine can read it\n");
    const std::int64_t d_quoter = arg_i64(argc, argv, "--quoter-delay-ns", 100'000);
    const std::int64_t d_s1 = arg_i64(argc, argv, "--s1-delay-ns", 0);
    const std::int64_t d_s2 = arg_i64(argc, argv, "--s2-delay-ns", 20'000);
    int cores[5] = {-1, -1, -1, -1, -1};
    if (const char* cs = arg_str(argc, argv, "--cores", nullptr)) {
        std::sscanf(cs, "%d,%d,%d,%d,%d", &cores[0], &cores[1], &cores[2], &cores[3], &cores[4]);
    }

    const bool fence = flag(argc, argv, "--fence");
    const tp::MatchConfig cfg = race_config(seed, static_cast<int>(tp::clamp_i(arg_i64(argc, argv, "--data-level", 2), 1, 3)));
    tp::L2aConfig l2;
    l2.tick_interval_ns = interval;
    l2.num_ticks = ticks;
    l2.drain_ns = 10'000'000;
    l2.watch_core = cores[0];
    const std::vector<std::string> names = {"quoter", "sniper-fast", "sniper-slow"};

    tp::L2aEngine eng(cfg, l2, names);
    if (!eng.valid()) {
        std::fprintf(stderr, "shm setup failed\n");
        return 1;
    }

    // The bots sit next to this program. Each is told what it is, and the
    // seed, through a pipe on its handle 5.
    std::string dir = argv[0];
    dir = dir.find('/') == std::string::npos ? "." : dir.substr(0, dir.rfind('/'));
    const std::int64_t delays[3] = {d_quoter, d_s1, d_s2};
    pid_t kids[3];
    for (int i = 0; i < 3; ++i) {
        int tell[2];
        if (::pipe(tell) != 0) return 1;
        tp::L2aLaunch how;
        how.program = dir + "/l2a_race_bot";
        how.handles = eng.handles(i);
        how.extra = tell[0];
        how.core = cores[i + 1];
        how.fence = fence;
        how.memory_bytes = fence ? std::size_t{64} << 20 : 0;
        kids[i] = tp::l2a_launch(how);
        ::close(tell[0]);
        const RaceBotSetup setup{seed, i != 0, cfg.data_level, delays[i]};
        if (kids[i] < 0 || ::write(tell[1], &setup, sizeof setup) != static_cast<ssize_t>(sizeof setup)) {
            std::fprintf(stderr, fence ? "could not start a bot inside the fence\n" : "could not start a bot\n");
            for (int k = 0; k < i; ++k) ::kill(kids[k], SIGKILL);      // ours: started above
            return 1;
        }
        ::close(tell[1]);
    }
    if (eng.wait_joined(10'000'000'000LL) != 3) {
        std::fprintf(stderr, "the bots never joined\n");
        for (pid_t k : kids) ::kill(k, SIGKILL);                        // ours
        return 1;
    }

    if (cores[4] >= 0) tp::pin_this_thread(cores[4]);
    tp::MatchLog live_log;
    tp::L2aTape tape;
    const tp::MatchResult res = eng.run(&live_log, &tape);
    for (pid_t k : kids) waitpid(k, nullptr, 0);      // each leaves when the feed says the match is over

    // Instrumented re-run of the tape: attribute each post-tick market order
    // to its agent and measure receipt-vs-tick latency.
    AgentStats stats[3];
    std::int64_t pairs = 0, misordered = 0;   // same tick, both snipers fired: was the first one first?
    {
        std::pair<int, std::uint64_t> first{0, 0};   // (agent, send time) of this tick's first sniper order
        tp::MatchCore core(cfg);
        core.init_agents(3);
        std::int64_t last_tick = -1;
        std::vector<tp::Trade> tr;
        std::vector<tp::RejectRecord> rj;
        for (const tp::L2aTapeEvent& e : tape.events) {
            if (e.is_tick) {
                core.set_fair(e.fair);
                last_tick = e.ts;
                first = {0, 0};
                continue;
            }
            if (!e.msg.is_cancel && e.msg.order.type == tp::OrderType::Market) {
                if (first.first == 0) first = {e.msg.agent, e.tag};
                else if (first.first > 0 && first.first != e.msg.agent) {
                    ++pairs;
                    if (e.tag < first.second) ++misordered;
                    first = {-1, ~0ULL};             // one pair per tick
                }
            }
            tr.clear();
            rj.clear();
            core.apply(e.msg, tr, rj);
            if (!e.msg.is_cancel && e.msg.order.type == tp::OrderType::Market && last_tick >= 0) {
                AgentStats& s = stats[e.msg.agent];
                ++s.attempts;
                s.t2t.push_back(e.msg.ts - last_tick);
                if (!tr.empty()) {
                    ++s.wins;
                    for (const tp::Trade& t : tr) s.qty += t.qty;
                }
            }
        }
    }

    std::printf("match       : %" PRId64 " ticks x %" PRId64 " ns, seed %" PRIu64 "\n",
                ticks, interval, seed);
    std::printf("delays (ns) : quoter %" PRId64 "  s1 %" PRId64 "  s2 %" PRId64 "\n",
                d_quoter, d_s1, d_s2);
    std::printf("bots        : three programs, %s\n", fence ? "inside the fence" : "not fenced");
    std::printf("volume      : %" PRId64 "\n\n", res.total_volume);
    std::printf("%-12s %9s %7s %7s %12s %12s %14s\n", "agent", "attempts", "wins",
                "qty", "t2t p50 ns", "t2t p99 ns", "pnl");
    for (int a = 1; a < 3; ++a) {  // snipers
        AgentStats& s = stats[a];
        tp::Cash pnl = 0;
        for (const auto& o : res.outcomes)
            if (o.id == a) pnl = o.pnl;
        std::printf("%-12s %9" PRId64 " %7" PRId64 " %7" PRId64 " %12" PRId64 " %12" PRId64
                    " %14" PRId64 "\n",
                    names[static_cast<std::size_t>(a)].c_str(), s.attempts, s.wins, s.qty,
                    pct(s.t2t, 0.5), pct(s.t2t, 0.99), pnl);
    }
    for (const auto& o : res.outcomes)
        if (o.id == 0)
            std::printf("%-12s %9s %7s %7" PRId64 " %12s %12s %14" PRId64 "\n", "quoter", "-",
                        "-", o.maker_volume, "-", "-", o.pnl);

    // Acceptance: the tape replays bit-identical.
    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    const bool replay_ok = replay_log.hash() == live_log.hash();
    std::printf("\ntape        : %zu events, hash %" PRIu64 ", replay %s\n", tape.events.size(),
                live_log.hash(), replay_ok ? "IDENTICAL" : "MISMATCH");

#if defined(__linux__)   // macOS gives each process its own view of the counter
    std::printf("order       : %" PRId64 " of %" PRId64 " same-tick sniper pairs applied in the wrong order\n",
                misordered, pairs);
#else
    (void)pairs; (void)misordered;
#endif
    std::printf("watcher     : %" PRIu64 " tied passes, %" PRIu64 " stalls\n", eng.tied_passes(),
                eng.stream_stalls());

    const bool faster_won = stats[1].wins > stats[2].wins;
    std::printf("race        : fast sniper wins %" PRId64 "/%" PRId64 " vs slow %" PRId64
                "/%" PRId64 " -> %s\n",
                stats[1].wins, stats[1].attempts, stats[2].wins, stats[2].attempts,
                faster_won ? "FASTER WINS" : "UNEXPECTED");
    // A full feed log drops what comes after, ticks included: the bots raced on less than the match.
    const bool feed_whole = eng.md_dropped() == 0;
    if (!feed_whole)
        std::printf("BROKEN      : the feed log filled up and %" PRIu64 " events were never published\n", eng.md_dropped());
    return (replay_ok && faster_won && feed_whole) ? 0 : 1;
}
