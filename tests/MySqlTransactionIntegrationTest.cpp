#include "repository/MySqlMatchSettlementRepository.h"
#include "repository/MySqlPlayerRepository.h"
#include "repository/MySqlTransaction.h"
#include "repository/TransactionGuard.h"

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

static_assert(!std::is_copy_constructible_v<MySqlTransaction>);
static_assert(!std::is_copy_assignable_v<MySqlTransaction>);
static_assert(!std::is_move_constructible_v<MySqlTransaction>);
static_assert(!std::is_move_assignable_v<MySqlTransaction>);
static_assert(!std::is_move_constructible_v<MySqlConnection>);
static_assert(!std::is_copy_constructible_v<MySqlConnection>);
static_assert(std::is_nothrow_destructible_v<MySqlTransaction>);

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
        std::cout << "TRANSACTION_MYSQL_SUMMARY total=" << total_ << " passed=" << total_ - failed_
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

template <class Exception, class F> void throws(F&& operation)
{
    bool caught = false;
    try { operation(); }
    catch (const Exception&) { caught = true; }
    require(caught, "Expected exception was not propagated");
}

void writePair(MySqlConnection& db, int uid, bool invalidHistory = false)
{
    MySqlPlayerRepository players(db);
    MySqlMatchSettlementRepository history(db);
    players.updatePlayerStats({uid, 1, 1, 1, 1, std::int64_t{20}, 1});
    history.insertSettlement({std::int64_t{uid} + 5000000000LL, uid, 1,
                              invalidHistory ? 0 : 1, true, 10, 20, 0, 1});
}

void pairEquals(sql::Connection& observer, int uid, bool committed)
{
    const auto key = " WHERE uid=" + std::to_string(uid) + " AND season_id=1";
    const auto fields = committed
        ? " AND score=1 AND wins=1 AND total_games=1 AND score_reached_at=20 AND highest_score=1"
        : " AND score=0 AND wins=0 AND total_games=0 AND score_reached_at IS NULL AND highest_score=0";
    require(scalar(observer, "SELECT COUNT(*) FROM player_season_stats" + key + fields) == "1",
            "Unexpected persisted player fields");
    require(scalar(observer, "SELECT COUNT(*) FROM match_settlements" + key) == (committed ? "1" : "0"),
            "Player and history did not share the same transaction outcome");
    if (committed)
        require(scalar(observer, "SELECT COUNT(*) FROM match_settlements" + key +
            " AND match_id=" + std::to_string(std::int64_t{uid} + 5000000000LL) +
            " AND match_sequence=1 AND is_win=1 AND start_time=10 AND end_time=20 AND score_before=0 AND score_after=1") == "1",
            "Unexpected persisted history fields");
}

void usable(MySqlConnection& db)
{
    require(db.isUsable(), "Healthy connection marked invalid");
    require(db.getConnection().getAutoCommit(), "Driver autocommit not restored");
    require(scalar(db.getConnection(), "SELECT @@SESSION.autocommit") == "1", "Server autocommit not restored");
}

void unusable(MySqlConnection& db)
{
    require(!db.isUsable(), "Uncertain connection remained reusable");
    throws<std::runtime_error>([&] { db.getConnection(); });
    MySqlTransaction next(db);
    throws<std::runtime_error>([&] { next.begin(); });
}

void transactionTests(Tests& tests, const Config& config, const std::string& schema, sql::Connection& observer)
{
    int nextUid = 100090001;
    const auto run = [&](const std::string& name, auto&& body) {
        tests.run("transaction/" + name, [&] {
            const int uid = nextUid++;
            execute(observer, "INSERT INTO player_season_stats(uid,season_id) VALUES(" + std::to_string(uid) + ",1)");
            MySqlConnection db(config.host, config.user, config.password, schema);
            body(db, uid);
        });
    };
    run("begin-and-explicit-rollback", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        require(tx.state() == TransactionState::Idle, "Initial state wrong");
        tx.begin();
        require(tx.state() == TransactionState::Active && !db.getConnection().getAutoCommit(), "Not active");
        require(scalar(db.getConnection(), "SELECT @@SESSION.autocommit") == "0", "Server transaction mode not set");
        writePair(db, uid);
        tx.rollback();
        require(tx.state() == TransactionState::RolledBack, "Rollback state wrong");
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("guard-commit-both-repositories", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        { TransactionGuard guard(tx); writePair(db, uid); guard.commit(); require(guard.isCommitted(), "not committed"); }
        require(tx.state() == TransactionState::Committed, "Committed transaction cleaned twice");
        usable(db);
        pairEquals(observer, uid, true);
    });
    run("scope-exit-rolls-back-both", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        { TransactionGuard guard(tx); writePair(db, uid); }
        require(tx.state() == TransactionState::RolledBack, "Missing destructor rollback");
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("early-return-rolls-back-both", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        const auto business = [&] { TransactionGuard guard(tx); writePair(db, uid); return 7; };
        require(business() == 7, "Unexpected early return");
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("business-exception-rolls-back-both", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        throws<std::runtime_error>([&] { TransactionGuard guard(tx); writePair(db, uid); throw std::runtime_error("business"); });
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("history-check-failure-rolls-back-player", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        throws<sql::SQLException>([&] { TransactionGuard guard(tx); writePair(db, uid, true); guard.commit(); });
        require(tx.state() == TransactionState::RolledBack, "Constraint failure not rolled back");
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("next-transaction-after-commit", [&](MySqlConnection& db, int uid) {
        { MySqlTransaction first(db); TransactionGuard guard(first); writePair(db, uid); guard.commit(); }
        { MySqlTransaction second(db); TransactionGuard guard(second); }
        usable(db);
        pairEquals(observer, uid, true);
    });
    run("next-transaction-after-rollback", [&](MySqlConnection& db, int uid) {
        { MySqlTransaction first(db); TransactionGuard guard(first); writePair(db, uid); }
        { MySqlTransaction second(db); TransactionGuard guard(second); writePair(db, uid); guard.commit(); }
        usable(db);
        pairEquals(observer, uid, true);
    });
    run("end-before-begin-rejected", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        throws<std::logic_error>([&] { tx.commit(); });
        throws<std::logic_error>([&] { tx.rollback(); });
        require(tx.state() == TransactionState::Idle, "Misuse changed state");
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("duplicate-begin-preserves-active-transaction", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        TransactionGuard guard(tx);
        writePair(db, uid);
        throws<std::logic_error>([&] { tx.begin(); });
        require(tx.state() == TransactionState::Active, "Double begin changed active state");
        guard.commit();
        pairEquals(observer, uid, true);
    });
    for (const bool commit : {false, true})
        run(commit ? "single-use-after-commit" : "single-use-after-rollback", [&](MySqlConnection& db, int uid) {
            MySqlTransaction tx(db);
            tx.begin();
            writePair(db, uid);
            if (commit) tx.commit(); else tx.rollback();
            throws<std::logic_error>([&] { tx.begin(); });
            throws<std::logic_error>([&] { tx.commit(); });
            throws<std::logic_error>([&] { tx.rollback(); });
            usable(db);
            pairEquals(observer, uid, commit);
        });
    run("second-manager-cannot-steal-same-connection", [&](MySqlConnection& db, int uid) {
        MySqlTransaction first(db), second(db);
        first.begin();
        writePair(db, uid);
        throws<std::logic_error>([&] { second.begin(); });
        require(first.state() == TransactionState::Active && second.state() == TransactionState::Idle, "Owner disturbed");
        first.commit();
        second.begin(); // The successful owner released the connection.
        second.rollback();
        usable(db);
        pairEquals(observer, uid, true);
    });
    run("nested-guards-cannot-share-connection", [&](MySqlConnection& db, int uid) {
        MySqlTransaction first(db), second(db);
        { TransactionGuard guard(first); writePair(db, uid); throws<std::logic_error>([&] { TransactionGuard nested(second); }); }
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("reject-preexisting-manual-transaction-without-ending-it", [&](MySqlConnection& db, int uid) {
        db.getConnection().setAutoCommit(false);
        writePair(db, uid);
        MySqlTransaction tx(db);
        throws<std::logic_error>([&] { tx.begin(); });
        require(db.isUsable() && !db.getConnection().getAutoCommit(), "Rejected adoption changed caller state");
        MySqlMatchSettlementRepository history(db);
        require(history.getSettlement(std::int64_t{uid} + 5000000000LL, uid).has_value(), "Caller pending writes lost");
        db.getConnection().rollback();
        db.getConnection().setAutoCommit(true);
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("begin-on-closed-connection-invalidates", [&](MySqlConnection& db, int uid) {
        db.getConnection().close();
        MySqlTransaction tx(db);
        throws<std::exception>([&] { tx.begin(); });
        require(tx.state() == TransactionState::Failed, "Begin failure state wrong");
        unusable(db);
        pairEquals(observer, uid, false);
    });
    run("reject-raw-sql-autocommit-change-without-implicit-commit", [&](MySqlConnection& db, int uid) {
        execute(db.getConnection(), "SET SESSION autocommit=0");
        writePair(db, uid);
        MySqlTransaction tx(db);
        throws<std::logic_error>([&] { tx.begin(); });
        require(db.isUsable(), "Rejected raw transaction was discarded");
        execute(db.getConnection(), "ROLLBACK");
        db.getConnection().setAutoCommit(true);
        usable(db);
        pairEquals(observer, uid, false);
    });
    run("commit-exception-outcome-unknown-no-unsafe-reuse", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        TransactionGuard guard(tx);
        writePair(db, uid);
        db.getConnection().close(); // Controlled local close, not a real lost COMMIT acknowledgment.
        throws<std::exception>([&] { guard.commit(); });
        require(tx.state() == TransactionState::CommitUnknown && !guard.isCommitted(), "Unknown outcome claimed success");
        throws<std::logic_error>([&] { tx.rollback(); });
        unusable(db);
        pairEquals(observer, uid, false);
    });
    run("rollback-exception-invalidates-without-autocommit-restore", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        tx.begin();
        writePair(db, uid);
        db.getConnection().close();
        throws<std::exception>([&] { tx.rollback(); });
        require(tx.state() == TransactionState::Failed, "Rollback failure state wrong");
        unusable(db);
        pairEquals(observer, uid, false);
    });
    run("guard-destructor-rollback-error-does-not-terminate", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        { TransactionGuard guard(tx); writePair(db, uid); db.getConnection().close(); }
        require(tx.state() == TransactionState::Failed, "Destructor failure state wrong");
        unusable(db);
        pairEquals(observer, uid, false);
    });
    run("naked-active-manager-destruction-discards-connection", [&](MySqlConnection& db, int uid) {
        { MySqlTransaction tx(db); tx.begin(); writePair(db, uid); }
        unusable(db);
        pairEquals(observer, uid, false);
    });
    run("confirmed-commit-then-restore-fails", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        {
            TransactionGuard guard(tx);
            writePair(db, uid);
            // RELEASE sends a successful COMMIT acknowledgment then closes ONLY
            // this test session, making the subsequent restoration fail for real.
            execute(db.getConnection(), "SET SESSION completion_type=2");
            throws<sql::SQLException>([&] { guard.commit(); });
            require(tx.state() == TransactionState::Committed && guard.isCommitted(), "Confirmed commit lost");
            unusable(db);
        }
        pairEquals(observer, uid, true);
    });
    run("confirmed-rollback-then-restore-fails", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        tx.begin();
        writePair(db, uid);
        execute(db.getConnection(), "SET SESSION completion_type=2");
        throws<sql::SQLException>([&] { tx.rollback(); });
        require(tx.state() == TransactionState::RolledBack, "Confirmed rollback lost");
        unusable(db);
        pairEquals(observer, uid, false);
    });
    run("guard-rollback-confirmed-restore-error-is-contained", [&](MySqlConnection& db, int uid) {
        MySqlTransaction tx(db);
        { TransactionGuard guard(tx); writePair(db, uid); execute(db.getConnection(), "SET SESSION completion_type=2"); }
        require(tx.state() == TransactionState::RolledBack, "Restoration error lost rollback outcome");
        unusable(db);
        pairEquals(observer, uid, false);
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
        if (!value) { std::cout << "[SKIP] Missing " << name << "; transaction cases executed=0\n"; return 77; }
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
        const auto schema = name.str();
        require(schema.size() <= 64, "Generated schema name too long");
        auto observer = connect(config);
        execute(*observer, "CREATE DATABASE `" + schema + "`");
        observer->setSchema(schema);
        std::cout << "TRANSACTION_TEST_DATABASE=" << schema << " (new; retained for audit)\n";
        std::cout << "SERVER_VERSION=" << scalar(*observer, "SELECT VERSION()") << '\n';
        if (!tests.run("transaction/initialize-canonical-schema", [&] {
                runScript(*observer, std::string(GL_SQL_DIRECTORY) + "/schema.sql");
                runScript(*observer, std::string(GL_SQL_DIRECTORY) + "/seed.sql");
                require(scalar(*observer, "SELECT @@SESSION.autocommit") == "1", "Observer must use autocommit");
            })) return tests.finish();
        transactionTests(tests, config, schema, *observer);
    }
    catch (const sql::SQLException& e)
    {
        tests.run("transaction/setup-or-fixture", [&] {
            throw std::runtime_error("SQL code=" + std::to_string(e.getErrorCode()) + " state=" + e.getSQLState() +
                                     " " + sanitized(e.what()));
        });
    }
    catch (const std::exception& e)
    {
        tests.run("transaction/setup-or-fixture", [&] { throw std::runtime_error(sanitized(e.what())); });
    }
    return tests.finish();
}
