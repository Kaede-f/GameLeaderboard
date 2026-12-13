#include "repository/MySqlConnection.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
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
        std::cout << "MIGRATION_SUMMARY total=" << total_ << " passed=" << total_ - failed_
                  << " failed=" << failed_ << '\n';
        return failed_ == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

  private:
    int total_ = 0, failed_ = 0;
};

struct Config
{
    std::string host, user, password, prefix;
};

bool safePrefix(const std::string &prefix)
{
    if (!prefix.starts_with("gl004_test_") || prefix.size() > 32)
        return false;
    for (const unsigned char c : prefix)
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
    std::unique_ptr<sql::Statement> statement(connection.createStatement());
    if (statement->execute(query))
    {
        // Migration preflight returns a result set. Consume it before the ALTER;
        // otherwise Classic API reports "Commands out of sync" on the next SQL.
        std::unique_ptr<sql::ResultSet> rows(statement->getResultSet());
        while (rows->next())
            std::cout << "SQL_RESULT=" << rows->getString(1) << '\n';
    }
}

std::string scalar(sql::Connection &connection, const std::string &query)
{
    std::unique_ptr<sql::Statement> statement(connection.createStatement());
    std::unique_ptr<sql::ResultSet> row(statement->executeQuery(query));
    require(row->next(), "Scalar query returned no row");
    return row->getString(1).asStdString();
}

// Same restricted format as the project's SQL scripts. Stop on the first error.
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

std::string snapshot(sql::Connection &connection, bool definition)
{
    std::string result;
    for (const auto &[table, order] : std::vector<std::pair<std::string, std::string>>{
             {"seasons", "season_id"}, {"player_season_stats", "uid,season_id"},
             {"match_settlements", "match_id,uid"}})
    {
        std::unique_ptr<sql::Statement> statement(connection.createStatement());
        std::unique_ptr<sql::ResultSet> rows(statement->executeQuery(
            definition ? "SHOW CREATE TABLE " + table : "SELECT * FROM " + table + " ORDER BY " + order));
        result += table + '\n';
        while (rows->next())
            for (unsigned int column = 1; column <= rows->getMetaData()->getColumnCount(); ++column)
                result += rows->isNull(column) ? "<NULL>|" : rows->getString(column).asStdString() + '|';
    }
    return result;
}

template <class F>
void rejectedWithoutChanges(sql::Connection &connection, int expectedCode, F &&operation,
                            const std::string &diagnostic = {})
{
    const auto data = snapshot(connection, false);
    const auto ddl = snapshot(connection, true);
    bool rejected = false;
    try
    {
        operation();
    }
    catch (const sql::SQLException &e)
    {
        // MySQL can suppress FK details (1216) without REFERENCED-table privileges;
        // both variants must still report integrity SQLSTATE and preserve all data.
        const bool foreignKey = expectedCode == 1452 &&
                                (e.getErrorCode() == 1452 || e.getErrorCode() == 1216);
        require(e.getErrorCode() == expectedCode || foreignKey,
                "Expected SQL code " + std::to_string(expectedCode) + ", actual=" +
                    std::to_string(e.getErrorCode()) + " " + sanitized(e.what()));
        require(!foreignKey || e.getSQLState() == "23000", "Wrong foreign-key SQLSTATE");
        require(diagnostic.empty() || (foreignKey && e.getErrorCode() == 1216) ||
                    std::string(e.what()).find(diagnostic) != std::string::npos,
                "Missing expected constraint/column diagnostic: " + sanitized(e.what()));
        std::cout << "EXPECTED_REJECTION code=" << e.getErrorCode() << " state=" << e.getSQLState() << '\n';
        rejected = true;
    }
    require(rejected, "Invalid operation unexpectedly succeeded");
    require(snapshot(connection, false) == data, "Rejected operation changed persisted data");
    require(snapshot(connection, true) == ddl, "Rejected operation changed table definitions");
}

std::string settlement(const std::string &id, const std::string &uid, const std::string &season,
                       const std::string &sequence)
{
    return "INSERT INTO match_settlements VALUES(" + id + ',' + uid + ',' + season + ',' +
           sequence + ",1,10,20,0,1)";
}

void schemaCases(Tests &tests, sql::Connection &connection, const std::string &path)
{
    tests.run(path + "/signed-int-not-null-no-default", [&] {
        require(scalar(connection, "SELECT CONCAT(column_type,':',is_nullable,':',"
                                   "IF(column_default IS NULL,'none',column_default)) "
                                   "FROM information_schema.columns WHERE table_schema=DATABASE() "
                                   "AND table_name='match_settlements' AND column_name='match_sequence'") ==
                    "int:NO:none", "match_sequence must be signed INT NOT NULL without a default");
    });
    tests.run(path + "/unique-column-order-and-no-redundant-index", [&] {
        require(scalar(connection, "SELECT GROUP_CONCAT(column_name ORDER BY seq_in_index) FROM "
                                   "information_schema.statistics WHERE table_schema=DATABASE() "
                                   "AND table_name='match_settlements' AND non_unique=0 "
                                   "AND index_name='uq_match_settlements_player_sequence'") ==
                    "uid,season_id,match_sequence", "Wrong unique key definition");
        require(scalar(connection, "SELECT COUNT(DISTINCT index_name) FROM information_schema.statistics "
                                   "WHERE table_schema=DATABASE() AND table_name='match_settlements'") == "2",
                "Only the primary and replacement unique index should remain");
    });
    tests.run(path + "/primary-key-and-foreign-key-retained", [&] {
        require(scalar(connection, "SELECT GROUP_CONCAT(column_name ORDER BY seq_in_index) FROM "
                                   "information_schema.statistics WHERE table_schema=DATABASE() "
                                   "AND table_name='match_settlements' AND index_name='PRIMARY'") == "match_id,uid",
                "Original composite primary key changed");
        require(scalar(connection, "SELECT GROUP_CONCAT(CONCAT(column_name,'=',referenced_table_name,'.',"
                                   "referenced_column_name) ORDER BY ordinal_position) FROM "
                                   "information_schema.key_column_usage WHERE constraint_schema=DATABASE() "
                                   "AND constraint_name='fk_match_settlements_player_season'") ==
                    "uid=player_season_stats.uid,season_id=player_season_stats.season_id",
                "Original composite foreign key changed");
    });
    tests.run(path + "/all-checks-enforced", [&] {
        require(scalar(connection, "SELECT COUNT(*) FROM information_schema.table_constraints WHERE "
                                   "constraint_schema=DATABASE() AND table_name IN "
                                   "('seasons','player_season_stats','match_settlements') "
                                   "AND constraint_type='CHECK' AND enforced='YES'") ==
                    "17", "Expected all 17 current original-table CHECK constraints");
    });
    if (!tests.run(path + "/independent-ddl-fixtures", [&] {
            // Synthetic rows in NEW test databases only, not backfilled GL-005 history.
            execute(connection, "INSERT INTO seasons VALUES(2,20,30,0)");
            execute(connection, "INSERT INTO player_season_stats(uid,season_id) "
                                "VALUES(100000010,1),(100000010,2),(100000011,1)");
        }))
        return;
    for (const auto &[name, value, code] : std::vector<std::tuple<std::string, std::string, int>>{
             {"zero", "0", 3819}, {"negative", "-1", 3819}, {"int-min", "-2147483648", 3819},
             {"null", "NULL", 1048}, {"above-int-max", "2147483648", 1264}})
        tests.run(path + "/reject-sequence/" + name, [&] {
            rejectedWithoutChanges(connection, code, [&] {
                execute(connection, settlement("100", "100000010", "1", value));
            }, code == 3819 ? "chk_match_settlements_sequence" : "match_sequence");
        });
    tests.run(path + "/missing-sequence-rejected", [&] {
        rejectedWithoutChanges(connection, 1364, [&] {
            execute(connection, "INSERT INTO match_settlements(match_id,uid,season_id,is_win,start_time,"
                                "end_time,score_before,score_after) VALUES(100,100000010,1,1,10,20,0,1)");
        }, "match_sequence");
    });
    tests.run(path + "/sequence-one-and-int-max-match-id-bounds", [&] {
        execute(connection, settlement("1", "100000010", "1", "1"));
        execute(connection, settlement("9223372036854775807", "100000010", "1", "2147483647"));
        require(scalar(connection, "SELECT COUNT(*) FROM match_settlements WHERE uid=100000010 "
                                   "AND season_id=1 AND match_sequence IN(1,2147483647)") == "2",
                "Valid sequence/positive int64 match ID boundaries failed");
    });
    tests.run(path + "/reject-duplicate-player-season-sequence", [&] {
        rejectedWithoutChanges(connection, 1062, [&] {
            execute(connection, settlement("2", "100000010", "1", "1"));
        }, "uq_match_settlements_player_sequence");
    });
    tests.run(path + "/same-sequence-independent-player-and-season", [&] {
        execute(connection, settlement("1", "100000011", "1", "1"));
        execute(connection, settlement("3", "100000010", "2", "1"));
        require(scalar(connection, "SELECT COUNT(*) FROM match_settlements WHERE match_sequence=1") == "3",
                "Sequence uniqueness must be scoped to (uid,season_id)");
    });
    tests.run(path + "/original-primary-key-rejects-duplicate", [&] {
        rejectedWithoutChanges(connection, 1062, [&] {
            execute(connection, settlement("1", "100000010", "1", "2"));
        }, "PRIMARY");
    });
    for (const auto &[name, uid, season] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"missing-player", "100000012", "1"}, {"missing-player-season", "100000011", "2"},
             {"missing-season", "100000010", "999"}})
        tests.run(path + "/original-foreign-key/" + name, [&] {
            rejectedWithoutChanges(connection, 1452, [&] {
                execute(connection, settlement("4", uid, season, "2"));
            }, "fk_match_settlements_player_season");
        });
    tests.run(path + "/parent-season-foreign-key-retained", [&] {
        rejectedWithoutChanges(connection, 1452, [&] {
            execute(connection, "INSERT INTO player_season_stats(uid,season_id) VALUES(100000012,999)");
        }, "fk_player_season_stats_season");
    });
    for (const std::string id : {"0", "-1"})
        tests.run(path + "/original-match-id-check/" + id, [&] {
            rejectedWithoutChanges(connection, 3819, [&] {
                execute(connection, settlement(id, "100000010", "1", "2"));
            }, "chk_match_settlements_id");
        });
    tests.run(path + "/constraints-do-not-enforce-continuity", [&] {
        execute(connection, settlement("1000", "100000011", "1", "5"));
        require(scalar(connection, "SELECT COUNT(*) FROM match_settlements WHERE uid=100000011 "
                                   "AND season_id=1 AND match_sequence=5") == "1",
                "DDL only enforces positive uniqueness; continuity belongs to later business logic");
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
            std::cout << "[SKIP] Missing " << name << "; migration cases executed=0.\n";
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
        auto connection = connect(config);
        const auto mode = scalar(*connection, "SELECT @@SESSION.sql_mode");
        require(mode.find("STRICT_TRANS_TABLES") != std::string::npos ||
                    mode.find("STRICT_ALL_TABLES") != std::string::npos, "Strict SQL mode required");
        std::cout << "SERVER_VERSION=" << scalar(*connection, "SELECT VERSION()") << '\n';
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
        std::ostringstream name;
        name << config.prefix << '_' << millis << '_' << std::hex << std::random_device{}();
        const auto base = name.str();
        const auto fresh = base + "_f", empty = base + "_e", full = base + "_h", loose = base + "_l";
        for (const auto &schema : {fresh, empty, full, loose})
        {
            require(schema.size() <= 64, "Generated schema name too long");
            // No IF NOT EXISTS: collision fails before any existing schema can be selected.
            execute(*connection, "CREATE DATABASE `" + schema + "`");
            std::cout << "MIGRATION_TEST_DATABASE=" << schema << " (new; retained for audit)\n";
        }
        const std::string sql = GL_SQL_DIRECTORY;
        const std::string legacy = std::string(GL_FIXTURE_DIRECTORY) + "/gl005-schema.sql";
        const auto migrate = [&] { runScript(*connection, sql + "/migrations/001-match-settlements-sequence.sql"); };
        connection->setSchema(fresh);
        if (!tests.run("fresh/initialize-schema-and-unchanged-seed", [&] {
                runScript(*connection, sql + "/schema.sql");
                runScript(*connection, sql + "/seed.sql");
                require(scalar(*connection, "SELECT COUNT(*) FROM match_settlements") == "0",
                        "Seed must not manufacture historical settlements");
            }))
            return tests.finish();
        const auto canonicalDdl = snapshot(*connection, true);
        const auto seededData = snapshot(*connection, false);
        schemaCases(tests, *connection, "fresh");

        connection->setSchema(empty);
        if (!tests.run("migration/empty-legacy-upgrade", [&] {
                runScript(*connection, legacy);
                runScript(*connection, sql + "/seed.sql");
                migrate();
                runScript(*connection, sql + "/migrations/003-season-duration.sql");
                require(snapshot(*connection, true) == canonicalDdl, "Migrated DDL differs from fresh initialization");
                require(snapshot(*connection, false) == seededData, "Migration changed seed data");
            }))
            return tests.finish();
        tests.run("migration/repeat-fails-without-changes", [&] {
            rejectedWithoutChanges(*connection, 3822, migrate, "chk_match_settlements_sequence");
        });
        schemaCases(tests, *connection, "migrated");

        for (const auto &[schema, label] : std::vector<std::pair<std::string, std::string>>{
                 {full, "strict"}, {loose, "non-strict"}})
        {
            connection->setSchema(schema);
            if (!tests.run("migration/legacy-history-fixture/" + label, [&] {
                    runScript(*connection, legacy);
                    runScript(*connection, sql + "/seed.sql");
                    execute(*connection, "INSERT INTO player_season_stats(uid,season_id) VALUES(100000010,1)");
                    execute(*connection, "INSERT INTO match_settlements VALUES(100,100000010,1,1,10,20,0,1)");
                }))
                continue;
            if (label == "non-strict")
                execute(*connection, "SET SESSION sql_mode=''");
            tests.run("migration/nonempty-stops-atomically/" + label, [&] {
                rejectedWithoutChanges(*connection, 3819, migrate, "chk_match_settlements_sequence");
                require(scalar(*connection, "SELECT COUNT(*) FROM information_schema.columns WHERE "
                                           "table_schema=DATABASE() AND table_name='match_settlements' "
                                           "AND column_name='match_sequence'") == "0",
                        "Nonempty legacy table must retain its original eight columns");
            });
            if (label == "non-strict")
            {
                // Restore this connection only. Never change global server configuration.
                std::unique_ptr<sql::PreparedStatement> restore(connection->prepareStatement("SET SESSION sql_mode=?"));
                restore->setString(1, mode);
                restore->execute();
            }
        }
    }
    catch (const sql::SQLException &e)
    {
        tests.run("migration/setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) +
                                     " state=" + e.getSQLState() + " " + sanitized(e.what()));
        });
    }
    catch (const std::exception &e)
    {
        tests.run("migration/setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); });
    }
    return tests.finish();
}
