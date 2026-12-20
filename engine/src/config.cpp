#include "tp/config.hpp"

namespace tp {

// The default house market: one quoting market maker + three noise traders.
MatchConfig default_config(std::uint64_t seed) {
    MatchConfig c;
    c.seed = seed;

    BotSpec mm;
    mm.kind = BotSpec::Kind::Quoter;
    mm.name = "house-mm";
    mm.quote_size = 5;
    mm.half_spread = 30;
    mm.inventory_skew = 1;
    c.bots.push_back(mm);

    for (int i = 0; i < 3; ++i) {
        BotSpec nz;
        nz.kind = BotSpec::Kind::Noise;
        nz.name = "noise-" + std::to_string(i);
        nz.arrival_pct = 50;
        nz.max_order_size = 5;
        c.bots.push_back(nz);
    }
    return c;
}

} // namespace tp
