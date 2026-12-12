#include "repository/MySqlSeasonRepository.h"
#include "service/SettlementService.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

static_assert(static_cast<int>(SeasonStatus::Active) == 0);
static_assert(static_cast<int>(SeasonStatus::Settling) == 1);
static_assert(static_cast<int>(SeasonStatus::Archived) == 2);
static_assert(!std::is_convertible_v<int, SeasonStatus>);
static_assert(std::is_constructible_v<SettlementService, IPlayerRepository &, ISeasonRepository &,
                                      IMatchSettlementRepository &, IOutboxRepository &>);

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
        std::cout << "SEASON_SUMMARY total=" << total_ << " passed=" << total_ - failed_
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

void readEqual(ISeasonRepository &repo, const Season &expected)
{
    auto actual = repo.getSeason(expected.seasonId);
    require(actual.has_value(), "Expected season missing: " + std::to_string(expected.seasonId));
    require(actual->seasonId == expected.seasonId, "seasonId mismatch");
    require(actual->startTime == expected.startTime, "startTime mismatch");
    require(actual->endTime == expected.endTime, "endTime mismatch");
    require(actual->status == expected.status, "SeasonStatus mismatch");
}

std::string snapshot(sql::Connection &connection)
{
    std::unique_ptr<sql::Statement> stmt(connection.createStatement());
    std::unique_ptr<sql::ResultSet> rows(
        stmt->executeQuery("SELECT season_id, start_time, end_time, status FROM seasons ORDER BY season_id"));
    std::string data;
    while (rows->next())
        for (int column = 1; column <= 4; ++column)
            data += rows->getString(column).asStdString() + '|';
    return data;
}

void writeFixtureStatus(sql::Connection &connection, int status)
{
    std::unique_ptr<sql::PreparedStatement> stmt(
        connection.prepareStatement("UPDATE seasons SET status = ? WHERE season_id = ?"));
    stmt->setInt(1, status);
    stmt->setInt(2, 91);
    stmt->executeUpdate();
}

// Malformed data is confined to a second NEW fixture schema.
// The canonical schema and its CHECK constraints are never altered or disabled.
void invalidStatusTest(MySqlConnection &db, ISeasonRepository &repo, int status)
{
    auto &connection = db.getConnection();
    writeFixtureStatus(connection, status);
    try
    {
        bool rejected = false;
        try
        {
            repo.getSeason(91);
        }
        catch (const sql::SQLException &)
        {
            throw;
        }
        catch (const std::runtime_error &e)
        {
            require(std::string(e.what()) ==
                        "Invalid season status in database: seasonId=91, status=" + std::to_string(status),
                    "Unexpected invalid-status diagnostic");
            rejected = true;
        }
        require(rejected, "Unknown persisted status must throw, not return nullopt or a valid enum");
    }
    catch (...)
    {
        writeFixtureStatus(connection, 0);
        throw;
    }
    writeFixtureStatus(connection, 0);
    readEqual(repo, {91, 5000000000LL, 5000000100LL, SeasonStatus::Active});
}

void repositoryTests(Tests &tests, const Config &config, const std::string &schema,
                     const std::string &emptySchema, sql::Connection &admin)
{
    MySqlConnection db(config.host, config.user, config.password, schema);
    MySqlSeasonRepository repo(db);
    ISeasonRepository &abstraction = repo;
    const auto before = snapshot(admin);

    tests.run("season/select-seed-active",
              [&] { readEqual(abstraction, {1, 1795564800, 1803340800, SeasonStatus::Active}); });
    tests.run("season/select-active-int64-timestamps",
              [&] { readEqual(abstraction, {91, 5000000000LL, 5000000100LL, SeasonStatus::Active}); });
    tests.run("season/select-settling",
              [&] { readEqual(abstraction, {92, 20, 30, SeasonStatus::Settling}); });
    tests.run("season/select-archived",
              [&] { readEqual(abstraction, {93, 30, 40, SeasonStatus::Archived}); });
    tests.run("season/select-beyond-int32",
              [&] { readEqual(abstraction, {94, 2147483647LL, 2147483648LL, SeasonStatus::Active}); });
    tests.run("season/select-int64-upper-bound", [&] {
        readEqual(abstraction, {95, std::numeric_limits<std::int64_t>::max() - 1,
                                std::numeric_limits<std::int64_t>::max(), SeasonStatus::Active});
    });
    for (const int key : {999999, 0, -1, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()})
        tests.run("season/missing/" + std::to_string(key),
                  [&] { require(!abstraction.getSeason(key), "Missing key must return nullopt"); });
    tests.run("season/result-value-independent", [&] {
        auto copy = abstraction.getSeason(1);
        require(copy.has_value(), "Seed fixture missing");
        copy->status = SeasonStatus::Archived;
        readEqual(abstraction, {1, 1795564800, 1803340800, SeasonStatus::Active});
    });
    tests.run("season/server-sql-exception-propagates", [&] {
        auto &connection = db.getConnection();
        connection.setSchema(emptySchema);
        try
        {
            bool rejected = false;
            try
            {
                abstraction.getSeason(1);
            }
            catch (const sql::SQLException &e)
            {
                require(e.getErrorCode() == 1146 && e.getSQLState() == "42S02",
                        "Expected missing-table SQLException unchanged");
                rejected = true;
            }
            require(rejected, "Database query error must propagate, not return nullopt");
        }
        catch (...)
        {
            connection.setSchema(schema);
            throw;
        }
        connection.setSchema(schema);
    });
    tests.run("season/query-after-sql-error",
              [&] { readEqual(abstraction, {1, 1795564800, 1803340800, SeasonStatus::Active}); });
    if (!tests.run("season/create-separate-corrupt-data-fixture", [&] {
            // New table in the NEW error-fixture schema, not a change to any existing table.
            execute(admin, "CREATE TABLE `" + emptySchema +
                               "`.seasons ("
                               "season_id INT NOT NULL PRIMARY KEY, start_time BIGINT NOT NULL, "
                               "end_time BIGINT NOT NULL, status TINYINT NOT NULL) ENGINE=InnoDB");
            execute(admin, "INSERT INTO `" + emptySchema + "`.seasons VALUES(91,5000000000,5000000100,0)");
        }))
        return;
    MySqlConnection corruptDb(config.host, config.user, config.password, emptySchema);
    MySqlSeasonRepository corruptRepo(corruptDb);
    for (const int status : {-1, 3, -128, 127})
        tests.run("season/invalid-stored-status/" + std::to_string(status),
                  [&] { invalidStatusTest(corruptDb, corruptRepo, status); });
    for (const auto& [start, end] : std::vector<std::pair<std::int64_t, std::int64_t>>{
        {5000000000LL, 5000000000LL}, {5000000000LL, 4999999999LL},
        {5000000000LL, 5031449601LL},
        {(std::numeric_limits<std::int64_t>::min)(), (std::numeric_limits<std::int64_t>::max)()}})
        tests.run("season/invalid-stored-period/" + std::to_string(start) + "/" + std::to_string(end), [&] {
            auto& connection = corruptDb.getConnection();
            const auto write = [&](std::int64_t from, std::int64_t to) {
                std::unique_ptr<sql::PreparedStatement> stmt(connection.prepareStatement(
                    "UPDATE seasons SET start_time=?,end_time=? WHERE season_id=91"));
                stmt->setInt64(1, from);
                stmt->setInt64(2, to);
                stmt->executeUpdate();
            };
            write(start, end);
            try
            {
                bool rejected = false;
                try { corruptRepo.getSeason(91); }
                catch (const sql::SQLException&) { throw; }
                catch (const std::runtime_error&) { rejected = true; }
                require(rejected, "Invalid stored season period was accepted");
            }
            catch (...) { write(5000000000LL, 5000000100LL); throw; }
            write(5000000000LL, 5000000100LL);
        });
    tests.run("season/closed-connection-exception-propagates", [&] {
        MySqlConnection closed(config.host, config.user, config.password, schema);
        MySqlSeasonRepository repository(closed);
        closed.getConnection().close();
        bool rejected = false;
        try
        {
            repository.getSeason(1);
        }
        catch (const sql::SQLException &)
        {
            rejected = true;
        }
        require(rejected, "Closed connection must raise SQLException");
    });
    tests.run("season/reads-and-error-fixtures-preserve-data", [&] {
        require(snapshot(admin) == before, "Season queries or fixture restoration changed stored data");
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
            std::cout << "[SKIP] Missing " << name << "; season database cases executed=0.\n";
            return 77;
        }
        *field = value;
    }
    password = config.password;
    Tests tests;
    try
    {
        require(safePrefix(config.prefix),
                "GL_TEST_DB_SCHEMA must be a safe gl004_test_ prefix, max 32 characters");
        require(!config.host.empty() && !config.user.empty(), "Host and user must not be empty");
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        std::ostringstream name;
        name << config.prefix << '_' << millis << '_' << std::hex << std::random_device{}();
        const auto schema = name.str();
        const auto emptySchema = schema + "_e";
        require(emptySchema.size() <= 64, "Generated test schema name too long");
        auto admin = connect(config);
        // Collision fails, never selects or overwrites an existing schema.
        execute(*admin, "CREATE DATABASE `" + schema + "`");
        execute(*admin, "CREATE DATABASE `" + emptySchema + "`");
        admin->setSchema(schema);
        std::cout << "SEASON_TEST_DATABASE=" << schema << " ERROR_FIXTURE_DATABASE=" << emptySchema
                  << " (new isolated databases; retained for audit)\n";
        std::cout << "SERVER_VERSION=" << scalar(*admin, "SELECT @@version") << '\n';
        if (!tests.run("season/initialize-real-schema-and-fixtures", [&] {
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
                execute(*admin, "INSERT INTO seasons VALUES (91,5000000000,5000000100,0),"
                                "(92,20,30,1),(93,30,40,2),(94,2147483647,2147483648,0),"
                                "(95,9223372036854775806,9223372036854775807,0)");
                require(scalar(*admin, "SELECT COUNT(*) FROM information_schema.table_constraints "
                                       "WHERE constraint_schema=DATABASE() AND table_name='seasons' "
                                       "AND constraint_type='CHECK' AND enforced='YES'") == "5",
                        "Canonical seasons CHECK constraints must remain enforced");
            }))
            return tests.finish();
        repositoryTests(tests, config, schema, emptySchema, *admin);
    }
    catch (const sql::SQLException &e)
    {
        tests.run("season/setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) +
                                     " state=" + e.getSQLState() + " " + sanitized(e.what()));
        });
    }
    catch (const std::exception &e)
    {
        tests.run("season/setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); });
    }
    return tests.finish();
}
