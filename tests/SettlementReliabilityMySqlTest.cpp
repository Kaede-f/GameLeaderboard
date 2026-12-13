#include "repository/MySqlMatchSettlementRepository.h"
#include "repository/MySqlPlayerRepository.h"
#include "repository/MySqlTransaction.h"
#include "repository/TransactionGuard.h"
#include "repository/MySqlSeasonRepository.h"
#include "repository/MySqlOutboxRepository.h"
#include "service/RankingEncoder.h"
#include "service/SettlementService.h"
#include "support/SettlementTestSupport.h"
#include <condition_variable>
#include <mutex>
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
        std::cout << "RELIABILITY_SUMMARY total=" << total_ << " passed=" << total_ - failed_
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

// Bounded rendezvous: all participants must reach the same logical operation,
// not merely spend a chosen amount of time asleep.
class Gate
{
public:
    explicit Gate(int participants) : participants_(participants) {}
    void arrive()
    {
        std::unique_lock lock(mutex_);
        if (++arrived_ == participants_) { open_ = true; cv_.notify_all(); }
        if (!cv_.wait_for(lock, std::chrono::seconds(8), [&] { return open_ || aborted_; }) || aborted_)
            throw std::runtime_error("Concurrent test rendezvous failed/timed out");
    }
    void abort()
    {
        std::lock_guard lock(mutex_);
        aborted_ = true;
        cv_.notify_all();
    }
    int arrived() { std::lock_guard lock(mutex_); return arrived_; }
private:
    int participants_, arrived_ = 0;
    bool open_ = false, aborted_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
};

struct Outcome
{
    SettlementResponse response{};
    TransactionState state = TransactionState::Idle;
    int sqlCode = 0;
    std::string sqlState;
    std::string duringIsolation;
    bool restored = false;
};

class ObservedHistory final : public IMatchSettlementRepository
{
public:
    ObservedHistory(MySqlMatchSettlementRepository& inner, MySqlConnection& db, Outcome& outcome, Gate* missingGate = nullptr,
                    bool rejectInsert = false)
        : inner_(inner), db_(db), outcome_(outcome), missingGate_(missingGate), rejectInsert_(rejectInsert) {}
    std::optional<MatchSettlement> getSettlement(std::int64_t id, int uid) override
    { return inner_.getSettlement(id, uid); }
    std::optional<MatchSettlement> getSettlementForUpdate(std::int64_t id, int uid) override
    {
        auto row = inner_.getSettlementForUpdate(id, uid);
        outcome_.duringIsolation = scalar(db_.getConnection(), "SELECT @@SESSION.transaction_isolation");
        if (missingGate_)
        {
            require(!row, "Gap experiment requires two missing keys");
            missingGate_->arrive(); // Both gap searches have completed before either insert.
        }
        return row;
    }
    void insertSettlement(const MatchSettlement& row) override
    {
        auto input = row;
        if (rejectInsert_) input.matchSequence = 0; // Real CHECK failure after real player UPDATE.
        try { inner_.insertSettlement(input); }
        catch (const sql::SQLException& e)
        {
            outcome_.sqlCode = e.getErrorCode();
            outcome_.sqlState = e.getSQLState();
            throw;
        }
    }
private:
    MySqlMatchSettlementRepository& inner_;
    MySqlConnection& db_;
    Outcome& outcome_;
    Gate* missingGate_;
    bool rejectInsert_;
};

constexpr std::int64_t start = 1795564800;

SettlementRequest request(int uid, std::int64_t id, bool win = true)
{ return {id, uid, 1, 1, win, start + 10, start + 20}; }

// Negative control only: keep the old RR schedule reproducible after Service
// starts requesting RC. Production never bypasses the requested isolation.
class DefaultIsolationControl final : public ITransaction
{
public:
    explicit DefaultIsolationControl(MySqlTransaction& inner) : inner_(inner) {}
    void begin(TransactionIsolation = TransactionIsolation::Default) override { inner_.begin(); }
    void commit() override { inner_.commit(); }
    void rollback() override { inner_.rollback(); }
    TransactionState state() const noexcept override { return inner_.state(); }
private:
    MySqlTransaction& inner_;
};

Outcome runRequest(const Config& config, const std::string& schema, SettlementRequest request,
                   Gate* startGate = nullptr, Gate* missingGate = nullptr,
                   sql::enum_transaction_isolation isolation = sql::TRANSACTION_REPEATABLE_READ,
                   bool rejectInsert = false, bool forceDefault = false)
{
    auto* driver = sql::mysql::get_driver_instance();
    driver->threadInit();
    struct EndThread { sql::Driver* driver; ~EndThread() { driver->threadEnd(); } } end{driver};
    try
    {
        MySqlConnection db(config.host, config.user, config.password, schema);
        db.getConnection().setTransactionIsolation(isolation);
        const auto originalIsolation = scalar(db.getConnection(), "SELECT @@SESSION.transaction_isolation");
        require(originalIsolation == (isolation == sql::TRANSACTION_REPEATABLE_READ ? "REPEATABLE-READ" :
            isolation == sql::TRANSACTION_READ_COMMITTED ? "READ-COMMITTED" : "SERIALIZABLE"), "Unexpected test baseline");
        execute(db.getConnection(), "SET SESSION innodb_lock_wait_timeout=5");
        MySqlPlayerRepository players(db);
        MySqlSeasonRepository seasons(db);
        MySqlMatchSettlementRepository history(db);
        MySqlOutboxRepository outbox(db);
        Outcome outcome;
        ObservedHistory observed(history, db, outcome, missingGate, rejectInsert);
        MySqlTransaction transaction(db);
        DefaultIsolationControl control(transaction);
        SettlementService service(players, seasons, observed, outbox);
        if (startGate) startGate->arrive();
        outcome.response = service.settle(request, forceDefault ? static_cast<ITransaction&>(control) : transaction);
        outcome.state = transaction.state();
        outcome.restored = db.isUsable() && db.getConnection().getAutoCommit() &&
                            db.getConnection().getTransactionIsolation() == isolation &&
                            scalar(db.getConnection(), "SELECT @@SESSION.transaction_isolation") == originalIsolation &&
                            scalar(db.getConnection(), "SELECT @@SESSION.autocommit") == "1";
        return outcome;
    }
    catch (...)
    {
        if (startGate) startGate->abort();
        if (missingGate) missingGate->abort();
        throw;
    }
}

void fixture(sql::Connection& db, int uid)
{ execute(db, "INSERT INTO player_season_stats(uid,season_id) VALUES(" + std::to_string(uid) + ",1)"); }

void persisted(sql::Connection& db, const SettlementRequest& q, bool success)
{
    const auto key = " WHERE uid=" + std::to_string(q.uid) + " AND season_id=1";
    const auto fields = success
        ? (q.isWin ? " AND score=1 AND wins=1 AND total_games=1 AND highest_score=1"
                   : " AND score=0 AND wins=0 AND total_games=1 AND highest_score=0")
        : " AND score=0 AND wins=0 AND total_games=0 AND highest_score=0";
    const auto time = success ? " AND score_reached_at=" + std::to_string(q.endTime)
                              : std::string(" AND score_reached_at IS NULL");
    require(scalar(db, "SELECT COUNT(*) FROM player_season_stats" + key + fields + time) == "1",
            "Persisted score/wins/games/highest/reached timestamp differs");
    require(scalar(db, "SELECT COUNT(*) FROM match_settlements" + key) == (success ? "1" : "0"),
            "History/player commit outcomes differ");
    require(scalar(db, "SELECT COUNT(*) FROM leaderboard_outbox" + key) == (success ? "1" : "0"),
            "Outbox/history/player commit outcomes differ");
    if (success)
    {
        const auto seasonStart = std::stoll(scalar(db, "SELECT start_time FROM seasons WHERE season_id=1"));
        const auto encoded = encodeRankingScore(q.isWin ? 1 : 0, q.isWin ? 1000 : 0,
                                                static_cast<int>(q.endTime - seasonStart));
        require(scalar(db, "SELECT COUNT(*) FROM leaderboard_outbox" + key + " AND match_sequence=1 "
            "AND encoded_score=" + std::to_string(encoded) + " AND status=0 AND retry_count=0 "
            "AND completed_at IS NULL AND created_at>0 AND next_retry_at=created_at") == "1",
            "Concurrent Outbox payload/version/metadata mismatch");
    }
    if (success)
        require(scalar(db, "SELECT COUNT(*) FROM match_settlements" + key +
            " AND match_id=" + std::to_string(q.matchId) + " AND match_sequence=1 AND is_win=" +
            (q.isWin ? "1" : "0") + " AND start_time=" + std::to_string(q.startTime) +
            " AND end_time=" + std::to_string(q.endTime) + " AND score_before=0 AND score_after=" +
            (q.isWin ? "1" : "0")) == "1", "History request/score fields differ");
}

void gapExperiment(Tests& tests, const Config& config, const std::string& schema, sql::Connection& observer,
                    sql::enum_transaction_isolation isolation, int uid, std::int64_t id)
{
    const bool rr = isolation == sql::TRANSACTION_REPEATABLE_READ;
    tests.run(rr ? "gap/RR-controlled-deadlock" : "gap/RC-same-schedule-two-commits", [&] {
        auto a = request(uid, id), b = request(uid + 1, id + 1);
        fixture(observer, a.uid);
        fixture(observer, b.uid);
        Gate missing(2);
        auto one = std::async(std::launch::async, [&] { return runRequest(config, schema, a, nullptr, &missing,
            sql::TRANSACTION_REPEATABLE_READ, false, rr); });
        auto two = std::async(std::launch::async, [&] { return runRequest(config, schema, b, nullptr, &missing,
            sql::TRANSACTION_REPEATABLE_READ, false, rr); });
        require(one.wait_for(std::chrono::seconds(12)) == std::future_status::ready &&
                    two.wait_for(std::chrono::seconds(12)) == std::future_status::ready, "Gap workers exceeded deadline");
        const auto x = one.get(), y = two.get();
        require(missing.arrived() == 2, "Missing-key reads were not synchronized");
        std::cout << "GAP_EVIDENCE isolation=" << (rr ? "RR" : "RC") << " codes=" << x.sqlCode << ',' << y.sqlCode
                  << " states=" << x.sqlState << ',' << y.sqlState << " actual=" << x.duringIsolation << ','
                  << y.duringIsolation << " original_RR_restored=" << (x.restored && y.restored) << '\n';
        require(x.duringIsolation == (rr ? "REPEATABLE-READ" : "READ-COMMITTED") &&
                    y.duringIsolation == x.duringIsolation, "Experiment used wrong isolation");
        if (rr)
        {
            require((x.sqlCode == 1213) != (y.sqlCode == 1213), "Expected exactly one real deadlock victim (1213)");
            const auto& winner = x.sqlCode == 1213 ? y : x;
            const auto& victim = x.sqlCode == 1213 ? x : y;
            require(winner.response.status == SettlementStatus::Success && victim.response.status == SettlementStatus::DatabaseError,
                    "Unexpected Service responses to deadlock");
            require(victim.sqlState == "40001", "Deadlock SQLSTATE must be 40001");
        }
        else
            require(x.response.status == SettlementStatus::Success && y.response.status == SettlementStatus::Success &&
                        x.sqlCode == 0 && y.sqlCode == 0, "RC candidate did not commit both players");
        require(x.restored && y.restored, "Connection state not reusable after experiment");
        persisted(observer, a, x.response.status == SettlementStatus::Success);
        persisted(observer, b, y.response.status == SettlementStatus::Success);
    });
}

std::vector<Outcome> concurrent(const Config& config, const std::string& schema,
                                 const std::vector<SettlementRequest>& requests)
{
    Gate startGate(static_cast<int>(requests.size()));
    std::vector<std::future<Outcome>> jobs;
    for (const auto& request : requests)
        jobs.push_back(std::async(std::launch::async, [&, request] { return runRequest(config, schema, request, &startGate); }));
    std::vector<Outcome> outcomes;
    for (auto& job : jobs)
    {
        require(job.wait_for(std::chrono::seconds(15)) == std::future_status::ready, "Concurrent worker exceeded deadline");
        outcomes.push_back(job.get());
    }
    require(startGate.arrived() == static_cast<int>(requests.size()), "Workers did not synchronize");
    for (std::size_t i = 0; i < outcomes.size(); ++i)
    {
        const auto& result = outcomes[i];
        require(result.response.matchId == requests[i].matchId && result.response.uid == requests[i].uid,
                "Response identity differs");
        require(result.restored && result.duringIsolation == "READ-COMMITTED", "Service did not scope/restore RC");
    }
    return outcomes;
}

void serviceCases(Tests& tests, const Config& config, const std::string& schema, sql::Connection& observer)
{
    const auto single = [&](SettlementRequest request,
                            sql::enum_transaction_isolation baseline = sql::TRANSACTION_REPEATABLE_READ,
                            bool reject = false) {
        auto job = std::async(std::launch::async, [&, request, baseline, reject] {
            return runRequest(config, schema, request, nullptr, nullptr, baseline, reject);
        });
        require(job.wait_for(std::chrono::seconds(15)) == std::future_status::ready, "Single worker exceeded deadline");
        return job.get(); // Driver threadEnd runs only on the dedicated worker.
    };
    tests.run("service/concurrent-identical-request-three-workers", [&] {
        const auto q = request(100120010, 3200001);
        fixture(observer, q.uid);
        const auto outcomes = concurrent(config, schema, {q, q, q});
        int committed = 0, replayed = 0;
        for (const auto& r : outcomes)
        {
            require(r.response.status == SettlementStatus::Success, "Identical retry failed");
            committed += r.state == TransactionState::Committed;
            replayed += r.state == TransactionState::RolledBack;
        }
        require(committed == 1 && replayed == 2, "Retry did not produce exactly one new commit");
        persisted(observer, q, true);
    });
    tests.run("service/concurrent-primary-key-conflict", [&] {
        auto a = request(100120011, 3200002), b = a;
        b.isWin = false;
        fixture(observer, a.uid);
        const auto result = concurrent(config, schema, {a, b});
        const bool aWon = result[0].response.status == SettlementStatus::Success;
        require(result[aWon ? 1 : 0].response.status == SettlementStatus::RequestConflict &&
                    result[aWon ? 0 : 1].response.status == SettlementStatus::Success,
                "Expected one Success and one RequestConflict");
        persisted(observer, aWon ? a : b, true);
    });
    tests.run("service/concurrent-primary-key-conflict-across-seasons", [&] {
        constexpr int uid = 100120030;
        execute(observer, "INSERT INTO seasons VALUES(2,1795565800,1795566800,0)");
        execute(observer, "INSERT INTO player_season_stats(uid,season_id) VALUES(100120030,1),(100120030,2)");
        auto a = request(uid, 3200003), b = a;
        b.seasonId = 2;
        b.startTime += 1000;
        b.endTime += 1000;
        Gate missing(2);
        auto first = std::async(std::launch::async, [&] { return runRequest(config, schema, a, nullptr, &missing); });
        auto second = std::async(std::launch::async, [&] { return runRequest(config, schema, b, nullptr, &missing); });
        require(first.wait_for(std::chrono::seconds(15)) == std::future_status::ready &&
                    second.wait_for(std::chrono::seconds(15)) == std::future_status::ready, "Cross-season workers timed out");
        const auto x = first.get(), y = second.get();
        require(x.response.matchId == a.matchId && y.response.matchId == b.matchId &&
                    x.response.uid == uid && y.response.uid == uid, "Cross-season response identity differs");
        std::cout << "CROSS_SEASON_EVIDENCE codes=" << x.sqlCode << ',' << y.sqlCode
                  << " statuses=" << static_cast<int>(x.response.status) << ',' << static_cast<int>(y.response.status) << '\n';
        const bool aWon = x.response.status == SettlementStatus::Success;
        require((aWon ? y.sqlCode : x.sqlCode) == 1062 &&
                    (aWon ? y.sqlState : x.sqlState) == "23000" &&
                    (aWon ? x.sqlCode : y.sqlCode) == 0,
                "Cross-season conflict must capture one actual duplicate-key error 1062/23000");
        require((aWon ? y.response.status : x.response.status) == SettlementStatus::RequestConflict &&
                    (aWon ? x.response.status : y.response.status) == SettlementStatus::Success,
                "Same primary key must produce one Success and one RequestConflict across season locks");
        const auto winner = aWon ? a : b;
        require(x.restored && y.restored && missing.arrived() == 2, "Cross-season connection/gate state invalid");
        require(scalar(observer, "SELECT COUNT(*) FROM match_settlements WHERE match_id=3200003 AND uid=100120030") == "1",
                "Cross-season conflict wrote multiple histories");
        for (int season : {1, 2})
        {
            const bool won = season == winner.seasonId;
            const auto key = " WHERE uid=100120030 AND season_id=" + std::to_string(season);
            const auto fields = won ? " AND score=1 AND wins=1 AND total_games=1 AND highest_score=1"
                                    : " AND score=0 AND wins=0 AND total_games=0 AND highest_score=0 AND score_reached_at IS NULL";
            require(scalar(observer, "SELECT COUNT(*) FROM player_season_stats" + key + fields +
                (won ? " AND score_reached_at=" + std::to_string(winner.endTime) : "")) == "1",
                    "Losing season retained partial player update");
            require(scalar(observer, "SELECT COUNT(*) FROM leaderboard_outbox" + key) == (won ? "1" : "0"),
                    "Cross-season loser retained an event or winner lost its event");
        }
        require(scalar(observer, "SELECT COUNT(*) FROM match_settlements WHERE match_id=3200003 AND uid=100120030 "
            "AND season_id=" + std::to_string(winner.seasonId) + " AND match_sequence=1 AND is_win=1 AND start_time=" +
            std::to_string(winner.startTime) + " AND end_time=" + std::to_string(winner.endTime) +
            " AND score_before=0 AND score_after=1") == "1", "Cross-season winner history differs");
    });
    tests.run("service/different-players-three-workers", [&] {
        const std::vector<SettlementRequest> requests{request(100120012, 3200010),
            request(100120013, 3200011, false), request(100120014, 3200012)};
        for (const auto& q : requests) fixture(observer, q.uid);
        const auto outcomes = concurrent(config, schema, requests);
        for (std::size_t i = 0; i < requests.size(); ++i)
        {
            require(outcomes[i].response.status == SettlementStatus::Success &&
                        outcomes[i].state == TransactionState::Committed, "Independent player failed");
            persisted(observer, requests[i], true);
        }
    });
    tests.run("service/history-check-failure-rolls-back-real-update", [&] {
        const auto q = request(100120015, 3200020);
        fixture(observer, q.uid);
        const auto failed = single(q, sql::TRANSACTION_REPEATABLE_READ, true);
        require(failed.response.status == SettlementStatus::DatabaseError && failed.sqlCode == 3819 &&
                    failed.state == TransactionState::RolledBack && failed.restored, "History failure not rolled back/restored");
        persisted(observer, q, false);
        const auto retry = single(q);
        require(retry.response.status == SettlementStatus::Success && retry.restored, "Fresh retry failed");
        persisted(observer, q, true);
    });
    for (const auto baseline : {sql::TRANSACTION_SERIALIZABLE, sql::TRANSACTION_READ_COMMITTED})
        tests.run("service/restore-baseline/" + std::to_string(static_cast<int>(baseline)), [&] {
            const auto q = request(100120020 + static_cast<int>(baseline), 3200030 + static_cast<int>(baseline));
            fixture(observer, q.uid);
            const auto result = single(q, baseline);
            require(result.response.status == SettlementStatus::Success && result.restored &&
                        result.duringIsolation == "READ-COMMITTED", "Requested RC or original isolation restoration failed");
            persisted(observer, q, true);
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
        if (!value) { std::cout << "[SKIP] Missing " << name << "; reliability cases executed=0\n"; return 77; }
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
        std::cout << "RELIABILITY_TEST_DATABASE=" << schema << " (new; retained for audit)\n";
        std::cout << "SERVER_VERSION=" << scalar(*observer, "SELECT VERSION()") << '\n';
        if (!tests.run("reliability/initialize-existing-fixtures", [&] {
                runScript(*observer, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*observer, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
            })) return tests.finish();
        gapExperiment(tests, config, schema, *observer, sql::TRANSACTION_REPEATABLE_READ, 100120001, 1200001);
        gapExperiment(tests, config, schema, *observer, sql::TRANSACTION_READ_COMMITTED, 100120003, 2200001);
        serviceCases(tests, config, schema, *observer);
    }
    catch (const std::exception& e)
    { tests.run("reliability/setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); }); }
    return tests.finish();
}
