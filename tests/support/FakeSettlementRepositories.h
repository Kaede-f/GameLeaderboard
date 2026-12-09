#pragma once

#include "repository/IPlayerRepository.h"
#include "repository/ISeasonRepository.h"

#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace settlement_test
{
using PlayerKey = std::pair<int, int>;

class FakePlayerRepository final : public IPlayerRepository
{
  public:
    enum class UpdateFailure
    {
        None,
        BeforeStore,
        AfterStore
    };
    explicit FakePlayerRepository(std::vector<std::string> &trace) : trace_(trace)
    {
    }

    std::optional<PlayerSeasonStats> getPlayerStats(int uid, int seasonId) override
    {
        ++reads;
        lastRead = {uid, seasonId};
        trace_.push_back("player.get");
        if (throwOnRead)
            throw std::runtime_error("Injected player read failure");
        auto found = rows.find({uid, seasonId});
        return found == rows.end() ? std::nullopt : std::optional<PlayerSeasonStats>(found->second);
    }

    // Interface substitute only; real row locking is verified by MySQL tests.
    std::optional<PlayerSeasonStats> getPlayerStatsForUpdate(int uid, int seasonId) override
    {
        ++lockingReads;
        return getPlayerStats(uid, seasonId);
    }

    void insertPlayerStats(const PlayerSeasonStats &) override
    {
        ++inserts;
        trace_.push_back("player.insert");
        throw std::runtime_error("Unexpected lazy initialization in GL-005");
    }

    void updatePlayerStats(const PlayerSeasonStats &row) override
    {
        ++updates;
        trace_.push_back("player.update");
        lastUpdate = row;
        if (updateFailure == UpdateFailure::BeforeStore)
            throw std::runtime_error("Injected before-store failure");
        rows.at({row.uid, row.seasonId}) = row;
        if (updateFailure == UpdateFailure::AfterStore)
            throw std::runtime_error("Injected after-store acknowledgement failure");
    }

    std::map<PlayerKey, PlayerSeasonStats> rows;
    int reads = 0, inserts = 0, updates = 0, lockingReads = 0;
    PlayerKey lastRead{};
    std::optional<PlayerSeasonStats> lastUpdate;
    bool throwOnRead = false;
    UpdateFailure updateFailure = UpdateFailure::None;

  private:
    std::vector<std::string> &trace_;
};

class FakeSeasonRepository final : public ISeasonRepository
{
  public:
    explicit FakeSeasonRepository(std::vector<std::string> &trace) : trace_(trace)
    {
    }
    std::optional<Season> getSeason(int seasonId) override
    {
        ++reads;
        lastRead = seasonId;
        trace_.push_back("season.get");
        if (throwOnRead)
            throw std::runtime_error("Injected season read failure");
        auto found = rows.find(seasonId);
        return found == rows.end() ? std::nullopt : std::optional<Season>(found->second);
    }
    std::map<int, Season> rows;
    int reads = 0, lastRead = 0;
    bool throwOnRead = false;

  private:
    std::vector<std::string> &trace_;
};
} // namespace settlement_test
