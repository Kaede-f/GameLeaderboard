#include "common/TimeRules.h"
#include "repository/MySqlSeasonRepository.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <tuple>
#include <vector>

static_assert(TimeRules::MaxSeasonDurationSeconds == 31449600);
static_assert(TimeRules::MaxMatchDurationSeconds == 86400);
static_assert(TimeRules::MaxRankingElapsedSeconds == 31536000);

namespace
{
void require(bool condition, const char* message)
{ if (!condition) throw std::runtime_error(message); }

struct Config { std::string host, user, password, prefix; };

std::unique_ptr<sql::Connection> connect(const Config& config)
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

void execute(sql::Connection& db, const std::string& query)
{
    std::unique_ptr<sql::Statement> stmt(db.createStatement());
    if (stmt->execute(query))
    {
        std::unique_ptr<sql::ResultSet> rows(stmt->getResultSet());
        while (rows->next()) {} // Consume migration preflight before ALTER.
    }
}

std::string scalar(sql::Connection& db, const std::string& query)
{
    std::unique_ptr<sql::Statement> stmt(db.createStatement());
    std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery(query));
    require(rows->next(), "Expected scalar row");
    return rows->getString(1).asStdString();
}

void script(sql::Connection& db, const std::string& path)
{
    std::ifstream file(path);
    require(file.good(), "Cannot read SQL script");
    std::string text, line;
    while (std::getline(file, line))
    {
        const auto first = line.find_first_not_of(" \t\r");
        if (first != std::string::npos && line.compare(first, 2, "--") != 0) text += line + '\n';
    }
    std::istringstream input(text);
    while (std::getline(input, line, ';'))
        if (line.find_first_not_of(" \t\r\n") != std::string::npos) execute(db, line);
}

std::string ddl(sql::Connection& db)
{
    std::unique_ptr<sql::Statement> stmt(db.createStatement());
    std::unique_ptr<sql::ResultSet> row(stmt->executeQuery("SHOW CREATE TABLE seasons"));
    require(row->next(), "Missing season definition");
    return row->getString(2).asStdString();
}

std::string snapshot(sql::Connection& db)
{
    std::string value;
    for (const auto* table : {"seasons", "player_season_stats", "match_settlements"})
    {
        std::unique_ptr<sql::Statement> stmt(db.createStatement());
        std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery(std::string("SELECT * FROM ") + table + " ORDER BY 1,2"));
        while (rows->next())
            for (unsigned int c = 1; c <= rows->getMetaData()->getColumnCount(); ++c)
                value += rows->isNull(c) ? "<NULL>|" : rows->getString(c).asStdString() + '|';
        value += '\n';
    }
    return value;
}

template<class Body> void sqlError(Body&& body, int expected)
{
    bool rejected = false;
    try { body(); }
    catch (const sql::SQLException& error)
    {
        require(error.getErrorCode() == expected, "Unexpected SQL error code");
        std::cout << "EXPECTED_SQL_EXCEPTION code=" << error.getErrorCode() << " state=" << error.getSQLState() << '\n';
        rejected = true;
    }
    require(rejected, "Expected SQL constraint/migration failure");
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
        const char* value = std::getenv(name);
        if (!value) { std::cout << "[SKIP] Missing " << name << "; duration cases executed=0.\n"; return 77; }
        *field = value;
    }
    int total = 0, passed = 0;
    const auto run = [&](const std::string& name, auto&& body) {
        ++total; body(); ++passed;
        std::cout << "[PASS] " << name << '\n';
    };
    try
    {
        require(config.prefix.starts_with("gl004_test_") && config.prefix.size() <= 32 &&
            std::all_of(config.prefix.begin(), config.prefix.end(), [](unsigned char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
            }), "Unsafe test schema prefix");
        require(!config.host.empty() && !config.user.empty(), "Empty runtime host/user");
        std::ostringstream name;
        name << config.prefix << '_' << std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() << '_' << std::hex << std::random_device{}();
        const auto fresh = name.str(), compatible = fresh + "_c", incompatible = fresh + "_i";
        require(incompatible.size() <= 64, "Schema name too long");
        auto admin = connect(config);
        for (const auto& schema : {fresh, compatible, incompatible})
            execute(*admin, "CREATE DATABASE `" + schema + "`");
        std::cout << "DURATION_TEST_SCHEMAS=" << fresh << ',' << compatible << ',' << incompatible
                  << " (new; retained for audit)\nSERVER_VERSION=" << scalar(*admin, "SELECT VERSION()") << '\n';
        const auto migrate = [&] { script(*admin, std::string(GL_SQL_DIRECTORY) + "/migrations/003-season-duration.sql"); };
        admin->setSchema(fresh);
        std::string canonical;
        run("fresh/initialize-five-enforced-season-checks", [&] {
            script(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
            script(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
            canonical = ddl(*admin);
            require(scalar(*admin, "SELECT COUNT(*) FROM information_schema.table_constraints WHERE "
                "constraint_schema=DATABASE() AND table_name='seasons' AND constraint_type='CHECK' "
                "AND enforced='YES'") == "5", "Expected five enforced season checks");
        });
        MySqlConnection db(config.host, config.user, config.password, fresh);
        MySqlSeasonRepository repo(db);
        int id = 100;
        const auto maximum = (std::numeric_limits<std::int64_t>::max)();
        const auto minimum = (std::numeric_limits<std::int64_t>::min)();
        for (const auto& [label, start, end, valid] : std::vector<std::tuple<std::string, std::int64_t, std::int64_t, bool>>{
            {"364-days", 1, 31449601, true}, {"364-days-plus-one", 1, 31449602, false},
            {"zero-duration", 10, 10, false}, {"negative-duration", 10, 9, false},
            {"zero-start", 0, 1, false}, {"negative-start", -1, 1, false},
            {"int64-max-one-second", maximum - 1, maximum, true},
            {"int64-max-364-days", maximum - 31449600, maximum, true},
            {"opposite-int64-endpoints", minimum, maximum, false}})
            run("period/" + label, [&] {
                const int key = id++;
                require(TimeRules::validSeasonPeriod(start, end) == valid, "C++ period rule mismatch");
                const auto insert = [&] {
                    std::unique_ptr<sql::PreparedStatement> stmt(admin->prepareStatement("INSERT INTO seasons VALUES(?,?,?,0)"));
                    stmt->setInt(1, key); stmt->setInt64(2, start); stmt->setInt64(3, end);
                    stmt->executeUpdate();
                };
                if (valid)
                {
                    insert();
                    const auto row = repo.getSeason(key);
                    require(row && row->startTime == start && row->endTime == end, "Valid period mapping mismatch");
                }
                else
                {
                    const auto before = snapshot(*admin);
                    sqlError(insert, 3819);
                    require(snapshot(*admin) == before, "Rejected period polluted data");
                }
            });
        admin->setSchema(compatible);
        run("migration/compatible-legacy-preserves-all-data-including-long-history", [&] {
            script(*admin, std::string(GL_FIXTURE_DIRECTORY) + "/gl005-schema.sql");
            script(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
            execute(*admin, "INSERT INTO match_settlements VALUES(900,100000001,1,1,1795564810,1795651211,92,93)");
            const auto before = snapshot(*admin);
            migrate();
            require(snapshot(*admin) == before && ddl(*admin) == canonical,
                    "Compatible migration changed data or differs from fresh DDL");
        });
        run("migration/repeated-upgrade-fails-without-changes", [&] {
            const auto before = snapshot(*admin), definition = ddl(*admin);
            sqlError(migrate, 3822);
            require(snapshot(*admin) == before && ddl(*admin) == definition, "Repeated migration changed state");
        });
        admin->setSchema(incompatible);
        run("migration/overlong-existing-season-stops-atomically-no-repair", [&] {
            script(*admin, std::string(GL_FIXTURE_DIRECTORY) + "/gl005-schema.sql");
            script(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
            execute(*admin, "INSERT INTO seasons VALUES(2,1,31449602,0)");
            const auto before = snapshot(*admin), definition = ddl(*admin);
            sqlError(migrate, 3819);
            require(snapshot(*admin) == before && ddl(*admin) == definition,
                    "Incompatible migration changed data or partially installed constraint");
        });
    }
    catch (const sql::SQLException& error)
    {
        if (total == passed) ++total;
        std::cerr << "[FAIL] SQL code=" << error.getErrorCode() << " state=" << error.getSQLState() << '\n';
    }
    catch (const std::exception& error)
    {
        if (total == passed) ++total;
        std::cerr << "[FAIL] " << error.what() << '\n';
    }
    std::cout << "SEASON_DURATION_SUMMARY total=" << total << " passed=" << passed << " failed=" << total - passed << '\n';
    return total == passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
