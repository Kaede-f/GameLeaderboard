#pragma once

#include <cstdint>

// Persisted values in seasons.status. Do not reorder or silently map unknown values.
enum class SeasonStatus : int
{
    Active = 0,
    Settling = 1,
    Archived = 2
};

struct Season
{
    int seasonId;
    std::int64_t startTime; // Unix seconds, from seasons.start_time.
    std::int64_t endTime;   // Unix seconds, from seasons.end_time.
    SeasonStatus status;
};
