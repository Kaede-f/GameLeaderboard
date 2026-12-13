#pragma once

#include <cstdint>

enum class ProjectionResult {
    Applied,
    Ignored
};

class ILeaderboardRepository {
public:
    virtual ~ILeaderboardRepository() = default;

    // Positive season/sequence, nine-digit UID, valid GL-003 encoded score.
    // Applied only for a strictly newer version; duplicate/stale input is Ignored.
    // Validation, Redis command and transport errors propagate as exceptions.
    virtual ProjectionResult updateRanking(
        int seasonId,
        int uid,
        std::int64_t encodedScore,
        int matchSequence
    ) = 0;
};
