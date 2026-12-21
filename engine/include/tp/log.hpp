#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "tp/types.hpp"
#include "tp/agent.hpp"
#include "tp/config.hpp"
#include "tp/match_core.hpp"   // SeqMsg (the L2a apply record carries one)

namespace tp {

// Canonical match log. Each step is serialized to a deterministic, integers-
// only JSON record with a fixed field order; the running FNV-1a over those
// record bytes is the match's replay fingerprint (stored in the header). The
// same records double as the downloadable research dataset.
class MatchLog {
public:
    explicit MatchLog(bool keep_records = false) : keep_(keep_records) {}

    void record_step(std::int64_t step, Price fair, const BookSnapshot& book,
                      const std::vector<Trade>& trades, const std::vector<RejectRecord>& rejects);
    void record_result(const MatchResult& result);

    // --- Tier L1 (virtual-time) records. A distinct schema from record_step, so
    // the L0 golden hash is never affected. A tick carries the fair + book; an
    // apply carries one sequenced message and whatever it matched/rejected. ---
    void record_l1_tick(std::int64_t ts, Price fair, const BookSnapshot& book);
    void record_l1_apply(std::int64_t ts, Seq seq, AgentId agent, bool is_cancel,
                         Price px, Qty qty,
                         const std::vector<Trade>& trades, const std::vector<RejectRecord>& rejects);

    // --- Tier L2a (real-time) records. Distinct keys again ("t2"/"a2"), and —
    // unlike L1, which replays from its seed — the apply record carries the
    // FULL message (side/type/px/qty/cancel id), because the tape is the only
    // way to reproduce an L2a match (tiers design section 8). ---
    void record_l2a_tick(std::int64_t ts, Price fair, const BookSnapshot& book);
    void record_l2a_apply(const SeqMsg& m,
                          const std::vector<Trade>& trades, const std::vector<RejectRecord>& rejects);

    std::uint64_t hash() const { return h_; }

    // Full JSONL (header + stored records). Requires keep_records == true.
    std::string to_jsonl(const MatchConfig& cfg, const std::string& engine_version,
                         const MatchResult& result) const;

private:
    void mix(std::string_view s);

    static constexpr std::uint64_t kOffset = 0xCBF29CE484222325ULL;
    std::uint64_t            h_ = kOffset;
    bool                     keep_;
    std::vector<std::string> records_;
};

} // namespace tp
