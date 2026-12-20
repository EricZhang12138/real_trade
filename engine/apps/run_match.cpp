#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include "tp/bots.hpp"
#include "tp/engine.hpp"
#include "tp/log.hpp"

static const char* kEngineVersion = "tp-engine-0.1.0";

int main(int argc, char** argv) {
    std::uint64_t seed = 1;
    std::int64_t  steps = 0;        // 0 => use config default
    std::string   out;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seed" && i + 1 < argc)       seed = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--steps" && i + 1 < argc) steps = std::strtoll(argv[++i], nullptr, 10);
        else if (a == "--out" && i + 1 < argc)   out = argv[++i];
        else {
            std::fprintf(stderr, "usage: run_match [--seed N] [--steps N] [--out file.jsonl]\n");
            return 2;
        }
    }

    tp::MatchConfig cfg = tp::default_config(seed);
    if (steps > 0) cfg.num_steps = steps;

    auto [agents, names] = tp::make_house_agents(cfg);
    tp::Engine engine(cfg, std::move(agents), std::move(names));

    tp::MatchLog log(!out.empty());
    tp::MatchResult res = engine.run(&log);

    std::printf("seed=%llu steps=%lld final_fair=%lld volume=%lld log_hash=%llu\n",
                (unsigned long long)cfg.seed, (long long)cfg.num_steps,
                (long long)res.final_fair, (long long)res.total_volume,
                (unsigned long long)res.log_hash);
    std::printf("%-4s %-12s %8s %12s %12s\n", "rank", "name", "pos", "cash", "pnl");
    for (const auto& o : res.outcomes)
        std::printf("%-4d %-12s %8lld %12lld %12lld\n", o.rank, o.name.c_str(),
                    (long long)o.position, (long long)o.cash, (long long)o.pnl);

    if (!out.empty()) {
        std::ofstream f(out);
        f << log.to_jsonl(cfg, kEngineVersion, res);
        std::printf("wrote %s\n", out.c_str());
    }
    return 0;
}
