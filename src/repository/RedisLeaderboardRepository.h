#pragma once

#include "ILeaderboardRepository.h"
#include "cache/RedisConnection.h"
#include <cstdint>
#include <string>

class RedisLeaderboardRepository : public ILeaderboardRepository
{
public:
    // Borrows a thread-exclusive connection. Override prefix only for isolated
    // namespaces; default keys remain gl:leaderboard:<seasonId>:rank/version.
    explicit RedisLeaderboardRepository(RedisConnection& connection,
                                        const std::string& keyPrefix = "gl:leaderboard");

    ProjectionResult updateRanking(
        int seasonId,
        int uid,
        std::int64_t encodedScore,
        int matchSequence
    ) override;

private:
    RedisConnection& connection_;
    std::string keyPrefix_;
};
