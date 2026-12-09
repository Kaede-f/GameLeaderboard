#pragma once

#include "model/PlayerSeasonStats.h"
#include <optional>

class IPlayerRepository
{
public:
    virtual std::optional<PlayerSeasonStats> getPlayerStats(int uid, int seasonId) = 0;

    // Current/locking read. Caller must use an active transaction on the same
    // connection for all related reads/writes; commit/rollback releases locks.
    // Missing => nullopt; database failures propagate. Not a consistent read.
    virtual std::optional<PlayerSeasonStats> getPlayerStatsForUpdate(int uid, int seasonId) = 0;

    virtual void insertPlayerStats(const PlayerSeasonStats& stats) = 0;

    virtual void updatePlayerStats(const PlayerSeasonStats& stats) = 0;

    virtual ~IPlayerRepository() = default;
};
