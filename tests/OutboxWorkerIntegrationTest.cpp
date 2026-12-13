#include "service/MySqlRedisOutboxSession.h"
#include "repository/MySqlOutboxRepository.h"
#include "repository/RedisLeaderboardRepository.h"
#include "service/RankingEncoder.h"
#include "support/SettlementTestSupport.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <random>
#include <sstream>
#include <tuple>

using settlement_test::require;
namespace
{
struct Config { std::string host, user, password, prefix; RedisConnectionOptions redis; };
std::unique_ptr<sql::Connection> connect(const Config& c)
{
    sql::ConnectOptionsMap options;
    options["hostName"] = c.host; options["userName"] = c.user; options["password"] = c.password;
    options["OPT_CONNECT_TIMEOUT"] = 3; options["OPT_READ_TIMEOUT"] = 3; options["OPT_WRITE_TIMEOUT"] = 3;
    return std::unique_ptr<sql::Connection>(sql::mysql::get_driver_instance()->connect(options));
}
void execute(sql::Connection& db, const std::string& query)
{ std::unique_ptr<sql::Statement> s(db.createStatement()); s->execute(query); }
std::string scalar(sql::Connection& db, const std::string& query)
{
    std::unique_ptr<sql::Statement> s(db.createStatement());
    std::unique_ptr<sql::ResultSet> row(s->executeQuery(query));
    require(row->next(), "Expected SQL scalar"); return row->getString(1).asStdString();
}
void script(sql::Connection& db, const std::string& path)
{
    std::ifstream input(path); require(input.good(), "Cannot read SQL script");
    std::string text, line;
    while (std::getline(input, line)) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first != std::string::npos && line.compare(first, 2, "--") != 0) text += line + '\n';
    }
    std::istringstream statements(text);
    while (std::getline(statements, line, ';'))
        if (line.find_first_not_of(" \t\r\n") != std::string::npos) execute(db, line);
}
std::string definition(sql::Connection& db)
{
    std::unique_ptr<sql::Statement> s(db.createStatement());
    std::unique_ptr<sql::ResultSet> row(s->executeQuery("SHOW CREATE TABLE leaderboard_outbox"));
    require(row->next(), "Missing Outbox DDL");
    std::string result = row->getString(2).asStdString();
    const auto pos = result.find(" AUTO_INCREMENT=");
    if (pos != std::string::npos) {
        const auto end = result.find(' ', pos + 1);
        result.erase(pos, end == std::string::npos ? result.size() - pos : end - pos);
    }
    return result;
}
std::string oldRows(sql::Connection& db)
{
    std::unique_ptr<sql::Statement> s(db.createStatement());
    std::unique_ptr<sql::ResultSet> rows(s->executeQuery("SELECT id,season_id,uid,encoded_score,match_sequence,status,"
        "retry_count,next_retry_at,created_at,completed_at FROM leaderboard_outbox ORDER BY id"));
    std::string result;
    while (rows->next())
        for (unsigned int i = 1; i <= 10; ++i) result += rows->isNull(i) ? "NULL|" : rows->getString(i).asStdString() + '|';
    return result;
}
template<class Body> void sqlError(Body&& body, int expected)
{
    bool caught = false;
    try { body(); } catch (const sql::SQLException& e) {
        require(expected == 0 || e.getErrorCode() == expected, "Unexpected SQL error code=" + std::to_string(e.getErrorCode()));
        std::cout << "EXPECTED_SQL_EXCEPTION code=" << e.getErrorCode() << '\n';
        caught = true;
    }
    require(caught, "Expected SQL rejection");
}
std::int64_t nowSeconds()
{ return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
std::string bulk(const RedisConnection::Reply& row)
{
    require(row->type == REDIS_REPLY_STRING && row->str, "Expected Redis bulk string");
    return {row->str, row->len};
}
class RedisKeys
{
public:
    RedisKeys(RedisConnection& db, const std::string& prefix) : db_(db), keys_{prefix+":owner", prefix+":1:rank", prefix+":1:version"}
    {
        auto reply = db_.execute({"SET", keys_[0], "owned", "NX", "EX", "300"});
        require(reply->type == REDIS_REPLY_STATUS, "Redis namespace collision");
        auto existing = db_.execute({"EXISTS", keys_[1], keys_[2]});
        require(existing->type == REDIS_REPLY_INTEGER && existing->integer == 0, "Redis keys preexist");
        owned_ = true;
    }
    ~RedisKeys() noexcept { if (owned_) try { cleanup(); } catch (...) { std::cerr << "[FAIL] Test Redis cleanup failed\n"; } }
    void cleanup()
    {
        db_.execute({"DEL", keys_[0], keys_[1], keys_[2]});
        auto check = db_.execute({"EXISTS", keys_[0], keys_[1], keys_[2]});
        require(check->integer == 0, "Test Redis keys remain"); owned_ = false;
    }
private:
    RedisConnection& db_; std::vector<std::string> keys_; bool owned_ = false;
};
}

int main()
{
    std::cout << std::unitbuf;
    Config c;
    std::string redisPort;
    for (const auto& [name, field] : std::vector<std::pair<const char*,std::string*>>{
        {"GL_TEST_DB_HOST",&c.host},{"GL_TEST_DB_USER",&c.user},{"GL_TEST_DB_PASSWORD",&c.password},
        {"GL_TEST_DB_SCHEMA",&c.prefix},{"GL_TEST_REDIS_HOST",&c.redis.host},{"GL_TEST_REDIS_PORT",&redisPort}})
    {
        const char* value = std::getenv(name);
        if (!value) { std::cout << "[SKIP] Missing " << name << "; Worker integration executed=0\n"; return 77; }
        *field = value;
    }
    if (const char* value = std::getenv("GL_TEST_REDIS_USER")) c.redis.username = value;
    if (const char* value = std::getenv("GL_TEST_REDIS_PASSWORD")) c.redis.password = value;
    settlement_test::Tests tests("WORKER_INTEGRATION_SUMMARY", c.password);
    try
    {
        require(c.prefix.starts_with("gl004_test_") && c.prefix.size() <= 32 &&
            std::all_of(c.prefix.begin(), c.prefix.end(), [](unsigned char v) {
                return (v>='a' && v<='z') || (v>='0' && v<='9') || v=='_'; }), "Unsafe test prefix");
        const auto parsed = std::from_chars(redisPort.data(), redisPort.data()+redisPort.size(), c.redis.port);
        require(parsed.ec == std::errc{} && parsed.ptr == redisPort.data()+redisPort.size(), "Invalid Redis port");
        std::ostringstream suffix; suffix << nowSeconds() << '_' << std::hex << std::random_device{}();
        const auto fresh = c.prefix + '_' + suffix.str(), legacy = fresh + "_l";
        require(legacy.size() <= 64, "Test name too long");
        auto admin = connect(c);
        execute(*admin, "CREATE DATABASE `"+fresh+"`"); execute(*admin,"CREATE DATABASE `"+legacy+"`");
        admin->setSchema(fresh);
        std::cout << "WORKER_SCHEMAS=" << fresh << ',' << legacy << " (new isolated schemas retained)\n"
                  << "SERVER_VERSION=" << scalar(*admin,"SELECT VERSION()") << '\n';
        std::string canonical;
        if (!tests.run("schema/fresh-twelve-columns-ten-checks", [&] {
            script(*admin, std::string(GL_SQL_DIRECTORY)+"/schema.sql"); canonical = definition(*admin);
            require(scalar(*admin,"SELECT COUNT(*) FROM information_schema.columns WHERE table_schema=DATABASE() "
                "AND table_name='leaderboard_outbox'")=="12", "Expected twelve columns");
            require(scalar(*admin,"SELECT COUNT(*) FROM information_schema.table_constraints WHERE constraint_schema=DATABASE() "
                "AND table_name='leaderboard_outbox' AND constraint_type='CHECK' AND enforced='YES'")=="10", "Expected ten checks");
        })) return tests.finish();
        admin->setSchema(legacy);
        if (!tests.run("migration/old-Pending-Completed-and-retry-data-preserved", [&] {
            script(*admin,std::string(GL_SQL_DIRECTORY)+"/migrations/002-leaderboard-outbox.sql"); // NEW legacy fixture only.
            execute(*admin,"INSERT INTO leaderboard_outbox VALUES(1,1,100000001,0,1,0,0,1,1,NULL),"
                "(2,1,100000001,0,2,0,2,1,1,NULL),(3,1,100000001,0,3,1,0,1,1,2),(4,1,100000001,0,4,1,2,1,1,2)");
            const auto before = oldRows(*admin);
            script(*admin,std::string(GL_SQL_DIRECTORY)+"/migrations/004-outbox-failed-state.sql");
            require(oldRows(*admin)==before && definition(*admin)==canonical, "Migration changed old values/DDL mismatch");
            require(scalar(*admin,"SELECT COUNT(*) FROM leaderboard_outbox WHERE last_error_code IS NULL AND failed_at IS NULL")=="4",
                    "Migration fabricated diagnostics");
        })) return tests.finish();
        tests.run("migration/repeat-fails-without-changing-data", [&] {
            const auto before=oldRows(*admin), ddl=definition(*admin);
            // Duplicate new column is the first repeat guard.
            sqlError([&] { script(*admin,std::string(GL_SQL_DIRECTORY)+"/migrations/004-outbox-failed-state.sql"); },0);
            require(oldRows(*admin)==before && definition(*admin)==ddl,"Repeat migration changed state");
        });
        admin->setSchema(fresh);
        MySqlConnection db(c.host,c.user,c.password,fresh);
        MySqlOutboxRepository outbox(db);
        OutboxEvent row; row.uid=100000001; row.seasonId=1; row.matchSequence=101;
        row.encodedScore=encodeRankingScore(1,1000,10); row.createdAt=row.nextRetryAt=nowSeconds()-1;
        std::int64_t id=0;
        tests.run("failure/atomic-count-code-next-retry-and-stale-count-guard", [&] {
            outbox.insertEvent(row);
            auto events=outbox.getPendingEvents(nowSeconds(),100); require(events.size()==1,"Missing Pending row"); id=events[0].id;
            const auto now=nowSeconds();
            require(outbox.recordFailure(id,0,now+5,now,2,"INVALID_EVENT"),"Failure update missed row");
            require(!outbox.recordFailure(id,0,now+5,now,2,"INVALID_EVENT"),"Stale count incremented twice");
            require(outbox.getPendingEvents(now,100).empty(),"Retry returned before due time");
            events=outbox.getPendingEvents(now+5,100);
            require(events.size()==1 && events[0].retryCount==1 && events[0].lastErrorCode=="INVALID_EVENT" && !events[0].failedAt,
                "Retry metadata mapping mismatch");
        });
        tests.run("failure/threshold-terminal-state-and-no-automatic-reopen", [&] {
            const auto now=nowSeconds();
            require(outbox.recordFailure(id,1,now+5,now,2,"GL_TASK_VERSION"),"Terminal update failed");
            require(scalar(*admin,"SELECT COUNT(*) FROM leaderboard_outbox WHERE status=2 AND retry_count=2 "
                "AND failed_at>=created_at AND completed_at IS NULL AND last_error_code='GL_TASK_VERSION'")=="1","Failed fields mismatch");
            require(outbox.getPendingEvents(now+10,100).empty() && !outbox.markCompleted(id,now) &&
                !outbox.scheduleRetry(id,now+10) && !outbox.recordFailure(id,2,now+10,now,2,"INVALID_EVENT"),"Failed task reopened");
        });
        tests.run("failure/exhausted-legacy-int-max-count-no-overflow", [&] {
            execute(*admin,"INSERT INTO leaderboard_outbox(season_id,uid,encoded_score,match_sequence,status,retry_count,"
                "next_retry_at,created_at) VALUES(1,100000001,0,102,0,2147483647,1,1)");
            const auto exhausted=std::stoll(scalar(*admin,"SELECT id FROM leaderboard_outbox WHERE match_sequence=102"));
            const auto now=nowSeconds();
            require(outbox.recordFailure(exhausted,2147483647,now+1,now,10,"RETRY_LIMIT_REACHED"),"Exhausted row not failed");
            require(scalar(*admin,"SELECT COUNT(*) FROM leaderboard_outbox WHERE match_sequence=102 AND status=2 "
                "AND retry_count=2147483647 AND last_error_code='RETRY_LIMIT_REACHED'")=="1","Counter overflow/reset");
        });
        for (const auto& values : {"2,0,NULL,NULL,NULL","2,1,NULL,NULL,2","2,1,NULL,'',2", "1,0,2,NULL,2", "0,0,NULL,NULL,2"})
            tests.run(std::string("constraints/reject-invalid-lifecycle/")+values,[&] {
                sqlError([&] { execute(*admin,"INSERT INTO leaderboard_outbox(season_id,uid,encoded_score,match_sequence,"
                    "next_retry_at,created_at,status,retry_count,completed_at,last_error_code,failed_at) "
                    "VALUES(1,100090001,0,1,1,1,"+std::string(values)+")"); },3819);
            });

        RedisConnection redis(c.redis);
        const std::string prefix="gl007_test_worker_"+suffix.str();
        RedisKeys keys(redis,prefix);
        RedisLeaderboardRepository ranking(redis,prefix);
        tests.run("classification/real-shared-key-error-code-is-service-category",[&] {
            redis.execute({"SET",prefix+":1:rank","wrong-type"});
            bool rejected=false;
            try { ranking.updateRanking(1,100070001,0,1); }
            catch (const RedisCommandError& error) { rejected=error.code()=="GL_SERVICE_KEY_TYPE"; }
            require(rejected,"Wrong key type misclassified");
            redis.execute({"DEL",prefix+":1:rank"});
        });
        if (!tests.run("worker/real-Applied-Ignored-Failed-and-healthy-task-progress",[&] {
            ranking.updateRanking(1,100070002,encodeRankingScore(50,0,1),5);
            redis.execute({"HSET",prefix+":1:version","100070003","invalid"});
            for (const auto& [uid,seq,score] : std::vector<std::tuple<int,int,int>>{
                {100070001,1,100},{100070001,2,90},{100070002,3,1},{100070003,1,1},{100070004,1,1}})
            {
                auto e=row; e.uid=uid; e.matchSequence=seq; e.encodedScore=encodeRankingScore(score,500,10);
                outbox.insertEvent(e);
            }
            MySqlRedisOutboxOptions options;
            options.mysqlHost=c.host; options.mysqlUser=c.user; options.mysqlPassword=c.password; options.mysqlSchema=fresh;
            options.redis=c.redis; options.keyPrefix=prefix;
            OutboxWorkerOptions workerOptions; workerOptions.maxFailureAttempts=1; workerOptions.batchSize=2;
            OutboxWorker worker(makeMySqlRedisOutboxSessionFactory(options),workerOptions);
            worker.start();
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(15);
            bool done=false;
            while (std::chrono::steady_clock::now()<deadline) {
                if (scalar(*admin,"SELECT COUNT(*) FROM leaderboard_outbox WHERE uid BETWEEN 100070001 AND 100070004 "
                    "AND status=1")=="4" && scalar(*admin,"SELECT COUNT(*) FROM leaderboard_outbox WHERE uid=100070003 "
                    "AND status=2 AND retry_count=1 AND last_error_code='GL_TASK_VERSION' AND failed_at>=created_at")=="1")
                { done=true; break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(20)); // Poll actual SQL condition with deadline.
            }
            worker.stop(); require(done,"Real worker did not drain/retain Failed event");
            worker.start(); worker.stop(); // Fresh session lifecycle; no controller-thread connections reused.
            require(bulk(redis.execute({"HGET",prefix+":1:version","100070001"}))=="2" &&
                std::stod(bulk(redis.execute({"ZSCORE",prefix+":1:rank","100070001"})))==
                    static_cast<double>(encodeRankingScore(90,500,10)),"Newer lower score not projected");
            require(bulk(redis.execute({"HGET",prefix+":1:version","100070002"}))=="5" &&
                std::stod(bulk(redis.execute({"ZSCORE",prefix+":1:rank","100070002"})))==
                    static_cast<double>(encodeRankingScore(50,0,1)),"Ignored event overwrote newer data");
            require(redis.execute({"ZSCORE",prefix+":1:rank","100070003"})->type==REDIS_REPLY_NIL,"Failed event projected");
        })) return tests.finish();
        tests.run("cleanup/exact-unique-Redis-test-keys-only",[&] { keys.cleanup(); });
    }
    catch (const sql::SQLException& error) { tests.run("setup/sql",[&] { throw std::runtime_error("SQL code="+std::to_string(error.getErrorCode())); }); }
    catch (const RedisConnectionError&) { tests.run("setup/redis",[] { throw std::runtime_error("Redis transport setup failed"); }); }
    catch (const std::exception& error) { tests.run("setup/fixture",[&] { throw std::runtime_error(error.what()); }); }
    return tests.finish();
}
