#pragma once

#include "model/PlayerSeasonStats.h"
#include <optional>

class IPlayerRepository
{
public:
    virtual std::optional<PlayerSeasonStats> getPlayerStats(int uid, int seasonId) = 0;

    virtual void insertPlayerStats(const PlayerSeasonStats& stats) = 0;

    virtual void updatePlayerStats(const PlayerSeasonStats& stats) = 0;

    virtual ~IPlayerRepository() = default;
};