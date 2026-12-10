#pragma once

#include "repository/IPlayerRepository.h"
#include "repository/ISeasonRepository.h"
#include "repository/IMatchSettlementRepository.h"
#include "repository/ITransaction.h"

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
using HistoryKey = std::pair<std::int64_t, int>;

class FakeMatchSettlementRepository final : public IMatchSettlementRepository
{
public:
    explicit FakeMatchSettlementRepository(std::vector<std::string>& trace) : trace_(trace) {}
    std::optional<MatchSettlement> getSettlement(std::int64_t id, int uid) override
    {
        ++reads;
        trace_.push_back("history.get");
        if (throwOnRead) throw std::runtime_error("Injected history read failure");
        const auto found = rows.find({id, uid});
        return found == rows.end() ? std::nullopt : std::optional<MatchSettlement>{found->second};
    }
    std::optional<MatchSettlement> getSettlementForUpdate(std::int64_t id, int uid) override
    {
        ++lockingReads;
        return getSettlement(id, uid);
    }
    void insertSettlement(const MatchSettlement& row) override
    {
        ++inserts;
        trace_.push_back("history.insert");
        if (throwOnInsert) throw std::runtime_error("Injected history insert failure");
        if (!rows.emplace(HistoryKey{row.matchId, row.uid}, row).second)
            throw std::runtime_error("Duplicate fake history primary key");
    }
    std::map<HistoryKey, MatchSettlement> rows;
    int reads = 0, lockingReads = 0, inserts = 0;
    bool throwOnRead = false, throwOnInsert = false;
private:
    std::vector<std::string>& trace_;
};

// Models transaction-visible stores for service unit tests, not real MySQL
// isolation/durability. Each settle call must construct a fresh instance.
class FakeSettlementTransaction final : public ITransaction
{
public:
    enum class CommitFailure { None, UnknownAfterWrite, RestoreAfterCommit };
    FakeSettlementTransaction(std::vector<std::string>& trace, FakePlayerRepository& players,
                              FakeMatchSettlementRepository& history)
        : trace_(trace), players_(players), history_(history) {}
    void begin(TransactionIsolation isolation = TransactionIsolation::Default) override
    {
        if (current != TransactionState::Idle) throw std::logic_error("Fake transaction is not Idle");
        trace_.push_back("tx.begin");
        lastIsolation = isolation;
        if (failBegin) { current = TransactionState::Failed; throw std::runtime_error("Injected begin failure"); }
        playerSnapshot_ = players_.rows;
        historySnapshot_ = history_.rows;
        current = TransactionState::Active;
    }
    void commit() override
    {
        trace_.push_back("tx.commit");
        if (failure == CommitFailure::UnknownAfterWrite)
        {
            current = TransactionState::CommitUnknown;
            throw std::runtime_error("Injected unknown commit outcome");
        }
        current = TransactionState::Committed;
        if (failure == CommitFailure::RestoreAfterCommit)
            throw std::runtime_error("Injected restore failure after commit");
    }
    void rollback() override
    {
        trace_.push_back("tx.rollback");
        players_.rows = playerSnapshot_;
        history_.rows = historySnapshot_;
        current = TransactionState::RolledBack;
    }
    TransactionState state() const noexcept override { return current; }
    TransactionState current = TransactionState::Idle;
    CommitFailure failure = CommitFailure::None;
    bool failBegin = false;
    TransactionIsolation lastIsolation = TransactionIsolation::Default;
private:
    std::vector<std::string>& trace_;
    FakePlayerRepository& players_;
    FakeMatchSettlementRepository& history_;
    std::map<PlayerKey, PlayerSeasonStats> playerSnapshot_;
    std::map<HistoryKey, MatchSettlement> historySnapshot_;
};
} // namespace settlement_test
