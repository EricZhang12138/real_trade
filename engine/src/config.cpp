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

void clamp_config(MatchConfig& cfg) {
    // Defensive: fee_bps and position_limit are Python-mutable and not covered
    // by the px/qty reject bounds; clamp them so an adversarial/typo'd value
    // can't overflow a signed int64 outcome path (UB). In-range values pass
    // through unchanged, so this never alters an honest match.
    cfg.maker_fee_bps  = clamp_i(cfg.maker_fee_bps, 0, kMaxFeeBps);
    cfg.taker_fee_bps  = clamp_i(cfg.taker_fee_bps, 0, kMaxFeeBps);
    cfg.position_limit = clamp_i(cfg.position_limit, 0, kMaxPositionLimit);
}

} // namespace tp
