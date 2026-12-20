#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "tp/types.hpp"
#include "tp/agent.hpp"
#include "tp/config.hpp"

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
