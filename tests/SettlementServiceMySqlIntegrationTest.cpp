#include "repository/MySqlPlayerRepository.h"
#include "repository/MySqlSeasonRepository.h"
#include "repository/MySqlMatchSettlementRepository.h"
#include "repository/MySqlTransaction.h"
#include "repository/MySqlOutboxRepository.h"
#include "service/RankingEncoder.h"
#include "common/TimeRules.h"
#include "service/SettlementService.h"
#include "support/SettlementTestSupport.h"

#include <chrono>
#include <fstream>
#include <map>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

using namespace settlement_test;

namespace
{
using Key = std::pair<int, int>;
using Rows = std::map<Key, PlayerSeasonStats>;
constexpr int playerA = 100100001, playerB = 100100002, zeroPlayer = 100100003, maxPlayer = 100100004,
              errorPlayer = 100100005;
constexpr std::int64_t s1Start = 1795564800, s1End = 1803340800, s2Start = 1803340800, s2End = 1811116800;

struct Config
{
    std::string host, user, password, prefix;
};

bool safePrefix(const std::string &value)
{
    if (!value.starts_with("gl004_test_") || value.size() > 32)
        return false;
    for (unsigned char c : value)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    return true;
}
std::unique_ptr<sql::Connection> connect(const Config &config)
{
    sql::ConnectOptionsMap options;
    options["hostName"] = config.host;
    options["userName"] = config.user;
    options["password"] = config.password;
    options["OPT_CONNECT_TIMEOUT"] = 5;
    options["OPT_READ_TIMEOUT"] = 10;
    options["OPT_WRITE_TIMEOUT"] = 10;
    return std::unique_ptr<sql::Connection>(sql::mysql::get_driver_instance()->connect(options));
}
void execute(sql::Connection &db, const std::string &query)
{
    std::unique_ptr<sql::Statement> stmt(db.createStatement());
    stmt->execute(query);
}
std::string scalar(sql::Connection &db, const std::string &query)
{
    std::unique_ptr<sql::Statement> stmt(db.createStatement());
    std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery(query));
    require(rows->next(), "Scalar query returned no row");
    return rows->getString(1).asStdString();
}
void runScript(sql::Connection &db, const std::string &path)
{
    std::ifstream file(path);
    require(file.good(), "Cannot read initialization script: " + path);
    std::string script, line;
    while (std::getline(file, line))
    {
        const auto start = line.find_first_not_of(" \t\r");
        if (start != std::string::npos && line.compare(start, 2, "--") != 0)
            script += line + '\n';
    }
    std::istringstream input(script);
    while (std::getline(input, line, ';'))
        if (line.find_first_not_of(" \t\r\n") != std::string::npos)
            execute(db, line);
}
std::string serialize(sql::ResultSet &rows)
{
    std::string text;
    const auto columns = rows.getMetaData()->getColumnCount();
    while (rows.next())
    {
        for (unsigned int c = 1; c <= columns; ++c)
        {
            if (rows.isNull(c))
                text += "[NULL]";
            else
            {
                const auto s = rows.getString(c).asStdString();
                text += '[' + std::to_string(s.size()) + ':' + s + ']';
            }
        }
        text += '\n';
    }
    return text;
}
std::string snapshot(sql::Connection &db)
{
    std::string all;
    for (const auto *query : {"SELECT * FROM seasons ORDER BY season_id",
                              "SELECT * FROM player_season_stats ORDER BY uid,season_id",
                              "SELECT * FROM match_settlements ORDER BY match_id,uid",
                              "SELECT * FROM leaderboard_outbox ORDER BY id"})
    {
        std::unique_ptr<sql::Statement> stmt(db.createStatement());
        std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery(query));
        all += query;
        all += serialize(*rows);
    }
    return all;
}
std::string otherPlayers(sql::Connection &db, int uid, int season)
{
    std::unique_ptr<sql::PreparedStatement> stmt(db.prepareStatement(
        "SELECT * FROM player_season_stats WHERE NOT(uid=? AND season_id=?) ORDER BY uid,season_id"));
    stmt->setInt(1, uid);
    stmt->setInt(2, season);
    std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery());
    return serialize(*rows);
}
void readEqual(MySqlPlayerRepository &repo, const PlayerSeasonStats &expected)
{
    const auto row = repo.getPlayerStats(expected.uid, expected.seasonId);
    require(row.has_value(), "Expected persisted player/season missing");
    statsEqual(*row, expected);
}
SettlementRequest request(int uid, int season, int sequence, bool win, std::int64_t match, std::int64_t end)
{
    return {match, uid, season, sequence, win, end - 20, end};
}

// Test-only fault injection around the real repository, not a production retry/transaction layer.
class FaultingPlayerRepository final : public IPlayerRepository
{
  public:
    enum class Mode
    {
        CloseBeforeWrite,
        CloseBeforeRead,
        ThrowAfterWrite
    };
    FaultingPlayerRepository(MySqlPlayerRepository &inner, MySqlConnection &db, Mode mode)
        : inner_(inner), db_(db), mode_(mode)
    {
    }
    std::optional<PlayerSeasonStats> getPlayerStats(int uid, int season) override
    {
        return inner_.getPlayerStats(uid, season);
    }
    std::optional<PlayerSeasonStats> getPlayerStatsForUpdate(int uid, int season) override
    {
        if (mode_ == Mode::CloseBeforeRead) db_.getConnection().close();
        return inner_.getPlayerStatsForUpdate(uid, season);
    }
    void insertPlayerStats(const PlayerSeasonStats &) override
    {
        throw std::runtime_error("Unexpected initialization");
    }
    void updatePlayerStats(const PlayerSeasonStats &row) override
    {
        ++updates;
        if (mode_ == Mode::CloseBeforeWrite)
            db_.getConnection().close();
        inner_.updatePlayerStats(row);
        if (mode_ == Mode::ThrowAfterWrite)
            throw std::runtime_error("Injected exception after transactional update");
    }
    int updates = 0;

  private:
    MySqlPlayerRepository &inner_;
    MySqlConnection &db_;
    Mode mode_;
};

class ClosingSeasonRepository final : public ISeasonRepository
{
public:
    ClosingSeasonRepository(MySqlSeasonRepository& inner, MySqlConnection& db) : inner_(inner), db_(db) {}
    std::optional<Season> getSeason(int id) override
    {
        db_.getConnection().close();
        return inner_.getSeason(id);
    }
private:
    MySqlSeasonRepository& inner_;
    MySqlConnection& db_;
};

class ClosingOutboxRepository final : public IOutboxRepository
{
public:
    ClosingOutboxRepository(MySqlOutboxRepository& inner, MySqlConnection& db) : inner_(inner), db_(db) {}
    void insertEvent(const OutboxEvent& row) override
    {
        inner_.insertEvent(row);
        db_.getConnection().close(); // All THREE writes happened, before COMMIT; not ACK loss.
    }
    std::vector<OutboxEvent> getPendingEvents(std::int64_t now, int limit) override
    { return inner_.getPendingEvents(now, limit); }
    bool markCompleted(std::int64_t id, std::int64_t time) override { return inner_.markCompleted(id, time); }
    bool scheduleRetry(std::int64_t id, std::int64_t time) override { return inner_.scheduleRetry(id, time); }
    bool recordFailure(std::int64_t id, int count, std::int64_t next, std::int64_t failed,
                       int maximum, const std::string& code) override
    { return inner_.recordFailure(id, count, next, failed, maximum, code); }
private:
    MySqlOutboxRepository& inner_;
    MySqlConnection& db_;
};

std::int64_t nowSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void outboxEqual(sql::Connection& db, const SettlementRequest& request, const PlayerSeasonStats& player,
                 std::int64_t before, std::int64_t after)
{
    std::unique_ptr<sql::PreparedStatement> stmt(db.prepareStatement(
        "SELECT * FROM leaderboard_outbox WHERE uid=? AND season_id=? AND match_sequence=?"));
    stmt->setInt(1, request.uid);
    stmt->setInt(2, request.seasonId);
    stmt->setInt(3, request.matchSequence);
    std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery());
    require(rows->next(), "Missing committed Outbox event");
    const auto decoded = decodeRankingScore(rows->getInt64("encoded_score"));
    const auto seasonStart = std::stoll(scalar(db, "SELECT start_time FROM seasons WHERE season_id=" +
        std::to_string(request.seasonId)));
    require(rows->getInt64("id") > 0 && rows->getInt("uid") == player.uid &&
        rows->getInt("season_id") == player.seasonId && rows->getInt("match_sequence") == player.totalGames &&
        decoded.score == player.score &&
        decoded.winRateCode == (1000LL * player.wins + player.totalGames / 2) / player.totalGames &&
        decoded.elapsedSeconds == *player.scoreReachedAt - seasonStart && rows->getInt("status") == 0 &&
        rows->getInt("retry_count") == 0 && rows->isNull("completed_at") &&
        rows->getInt64("created_at") >= before && rows->getInt64("created_at") <= after &&
        rows->getInt64("next_retry_at") == rows->getInt64("created_at"), "Outbox state/seconds metadata mismatch");
    require(!rows->next(), "More than one event for a settlement version");
}

void historyEqual(const std::optional<MatchSettlement>& actual, const MatchSettlement& expected)
{
    require(actual && actual->matchId == expected.matchId && actual->uid == expected.uid &&
        actual->seasonId == expected.seasonId && actual->matchSequence == expected.matchSequence &&
        actual->isWin == expected.isWin && actual->startTime == expected.startTime && actual->endTime == expected.endTime &&
        actual->scoreBefore == expected.scoreBefore && actual->scoreAfter == expected.scoreAfter, "History payload mismatch");
}

void runCases(Tests &tests, const Config &config, const std::string &schema, sql::Connection &admin,
              Rows &expected)
{
    MySqlConnection db(config.host, config.user, config.password, schema);
    MySqlPlayerRepository players(db);
    MySqlSeasonRepository seasons(db);
    MySqlMatchSettlementRepository history(db);
    MySqlOutboxRepository outbox(db);
    SettlementService service(players, seasons, history, outbox);
    const auto settle = [&](const SettlementRequest& req) {
        MySqlTransaction transaction(db); // Fresh per call, same connection as all repositories.
        return service.settle(req, transaction);
    };
    std::map<std::pair<std::int64_t, int>, MatchSettlement> histories;
    std::size_t legacyHistoryCount = 0;
    auto success = [&](const std::string &name, const SettlementRequest &req, const PlayerSeasonStats &row) {
        expected[{row.uid, row.seasonId}] = row;
        tests.run(name, [&] {
            const auto others = otherPlayers(admin, req.uid, req.seasonId);
            const auto before = players.getPlayerStats(req.uid, req.seasonId);
            require(before.has_value(), "Fixture player missing");
            const auto beforeSeconds = nowSeconds();
            const auto eventCount = std::stoll(scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox"));
            responseIs(settle(req), req.matchId, req.uid, SettlementStatus::Success);
            outboxEqual(admin, req, row, beforeSeconds, nowSeconds());
            require(std::stoll(scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox")) == eventCount + 1,
                    "New settlement must add exactly one event");
            readEqual(players, row);
            const MatchSettlement recorded{req.matchId, req.uid, req.seasonId, req.matchSequence, req.isWin,
                                            req.startTime, req.endTime, before->score, row.score};
            historyEqual(history.getSettlement(req.matchId, req.uid), recorded);
            histories[{req.matchId, req.uid}] = recorded;
            require(otherPlayers(admin, req.uid, req.seasonId) == others,
                    "Other player/season record changed");
        });
    };
    SettlementRequest last{};
    const std::vector<std::tuple<bool, int, int, int>> steps{
        {true, 94, 1, 100},   {true, 95, 2, 100}, {true, 96, 3, 100},  {true, 97, 4, 100},
        {true, 98, 5, 100},   {true, 99, 6, 100}, {true, 100, 7, 100}, {true, 101, 8, 101},
        {false, 100, 8, 101}, {true, 101, 9, 101}};
    for (std::size_t i = 0; i < steps.size(); ++i)
    {
        const auto [win, score, wins, highest] = steps[i];
        const int n = static_cast<int>(i) + 1;
        last = request(playerA, 1, n, win, 5000 + n, s1Start + 100 + n * 100);
        success("mysql/continuous-player-A/" + std::to_string(n), last,
                {playerA, 1, score, wins, n, last.endTime, highest});
    }
    auto req = request(playerB, 1, 1, true, 6001, s1Start + 300);
    success("mysql/other-player-first", req, {playerB, 1, 101, 1, 1, req.endTime, 101});
    req = request(playerB, 1, 2, false, 6002, s1Start + 400);
    success("mysql/other-player-second", req, {playerB, 1, 100, 1, 2, req.endTime, 101});
    req = request(playerA, 2, 1, true, 7001, s2Start + 300);
    success("mysql/same-player-settling-season", req, {playerA, 2, 26, 1, 1, req.endTime, 26});
    req = request(playerA, 2, 2, false, 7002, s2End + 300);
    req.startTime = s2End - 1;
    success("mysql/cross-season-end-preserved", req, {playerA, 2, 25, 1, 2, req.endTime, 26});
    auto firstZero = request(zeroPlayer, 1, 1, false, 8001, s1Start + 200);
    success("mysql/zero-first-loss-time", firstZero, {zeroPlayer, 1, 0, 0, 1, firstZero.endTime, 0});
    req = request(zeroPlayer, 1, 2, false, 8002, s1Start + 400);
    success("mysql/zero-existing-loss-keeps-time", req, {zeroPlayer, 1, 0, 0, 2, firstZero.endTime, 0});
    auto firstMax = request(maxPlayer, 1, 1, true, 8101, s1Start + 200);
    success("mysql/max-first-win-time", firstMax, {maxPlayer, 1, 735, 1, 1, firstMax.endTime, 735});
    req = request(maxPlayer, 1, 2, true, 8102, s1Start + 400);
    success("mysql/max-existing-win-keeps-time", req, {maxPlayer, 1, 735, 2, 2, firstMax.endTime, 735});

    auto reject = [&](const std::string &name, const SettlementRequest &q, SettlementStatus status) {
        tests.run(name, [&] {
            const auto before = snapshot(admin);
            responseIs(settle(q), q.matchId, q.uid, status);
            require(snapshot(admin) == before, "Rejected validation changed a table");
        });
    };
    reject("mysql/reject-archived", request(playerA, 3, 1, true, 9001, 1811117000),
           SettlementStatus::SeasonArchived);
    reject("mysql/reject-missing-season", request(playerA, 999999, 1, true, 9002, s1Start + 300),
           SettlementStatus::SeasonNotFound);
    reject("mysql/reject-missing-player", request(100199999, 1, 1, true, 9003, s1Start + 300),
           SettlementStatus::PlayerNotFound);
    req = request(playerA, 1, 11, true, 9004, s1End + 100);
    req.startTime = s1End;
    reject("mysql/reject-start-at-season-end", req, SettlementStatus::InvalidRequest);
    req = request(0, 1, 1, true, 9005, s1Start + 300);
    reject("mysql/reject-basic-invalid", req, SettlementStatus::InvalidRequest);
    reject("mysql/reject-gap-sequence", request(playerA, 1, 12, true, 9006, s1Start + 400),
           SettlementStatus::UnexpectedSequence);
    reject("mysql/replay-same-request-without-write", last, SettlementStatus::Success);
    for (const int field : {0, 1, 2, 3, 4})
    {
        auto conflict = last;
        if (field == 0) ++conflict.seasonId;
        if (field == 1) ++conflict.matchSequence;
        if (field == 2) conflict.isWin = !conflict.isWin;
        if (field == 3) ++conflict.startTime;
        if (field == 4) ++conflict.endTime;
        reject("mysql/conflict-field/" + std::to_string(field), conflict, SettlementStatus::RequestConflict);
    }

    const auto errorRequest = request(errorPlayer, 1, 1, true, 9101, s1Start + 500);
    tests.run("mysql/exception-season-closed-connection", [&] {
        const auto before = snapshot(admin);
        MySqlConnection closed(config.host, config.user, config.password, schema);
        MySqlPlayerRepository p(closed);
        MySqlSeasonRepository s(closed);
        MySqlMatchSettlementRepository h(closed);
        MySqlOutboxRepository o(closed);
        ClosingSeasonRepository failedSeason(s, closed);
        SettlementService failed(p, failedSeason, h, o);
        MySqlTransaction tx(closed);
        responseIs(failed.settle(errorRequest, tx), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        require(snapshot(admin) == before, "Known pre-query failure changed data");
    });
    tests.run("mysql/exception-player-closed-connection", [&] {
        const auto before = snapshot(admin);
        MySqlConnection closed(config.host, config.user, config.password, schema);
        MySqlPlayerRepository p(closed);
        MySqlSeasonRepository s(closed);
        MySqlMatchSettlementRepository h(closed);
        MySqlOutboxRepository o(closed);
        FaultingPlayerRepository failedPlayer(p, closed, FaultingPlayerRepository::Mode::CloseBeforeRead);
        SettlementService failed(failedPlayer, s, h, o);
        MySqlTransaction tx(closed);
        responseIs(failed.settle(errorRequest, tx), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        require(snapshot(admin) == before, "Known pre-query failure changed data");
    });
    tests.run("mysql/exception-update-before-sql", [&] {
        const auto before = snapshot(admin);
        MySqlConnection connection(config.host, config.user, config.password, schema);
        MySqlPlayerRepository inner(connection);
        MySqlSeasonRepository s(connection);
        MySqlMatchSettlementRepository h(connection);
        MySqlOutboxRepository o(connection);
        FaultingPlayerRepository fault(inner, connection, FaultingPlayerRepository::Mode::CloseBeforeWrite);
        SettlementService failed(fault, s, h, o);
        MySqlTransaction tx(connection);
        responseIs(failed.settle(errorRequest, tx), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        require(fault.updates == 1, "Expected one failed update attempt");
        require(snapshot(admin) == before, "Controlled failure before preparing UPDATE changed data");
    });
    FaultingPlayerRepository afterWrite(players, db, FaultingPlayerRepository::Mode::ThrowAfterWrite);
    SettlementService failedWrite(afterWrite, seasons, history, outbox);
    tests.run("mysql/exception-after-transactional-update-rolls-back", [&] {
        const auto before = snapshot(admin);
        MySqlTransaction tx(db);
        responseIs(failedWrite.settle(errorRequest, tx), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        readEqual(players, expected.at({errorPlayer, 1}));
        require(afterWrite.updates == 1 && tx.state() == TransactionState::RolledBack, "Missing transaction rollback");
        require(snapshot(admin) == before, "Failed transactional update polluted data");
    });
    tests.run("mysql/outbox-unique-failure-rolls-back-player-and-history", [&] {
        OutboxEvent collision;
        collision.seasonId = 1;
        collision.uid = errorPlayer;
        collision.encodedScore = encodeRankingScore(50, 0, 0);
        collision.matchSequence = 1;
        collision.createdAt = collision.nextRetryAt = nowSeconds();
        outbox.insertEvent(collision); // Deliberate fixture conflict in the fresh test schema only.
        const auto before = snapshot(admin);
        MySqlTransaction tx(db);
        responseIs(service.settle(errorRequest, tx), errorRequest.matchId, errorPlayer, SettlementStatus::DatabaseError);
        require(tx.state() == TransactionState::RolledBack && snapshot(admin) == before,
                "Failed Outbox insert left player/history/new event changes");
        execute(admin, "DELETE FROM leaderboard_outbox WHERE uid=" + std::to_string(errorPlayer) +
            " AND season_id=1 AND match_sequence=1"); // Remove only the synthetic conflict fixture.
    });
    success("mysql/fresh-retry-after-rollback", errorRequest,
            {errorPlayer, 1, 51, 1, 1, errorRequest.endTime, 51});

    tests.run("mysql/replay-after-archive", [&] {
        execute(admin, "UPDATE seasons SET status=2 WHERE season_id=1");
        try
        {
            const auto before = snapshot(admin);
            responseIs(settle(last), last.matchId, last.uid, SettlementStatus::Success);
            require(snapshot(admin) == before, "Archived replay changed data");
        }
        catch (...) { execute(admin, "UPDATE seasons SET status=0 WHERE season_id=1"); throw; }
        execute(admin, "UPDATE seasons SET status=0 WHERE season_id=1");
    });
    tests.run("mysql/used-committed-transaction-must-not-succeed", [&] {
        MySqlTransaction old(db);
        old.begin();
        old.commit();
        const auto before = snapshot(admin);
        responseIs(service.settle(last, old), last.matchId, last.uid, SettlementStatus::DatabaseError);
        require(snapshot(admin) == before && old.state() == TransactionState::Committed, "Old transaction was reused");
    });
    const auto restoredRequest = request(errorPlayer, 1, 2, true, 9201, s1Start + 600);
    tests.run("mysql/confirmed-commit-restore-failure-is-success", [&] {
        MySqlConnection connection(config.host, config.user, config.password, schema);
        MySqlPlayerRepository p(connection);
        MySqlSeasonRepository s(connection);
        MySqlMatchSettlementRepository h(connection);
        MySqlOutboxRepository o(connection);
        SettlementService operation(p, s, h, o);
        MySqlTransaction tx(connection);
        execute(connection.getConnection(), "SET SESSION completion_type=2");
        responseIs(operation.settle(restoredRequest, tx), restoredRequest.matchId, errorPlayer, SettlementStatus::Success);
        require(tx.state() == TransactionState::Committed && !connection.isUsable(), "Confirmed outcome lost");
        expected[{errorPlayer, 1}] = {errorPlayer, 1, 52, 2, 2, restoredRequest.endTime, 52};
        readEqual(players, expected.at({errorPlayer, 1}));
        const MatchSettlement row{9201, errorPlayer, 1, 2, true, restoredRequest.startTime, restoredRequest.endTime, 51, 52};
        historyEqual(history.getSettlement(9201, errorPlayer), row);
        histories[{9201, errorPlayer}] = row;
        outboxEqual(admin, restoredRequest, expected.at({errorPlayer, 1}), 1, nowSeconds());
    });
    tests.run("mysql/commit-exception-unknown-is-database-error", [&] {
        const auto before = snapshot(admin);
        MySqlConnection connection(config.host, config.user, config.password, schema);
        MySqlPlayerRepository p(connection);
        MySqlSeasonRepository s(connection);
        MySqlMatchSettlementRepository h(connection);
        MySqlOutboxRepository o(connection);
        ClosingOutboxRepository closeAfterInsert(o, connection);
        SettlementService operation(p, s, h, closeAfterInsert);
        MySqlTransaction tx(connection);
        const auto q = request(errorPlayer, 1, 3, true, 9301, s1Start + 700);
        responseIs(operation.settle(q, tx), q.matchId, q.uid, SettlementStatus::DatabaseError);
        require(tx.state() == TransactionState::CommitUnknown && !connection.isUsable(), "Unknown commit claimed success/reuse");
        require(snapshot(admin) == before, "Controlled pre-commit close persisted partial data");
    });
    tests.run("mysql/committed-response-discarded-retry-no-extra-event", [&] {
        const auto q = request(errorPlayer, 1, 3, true, 9400, s1Start + 800);
        const auto beforeSeconds = nowSeconds();
        (void)settle(q); // Application loses/discards the response, not a real network fault.
        const PlayerSeasonStats row{errorPlayer, 1, 53, 3, 3, q.endTime, 53};
        readEqual(players, row);
        const MatchSettlement recorded{q.matchId, q.uid, 1, 3, true, q.startTime, q.endTime, 52, 53};
        historyEqual(history.getSettlement(q.matchId, q.uid), recorded);
        outboxEqual(admin, q, row, beforeSeconds, nowSeconds());
        expected[{errorPlayer, 1}] = row;
        histories[{q.matchId, q.uid}] = recorded;
        const auto committed = snapshot(admin);
        responseIs(settle(q), q.matchId, q.uid, SettlementStatus::Success);
        require(snapshot(admin) == committed, "Response-loss retry generated another write/event");
    });
    constexpr int boundaryPlayer = 100100006;
    const auto seasonEnd = s1Start + TimeRules::MaxSeasonDurationSeconds;
    execute(admin, "INSERT INTO seasons VALUES(4," + std::to_string(s1Start) + "," +
        std::to_string(seasonEnd) + ",0)");
    players.insertPlayerStats({boundaryPlayer, 4, 0, 0, 0, std::nullopt, 0});
    auto atLimit = request(boundaryPlayer, 4, 1, true, 9401,
        seasonEnd - 1 + TimeRules::MaxMatchDurationSeconds);
    atLimit.startTime = seasonEnd - 1;
    success("mysql/max-season-last-second-plus-24h-cross-boundary", atLimit,
            {boundaryPlayer, 4, 1, 1, 1, atLimit.endTime, 1});
    auto overLimit = atLimit;
    overLimit.matchId = 9402;
    overLimit.matchSequence = 2;
    ++overLimit.endTime;
    reject("mysql/new-match-over-24h-no-writes", overLimit, SettlementStatus::InvalidRequest);
    auto atSeasonEnd = atLimit;
    atSeasonEnd.matchId = 9403;
    atSeasonEnd.matchSequence = 2;
    atSeasonEnd.startTime = seasonEnd;
    atSeasonEnd.endTime = seasonEnd + 1;
    reject("mysql/start-at-max-season-end-rejected", atSeasonEnd, SettlementStatus::InvalidRequest);
    tests.run("mysql/corrupt-retained-ranking-time-still-rolls-back-all-writes", [&] {
        const auto validTime = *expected.at({zeroPlayer, 1}).scoreReachedAt;
        execute(admin, "UPDATE player_season_stats SET score_reached_at=" + std::to_string(s1Start + 31536001) +
            " WHERE uid=" + std::to_string(zeroPlayer) + " AND season_id=1");
        try
        {
            const auto corrupted = snapshot(admin);
            const auto q = request(zeroPlayer, 1, 3, false, 9404, s1Start + 1000);
            MySqlTransaction tx(db);
            responseIs(service.settle(q, tx), q.matchId, q.uid, SettlementStatus::DatabaseError);
            require(tx.state() == TransactionState::RolledBack && snapshot(admin) == corrupted,
                    "Defensive encoding failure persisted part of the three writes");
        }
        catch (...) {
            execute(admin, "UPDATE player_season_stats SET score_reached_at=" + std::to_string(validTime) +
                " WHERE uid=" + std::to_string(zeroPlayer) + " AND season_id=1");
            throw;
        }
        execute(admin, "UPDATE player_season_stats SET score_reached_at=" + std::to_string(validTime) +
            " WHERE uid=" + std::to_string(zeroPlayer) + " AND season_id=1");
    });
    tests.run("mysql/legacy-overlong-history-replay-and-conflict-no-new-event", [&] {
        constexpr int uid = 100100007;
        const SettlementRequest q{9405, uid, 1, 1, true, s1Start + 10,
            s1Start + 10 + TimeRules::MaxMatchDurationSeconds + 1};
        const PlayerSeasonStats row{uid, 1, 1, 1, 1, q.endTime, 1};
        players.insertPlayerStats(row);
        const MatchSettlement record{q.matchId, q.uid, 1, 1, true, q.startTime, q.endTime, 0, 1};
        history.insertSettlement(record); // A pre-upgrade immutable history fixture; no Outbox backfill.
        expected[{uid, 1}] = row;
        histories[{q.matchId, uid}] = record;
        ++legacyHistoryCount;
        const auto before = snapshot(admin);
        responseIs(settle(q), q.matchId, uid, SettlementStatus::Success);
        auto conflict = q;
        conflict.isWin = false;
        responseIs(settle(conflict), q.matchId, uid, SettlementStatus::RequestConflict);
        require(snapshot(admin) == before && scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox WHERE uid=" +
            std::to_string(uid)) == "0", "Legacy replay/conflict changed persisted state");
    });
    tests.run("mysql/all-success-histories-match-and-persist", [&] {
        MySqlConnection reconnected(config.host, config.user, config.password, schema);
        MySqlMatchSettlementRepository reader(reconnected);
        require(scalar(admin, "SELECT COUNT(*) FROM match_settlements") == std::to_string(histories.size()),
                "Unexpected history row count");
        require(scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox") ==
                    std::to_string(histories.size() - legacyHistoryCount),
                "Expected one durable event per newly committed history");
        for (const auto& [key, row] : histories) historyEqual(reader.getSettlement(key.first, key.second), row);
    });
}
} // namespace

int main()
{
    std::cout << std::unitbuf;
    Config config;
    for (const auto &[name, field] :
         std::vector<std::pair<const char *, std::string *>>{{"GL_TEST_DB_HOST", &config.host},
                                                             {"GL_TEST_DB_USER", &config.user},
                                                             {"GL_TEST_DB_PASSWORD", &config.password},
                                                             {"GL_TEST_DB_SCHEMA", &config.prefix}})
    {
        const auto *value = std::getenv(name);
        if (!value)
        {
            std::cout << "[SKIP] Missing " << name << "; settlement database cases executed=0.\n";
            return 77;
        }
        *field = value;
    }
    Tests tests("SETTLEMENT_MYSQL_SUMMARY", config.password);
    try
    {
        require(safePrefix(config.prefix),
                "GL_TEST_DB_SCHEMA must be a safe gl004_test_ prefix, max 32 characters");
        require(!config.host.empty() && !config.user.empty(), "Host and user required");
        const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
        std::ostringstream name;
        name << config.prefix << '_' << time << '_' << std::hex << std::random_device{}();
        const auto schema = name.str();
        require(schema.size() <= 64, "Generated schema name too long");
        auto admin = connect(config);
        execute(*admin, "CREATE DATABASE `" + schema + "`");
        admin->setSchema(schema);
        std::cout << "SETTLEMENT_TEST_DATABASE=" << schema << " (new isolated schema; retained for audit)\n";
        std::cout << "SERVER_VERSION=" << scalar(*admin, "SELECT @@version") << '\n';
        Rows expected;
        expected[{100000001, 1}] = {100000001, 1, 93, 60, 100, 1795620000, 100};
        for (auto row : std::vector<PlayerSeasonStats>{{playerA, 1, 93, 0, 0, std::nullopt, 100},
                                                       {playerB, 1, 100, 0, 0, std::nullopt, 100},
                                                       {playerA, 2, 25, 0, 0, std::nullopt, 25},
                                                       {playerA, 3, 50, 0, 0, std::nullopt, 50},
                                                       {zeroPlayer, 1, 0, 0, 0, std::nullopt, 0},
                                                       {maxPlayer, 1, 735, 0, 0, std::nullopt, 735},
                                                       {errorPlayer, 1, 50, 0, 0, std::nullopt, 50}})
            expected[{row.uid, row.seasonId}] = row;
        if (!tests.run("mysql/initialize-existing-schema-and-fixtures", [&] {
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
                execute(*admin,
                        "INSERT INTO seasons VALUES(2,1803340800,1811116800,1),(3,1811116800,1818892800,2)");
                MySqlConnection setup(config.host, config.user, config.password, schema);
                MySqlPlayerRepository repo(setup);
                for (const auto &[key, row] : expected)
                    if (key != Key{100000001, 1})
                        repo.insertPlayerStats(row);
            }))
            return tests.finish();
        runCases(tests, config, schema, *admin, expected); // All writer/adapter connections leave scope here.
        tests.run("mysql/reconnect-persists-all-players-and-seasons", [&] {
            MySqlConnection reader(config.host, config.user, config.password, schema);
            MySqlPlayerRepository repo(reader);
            for (const auto &[key, row] : expected)
                readEqual(repo, row);
        });
        tests.run("mysql/canonical-constraints-retained", [&] {
            require(scalar(*admin,
                           "SELECT COUNT(*) FROM information_schema.table_constraints WHERE "
                           "constraint_schema=DATABASE() AND table_name IN "
                           "('seasons','player_season_stats','match_settlements') "
                           "AND constraint_type='CHECK' AND enforced='YES'") ==
                        "17",
                    "Canonical constraints changed");
        });
    }
    catch (const sql::SQLException &e)
    {
        tests.run("mysql/setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) +
                                     " state=" + e.getSQLState() + " " + e.what());
        });
    }
    catch (const std::exception &e)
    {
        tests.run("mysql/setup-or-fixture", [&] { throw std::runtime_error(e.what()); });
    }
    return tests.finish();
}
