#pragma once

#include <cstdint>

struct MatchSettlement
{
    std::int64_t matchId;
    int uid;
    int seasonId;
    int matchSequence;
    bool isWin;
    std::int64_t startTime;
    std::int64_t endTime;
    int scoreBefore;
    int scoreAfter;
};
