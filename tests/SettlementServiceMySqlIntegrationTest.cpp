#include "repository/MySqlPlayerRepository.h"
#include "repository/MySqlSeasonRepository.h"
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
                              "SELECT * FROM match_settlements ORDER BY match_id,uid"})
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
            throw std::runtime_error("Injected acknowledgement failure after successful autocommit");
    }
    int updates = 0;

  private:
    MySqlPlayerRepository &inner_;
    MySqlConnection &db_;
    Mode mode_;
};

void runCases(Tests &tests, const Config &config, const std::string &schema, sql::Connection &admin,
              Rows &expected)
{
    MySqlConnection db(config.host, config.user, config.password, schema);
    MySqlPlayerRepository players(db);
    MySqlSeasonRepository seasons(db);
    SettlementService service(players, seasons);
    auto success = [&](const std::string &name, const SettlementRequest &req, const PlayerSeasonStats &row) {
        expected[{row.uid, row.seasonId}] = row;
        tests.run(name, [&] {
            const auto others = otherPlayers(admin, req.uid, req.seasonId);
            responseIs(service.settle(req), req.matchId, req.uid, SettlementStatus::Success);
            readEqual(players, row);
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
            responseIs(service.settle(q), q.matchId, q.uid, status);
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
    reject("mysql/reject-repeated-sequence-not-replay", last, SettlementStatus::UnexpectedSequence);

    const auto errorRequest = request(errorPlayer, 1, 1, true, 9101, s1Start + 500);
    tests.run("mysql/exception-season-closed-connection", [&] {
        const auto before = snapshot(admin);
        MySqlConnection closed(config.host, config.user, config.password, schema);
        MySqlSeasonRepository failedSeason(closed);
        closed.getConnection().close();
        SettlementService failed(players, failedSeason);
        responseIs(failed.settle(errorRequest), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        require(snapshot(admin) == before, "Known pre-query failure changed data");
    });
    tests.run("mysql/exception-player-closed-connection", [&] {
        const auto before = snapshot(admin);
        MySqlConnection closed(config.host, config.user, config.password, schema);
        MySqlPlayerRepository failedPlayer(closed);
        closed.getConnection().close();
        SettlementService failed(failedPlayer, seasons);
        responseIs(failed.settle(errorRequest), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        require(snapshot(admin) == before, "Known pre-query failure changed data");
    });
    tests.run("mysql/exception-update-before-sql", [&] {
        const auto before = snapshot(admin);
        MySqlConnection connection(config.host, config.user, config.password, schema);
        MySqlPlayerRepository inner(connection);
        FaultingPlayerRepository fault(inner, connection, FaultingPlayerRepository::Mode::CloseBeforeWrite);
        SettlementService failed(fault, seasons);
        responseIs(failed.settle(errorRequest), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        require(fault.updates == 1, "Expected one failed update attempt");
        require(snapshot(admin) == before, "Controlled failure before preparing UPDATE changed data");
    });
    FaultingPlayerRepository afterWrite(players, db, FaultingPlayerRepository::Mode::ThrowAfterWrite);
    SettlementService ambiguous(afterWrite, seasons);
    expected[{errorPlayer, 1}] = {errorPlayer, 1, 51, 1, 1, errorRequest.endTime, 51};
    tests.run("mysql/exception-after-real-autocommit-write", [&] {
        const auto others = otherPlayers(admin, errorPlayer, 1);
        responseIs(ambiguous.settle(errorRequest), errorRequest.matchId, errorPlayer,
                   SettlementStatus::DatabaseError);
        readEqual(players, expected.at({errorPlayer, 1}));
        require(afterWrite.updates == 1, "Expected one committed update followed by injected error");
        require(otherPlayers(admin, errorPlayer, 1) == others, "Injected error changed another player");
    });
    tests.run("mysql/ambiguous-write-retry-is-not-idempotent-replay", [&] {
        const auto before = snapshot(admin);
        responseIs(ambiguous.settle(errorRequest), errorRequest.matchId, errorPlayer,
                   SettlementStatus::UnexpectedSequence);
        require(afterWrite.updates == 1 && snapshot(admin) == before,
                "Repeat changed state after ambiguous write");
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
        tests.run("mysql/canonical-constraints-and-no-gl006-history", [&] {
            require(scalar(*admin, "SELECT COUNT(*) FROM match_settlements") == "0",
                    "GL-006 history must not be implemented by tests");
            require(scalar(*admin,
                           "SELECT COUNT(*) FROM information_schema.table_constraints WHERE "
                           "constraint_schema=DATABASE() AND constraint_type='CHECK' AND enforced='YES'") ==
                        "16",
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
