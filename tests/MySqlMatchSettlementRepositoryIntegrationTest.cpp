#include "repository/MySqlMatchSettlementRepository.h"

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

static_assert(std::has_virtual_destructor_v<IMatchSettlementRepository>);
static_assert(std::is_abstract_v<IMatchSettlementRepository>);
static_assert(std::is_same_v<decltype(MatchSettlement::matchId), std::int64_t>);
static_assert(std::is_same_v<decltype(MatchSettlement::startTime), std::int64_t>);
static_assert(std::is_same_v<decltype(MatchSettlement::endTime), std::int64_t>);
static_assert(std::is_same_v<decltype(MatchSettlement::isWin), bool>);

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
        std::cout << "HISTORY_SUMMARY total=" << total_ << " passed=" << total_ - failed_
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

constexpr int player = 100080001, otherPlayer = 100080002;

void readEqual(IMatchSettlementRepository& repo, const MatchSettlement& expected)
{
    const auto actual = repo.getSettlement(expected.matchId, expected.uid);
    require(actual.has_value(), "Expected settlement not found");
    require(actual->matchId == expected.matchId, "matchId mismatch");
    require(actual->uid == expected.uid, "uid mismatch");
    require(actual->seasonId == expected.seasonId, "seasonId mismatch");
    require(actual->matchSequence == expected.matchSequence, "matchSequence mismatch");
    require(actual->isWin == expected.isWin, "isWin mismatch");
    require(actual->startTime == expected.startTime, "startTime mismatch");
    require(actual->endTime == expected.endTime, "endTime mismatch");
    require(actual->scoreBefore == expected.scoreBefore, "scoreBefore mismatch");
    require(actual->scoreAfter == expected.scoreAfter, "scoreAfter mismatch");
}

std::string snapshot(sql::Connection& connection)
{
    std::string data;
    for (const auto& query : {"SELECT * FROM seasons ORDER BY season_id",
                              "SELECT * FROM player_season_stats ORDER BY uid,season_id",
                              "SELECT * FROM match_settlements ORDER BY match_id,uid"})
    {
        std::unique_ptr<sql::Statement> stmt(connection.createStatement());
        std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery(query));
        while (rows->next())
            for (unsigned int column = 1; column <= rows->getMetaData()->getColumnCount(); ++column)
                data += rows->isNull(column) ? "<NULL>|" : rows->getString(column).asStdString() + '|';
        data += '\n';
    }
    return data;
}

template <class F> void expectSqlException(F&& operation, int code, const std::string& state)
{
    bool rejected = false;
    try
    {
        operation();
    }
    catch (const sql::SQLException& e)
    {
        // Restricted MySQL accounts can receive 1216 instead of detailed 1452.
        const bool foreignKey = code == 1452 && (e.getErrorCode() == 1452 || e.getErrorCode() == 1216);
        require(code == 0 || e.getErrorCode() == code || foreignKey,
                "Unexpected SQL error code=" + std::to_string(e.getErrorCode()));
        require(state.empty() || e.getSQLState() == state, "Unexpected SQLSTATE=" + e.getSQLState());
        std::cout << "EXPECTED_SQL_EXCEPTION code=" << e.getErrorCode() << " state=" << e.getSQLState() << '\n';
        rejected = true;
    }
    require(rejected, "Expected original sql::SQLException to propagate");
}

void repositoryTests(Tests& tests, const Config& config, const std::string& schema,
                     const std::string& emptySchema, sql::Connection& admin)
{
    MySqlConnection db(config.host, config.user, config.password, schema);
    MySqlMatchSettlementRepository implementation(db);
    IMatchSettlementRepository& repo = implementation;
    const MatchSettlement win{5000000001LL, player, 1, 7, true, 5000000123LL, 5000000456LL, 92, 93};
    const MatchSettlement loss{5000000002LL, player, 1, 8, false, 6000000123LL, 6000000456LL, 314, 313};

    tests.run("history/caller-connection-and-default-autocommit", [&] {
        require(db.getConnection().getAutoCommit(), "Unexpected default autocommit state");
        require(scalar(db.getConnection(), "SELECT DATABASE()") == schema, "Repository changed schema");
    });
    if (!tests.run("history/insert-win-all-nine-fields", [&] {
            repo.insertSettlement(win);
            readEqual(repo, win);
            // Independent SQL oracle prevents matching write/read mapping mistakes
            // from cancelling each other out in a simple round trip.
            require(scalar(admin, "SELECT COUNT(*) FROM match_settlements WHERE match_id=5000000001 "
                                  "AND uid=100080001 AND season_id=1 AND match_sequence=7 AND is_win=1 "
                                  "AND start_time=5000000123 AND end_time=5000000456 "
                                  "AND score_before=92 AND score_after=93") == "1", "Stored field mapping differs");
        }))
        return;
    tests.run("history/insert-loss-boolean-false", [&] {
        repo.insertSettlement(loss);
        readEqual(repo, loss);
        require(scalar(admin, "SELECT is_win FROM match_settlements WHERE match_id=5000000002 AND uid=100080001") ==
                    "0", "False BOOLEAN was not stored as zero");
    });
    tests.run("history/read-independently-inserted-sql-row", [&] {
        execute(admin, "INSERT INTO match_settlements VALUES(7000000001,100080002,2,19,0,7000000011,7000000022,735,734)");
        readEqual(repo, {7000000001LL, otherPlayer, 2, 19, false, 7000000011LL, 7000000022LL, 735, 734});
    });
    tests.run("history/composite-key-same-match-different-uid", [&] {
        auto row = win;
        row.uid = otherPlayer;
        row.matchSequence = 1;
        row.scoreBefore = 0;
        row.scoreAfter = 1;
        repo.insertSettlement(row);
        readEqual(repo, row);
        readEqual(repo, win);
    });
    tests.run("history/sequence-scoped-to-season", [&] {
        auto row = win;
        row.matchId = 5000000003LL;
        row.seasonId = 2;
        repo.insertSettlement(row);
        readEqual(repo, row);
        readEqual(repo, win);
    });
    const auto beforeReads = snapshot(admin);
    for (const auto& [id, uid] : std::vector<std::pair<std::int64_t, int>>{
             {99999, player}, {win.matchId, 100080003}, {0, player}, {-1, player},
             {std::numeric_limits<std::int64_t>::max(), player}, {win.matchId, -1}})
        tests.run("history/missing/" + std::to_string(id) + "/" + std::to_string(uid), [&] {
            require(!repo.getSettlement(id, uid), "Missing composite key must return nullopt");
        });
    tests.run("history/reads-preserve-data", [&] { require(snapshot(admin) == beforeReads, "Queries changed data"); });
    int sequence = 30;
    for (const std::int64_t id : {std::int64_t{1}, std::int64_t{2147483648LL},
                                 std::int64_t{9007199254740993LL}, std::numeric_limits<std::int64_t>::max()})
        tests.run("history/int64-boundaries/" + std::to_string(id), [&] {
            const MatchSettlement row{id, player, 1, sequence++, true,
                                      std::numeric_limits<std::int64_t>::max() - 1,
                                      std::numeric_limits<std::int64_t>::max(), 734, 735};
            repo.insertSettlement(row);
            readEqual(repo, row);
            require(scalar(admin, "SELECT end_time FROM match_settlements WHERE match_id=" +
                                      std::to_string(id) + " AND uid=100080001") == "9223372036854775807",
                    "BIGINT timestamp lost precision");
        });
    tests.run("history/int-sequence-max-and-min-time-score", [&] {
        const MatchSettlement row{8000000001LL, otherPlayer, 1, std::numeric_limits<int>::max(), false, 1, 2, 0, 0};
        repo.insertSettlement(row);
        readEqual(repo, row);
    });

    const auto rejectInsert = [&](const std::string& name, const MatchSettlement& row, int code,
                                  const std::string& state) {
        tests.run("history/reject/" + name, [&] {
            const auto before = snapshot(admin);
            expectSqlException([&] { repo.insertSettlement(row); }, code, state);
            require(snapshot(admin) == before, "Rejected insert polluted persisted data");
            readEqual(repo, win);
        });
    };
    rejectInsert("duplicate-primary-identical", win, 1062, "23000");
    auto conflicting = win;
    conflicting.matchSequence = 20;
    conflicting.isWin = false;
    conflicting.scoreBefore = 401;
    conflicting.scoreAfter = 400;
    rejectInsert("duplicate-primary-conflicting-payload", conflicting, 1062, "23000");
    auto duplicateSequence = win;
    duplicateSequence.matchId = 5000000099LL;
    rejectInsert("duplicate-player-season-sequence", duplicateSequence, 1062, "23000");
    auto invalid = MatchSettlement{8100000001LL, player, 1, 100, true, 10, 20, 0, 1};
    for (const auto& [name, uid, season] : std::vector<std::tuple<std::string, int, int>>{
             {"missing-player-foreign-key", 100080003, 1},
             {"missing-player-season-foreign-key", 100000001, 2}, {"missing-season-foreign-key", player, 999}})
    {
        auto row = invalid;
        row.uid = uid;
        row.seasonId = season;
        rejectInsert(name, row, 1452, "23000");
    }
    for (const std::int64_t id : {std::int64_t{0}, std::int64_t{-1}})
    {
        auto row = invalid;
        row.matchId = id;
        rejectInsert("nonpositive-match/" + std::to_string(id), row, 3819, "HY000");
    }
    for (const int value : {0, -1, std::numeric_limits<int>::min()})
    {
        auto row = invalid;
        row.matchSequence = value;
        rejectInsert("nonpositive-sequence/" + std::to_string(value), row, 3819, "HY000");
    }
    for (const int value : {-1, 736})
    {
        auto row = invalid;
        row.scoreBefore = value;
        rejectInsert("score-before/" + std::to_string(value), row, 3819, "HY000");
        row = invalid;
        row.scoreAfter = value;
        rejectInsert("score-after/" + std::to_string(value), row, 3819, "HY000");
    }
    for (const auto& [start, end] : std::vector<std::pair<std::int64_t, std::int64_t>>{{0, 20}, {10, 10}, {10, 9}})
    {
        auto row = invalid;
        row.startTime = start;
        row.endTime = end;
        rejectInsert("time/" + std::to_string(start) + "/" + std::to_string(end), row, 3819, "HY000");
    }
    tests.run("history/query-and-insert-missing-table-exceptions", [&] {
        MySqlConnection empty(config.host, config.user, config.password, emptySchema);
        MySqlMatchSettlementRepository missing(empty);
        expectSqlException([&] { missing.getSettlement(win.matchId, win.uid); }, 1146, "42S02");
        expectSqlException([&] { missing.insertSettlement(invalid); }, 1146, "42S02");
        readEqual(repo, win);
    });
    tests.run("history/query-and-insert-closed-connection-exceptions", [&] {
        MySqlConnection closed(config.host, config.user, config.password, schema);
        MySqlMatchSettlementRepository repository(closed);
        closed.getConnection().close();
        expectSqlException([&] { repository.getSettlement(win.matchId, win.uid); }, 0, "");
        expectSqlException([&] { repository.insertSettlement(invalid); }, 0, "");
        readEqual(repo, win);
    });
    tests.run("history/persistence-after-writer-reconnect", [&] {
        const MatchSettlement row{8200000001LL, otherPlayer, 1, 200, true, 10, 20, 24, 25};
        {
            MySqlConnection writer(config.host, config.user, config.password, schema);
            MySqlMatchSettlementRepository repository(writer);
            repository.insertSettlement(row);
        }
        MySqlConnection reader(config.host, config.user, config.password, schema);
        MySqlMatchSettlementRepository repository(reader);
        readEqual(repository, row);
    });
    tests.run("history/caller-owned-transaction-no-implicit-commit-or-rollback", [&] {
        // Test-only caller control, not a transaction manager or service integration.
        auto& connection = db.getConnection();
        const auto before = snapshot(admin);
        auto row = invalid;
        row.matchId = 8300000001LL;
        row.matchSequence = 201;
        connection.setAutoCommit(false);
        try
        {
            repo.insertSettlement(row);
            readEqual(repo, row);
            expectSqlException([&] { repo.insertSettlement(win); }, 1062, "23000");
            readEqual(repo, row); // A duplicate must not roll back the caller's pending row.
            require(!connection.getAutoCommit(), "Repository changed caller autocommit state");
            connection.rollback();
            require(!repo.getSettlement(row.matchId, row.uid), "Repository committed behind caller's back");
            connection.setAutoCommit(true);
        }
        catch (...)
        {
            connection.rollback();
            connection.setAutoCommit(true);
            throw;
        }
        require(snapshot(admin) == before, "Caller rollback did not preserve prior persisted data");
    });
}
} // namespace

int main()
{
    std::cout << std::unitbuf;
    Config config;
    for (const auto& [name, field] :
         std::vector<std::pair<const char*, std::string*>>{{"GL_TEST_DB_HOST", &config.host},
             {"GL_TEST_DB_USER", &config.user}, {"GL_TEST_DB_PASSWORD", &config.password},
             {"GL_TEST_DB_SCHEMA", &config.prefix}})
    {
        const auto* value = std::getenv(name);
        if (!value)
        {
            std::cout << "[SKIP] Missing " << name << "; history database cases executed=0.\n";
            return 77;
        }
        *field = value;
    }
    password = config.password;
    Tests tests;
    try
    {
        require(safePrefix(config.prefix), "GL_TEST_DB_SCHEMA must be a safe gl004_test_ prefix, max 32 characters");
        require(!config.host.empty() && !config.user.empty(), "Host and user must not be empty");
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::ostringstream name;
        name << config.prefix << '_' << millis << '_' << std::hex << std::random_device{}();
        const auto schema = name.str(), emptySchema = schema + "_e";
        require(emptySchema.size() <= 64, "Generated test schema name too long");
        auto admin = connect(config);
        execute(*admin, "CREATE DATABASE `" + schema + "`");
        execute(*admin, "CREATE DATABASE `" + emptySchema + "`");
        admin->setSchema(schema); // Only after successful creation; never select an existing schema.
        std::cout << "HISTORY_TEST_DATABASE=" << schema << " ERROR_FIXTURE_DATABASE=" << emptySchema
                  << " (new isolated databases; retained for audit)\n";
        std::cout << "SERVER_VERSION=" << scalar(*admin, "SELECT VERSION()") << '\n';
        if (!tests.run("history/initialize-canonical-schema-and-fixtures", [&] {
                const auto mode = scalar(*admin, "SELECT @@SESSION.sql_mode");
                require(mode.find("STRICT_TRANS_TABLES") != std::string::npos ||
                            mode.find("STRICT_ALL_TABLES") != std::string::npos, "Strict SQL mode required");
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
                execute(*admin, "INSERT INTO seasons VALUES(2,20,30,0)");
                execute(*admin, "INSERT INTO player_season_stats(uid,season_id) VALUES"
                                "(100080001,1),(100080001,2),(100080002,1),(100080002,2)");
                require(scalar(*admin, "SELECT COUNT(*) FROM match_settlements") == "0", "Expected empty history");
            }))
            return tests.finish();
        repositoryTests(tests, config, schema, emptySchema, *admin);
    }
    catch (const sql::SQLException& e)
    {
        tests.run("history/setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) +
                                    " state=" + e.getSQLState() + " " + sanitized(e.what()));
        });
    }
    catch (const std::exception& e)
    {
        tests.run("history/setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); });
    }
    return tests.finish();
}
