#include "repository/MySqlPlayerRepository.h"
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
std::string secret;
std::string sanitized(std::string message)
{
    if (!secret.empty())
        for (std::size_t pos = 0; (pos = message.find(secret, pos)) != std::string::npos; pos += 10)
            message.replace(pos, secret.size(), "<redacted>");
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
        ++total;
        try
        {
            body();
            std::cout << "[PASS] " << name << '\n';
            return true;
        }
        catch (const sql::SQLException &e)
        {
            std::cerr << "[FAIL] " << name << ": SQL code=" << e.getErrorCode()
                      << " state=" << e.getSQLState() << " " << sanitized(e.what()) << '\n';
        }
        catch (const std::exception &e)
        {
            std::cerr << "[FAIL] " << name << ": " << sanitized(e.what()) << '\n';
        }
        ++failed;
        return false;
    }
    int finish() const
    {
        std::cout << "SUMMARY total=" << total << " passed=" << total - failed << " failed=" << failed
                  << '\n';
        return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    int total = 0, failed = 0;
};

// A caller-selected test prefix, never the name of an existing schema.
bool safePrefix(const std::string &prefix)
{
    if (!prefix.starts_with("gl004_test_") || prefix.size() > 32)
        return false;
    for (const unsigned char c : prefix)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    return true;
}
int safetyTests()
{
    Tests tests;
    const std::vector<std::pair<std::string, bool>> cases{
        {"gl004_test_local", true},
        {"gl004_test_", true},
        {std::string("gl004_test_") + std::string(21, 'a'), true},
        {"", false},
        {"game_leaderboard", false},
        {"mysql", false},
        {"sys", false},
        {"information_schema", false},
        {"performance_schema", false},
        {"GL004_TEST_x", false},
        {"gl004_test_x`", false},
        {"gl004_test_x;DROP DATABASE x", false},
        {"gl004_test_x y", false},
        {"gl004_test_x/y", false},
        {"gl004_test_x\\y", false},
        {"gl004_test_x\ny", false},
        {std::string("gl004_test_") + std::string(22, 'a'), false}};
    for (std::size_t i = 0; i < cases.size(); ++i)
        tests.run("schema-prefix-guard/" + std::to_string(i + 1), [&] {
            require(safePrefix(cases[i].first) == cases[i].second,
                    "Unsafe prefix accepted or safe prefix rejected");
        });
    return tests.finish();
}
struct Config
{
    std::string host, user, password, prefix;
};
std::unique_ptr<sql::Connection> connect(const Config &config, int foundRows = -1)
{
    sql::ConnectOptionsMap options;
    options["hostName"] = config.host;
    options["userName"] = config.user;
    options["password"] = config.password;
    options["OPT_CONNECT_TIMEOUT"] = 5;
    options["OPT_READ_TIMEOUT"] = 10;
    options["OPT_WRITE_TIMEOUT"] = 10;
    if (foundRows >= 0)
        options["CLIENT_FOUND_ROWS"] = foundRows != 0;
    return std::unique_ptr<sql::Connection>(sql::mysql::get_driver_instance()->connect(options));
}
void execute(sql::Connection &conn, const std::string &query)
{
    std::unique_ptr<sql::Statement> stmt(conn.createStatement());
    stmt->execute(query);
}
std::string scalar(sql::Connection &conn, const std::string &query)
{
    std::unique_ptr<sql::Statement> stmt(conn.createStatement());
    std::unique_ptr<sql::ResultSet> result(stmt->executeQuery(query));
    require(result->next(), "Scalar query returned no row");
    return result->getString(1).asStdString();
}
// Narrow runner for the project's simple SQL scripts, not a generic SQL parser.
// No routines/DELIMITER; comments occupy complete lines. Stop at first failure.
void runScript(sql::Connection &conn, const std::string &file)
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
            execute(conn, line);
}
std::string snapshot(sql::Connection &conn)
{
    std::string data;
    for (const auto &query : {"SELECT * FROM seasons ORDER BY season_id",
                              "SELECT * FROM player_season_stats ORDER BY uid,season_id",
                              "SELECT * FROM match_settlements ORDER BY match_id,uid"})
    {
        std::unique_ptr<sql::Statement> stmt(conn.createStatement());
        std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery(query));
        const auto columns = rows->getMetaData()->getColumnCount();
        data += query;
        while (rows->next())
        {
            for (unsigned int column = 1; column <= columns; ++column)
            {
                if (rows->isNull(column))
                    data += "[NULL]";
                else
                {
                    const auto value = rows->getString(column).asStdString();
                    data += '[' + std::to_string(value.size()) + ':' + value + ']';
                }
            }
            data += '\n';
        }
    }
    return data;
}
template <class F> void rejectedWithoutPollution(sql::Connection &conn, int code, F &&operation)
{
    const auto before = snapshot(conn);
    bool rejected = false;
    try
    {
        operation();
    }
    catch (const sql::SQLException &e)
    {
        // Both server errors mean a missing FK parent. MySQL may hide detailed
        // 1452 diagnostics behind 1216 for a restricted account; do not grant
        // additional privileges just to obtain a different diagnostic number.
        const bool foreignKey = code == 1452 && (e.getErrorCode() == 1452 || e.getErrorCode() == 1216) &&
                                e.getSQLState() == "23000";
        require(code == 1452 ? foreignKey : e.getErrorCode() == code,
                "Wrong SQL error: expected=" + std::to_string(code) +
                    " actual=" + std::to_string(e.getErrorCode()) + " state=" + e.getSQLState());
        std::cout << "REJECTED expected=" << code << " actual=" << e.getErrorCode()
                  << " state=" << e.getSQLState() << '\n';
        rejected = true;
    }
    require(rejected, "Expected SQL rejection code=" + std::to_string(code) + "; write succeeded");
    require(snapshot(conn) == before, "Rejected write polluted one or more tables");
}
void equal(const PlayerSeasonStats &a, const PlayerSeasonStats &e)
{
    require(a.uid == e.uid && a.seasonId == e.seasonId && a.score == e.score && a.wins == e.wins &&
                a.totalGames == e.totalGames && a.scoreReachedAt == e.scoreReachedAt &&
                a.highestScore == e.highestScore,
            "PlayerSeasonStats field mismatch (including optional timestamp)");
}
void readEqual(MySqlPlayerRepository &repo, const PlayerSeasonStats &expected)
{
    auto row = repo.getPlayerStats(expected.uid, expected.seasonId);
    require(row.has_value(), "Expected player/season record missing");
    equal(*row, expected);
}
PlayerSeasonStats played(int uid, int season = 1)
{
    return {uid, season, 93, 6, 10, std::int64_t{1795620000}, 100};
}

void schemaTests(Tests &tests, sql::Connection &conn)
{
    tests.run("schema/three-innodb-tables", [&] {
        require(scalar(conn, "SELECT COUNT(*) FROM information_schema.tables WHERE table_schema=DATABASE() "
                             "AND table_name IN ('seasons','player_season_stats','match_settlements') "
                             "AND engine='InnoDB'") == "3",
                "Expected three InnoDB tables");
    });
    tests.run("schema/17-enforced-checks", [&] {
        require(scalar(conn, "SELECT COUNT(*) FROM information_schema.table_constraints WHERE "
                             "constraint_schema=DATABASE() AND table_name IN "
                             "('seasons','player_season_stats','match_settlements') "
                             "AND constraint_type='CHECK' AND enforced='YES'") ==
                    "17",
                "All 17 original-table CHECK constraints must be enforced");
    });
    tests.run("schema/only-timestamp-nullable", [&] {
        require(scalar(conn, "SELECT COUNT(*) FROM information_schema.columns WHERE table_schema=DATABASE() "
                             "AND table_name IN ('seasons','player_season_stats','match_settlements') "
                             "AND is_nullable='YES'") == "1",
                "Wrong nullable column count");
        require(scalar(conn, "SELECT column_name FROM information_schema.columns WHERE "
                             "table_schema=DATABASE() AND table_name IN "
                             "('seasons','player_season_stats','match_settlements') "
                             "AND is_nullable='YES'") == "score_reached_at",
                "Wrong nullable column");
    });
    for (const auto &[table, key] :
         std::vector<std::pair<std::string, std::string>>{{"seasons", "season_id"},
                                                          {"player_season_stats", "uid,season_id"},
                                                          {"match_settlements", "match_id,uid"}})
        tests.run("schema/primary-key/" + table, [&] {
            require(scalar(conn, "SELECT GROUP_CONCAT(column_name ORDER BY seq_in_index) FROM "
                                 "information_schema.statistics WHERE table_schema=DATABASE() AND "
                                 "index_name='PRIMARY' AND table_name='" +
                                     table + "'") == key,
                    "Wrong primary key/order");
            std::unique_ptr<sql::Statement> stmt(conn.createStatement());
            std::unique_ptr<sql::ResultSet> row(stmt->executeQuery("SHOW CREATE TABLE " + table));
            require(row->next(), "SHOW CREATE TABLE failed");
            std::cout << "DDL " << table << '\n' << row->getString(2) << '\n';
        });
    tests.run("schema/season-index", [&] {
        require(scalar(conn, "SELECT COUNT(*) FROM information_schema.statistics WHERE "
                             "table_schema=DATABASE() AND table_name='player_season_stats' AND "
                             "index_name='idx_player_season_stats_season' AND column_name='season_id'") ==
                    "1",
                "Missing season index");
    });
    tests.run("schema/foreign-keys", [&] {
        require(scalar(conn, "SELECT COUNT(*) FROM information_schema.referential_constraints WHERE "
                             "constraint_schema=DATABASE()") == "2",
                "Expected two foreign keys");
    });
    tests.run("schema/reexecute-preserves-data", [&] {
        const auto before = snapshot(conn);
        runScript(conn, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
        require(snapshot(conn) == before, "Reexecuting schema changed data");
    });
    tests.run("seed/reexecute-rejects-duplicate-preserves-data", [&] {
        const auto before = snapshot(conn);
        bool rejected = false;
        try
        {
            runScript(conn, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
        }
        catch (const sql::SQLException &e)
        {
            conn.rollback();
            require(e.getErrorCode() == 1062, "Seed retry: unexpected error");
            rejected = true;
        }
        require(rejected, "Seed retry must reject duplicates");
        require(snapshot(conn) == before, "Seed retry changed data");
    });
    for (const auto &[name, values] :
         std::vector<std::pair<std::string, std::string>>{{"id-zero", "0,10,20,0"},
                                                          {"id-negative", "-1,10,20,0"},
                                                          {"start-zero", "30,0,20,0"},
                                                          {"start-negative", "30,-1,20,0"},
                                                          {"end-equal", "30,20,20,0"},
                                                          {"end-before", "30,20,19,0"},
                                                          {"status-negative", "30,10,20,-1"},
                                                          {"status-high", "30,10,20,3"}})
        tests.run("seasons/reject/" + name, [&] {
            rejectedWithoutPollution(conn, 3819,
                                     [&] { execute(conn, "INSERT INTO seasons VALUES(" + values + ")"); });
        });
    tests.run("seasons/default-status", [&] {
        execute(conn, "INSERT INTO seasons(season_id,start_time,end_time) VALUES(2,1803340800,1811116800)");
        require(scalar(conn, "SELECT status FROM seasons WHERE season_id=2") == "0",
                "Status default must be zero");
    });
    tests.run("seasons/status-one-and-two", [&] {
        execute(conn, "INSERT INTO seasons VALUES(3,10,20,1),(4,20,30,2)");
        require(scalar(conn, "SELECT SUM(status) FROM seasons WHERE season_id IN (3,4)") == "3",
                "Legal status rejected");
    });
    for (const auto &[table, values] : std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"seasons", {"31", "10", "20", "0"}},
             {"player_season_stats", {"100020000", "1", "0", "0", "0", "NULL", "0"}},
             {"match_settlements", {"9010", "100000001", "1", "2", "1", "10", "20", "0", "0"}}})
        for (std::size_t column = 0; column < values.size(); ++column)
        {
            if (table == "player_season_stats" && column == 5)
                continue;
            tests.run("schema/not-null/" + table + "/" + std::to_string(column + 1), [&] {
                std::string joined;
                for (std::size_t i = 0; i < values.size(); ++i)
                    joined += (i ? "," : "") + (i == column ? "NULL" : values[i]);
                rejectedWithoutPollution(
                    conn, 1048, [&] { execute(conn, "INSERT INTO " + table + " VALUES(" + joined + ")"); });
            });
        }
    tests.run("settlements/valid-row", [&] {
        execute(conn, "INSERT INTO match_settlements VALUES(9001,100000001,1,1,1,10,20,0,735)");
        require(scalar(conn, "SELECT COUNT(*) FROM match_settlements WHERE match_id=9001") == "1",
                "Valid settlement missing");
    });
    for (const auto &[name, column, value, code] :
         std::vector<std::tuple<std::string, int, std::string, int>>{{"match-zero", 0, "0", 3819},
                                                                     {"match-negative", 0, "-1", 3819},
                                                                     {"win-high", 4, "2", 3819},
                                                                     {"win-negative", 4, "-1", 3819},
                                                                     {"start-zero", 5, "0", 3819},
                                                                     {"start-negative", 5, "-1", 3819},
                                                                     {"end-equal", 6, "10", 3819},
                                                                     {"end-before", 6, "9", 3819},
                                                                     {"score-before-negative", 7, "-1", 3819},
                                                                     {"score-before-high", 7, "736", 3819},
                                                                     {"score-after-negative", 8, "-1", 3819},
                                                                     {"score-after-high", 8, "736", 3819},
                                                                     {"foreign-uid", 1, "100099999", 1452},
                                                                     {"foreign-player-season", 2, "2", 1452}})
        tests.run("settlements/reject/" + name, [&] {
            auto fields = std::array<std::string, 9>{"9002", "100000001", "1", "2", "0", "10", "20", "0", "735"};
            fields[column] = value;
            std::string values;
            for (const auto &field : fields)
                values += (values.empty() ? "" : ",") + field;
            rejectedWithoutPollution(
                conn, code, [&] { execute(conn, "INSERT INTO match_settlements VALUES(" + values + ")"); });
        });
    tests.run("settlements/duplicate-primary-key", [&] {
        rejectedWithoutPollution(conn, 1062, [&] {
            execute(conn, "INSERT INTO match_settlements VALUES(9001,100000001,1,2,0,10,20,1,1)");
        });
    });
    tests.run("stats/sql-defaults", [&] {
        execute(conn, "INSERT INTO player_season_stats(uid,season_id) VALUES(100020001,1)");
        require(scalar(conn, "SELECT COUNT(*) FROM player_season_stats WHERE uid=100020001 AND score=0 AND "
                             "wins=0 AND total_games=0 AND score_reached_at IS NULL AND highest_score=0") ==
                    "1",
                "Wrong stats defaults");
    });
}

void repositoryTests(Tests &tests, const Config &config, const std::string &database, sql::Connection &admin)
{
    MySqlConnection db(config.host, config.user, config.password, database);
    MySqlPlayerRepository repo(db);
    auto &conn = db.getConnection();
    tests.run("repository/autocommit-and-schema", [&] {
        require(conn.getAutoCommit(), "Tests require default autocommit; caller owns transactions");
        require(scalar(conn, "SELECT DATABASE()") == database, "Wrong schema selected");
    });
    const PlayerSeasonStats seed{100000001, 1, 93, 60, 100, std::int64_t{1795620000}, 100};
    tests.run("select/seed-non-null-all-fields", [&] { readEqual(repo, seed); });
    tests.run("select/missing-player",
              [&] { require(!repo.getPlayerStats(199999999, 1), "Expected nullopt"); });
    tests.run("select/missing-season",
              [&] { require(!repo.getPlayerStats(seed.uid, 999999), "Expected nullopt"); });
    tests.run("select/illegal-uid-no-row",
              [&] { require(!repo.getPlayerStats(-1, 1), "Invalid key matched row"); });
    tests.run("insert/normal", [&] {
        auto row = played(100030001);
        repo.insertPlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("insert/null-and-select-null", [&] {
        const PlayerSeasonStats row{100030002, 1, 0, 0, 0, std::nullopt, 0};
        repo.insertPlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("insert/uid-score-min-boundary", [&] {
        const PlayerSeasonStats row{100000000, 1, 0, 0, 0, std::nullopt, 0};
        repo.insertPlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("insert/uid-score-max-int64-time", [&] {
        const PlayerSeasonStats row{199999999, 1, 735, 1, 1, std::numeric_limits<std::int64_t>::max(), 735};
        repo.insertPlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("insert/int-max-games", [&] {
        auto row = played(100030003);
        row.wins = row.totalGames = std::numeric_limits<int>::max();
        repo.insertPlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("insert/duplicate-primary-key", [&] {
        auto row = seed;
        row.score = 1;
        rejectedWithoutPollution(conn, 1062, [&] { repo.insertPlayerStats(row); });
        readEqual(repo, seed);
    });
    using Mutation = std::function<void(PlayerSeasonStats &)>;
    const std::vector<std::pair<std::string, Mutation>> invalid{
        {"score-negative", [](auto &x) { x.score = -1; }},
        {"score-high",
         [](auto &x) {
             x.score = 736;
             x.highestScore = 735;
         }},
        {"wins-negative", [](auto &x) { x.wins = -1; }},
        {"wins-greater-than-games", [](auto &x) { x.wins = x.totalGames + 1; }},
        {"games-negative",
         [](auto &x) {
             x.totalGames = -1;
             x.wins = 0;
         }},
        {"highest-below-score", [](auto &x) { x.highestScore = x.score - 1; }},
        {"highest-negative", [](auto &x) { x.highestScore = -1; }},
        {"highest-high", [](auto &x) { x.highestScore = 736; }},
        {"played-null-time", [](auto &x) { x.scoreReachedAt = std::nullopt; }},
        {"played-zero-time", [](auto &x) { x.scoreReachedAt = 0; }},
        {"played-negative-time", [](auto &x) { x.scoreReachedAt = -1; }},
        {"unplayed-non-null-time", [](auto &x) { x.wins = x.totalGames = 0; }}};
    for (const auto &[name, mutate] : invalid)
    {
        tests.run("insert/reject/" + name, [&] {
            auto row = played(100039999);
            mutate(row);
            rejectedWithoutPollution(conn, 3819, [&] { repo.insertPlayerStats(row); });
        });
        tests.run("update/reject/" + name, [&] {
            auto row = seed;
            mutate(row);
            rejectedWithoutPollution(conn, 3819, [&] { repo.updatePlayerStats(row); });
            readEqual(repo, seed);
        });
    }
    for (const auto uid : {-1, 0, 99999999, 200000000, std::numeric_limits<int>::max()})
        tests.run("insert/reject/uid/" + std::to_string(uid), [&] {
            auto row = played(uid);
            rejectedWithoutPollution(conn, 3819, [&] { repo.insertPlayerStats(row); });
        });
    for (const auto season : {-1, 0, 999999})
        tests.run("insert/reject/foreign-season/" + std::to_string(season), [&] {
            auto row = played(100039999, season);
            rejectedWithoutPollution(conn, 1452, [&] { repo.insertPlayerStats(row); });
        });
    tests.run("update/normal", [&] {
        auto row = played(100030001);
        row.score = row.highestScore = 127;
        ++row.wins;
        ++row.totalGames;
        row.scoreReachedAt = 1795621000;
        repo.updatePlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("update/identical-is-success-with-found-rows", [&] {
        auto row = repo.getPlayerStats(100030001, 1);
        require(row.has_value(), "Fixture missing");
        const auto before = snapshot(conn);
        repo.updatePlayerStats(*row);
        repo.updatePlayerStats(*row);
        require(snapshot(conn) == before, "Identical update changed data");
    });
    for (const auto &[uid, season] :
         std::vector<std::pair<int, int>>{{100039998, 1}, {100000001, 999999}, {-1, 1}})
        tests.run("update/missing/" + std::to_string(uid) + "/" + std::to_string(season), [&] {
            const auto before = snapshot(conn);
            bool rejected = false;
            try
            {
                repo.updatePlayerStats(played(uid, season));
            }
            catch (const sql::SQLException &)
            {
                throw;
            }
            catch (const std::runtime_error &e)
            {
                require(std::string(e.what()) == "Expected exactly one matched row", "Wrong not-found error");
                rejected = true;
            }
            require(rejected, "Missing update must throw runtime_error");
            require(snapshot(conn) == before, "Missing update changed data");
        });
    tests.run("update/null-to-non-null", [&] {
        auto row = played(100030002);
        repo.updatePlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("update/non-null-to-null", [&] {
        const PlayerSeasonStats row{100030002, 1, 0, 0, 0, std::nullopt, 100};
        repo.updatePlayerStats(row);
        readEqual(repo, row);
    });
    tests.run("isolation/same-player-two-seasons", [&] {
        auto row = played(100030001, 2);
        row.score = 30;
        repo.insertPlayerStats(row);
        readEqual(repo, row);
        auto first = repo.getPlayerStats(row.uid, 1);
        require(first && first->score == 127, "Creating season two changed season one");
    });
    tests.run("isolation/update-one-season-only", [&] {
        auto first = repo.getPlayerStats(100030001, 1);
        auto second = repo.getPlayerStats(100030001, 2);
        require(first && second, "Fixture missing");
        first->score = first->highestScore = 150;
        repo.updatePlayerStats(*first);
        readEqual(repo, *first);
        readEqual(repo, *second);
    });
    tests.run("persistence/close-and-reconnect", [&] {
        auto row = played(100030004);
        row.scoreReachedAt = std::int64_t{5000000000};
        {
            MySqlConnection writer(config.host, config.user, config.password, database);
            MySqlPlayerRepository repository(writer);
            repository.insertPlayerStats(row);
            row.score = row.highestScore = 110;
            repository.updatePlayerStats(row);
        }
        MySqlConnection reader(config.host, config.user, config.password, database);
        MySqlPlayerRepository repository(reader);
        readEqual(repository, row);
    });
    tests.run("failure-recovery/subsequent-valid-write", [&] {
        auto row = played(100030005);
        repo.insertPlayerStats(row);
        readEqual(repo, row);
        require(scalar(admin, "SELECT COUNT(*) FROM player_season_stats WHERE uid=100030005") == "1",
                "Write not visible from another connection");
    });
    // Three connections distinguish driver defaults, explicit false and explicit true.
    for (const auto mode : {-1, 0, 1})
    {
        auto raw = connect(config, mode);
        raw->setSchema(database);
        const int uid = 100040000 + mode + 1;
        repo.insertPlayerStats(played(uid));
        const auto label = mode < 0 ? "default" : (mode == 0 ? "explicit-false" : "explicit-true");
        for (int scenario = 0; scenario < 3; ++scenario)
        {
            const auto scenarioName = scenario == 0 ? "changed" : scenario == 1 ? "identical" : "missing";
            tests.run(std::string("found-rows/") + label + '/' + scenarioName, [&] {
                std::unique_ptr<sql::PreparedStatement> stmt(raw->prepareStatement(
                    "UPDATE player_season_stats SET score=? WHERE uid=? AND season_id=?"));
                stmt->setInt(1, 94);
                stmt->setInt(2, scenario == 2 ? 100049999 : uid);
                stmt->setInt(3, 1);
                const auto before = snapshot(conn);
                const int actual = stmt->executeUpdate();
                const int expected = scenario == 0 || (scenario == 1 && mode == 1) ? 1 : 0;
                std::cout << "ROWS mode=" << label << " scenario=" << scenarioName << " expected=" << expected
                          << " actual=" << actual << '\n';
                require(actual == expected, "CLIENT_FOUND_ROWS affected-row regression");
                if (scenario != 0)
                    require(snapshot(conn) == before, "Unchanged/missing raw update changed data");
                auto row = played(uid);
                row.score = 94;
                readEqual(repo, row);
            });
        }
    }
    tests.run("found-rows/production-connection-raw-identical", [&] {
        std::unique_ptr<sql::Statement> stmt(conn.createStatement());
        require(stmt->executeUpdate(
                    "UPDATE player_season_stats SET score=score WHERE uid=100000001 AND season_id=1") == 1,
                "MySqlConnection must enable CLIENT_FOUND_ROWS");
    });
    tests.run("final/seed-preserved", [&] { readEqual(repo, seed); });
}
} // namespace

int main(int argc, char **argv)
{
    std::cout << std::unitbuf;
    if (argc == 2 && std::string(argv[1]) == "--check-safety")
        return safetyTests();
    if (argc != 1)
    {
        std::cerr << "Unknown test argument\n";
        return EXIT_FAILURE;
    }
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
            std::cout << "[SKIP] Missing " << name
                      << "; database cases executed=0. No connection attempted.\n";
            return 77;
        }
        *field = value;
    }
    secret = config.password;
    Tests tests;
    try
    {
        require(safePrefix(config.prefix), "GL_TEST_DB_SCHEMA must be a lowercase gl004_test_ prefix, max 32 "
                                           "ASCII letters/digits/underscores");
        require(!config.host.empty() && !config.user.empty(), "Host and user must not be empty");
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        std::ostringstream name;
        name << config.prefix << '_' << millis << '_' << std::hex << std::random_device{}();
        const auto database = name.str();
        require(database.size() <= 64, "Generated schema name too long");
        auto admin = connect(config);
        // No IF NOT EXISTS: collisions/denied CREATE fail; never reuse an existing database.
        execute(*admin, "CREATE DATABASE `" + database + "`");
        admin->setSchema(database);
        std::cout << "TEST_DATABASE=" << database
                  << " (newly created; retained for audit; no DROP/DELETE/TRUNCATE)\n";
        std::cout << "SERVER_VERSION=" << scalar(*admin, "SELECT @@version")
                  << " SERVER_COMMENT=" << scalar(*admin, "SELECT @@version_comment")
                  << " SQL_MODE=" << scalar(*admin, "SELECT @@sql_mode") << '\n';
        if (!tests.run("environment/enforced-check-support-and-strict-mode", [&] {
                const auto version = scalar(*admin, "SELECT @@version");
                int major = 0, minor = 0, patch = 0;
                char dot = 0;
                std::istringstream input(version);
                input >> major >> dot >> minor >> dot >> patch;
                require(version.find("MariaDB") == std::string::npos &&
                            (major > 8 || (major == 8 && (minor > 0 || patch >= 16))),
                        "Requires real MySQL >=8.0.16");
                const auto mode = scalar(*admin, "SELECT @@sql_mode");
                require(mode.find("STRICT_TRANS_TABLES") != std::string::npos ||
                            mode.find("STRICT_ALL_TABLES") != std::string::npos,
                        "Requires strict SQL mode; no server settings changed");
            }))
            return tests.finish();
        if (!tests.run("initialization/real-schema-and-seed", [&] {
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
                require(scalar(*admin, "SELECT COUNT(*) FROM seasons") == "1", "Wrong seed season count");
                require(scalar(*admin, "SELECT COUNT(*) FROM player_season_stats") == "1",
                        "Wrong seed player count");
            }))
            return tests.finish();
        schemaTests(tests, *admin);
        repositoryTests(tests, config, database, *admin);
    }
    catch (const sql::SQLException &e)
    {
        tests.run("setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) +
                                     " state=" + e.getSQLState() + " " + sanitized(e.what()) +
                                     "; no account grants modified");
        });
    }
    catch (const std::exception &e)
    {
        tests.run("setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); });
    }
    return tests.finish();
}
