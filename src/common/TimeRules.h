#pragma once

#include <cstdint>

namespace TimeRules
{
inline constexpr std::int64_t MaxSeasonDurationSeconds = 31449600; // 364 days.
inline constexpr std::int64_t MaxMatchDurationSeconds = 86400;     // 24 hours.
inline constexpr int MaxRankingElapsedSeconds = 31536000;        // Existing 45-bit protocol.
static_assert(MaxSeasonDurationSeconds + MaxMatchDurationSeconds == MaxRankingElapsedSeconds);

// Short circuit checks make subtraction safe even at the int64_t endpoints.
inline bool validSeasonPeriod(std::int64_t start, std::int64_t end) noexcept
{
    return start > 0 && end > start && end - start <= MaxSeasonDurationSeconds;
}
} // namespace TimeRules
