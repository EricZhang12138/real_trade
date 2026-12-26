#include "tp/config.hpp"
#include <random>

namespace tp {

// The default house market: one market maker, three noise traders and two
// informed traders. Only the informed traders trade on the fair price; their
// buying and selling is how it reaches the book (docs/hidden-price-design.md).
std::uint64_t fresh_seed() {
    std::random_device os;   // the operating system's random source, on Linux and on the Mac
    const std::uint64_t hi = os(), lo = os();
    return ((hi << 32) | (lo & 0xFFFFFFFFu)) >> 2;
}

MatchConfig default_config(std::uint64_t seed) {
    // Room for the market maker and the informed traders to follow the price
    // across the whole band: (fmax - mu) / inventory_skew = 500 units, doubled.
    constexpr Qty kHouseLimit = 1000;

    MatchConfig c;
    c.seed = seed;

    BotSpec mm;
    mm.kind = BotSpec::Kind::Quoter;
    mm.name = "house-mm";
    mm.quote_size = 5;
    mm.half_spread = 30;
    mm.inventory_skew = 4;
    mm.levels = 3;
    mm.position_limit = kHouseLimit;
    c.bots.push_back(mm);

    for (int i = 0; i < 3; ++i) {
        BotSpec nz;
        nz.kind = BotSpec::Kind::Noise;
        nz.name = "noise-" + std::to_string(i);
        nz.arrival_pct = 50;
        nz.max_order_size = 5;
        c.bots.push_back(nz);
    }

    for (int i = 0; i < 2; ++i) {
        BotSpec in;
        in.kind = BotSpec::Kind::Informed;
        in.name = "informed-" + std::to_string(i);
        in.arrival_pct = 80;
        in.max_order_size = 5;
        in.edge = 10;
        in.position_limit = kHouseLimit;
        c.bots.push_back(in);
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
    cfg.data_level     = static_cast<int>(clamp_i(cfg.data_level, 1, 3));
}

} // namespace tp
