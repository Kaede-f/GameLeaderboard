#include "repository/MySqlOutboxRepository.h"
#include "repository/MySqlTransaction.h"
#include "repository/TransactionGuard.h"
#include "service/RankingEncoder.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <type_traits>

static_assert(std::has_virtual_destructor_v<IOutboxRepository>);
static_assert(std::is_abstract_v<IOutboxRepository>);
static_assert(std::is_base_of_v<IOutboxRepository, MySqlOutboxRepository>);
static_assert(std::is_same_v<decltype(OutboxEvent::id), std::int64_t>);

namespace
{
void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

class Tests {
public:
    template<class Body> void run(const std::string& name, Body&& body)
    {
        ++total;
        body();
        ++passed;
        std::cout << "[PASS] " << name << '\n';
    }
    int finish() const
    {
        std::cout << "OUTBOX_SUMMARY total=" << total << " passed=" << passed
                  << " failed=" << total - passed << '\n';
        return total == passed ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    int total = 0, passed = 0;
};

struct Config { std::string host, user, password, prefix; };

bool safePrefix(const std::string& prefix)
{
    return prefix.starts_with("gl004_test_") && prefix.size() <= 32 &&
        std::all_of(prefix.begin(), prefix.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        });
}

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

void execute(sql::Connection& connection, const std::string& query)
{
    std::unique_ptr<sql::Statement> stmt(connection.createStatement());
    stmt->execute(query);
}

std::string scalar(sql::Connection& connection, const std::string& query)
{
    std::unique_ptr<sql::Statement> stmt(connection.createStatement());
    std::unique_ptr<sql::ResultSet> row(stmt->executeQuery(query));
    require(row->next(), "Expected scalar row");
    return row->getString(1).asStdString();
}

void runScript(sql::Connection& connection, const std::string& path, bool legacyOnly = false)
{
    std::ifstream input(path);
    require(input.good(), "Cannot read SQL fixture");
    std::string script, line;
    while (std::getline(input, line))
    {
        const auto start = line.find_first_not_of(" \t\r");
        if (start != std::string::npos && line.compare(start, 2, "--") != 0)
            script += line + '\n';
    }
    std::istringstream statements(script);
    while (std::getline(statements, line, ';'))
    {
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        // T03-equivalent fixture: original tables only, never change a real schema.
        if (legacyOnly && line.find("CREATE TABLE IF NOT EXISTS leaderboard_outbox") != std::string::npos)
            continue;
        execute(connection, line);
    }
}

std::string snapshot(sql::Connection& connection, const std::vector<std::string>& tables)
{
    std::string data;
    for (const auto& table : tables)
    {
        std::unique_ptr<sql::Statement> stmt(connection.createStatement());
        std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery("SELECT * FROM " + table + " ORDER BY 1,2"));
        while (rows->next())
            for (unsigned int column = 1; column <= rows->getMetaData()->getColumnCount(); ++column)
                data += rows->isNull(column) ? "<NULL>|" : rows->getString(column).asStdString() + '|';
        data += '\n';
    }
    return data;
}

std::string ddl(sql::Connection& connection, const std::string& table)
{
    std::unique_ptr<sql::Statement> stmt(connection.createStatement());
    std::unique_ptr<sql::ResultSet> row(stmt->executeQuery("SHOW CREATE TABLE " + table));
    require(row->next(), "Expected table definition");
    return row->getString(2).asStdString();
}

template<class Body> void sqlError(Body&& body, int code)
{
    bool rejected = false;
    try { body(); }
    catch (const sql::SQLException& error)
    {
        require(error.getErrorCode() == code, "Unexpected SQL error code=" + std::to_string(error.getErrorCode()));
        std::cout << "EXPECTED_SQL_EXCEPTION code=" << error.getErrorCode()
                  << " state=" << error.getSQLState() << '\n';
        rejected = true;
    }
    require(rejected, "Expected original SQL exception");
}

template<class Body> void invalidArgument(Body&& body)
{
    bool rejected = false;
    try { body(); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "Expected invalid_argument");
}

OutboxEvent event(int sequence, std::int64_t due = 20, std::int64_t created = 1)
{
    OutboxEvent row;
    row.seasonId = 1;
    row.uid = 100000001;
    row.encodedScore = encodeRankingScore(93, 600, 1000);
    row.matchSequence = sequence;
    row.nextRetryAt = due;
    row.createdAt = created;
    return row;
}

OutboxEvent find(IOutboxRepository& repo, int sequence)
{
    const auto rows = repo.getPendingEvents((std::numeric_limits<std::int64_t>::max)(), 100);
    for (const auto& row : rows)
        if (row.matchSequence == sequence && row.uid == 100000001 && row.seasonId == 1) return row;
    throw std::runtime_error("Expected Pending event not found");
}

void repositoryTests(Tests& tests, const Config& config, const std::string& schema, sql::Connection& admin)
{
    MySqlConnection db(config.host, config.user, config.password, schema);
    MySqlOutboxRepository implementation(db);
    IOutboxRepository& repo = implementation;
    auto original = event(1, 5000000010LL, 5000000001LL);
    original.encodedScore = encodeRankingScore(735, 1000, 0);
    std::int64_t originalId = 0;
    tests.run("insert/generated-id-and-all-twelve-field-mapping", [&] {
        repo.insertEvent(original);
        require(original.id == 0 && !original.completedAt, "Insert mutated caller event");
        const auto rows = repo.getPendingEvents(original.nextRetryAt, 10);
        require(rows.size() == 1, "Expected first due event");
        const auto& row = rows[0];
        originalId = row.id;
        require(row.id > 0 && row.seasonId == original.seasonId && row.uid == original.uid &&
                    row.encodedScore == original.encodedScore && row.matchSequence == 1 &&
                    row.status == OutboxStatus::Pending && row.retryCount == 0 &&
                    row.nextRetryAt == 5000000010LL && row.createdAt == 5000000001LL && !row.completedAt &&
                    !row.lastErrorCode && !row.failedAt,
                "Mapped fields mismatch");
        require(scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox WHERE season_id=1 AND uid=100000001 "
            "AND encoded_score=" + std::to_string(original.encodedScore) +
            " AND match_sequence=1 AND status=0 AND retry_count=0 AND next_retry_at=5000000010 "
            "AND created_at=5000000001 AND completed_at IS NULL") == "1", "Independent SQL oracle mismatch");
    });
    tests.run("insert/unique-conflict-propagates-and-does-not-overwrite", [&] {
        const auto before = snapshot(admin, {"leaderboard_outbox"});
        auto conflicting = original;
        conflicting.encodedScore = 0;
        sqlError([&] { repo.insertEvent(conflicting); }, 1062);
        require(snapshot(admin, {"leaderboard_outbox"}) == before, "Duplicate overwrote original event");
    });
    const std::vector<std::pair<std::string, std::function<void(OutboxEvent&)>>> invalids{
        {"assigned-id", [](auto& e) { e.id = 1; }},
        {"zero-season", [](auto& e) { e.seasonId = 0; }},
        {"low-uid", [](auto& e) { e.uid = 99999999; }},
        {"high-uid", [](auto& e) { e.uid = 200000000; }},
        {"negative-score", [](auto& e) { e.encodedScore = -1; }},
        {"46-bit-score", [](auto& e) { e.encodedScore = std::int64_t{1} << 45; }},
        {"invalid-score-field", [](auto& e) { e.encodedScore = std::int64_t{736} << 35; }},
        {"invalid-win-rate", [](auto& e) { e.encodedScore = std::int64_t{1001} << 25; }},
        {"invalid-time-field", [](auto& e) { e.encodedScore = 31536001; }},
        {"zero-sequence", [](auto& e) { e.matchSequence = 0; }},
        {"completed-state", [](auto& e) { e.status = OutboxStatus::Completed; }},
        {"invalid-state", [](auto& e) { e.status = static_cast<OutboxStatus>(3); }},
        {"nonzero-retry", [](auto& e) { e.retryCount = 1; }},
        {"completed-time", [](auto& e) { e.completedAt = 20; }},
        {"zero-created", [](auto& e) { e.createdAt = 0; }},
        {"retry-before-created", [](auto& e) { e.nextRetryAt = e.createdAt - 1; }}
    };
    for (const auto& [name, mutate] : invalids)
        tests.run("insert/reject-local/" + name, [&] {
            auto row = original;
            row.matchSequence = 2;
            mutate(row);
            const auto before = snapshot(admin, {"leaderboard_outbox"});
            invalidArgument([&] { repo.insertEvent(row); });
            require(snapshot(admin, {"leaderboard_outbox"}) == before, "Invalid insert changed data");
        });

    tests.run("query/due-order-tied-id-limit-and-completed-exclusion", [&] {
        for (const auto& row : {event(20, 30), event(21, 20), event(22, 10), event(23, 20), event(24, 15)})
            repo.insertEvent(row);
        const auto completed = find(repo, 24);
        require(repo.markCompleted(completed.id, 15), "Completion setup failed");
        require(repo.getPendingEvents(9, 10).empty(), "Future events fetched too early");
        const auto all = repo.getPendingEvents(20, 10);
        require(all.size() == 3 && all[0].matchSequence == 22 && all[1].matchSequence == 21 &&
                    all[2].matchSequence == 23 && all[1].id < all[2].id, "Due/order predicate mismatch");
        const auto limited = repo.getPendingEvents(20, 2);
        require(limited.size() == 2 && limited[0].id == all[0].id && limited[1].id == all[1].id,
                "LIMIT not applied after deterministic ordering");
    });
    tests.run("retry/increment-reschedule-and-due-boundary", [&] {
        const auto row = find(repo, 22);
        require(repo.scheduleRetry(row.id, 40), "Retry did not update Pending event");
        auto retried = find(repo, 22);
        require(retried.retryCount == 1 && retried.nextRetryAt == 40 && retried.createdAt == row.createdAt &&
                    retried.encodedScore == row.encodedScore && !retried.completedAt, "Retry mapping mismatch");
        const auto early = repo.getPendingEvents(39, 100);
        require(std::none_of(early.begin(), early.end(), [&](const auto& e) { return e.id == row.id; }),
                "Retried event returned before due time");
        const auto due = repo.getPendingEvents(40, 100);
        require(std::any_of(due.begin(), due.end(), [&](const auto& e) { return e.id == row.id; }),
                "Due equality should be inclusive");
        require(repo.scheduleRetry(row.id, 40) && find(repo, 22).retryCount == 2,
                "Same retry timestamp must still increment retry_count");
    });
    tests.run("complete/pending-only-completion-and-immutable-terminal-state", [&] {
        const auto row = find(repo, 22);
        require(repo.markCompleted(row.id, 50), "Pending completion returned false");
        const auto before = snapshot(admin, {"leaderboard_outbox"});
        require(!repo.markCompleted(row.id, 90) && !repo.scheduleRetry(row.id, 100),
                "Completed event was changed or reset");
        require(snapshot(admin, {"leaderboard_outbox"}) == before, "Completed state was not preserved");
        require(scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox WHERE id=" + std::to_string(row.id) +
            " AND status=1 AND retry_count=2 AND completed_at=50 AND next_retry_at=40") == "1",
            "Completed fields mismatch");
        const auto pending = repo.getPendingEvents((std::numeric_limits<std::int64_t>::max)(), 100);
        require(std::none_of(pending.begin(), pending.end(), [&](const auto& e) { return e.id == row.id; }),
                "Completed event was fetched again");
    });
    tests.run("updates/missing-id-return-false", [&] {
        require(!repo.markCompleted((std::numeric_limits<std::int64_t>::max)(), 50) &&
                !repo.scheduleRetry((std::numeric_limits<std::int64_t>::max)(), 50), "Missing id should return false");
    });
    tests.run("operations/invalid-local-arguments", [&] {
        invalidArgument([&] { repo.getPendingEvents(0, 1); });
        invalidArgument([&] { repo.getPendingEvents(1, 0); });
        invalidArgument([&] { repo.getPendingEvents(1, -1); });
        invalidArgument([&] { repo.markCompleted(0, 1); });
        invalidArgument([&] { repo.markCompleted(originalId, 0); });
        invalidArgument([&] { repo.scheduleRetry(-1, 1); });
        invalidArgument([&] { repo.scheduleRetry(originalId, 0); });
    });
    tests.run("updates/before-creation-rejected-without-data-change", [&] {
        const auto before = snapshot(admin, {"leaderboard_outbox"});
        sqlError([&] { repo.markCompleted(originalId, 1); }, 3819);
        sqlError([&] { repo.scheduleRetry(originalId, 1); }, 3819);
        require(snapshot(admin, {"leaderboard_outbox"}) == before, "Failed update polluted event");
    });
    tests.run("transaction/commit-player-and-outbox-together", [&] {
        MySqlTransaction transaction(db);
        TransactionGuard guard(transaction);
        execute(db.getConnection(), "UPDATE player_season_stats SET score=94 WHERE uid=100000001 AND season_id=1");
        auto committed = event(201, 100, 100);
        committed.encodedScore = encodeRankingScore(94, 600, 1000);
        repo.insertEvent(committed);
        require(!db.getConnection().getAutoCommit() && find(repo, 201).matchSequence == 201,
                "Outbox did not use caller's transaction");
        require(scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox WHERE match_sequence=201") == "0" &&
                scalar(admin, "SELECT score FROM player_season_stats WHERE uid=100000001 AND season_id=1") == "93",
                "Uncommitted pair visible on independent connection");
        guard.commit();
        require(db.getConnection().getAutoCommit() &&
                scalar(admin, "SELECT COUNT(*) FROM leaderboard_outbox WHERE match_sequence=201") == "1" &&
                scalar(admin, "SELECT score FROM player_season_stats WHERE uid=100000001 AND season_id=1") == "94",
                "Pair did not commit together");
    });
    tests.run("transaction/RAII-rollback-player-and-outbox-together", [&] {
        const auto before = snapshot(admin, {"leaderboard_outbox", "player_season_stats"});
        {
            MySqlTransaction transaction(db);
            TransactionGuard guard(transaction);
            execute(db.getConnection(), "UPDATE player_season_stats SET score=95 WHERE uid=100000001 AND season_id=1");
            auto rolledBack = event(202, 100, 100);
            rolledBack.encodedScore = encodeRankingScore(95, 600, 1000);
            repo.insertEvent(rolledBack);
            require(find(repo, 202).matchSequence == 202, "Pending row absent inside transaction");
        }
        require(db.getConnection().getAutoCommit() &&
                snapshot(admin, {"leaderboard_outbox", "player_season_stats"}) == before,
                "RAII rollback left part of pair committed");
    });
    tests.run("mapping/independent-SQL-large-id-and-time-zero-encoding", [&] {
        execute(admin, "INSERT INTO leaderboard_outbox(id,season_id,uid,encoded_score,match_sequence,next_retry_at,created_at) "
            "VALUES(9007199254740993,1,100000001,0,300,9223372036854775807,9223372036854775806)");
        const auto row = find(repo, 300);
        require(row.id == 9007199254740993LL && row.encodedScore == 0 &&
                row.nextRetryAt == (std::numeric_limits<std::int64_t>::max)() &&
                row.createdAt == (std::numeric_limits<std::int64_t>::max)() - 1 &&
                row.status == OutboxStatus::Pending && row.retryCount == 0 && !row.completedAt,
                "BIGINT/default/zero-encoding mapping mismatch");
    });
    tests.run("persistence/reconnect-reads-committed-event", [&] {
        MySqlConnection reader(config.host, config.user, config.password, schema);
        MySqlOutboxRepository reopened(reader);
        require(find(reopened, 201).matchSequence == 201, "Committed event lost after reconnect");
    });
    tests.run("initialize/reexecution-preserves-outbox-data", [&] {
        const auto before = snapshot(admin, {"leaderboard_outbox", "player_season_stats"});
        runScript(admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
        require(snapshot(admin, {"leaderboard_outbox", "player_season_stats"}) == before, "Initialization replaced data");
    });
}

void constraintTests(Tests& tests, sql::Connection& admin)
{
    struct Invalid { const char* name; std::size_t column; const char* value; };
    for (const auto& bad : std::vector<Invalid>{
        {"season-zero", 0, "0"}, {"season-negative", 0, "-1"},
        {"uid-low", 1, "99999999"}, {"uid-high", 1, "200000000"},
        {"score-negative", 2, "-1"}, {"score-46bit", 2, "35184372088832"},
        {"score-field", 2, "25288767438848"}, {"win-rate-field", 2, "33587986432"},
        {"time-field", 2, "31536001"}, {"sequence-zero", 3, "0"},
        {"status-negative", 4, "-1"}, {"status-high", 4, "3"},
        {"retry-negative", 5, "-1"}, {"due-zero", 6, "0"},
        {"due-before-created", 6, "9"}, {"created-zero", 7, "0"},
        {"pending-with-completion", 8, "20"}})
        tests.run(std::string("sql-check/") + bad.name, [&] {
            std::vector<std::string> values{"1","100090001","0","10","0","0","20","10","NULL"};
            values[bad.column] = bad.value;
            std::string query = "INSERT INTO leaderboard_outbox(season_id,uid,encoded_score,match_sequence,status,"
                "retry_count,next_retry_at,created_at,completed_at) VALUES(";
            for (std::size_t i = 0; i < values.size(); ++i) query += (i ? "," : "") + values[i];
            query += ')';
            const auto before = snapshot(admin, {"leaderboard_outbox"});
            sqlError([&] { execute(admin, query); }, 3819);
            require(snapshot(admin, {"leaderboard_outbox"}) == before, "Rejected SQL polluted existing data");
        });
    for (const auto& completion : {"NULL", "9"})
        tests.run(std::string("sql-check/completed-inconsistent/") + completion, [&] {
            sqlError([&] { execute(admin, "INSERT INTO leaderboard_outbox(season_id,uid,encoded_score,match_sequence,status,"
                "next_retry_at,created_at,completed_at) VALUES(1,100090001,0,10,1,20,10," +
                std::string(completion) + ")"); }, 3819);
        });
    tests.run("sql-check/nonnullable-score", [&] {
        sqlError([&] { execute(admin, "INSERT INTO leaderboard_outbox(season_id,uid,encoded_score,match_sequence,"
            "next_retry_at,created_at) VALUES(1,100090001,NULL,10,20,10)"); }, 1048);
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
        const char* value = std::getenv(name);
        if (!value) { std::cout << "[SKIP] Missing " << name << "; outbox cases executed=0.\n"; return 77; }
        *field = value;
    }
    Tests tests;
    try
    {
        require(safePrefix(config.prefix) && !config.host.empty() && !config.user.empty(), "Unsafe test configuration");
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::ostringstream name;
        name << config.prefix << '_' << millis << '_' << std::hex << std::random_device{}();
        const auto fresh = name.str(), migrated = fresh + "_m";
        require(migrated.size() <= 64, "Test schema name too long");
        auto admin = connect(config);
        execute(*admin, "CREATE DATABASE `" + fresh + "`");
        execute(*admin, "CREATE DATABASE `" + migrated + "`");
        admin->setSchema(fresh);
        std::cout << "OUTBOX_TEST_DATABASE=" << fresh << " MIGRATION_TEST_DATABASE=" << migrated
                  << " (new isolated schemas; retained for audit)\nSERVER_VERSION="
                  << scalar(*admin, "SELECT VERSION()") << '\n';
        std::string canonical;
        tests.run("schema/fresh-initialize-and-outbox-definition", [&] {
            const auto mode = scalar(*admin, "SELECT @@SESSION.sql_mode");
            require(mode.find("STRICT_TRANS_TABLES") != std::string::npos ||
                    mode.find("STRICT_ALL_TABLES") != std::string::npos, "Strict SQL mode required");
            runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
            runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
            canonical = ddl(*admin, "leaderboard_outbox");
            require(scalar(*admin, "SELECT engine FROM information_schema.tables WHERE table_schema=DATABASE() "
                "AND table_name='leaderboard_outbox'") == "InnoDB", "Outbox must use InnoDB");
            require(scalar(*admin, "SELECT COUNT(*) FROM information_schema.table_constraints WHERE "
                "constraint_schema=DATABASE() AND table_name='leaderboard_outbox' AND constraint_type='CHECK' "
                "AND enforced='YES'") == "10", "Expected ten enforced Outbox checks");
            require(scalar(*admin, "SELECT COUNT(*) FROM information_schema.columns WHERE table_schema=DATABASE() "
                "AND table_name='leaderboard_outbox' AND is_nullable='YES' AND column_name='completed_at'") == "1",
                "Completion must be nullable");
            for (const auto& [index, columns] : std::vector<std::pair<std::string,std::string>>{
                {"PRIMARY","id"}, {"uq_outbox_player_sequence","uid,season_id,match_sequence"},
                {"idx_outbox_pending","status,next_retry_at,id"}})
                require(scalar(*admin, "SELECT GROUP_CONCAT(column_name ORDER BY seq_in_index) FROM "
                    "information_schema.statistics WHERE table_schema=DATABASE() AND table_name='leaderboard_outbox' "
                    "AND index_name='" + index + "'") == columns, "Index columns/order mismatch");
        });
        admin->setSchema(migrated);
        tests.run("migration/old-tables-retained-and-identical-new-definition", [&] {
            runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/schema.sql", true);
            runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
            const std::vector<std::string> old{"seasons","player_season_stats","match_settlements"};
            const auto before = snapshot(*admin, old);
            std::string definitions;
            for (const auto& table : old) definitions += ddl(*admin, table);
            runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/migrations/002-leaderboard-outbox.sql");
            runScript(*admin, std::string(GL_SQL_DIRECTORY) + "/migrations/004-outbox-failed-state.sql");
            require(ddl(*admin, "leaderboard_outbox") == canonical && snapshot(*admin, old) == before,
                    "Migration definition mismatch or changed existing data");
            std::string after;
            for (const auto& table : old) after += ddl(*admin, table);
            require(after == definitions, "Migration changed original table definitions");
        });
        tests.run("migration/repeat-fails-without-changing-existing-table", [&] {
            const auto before = ddl(*admin, "leaderboard_outbox");
            sqlError([&] { runScript(*admin, std::string(GL_SQL_DIRECTORY) +
                "/migrations/002-leaderboard-outbox.sql"); }, 1050);
            require(ddl(*admin, "leaderboard_outbox") == before, "Repeat migration changed structure");
        });
        admin->setSchema(fresh);
        repositoryTests(tests, config, fresh, *admin);
        constraintTests(tests, *admin);
    }
    catch (const sql::SQLException& error)
    {
        if (tests.total == tests.passed) ++tests.total;
        std::cerr << "[FAIL] SQL code=" << error.getErrorCode() << " state=" << error.getSQLState() << '\n';
    }
    catch (const std::exception& error)
    {
        if (tests.total == tests.passed) ++tests.total;
        std::cerr << "[FAIL] " << error.what() << '\n';
    }
    return tests.finish();
}
