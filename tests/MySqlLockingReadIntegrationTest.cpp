#include "repository/MySqlMatchSettlementRepository.h"
#include "repository/MySqlPlayerRepository.h"
#include "repository/MySqlTransaction.h"
#include "repository/TransactionGuard.h"
#include <future>
#include <thread>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
std::string password;

std::string sanitized(std::string message)
{
    if (!password.empty())
        for (std::size_t pos = 0; (pos = message.find(password, pos)) != std::string::npos; pos += 10)
            message.replace(pos, password.size(), "<redacted>");
    return message;
}

void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

class Tests
{
  public:
    template <class F> bool run(const std::string &name, F &&body)
    {
        ++total_;
        try
        {
            body();
            std::cout << "[PASS] " << name << '\n';
            return true;
        }
        catch (const sql::SQLException &e)
        {
            std::cerr << "[FAIL] " << name << ": SQL code=" << e.getErrorCode()
                      << " state=" << e.getSQLState() << ' ' << sanitized(e.what()) << '\n';
        }
        catch (const std::exception &e)
        {
            std::cerr << "[FAIL] " << name << ": " << sanitized(e.what()) << '\n';
        }
        ++failed_;
        return false;
    }

    int finish() const
    {
        std::cout << "LOCKING_SUMMARY total=" << total_ << " passed=" << total_ - failed_
                  << " failed=" << failed_ << '\n';
        return failed_ == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

  private:
    int total_ = 0;
    int failed_ = 0;
};

struct Config
{
    std::string host, user, password, prefix;
};

bool safePrefix(const std::string &value)
{
    if (!value.starts_with("gl004_test_") || value.size() > 32)
        return false;
    for (const unsigned char c : value)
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

void execute(sql::Connection &connection, const std::string &query)
{
    std::unique_ptr<sql::Statement> stmt(connection.createStatement());
    stmt->execute(query);
}

std::string scalar(sql::Connection &connection, const std::string &query)
{
    std::unique_ptr<sql::Statement> stmt(connection.createStatement());
    std::unique_ptr<sql::ResultSet> result(stmt->executeQuery(query));
    require(result->next(), "Scalar query returned no row");
    return result->getString(1).asStdString();
}

// Same simple statement format as schema.sql/seed.sql; stop on the first error.
void runScript(sql::Connection &connection, const std::string &file)
{
    std::ifstream input(file);
    require(input.good(), "Cannot read SQL script: " + file);
    std::string script, line;
    while (std::getline(input, line))
    {
        const auto first = line.find_first_not_of(" \t\r");
        if (first != std::string::npos && line.compare(first, 2, "--") != 0)
            script += line + '\n';
    }
    std::istringstream statements(script);
    while (std::getline(statements, line, ';'))
        if (line.find_first_not_of(" \t\r\n") != std::string::npos)
            execute(connection, line);
}

// Locking cases reuse the fixture utilities above.
// All connections below target only the newly created test schema.
constexpr int lockPlayer = 100100001, otherPlayer = 100100002, rrPlayer = 100100003;
constexpr std::int64_t historyId = 9007199254740993LL;

void equalPlayer(const std::optional<PlayerSeasonStats>& actual, const PlayerSeasonStats& expected)
{
    require(actual && actual->uid == expected.uid && actual->seasonId == expected.seasonId &&
        actual->score == expected.score && actual->wins == expected.wins &&
        actual->totalGames == expected.totalGames && actual->scoreReachedAt == expected.scoreReachedAt &&
        actual->highestScore == expected.highestScore, "Player fields/NULL timestamp differ");
}

void equalHistory(const std::optional<MatchSettlement>& actual, const MatchSettlement& expected)
{
    require(actual && actual->matchId == expected.matchId && actual->uid == expected.uid &&
        actual->seasonId == expected.seasonId && actual->matchSequence == expected.matchSequence &&
        actual->isWin == expected.isWin && actual->startTime == expected.startTime &&
        actual->endTime == expected.endTime && actual->scoreBefore == expected.scoreBefore &&
        actual->scoreAfter == expected.scoreAfter, "History nine-field mapping differs");
}

void expectLockTimeout(const auto& operation)
{
    bool timedOut = false;
    try { operation(); }
    catch (const sql::SQLException& e)
    {
        require(e.getErrorCode() == 1205, "Expected server row-lock timeout 1205, got " + std::to_string(e.getErrorCode()));
        timedOut = true;
    }
    require(timedOut, "Locking read did not wait for the conflicting record lock");
}

// Observe B executing the real repository FOR UPDATE on the server while A
// still owns the same row. Polling sleep is not itself evidence of blocking.
void observePendingQuery(sql::Connection& observer, std::uint64_t id,
                         std::future<std::optional<PlayerSeasonStats>>& pending)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline)
    {
        require(pending.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready,
                "B completed before A released its player lock");
        std::unique_ptr<sql::Statement> stmt(observer.createStatement());
        std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery("SHOW FULL PROCESSLIST"));
        while (rows->next())
            if (rows->getUInt64("Id") == id && !rows->isNull("Info"))
            {
                const auto query = rows->getString("Info").asStdString();
                if (query.find("FOR UPDATE") != std::string::npos &&
                    query.find("player_season_stats") != std::string::npos)
                    return;
            }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("B's pending FOR UPDATE was not observed within 3 seconds");
}

void releaseAndRead(Tests& tests, const Config& config, const std::string& schema,
                    sql::Connection& observer, bool commit)
{
    tests.run(commit ? "locking/commit-unblocks-pending-query-with-latest-data"
                     : "locking/rollback-unblocks-pending-query-with-prior-data", [&] {
        MySqlConnection a(config.host, config.user, config.password, schema);
        MySqlPlayerRepository players(a);
        MySqlTransaction tx(a);
        TransactionGuard guard(tx);
        const auto before = players.getPlayerStatsForUpdate(lockPlayer, 1);
        require(before.has_value(), "Fixture missing");
        auto changed = *before;
        ++changed.score;
        ++changed.wins;
        ++changed.totalGames;
        changed.highestScore = changed.score;
        changed.scoreReachedAt = 30;
        players.updatePlayerStats(changed);

        std::promise<std::uint64_t> idPromise;
        auto idReady = idPromise.get_future();
        auto pending = std::async(std::launch::async, [&config, &schema, &idPromise] {
            auto* driver = sql::mysql::get_driver_instance();
            driver->threadInit();
            struct EndThread { sql::Driver* driver; ~EndThread() { driver->threadEnd(); } } end{driver};
            MySqlConnection b(config.host, config.user, config.password, schema);
            execute(b.getConnection(), "SET SESSION innodb_lock_wait_timeout=5");
            MySqlTransaction txB(b);
            TransactionGuard guardB(txB);
            MySqlPlayerRepository repo(b);
            idPromise.set_value(std::stoull(scalar(b.getConnection(), "SELECT CONNECTION_ID()")));
            auto row = repo.getPlayerStatsForUpdate(lockPlayer, 1);
            guardB.commit();
            return row;
        });
        try
        {
            require(idReady.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "Worker setup timed out");
            observePendingQuery(observer, idReady.get(), pending);
            if (commit) guard.commit(); else tx.rollback();
            require(pending.wait_for(std::chrono::seconds(7)) == std::future_status::ready, "B did not resume after release");
            equalPlayer(pending.get(), commit ? changed : *before);
        }
        catch (...)
        {
            if (tx.state() == TransactionState::Active) tx.rollback();
            throw;
        }
    });
}

void lockingCases(Tests& tests, const Config& config, const std::string& schema, sql::Connection& observer)
{
    MySqlConnection a(config.host, config.user, config.password, schema);
    MySqlConnection b(config.host, config.user, config.password, schema);
    MySqlPlayerRepository playerA(a), playerB(b);
    MySqlMatchSettlementRepository historyA(a), historyB(b);
    execute(b.getConnection(), "SET SESSION innodb_lock_wait_timeout=1");
    const PlayerSeasonStats empty{lockPlayer, 1, 0, 0, 0, std::nullopt, 0};
    const PlayerSeasonStats played{otherPlayer, 1, 93, 60, 100, std::int64_t{5000000001LL}, 100};
    const MatchSettlement win{historyId, otherPlayer, 1, 7, true, 5000000001LL, 5000000002LL, 92, 93};
    const MatchSettlement loss{5000000002LL, otherPlayer, 1, 8, false, 10, 20, 93, 92};
    const auto read = [&](const std::string& name, auto&& body) {
        tests.run(name, [&] { MySqlTransaction tx(a); TransactionGuard guard(tx); body(); });
    };
    read("locking/player-null-timestamp", [&] { equalPlayer(playerA.getPlayerStatsForUpdate(lockPlayer, 1), empty); });
    read("locking/player-nonnull-all-fields", [&] { equalPlayer(playerA.getPlayerStatsForUpdate(otherPlayer, 1), played); });
    read("locking/missing-player", [&] { require(!playerA.getPlayerStatsForUpdate(100100099, 1), "Unexpected player"); });
    read("locking/missing-player-season", [&] { require(!playerA.getPlayerStatsForUpdate(lockPlayer, 2), "Unexpected season"); });
    read("locking/history-true-bigint-all-fields", [&] {
        playerA.getPlayerStatsForUpdate(otherPlayer, 1);
        equalHistory(historyA.getSettlementForUpdate(historyId, otherPlayer), win);
    });
    read("locking/history-false-all-fields", [&] {
        playerA.getPlayerStatsForUpdate(otherPlayer, 1);
        equalHistory(historyA.getSettlementForUpdate(loss.matchId, otherPlayer), loss);
    });
    read("locking/missing-history-id", [&] {
        playerA.getPlayerStatsForUpdate(otherPlayer, 1);
        require(!historyA.getSettlementForUpdate(9999, otherPlayer), "Unexpected history");
    });
    read("locking/missing-history-uid", [&] {
        playerA.getPlayerStatsForUpdate(lockPlayer, 1);
        require(!historyA.getSettlementForUpdate(historyId, lockPlayer), "Incomplete primary key lookup");
    });
    tests.run("locking/ordinary-player-and-history-select-do-not-block", [&] {
        MySqlTransaction tx(a);
        TransactionGuard guard(tx);
        playerA.getPlayerStatsForUpdate(lockPlayer, 1);
        playerA.getPlayerStatsForUpdate(otherPlayer, 1);
        historyA.getSettlementForUpdate(historyId, otherPlayer);
        playerA.updatePlayerStats({lockPlayer, 1, 1, 1, 1, std::int64_t{20}, 1});
        equalPlayer(playerB.getPlayerStats(lockPlayer, 1), empty); // No dirty read or lock timeout.
        equalHistory(historyB.getSettlement(historyId, otherPlayer), win);
    });
    tests.run("locking/different-existing-players-lock-independently", [&] {
        MySqlTransaction txA(a), txB(b);
        TransactionGuard guardA(txA), guardB(txB);
        equalPlayer(playerA.getPlayerStatsForUpdate(lockPlayer, 1), empty);
        equalPlayer(playerB.getPlayerStatsForUpdate(otherPlayer, 1), played);
    });
    tests.run("locking/same-player-server-proves-wait-1205", [&] {
        MySqlTransaction txA(a), txB(b);
        TransactionGuard guardA(txA), guardB(txB);
        playerA.getPlayerStatsForUpdate(lockPlayer, 1);
        expectLockTimeout([&] { playerB.getPlayerStatsForUpdate(lockPlayer, 1); });
    });
    tests.run("locking/history-row-server-proves-wait-1205", [&] {
        MySqlTransaction txA(a), txB(b);
        TransactionGuard guardA(txA), guardB(txB);
        playerA.getPlayerStatsForUpdate(otherPlayer, 1);
        historyA.getSettlementForUpdate(historyId, otherPlayer);
        // Direct conflicting history read isolates the history record's lock.
        expectLockTimeout([&] { historyB.getSettlementForUpdate(historyId, otherPlayer); });
    });
    releaseAndRead(tests, config, schema, observer, true);
    releaseAndRead(tests, config, schema, observer, false);
    tests.run("locking/rr-old-snapshot-history-current-read", [&] {
        MySqlConnection reader(config.host, config.user, config.password, schema);
        MySqlConnection writer(config.host, config.user, config.password, schema);
        reader.getConnection().setTransactionIsolation(sql::TRANSACTION_REPEATABLE_READ);
        MySqlTransaction readTx(reader);
        TransactionGuard readGuard(readTx);
        MySqlMatchSettlementRepository historyReader(reader), historyWriter(writer);
        MySqlPlayerRepository playerReader(reader), playerWriter(writer);
        constexpr std::int64_t id = 7000000001LL;
        const MatchSettlement row{id, rrPlayer, 1, 1, true, 10, 20, 0, 1};
        require(!historyReader.getSettlement(id, rrPlayer), "History should initially be absent");
        {
            MySqlTransaction writeTx(writer);
            TransactionGuard writeGuard(writeTx);
            playerWriter.getPlayerStatsForUpdate(rrPlayer, 1);
            playerWriter.updatePlayerStats({rrPlayer, 1, 1, 1, 1, std::int64_t{20}, 1});
            historyWriter.insertSettlement(row);
            writeGuard.commit();
        }
        require(!historyReader.getSettlement(id, rrPlayer), "Plain SELECT lost the old RR snapshot");
        equalPlayer(playerReader.getPlayerStatsForUpdate(rrPlayer, 1), {rrPlayer, 1, 1, 1, 1, std::int64_t{20}, 1});
        equalHistory(historyReader.getSettlementForUpdate(id, rrPlayer), row);
        require(!historyReader.getSettlement(id, rrPlayer), "Locking read must not replace the consistent snapshot");
    });
}
} // namespace

int main()
{
    std::cout << std::unitbuf;
    Config config;
    for (const auto& [name, field] : std::vector<std::pair<const char*, std::string*>>{
             {"GL_TEST_DB_HOST", &config.host}, {"GL_TEST_DB_USER", &config.user},
             {"GL_TEST_DB_PASSWORD", &config.password}, {"GL_TEST_DB_SCHEMA", &config.prefix}})
    {
        const auto* value = std::getenv(name);
        if (!value) { std::cout << "[SKIP] Missing " << name << "; locking cases executed=0\n"; return 77; }
        *field = value;
    }
    password = config.password;
    Tests tests;
    try
    {
        require(safePrefix(config.prefix), "GL_TEST_DB_SCHEMA must be a safe gl004_test_ prefix, max 32 characters");
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::ostringstream name;
        name << config.prefix << '_' << millis << '_' << std::hex << std::random_device{}();
        const auto schema = name.str();
        require(schema.size() <= 64, "Generated schema name too long");
        auto observer = connect(config);
        execute(*observer, "CREATE DATABASE `" + schema + "`");
        observer->setSchema(schema);
        std::cout << "LOCKING_TEST_DATABASE=" << schema << " (new; retained for audit)\n";
        std::cout << "SERVER_VERSION=" << scalar(*observer, "SELECT VERSION()") << '\n';
        if (!tests.run("locking/initialize-existing-fixture-mechanism", [&] {
                runScript(*observer, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*observer, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
                execute(*observer, "INSERT INTO player_season_stats(uid,season_id) VALUES(100100001,1),(100100003,1)");
                execute(*observer, "INSERT INTO player_season_stats VALUES(100100002,1,93,60,100,5000000001,100)");
                execute(*observer, "INSERT INTO match_settlements VALUES"
                    "(9007199254740993,100100002,1,7,1,5000000001,5000000002,92,93),"
                    "(5000000002,100100002,1,8,0,10,20,93,92)");
            })) return tests.finish();
        lockingCases(tests, config, schema, *observer);
    }
    catch (const sql::SQLException& e)
    {
        tests.run("locking/setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) + " state=" + e.getSQLState() +
                                     " " + sanitized(e.what()));
        });
    }
    catch (const std::exception& e)
    {
        tests.run("locking/setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); });
    }
    return tests.finish();
}
