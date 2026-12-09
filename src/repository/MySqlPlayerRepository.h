#pragma once

#include "MySqlConnection.h"
#include "IPlayerRepository.h"

class MySqlPlayerRepository : public IPlayerRepository
{
public:
    explicit MySqlPlayerRepository(MySqlConnection& db);

    std::optional<PlayerSeasonStats> getPlayerStats(int uid, int seasonId) override;

    // Requires an active transaction on db_; never starts/ends one here.
    std::optional<PlayerSeasonStats> getPlayerStatsForUpdate(int uid, int seasonId) override;

    void insertPlayerStats(const PlayerSeasonStats& stats) override;

    void updatePlayerStats(const PlayerSeasonStats& stats) override;

private:
    MySqlConnection& db_;
};
