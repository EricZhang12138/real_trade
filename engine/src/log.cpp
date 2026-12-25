#include "tp/log.hpp"
#include <string>

namespace tp {

static void app_i(std::string& s, std::int64_t v) { s += std::to_string(v); }

void MatchLog::mix(std::string_view s) {
    for (unsigned char c : s) { h_ ^= c; h_ *= 0x100000001B3ULL; }
}

void MatchLog::record_step(std::int64_t step, Price fair, const BookSnapshot& book,
                           const std::vector<Trade>& trades,
                           const std::vector<RejectRecord>& rejects) {
    std::string r;
    r.reserve(128);
    r += "{\"t\":";     app_i(r, step);
    r += ",\"fair\":";  app_i(r, fair);
    r += ",\"b\":[";
    for (std::size_t i = 0; i < book.bids.size(); ++i) {
        if (i) r += ',';
        r += '['; app_i(r, book.bids[i].px); r += ','; app_i(r, book.bids[i].qty); r += ']';
    }
    r += "],\"a\":[";
    for (std::size_t i = 0; i < book.asks.size(); ++i) {
        if (i) r += ',';
        r += '['; app_i(r, book.asks[i].px); r += ','; app_i(r, book.asks[i].qty); r += ']';
    }
    r += "],\"x\":[";
    for (std::size_t i = 0; i < trades.size(); ++i) {
        const Trade& t = trades[i];
        if (i) r += ',';
        r += '['; app_i(r, t.seq); r += ','; app_i(r, t.px); r += ','; app_i(r, t.qty);
        r += ',';  app_i(r, t.buyer); r += ','; app_i(r, t.seller); r += ']';
    }
    r += "],\"r\":[";
    for (std::size_t i = 0; i < rejects.size(); ++i) {
        const RejectRecord& x = rejects[i];
        if (i) r += ',';
        r += '['; app_i(r, x.agent); r += ','; app_i(r, x.reason);
        r += ',';  app_i(r, static_cast<std::int64_t>(x.side));
        r += ',';  app_i(r, x.px); r += ','; app_i(r, x.qty); r += ']';
    }
    r += "]}";
    mix(r);
    if (keep_) records_.push_back(std::move(r));
}

void MatchLog::record_l1_tick(std::int64_t ts, Price fair, const BookSnapshot& book) {
    std::string r;
    r.reserve(96);
    r += "{\"k\":\"tk\",\"ts\":"; app_i(r, ts);
    r += ",\"fair\":";            app_i(r, fair);
    r += ",\"b\":[";
    for (std::size_t i = 0; i < book.bids.size(); ++i) {
        if (i) r += ',';
        r += '['; app_i(r, book.bids[i].px); r += ','; app_i(r, book.bids[i].qty); r += ']';
    }
    r += "],\"a\":[";
    for (std::size_t i = 0; i < book.asks.size(); ++i) {
        if (i) r += ',';
        r += '['; app_i(r, book.asks[i].px); r += ','; app_i(r, book.asks[i].qty); r += ']';
    }
    r += "]}";
    mix(r);
    if (keep_) records_.push_back(std::move(r));
}

void MatchLog::record_l1_apply(std::int64_t ts, Seq seq, AgentId agent, bool is_cancel,
                               Price px, Qty qty,
                               const std::vector<Trade>& trades,
                               const std::vector<RejectRecord>& rejects) {
    std::string r;
    r.reserve(128);
    r += "{\"k\":\"ap\",\"ts\":"; app_i(r, ts);
    r += ",\"sq\":"; app_i(r, seq);
    r += ",\"ag\":"; app_i(r, agent);
    r += ",\"op\":"; app_i(r, is_cancel ? 0 : 1);
    r += ",\"px\":"; app_i(r, px);
    r += ",\"q\":";  app_i(r, qty);
    r += ",\"x\":[";
    for (std::size_t i = 0; i < trades.size(); ++i) {
        const Trade& t = trades[i];
        if (i) r += ',';
        r += '['; app_i(r, t.seq); r += ','; app_i(r, t.px); r += ','; app_i(r, t.qty);
        r += ',';  app_i(r, t.buyer); r += ','; app_i(r, t.seller); r += ']';
    }
    r += "],\"r\":[";
    for (std::size_t i = 0; i < rejects.size(); ++i) {
        const RejectRecord& x = rejects[i];
        if (i) r += ',';
        r += '['; app_i(r, x.agent); r += ','; app_i(r, x.reason);
        r += ',';  app_i(r, static_cast<std::int64_t>(x.side));
        r += ',';  app_i(r, x.px); r += ','; app_i(r, x.qty); r += ']';
    }
    r += "]}";
    mix(r);
    if (keep_) records_.push_back(std::move(r));
}

void MatchLog::record_l2a_tick(std::int64_t ts, Price fair, const BookSnapshot& book) {
    std::string r;
    r.reserve(96);
    r += "{\"k\":\"t2\",\"ts\":"; app_i(r, ts);
    r += ",\"fair\":";            app_i(r, fair);
    r += ",\"b\":[";
    for (std::size_t i = 0; i < book.bids.size(); ++i) {
        if (i) r += ',';
        r += '['; app_i(r, book.bids[i].px); r += ','; app_i(r, book.bids[i].qty); r += ']';
    }
    r += "],\"a\":[";
    for (std::size_t i = 0; i < book.asks.size(); ++i) {
        if (i) r += ',';
        r += '['; app_i(r, book.asks[i].px); r += ','; app_i(r, book.asks[i].qty); r += ']';
    }
    r += "]}";
    mix(r);
    if (keep_) records_.push_back(std::move(r));
}

void MatchLog::record_l2a_apply(const SeqMsg& m,
                                const std::vector<Trade>& trades,
                                const std::vector<RejectRecord>& rejects) {
    std::string r;
    r.reserve(160);
    r += "{\"k\":\"a2\",\"ts\":"; app_i(r, m.ts);
    r += ",\"sq\":";  app_i(r, m.seq);
    r += ",\"ag\":";  app_i(r, m.agent);
    r += ",\"op\":";  app_i(r, m.is_cancel ? 0 : 1);
    r += ",\"sd\":";  app_i(r, static_cast<std::int64_t>(m.order.side));
    r += ",\"ot\":";  app_i(r, static_cast<std::int64_t>(m.order.type));
    r += ",\"px\":";  app_i(r, m.order.px);
    r += ",\"q\":";   app_i(r, m.order.qty);
    r += ",\"cid\":"; app_i(r, m.cancel_id);
    r += ",\"x\":[";
    for (std::size_t i = 0; i < trades.size(); ++i) {
        const Trade& t = trades[i];
        if (i) r += ',';
        r += '['; app_i(r, t.seq); r += ','; app_i(r, t.px); r += ','; app_i(r, t.qty);
        r += ',';  app_i(r, t.buyer); r += ','; app_i(r, t.seller); r += ']';
    }
    r += "],\"r\":[";
    for (std::size_t i = 0; i < rejects.size(); ++i) {
        const RejectRecord& x = rejects[i];
        if (i) r += ',';
        r += '['; app_i(r, x.agent); r += ','; app_i(r, x.reason);
        r += ',';  app_i(r, static_cast<std::int64_t>(x.side));
        r += ',';  app_i(r, x.px); r += ','; app_i(r, x.qty); r += ']';
    }
    r += "]}";
    mix(r);
    if (keep_) records_.push_back(std::move(r));
}

void MatchLog::record_result(const MatchResult& result) {
    std::string r = "{\"result\":[";
    for (std::size_t i = 0; i < result.outcomes.size(); ++i) {
        const AgentOutcome& o = result.outcomes[i];
        if (i) r += ',';
        r += '['; app_i(r, o.id); r += ','; app_i(r, o.position); r += ',';
        app_i(r, o.cash); r += ','; app_i(r, o.pnl); r += ','; app_i(r, o.rank); r += ']';
    }
    r += "],\"final_fair\":"; app_i(r, result.final_fair);
    r += ",\"volume\":";      app_i(r, result.total_volume);
    r += '}';
    mix(r);
    if (keep_) records_.push_back(std::move(r));
}

std::string MatchLog::to_jsonl(const MatchConfig& cfg, const std::string& engine_version,
                               const MatchResult& result) const {
    std::string out;
    out += "{\"engine\":\"" + engine_version + "\"";
    out += ",\"seed\":"      + std::to_string(cfg.seed);
    out += ",\"num_steps\":" + std::to_string(cfg.num_steps);
    out += ",\"mu\":"        + std::to_string(cfg.mu);
    out += ",\"position_limit\":" + std::to_string(cfg.position_limit);
    // What the players were shown of the book (the records below hold all of it
    // by price, whatever this is). Like the rest of this line, not hashed.
    out += ",\"data_level\":"   + std::to_string(clamp_i(cfg.data_level, 1, 3));
    out += ",\"final_fair\":"     + std::to_string(result.final_fair);
    out += ",\"log_hash\":"  + std::to_string(h_);
    out += "}\n";
    for (const auto& line : records_) { out += line; out += '\n'; }
    return out;
}

} // namespace tp
