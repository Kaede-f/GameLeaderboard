#pragma once

// T07-only adapters. Every operation still reaches real, isolated storage;
// synthetic exceptions and deliberate connection closure are explicitly labelled.
#include "SettlementTestSupport.h"
#include "service/MySqlRedisOutboxSession.h"
#include "service/SettlementService.h"
#include "service/RankingEncoder.h"
#include "repository/MySqlPlayerRepository.h"
#include "repository/MySqlSeasonRepository.h"
#include "repository/MySqlMatchSettlementRepository.h"
#include "repository/MySqlOutboxRepository.h"
#include "repository/MySqlTransaction.h"
#include "repository/RedisLeaderboardRepository.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>

namespace cross_storage_test
{
using settlement_test::require;
using namespace std::chrono_literals;
inline constexpr int Player = 100200001, Other = 100200002;
inline constexpr std::int64_t SeasonStart = 1795564800;
struct Config { std::string host, user, password, prefix; RedisConnectionOptions redis; };
inline void execute(sql::Connection& db, const std::string& query)
{ std::unique_ptr<sql::Statement> s(db.createStatement()); s->execute(query); }
inline std::string scalar(sql::Connection& db, const std::string& query)
{
    std::unique_ptr<sql::Statement> s(db.createStatement());
    std::unique_ptr<sql::ResultSet> r(s->executeQuery(query));
    require(r->next(), "Missing SQL scalar"); return r->getString(1).asStdString();
}
inline std::int64_t nowSeconds()
{ return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
inline std::string uniqueSuffix()
{
    static std::atomic<unsigned int> sequence{0};
    static const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    static const auto nonce = std::random_device{}();
    return std::to_string(stamp) + '_' + std::to_string(nonce) + '_' + std::to_string(++sequence);
}
inline void script(sql::Connection& db)
{
    std::ifstream in(std::string(GL_SQL_DIRECTORY) + "/schema.sql");
    require(in.good(), "Cannot open canonical schema");
    std::string text, line;
    while (std::getline(in, line)) {
        auto start = line.find_first_not_of(" \t\r");
        if (start != std::string::npos && line.compare(start, 2, "--") != 0) text += line + '\n';
    }
    std::istringstream statements(text);
    while (std::getline(statements, line, ';'))
        if (line.find_first_not_of(" \t\r\n") != std::string::npos) execute(db, line);
}
template<class Predicate> void eventually(Predicate&& predicate, const std::string& message)
{
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    do {
        if (predicate()) return;
        std::this_thread::sleep_for(20ms); // Poll an observed condition, never proof of concurrency by itself.
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error(message);
}
inline std::string quote(const std::string& value)
{
    std::ostringstream out; out << '"';
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c) << std::dec;
        else out << c;
    }
    out << '"'; return out.str();
}
inline std::string redisValue(const RedisConnection::Reply& reply)
{
    if (reply->type == REDIS_REPLY_NIL) return "null";
    require(reply->type == REDIS_REPLY_STRING && reply->str, "Expected Redis string/nil");
    return quote({reply->str, reply->len});
}

enum class Fault {
    None, RedisQuit, QueryClosed, ConfirmClosed, BeforeConfirm,
    AfterConfirm, BeforeRetry, AfterRetry
};
inline const char* faultName(Fault f)
{
    switch (f) {
    case Fault::None: return "none";
    case Fault::RedisQuit: return "real-io-after-own-QUIT-not-network-outage";
    case Fault::QueryClosed: return "native-sdk-query-after-own-close";
    case Fault::ConfirmClosed: return "native-sdk-confirm-after-own-close";
    case Fault::BeforeConfirm: return "synthetic-before-confirm-then-normal-worker-recreation";
    case Fault::AfterConfirm: return "synthetic-after-real-confirm-not-ACK-loss";
    case Fault::BeforeRetry: return "native-sdk-retry-record-after-own-close";
    case Fault::AfterRetry: return "synthetic-after-real-retry-record-not-ACK-loss";
    }
    return "unknown";
}
struct Plan
{
    explicit Plan(Fault value = Fault::None) : fault(value) {}
    const Fault fault;
    std::atomic<bool> used{false};
    std::atomic<int> sessions{0}, destroyed{0}, emptyQueries{0}, queries{0}, applied{0}, ignored{0}, confirmations{0}, failures{0};
    std::mutex mutex;
    std::condition_variable cv;
    bool reached = false, released = false;
    std::vector<std::string> errors, connections;
    bool take(Fault point) { return fault == point && !used.exchange(true); }
    void pause(const std::string& error)
    {
        std::unique_lock<std::mutex> lock(mutex);
        errors.push_back(error); reached = true; cv.notify_all();
        if (!cv.wait_for(lock, 15s, [&] { return released; }))
            throw std::runtime_error("Controller did not release fault gate");
    }
    void awaitGate()
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(cv.wait_for(lock, 15s, [&] { return reached; }), "Fault gate was not reached");
    }
    void release() { std::lock_guard<std::mutex> lock(mutex); released = true; cv.notify_all(); }
    void nativeSql(const sql::SQLException& e)
    { pause("native-SQL-code=" + std::to_string(e.getErrorCode()) + ";state=" + e.getSQLState()); }
};

class ObservedOutbox final : public IOutboxRepository
{
public:
    ObservedOutbox(MySqlConnection& db, MySqlOutboxRepository& real, std::shared_ptr<Plan> plan)
        : db_(db), real_(real), plan_(std::move(plan)) {}
    void insertEvent(const OutboxEvent& e) override { real_.insertEvent(e); }
    std::vector<OutboxEvent> getPendingEvents(std::int64_t now, int limit) override
    {
        ++plan_->queries;
        if (plan_->take(Fault::QueryClosed)) {
            db_.getConnection().close();
            try { return real_.getPendingEvents(now, limit); }
            catch (const sql::SQLException& e) { plan_->nativeSql(e); throw; }
        }
        auto rows = real_.getPendingEvents(now, limit);
        if (rows.empty()) ++plan_->emptyQueries;
        return rows;
    }
    bool markCompleted(std::int64_t id, std::int64_t time) override
    {
        ++plan_->confirmations;
        if (plan_->take(Fault::BeforeConfirm)) {
            plan_->pause("synthetic-before-confirm");
            throw sql::SQLException("T07 controlled exception before confirmation", "HY000", 2013);
        }
        if (plan_->take(Fault::ConfirmClosed)) {
            db_.getConnection().close();
            try { return real_.markCompleted(id, time); }
            catch (const sql::SQLException& e) { plan_->nativeSql(e); throw; }
        }
        bool changed = real_.markCompleted(id, time);
        if (plan_->take(Fault::AfterConfirm)) {
            require(changed, "Real confirmation must have changed the row");
            plan_->pause("synthetic-2013-after-confirm-autocommit");
            throw sql::SQLException("T07 controlled exception after confirmation", "HY000", 2013);
        }
        return changed;
    }
    bool scheduleRetry(std::int64_t id, std::int64_t time) override { return real_.scheduleRetry(id, time); }
    bool recordFailure(std::int64_t id, int count, std::int64_t next, std::int64_t at,
                       int max, const std::string& code) override
    {
        ++plan_->failures;
        if (plan_->take(Fault::BeforeRetry)) {
            db_.getConnection().close();
            try { return real_.recordFailure(id, count, next, at, max, code); }
            catch (const sql::SQLException& e) { plan_->nativeSql(e); throw; }
        }
        bool changed = real_.recordFailure(id, count, next, at, max, code);
        if (plan_->take(Fault::AfterRetry)) {
            require(changed, "Real failure record must have changed the row");
            plan_->pause("synthetic-2013-after-retry-autocommit");
            throw sql::SQLException("T07 controlled exception after retry record", "HY000", 2013);
        }
        return changed;
    }
private:
    MySqlConnection& db_;
    MySqlOutboxRepository& real_;
    std::shared_ptr<Plan> plan_;
};
class ObservedLeaderboard final : public ILeaderboardRepository
{
public:
    ObservedLeaderboard(RedisConnection& redis, RedisLeaderboardRepository& real, std::shared_ptr<Plan> plan)
        : redis_(redis), real_(real), plan_(std::move(plan)) {}
    ProjectionResult updateRanking(int season, int uid, std::int64_t encoded, int sequence) override
    {
        if (plan_->take(Fault::RedisQuit)) {
            auto reply = redis_.execute({"QUIT"});
            require(reply->type == REDIS_REPLY_STATUS, "Own QUIT did not receive status");
            try { return real_.updateRanking(season, uid, encoded, sequence); }
            catch (const RedisConnectionError&) {
                require(!redis_.isUsable(), "Transport failure did not invalidate connection");
                plan_->pause("native-RedisConnectionError-after-own-QUIT"); throw;
            }
        }
        auto result = real_.updateRanking(season, uid, encoded, sequence);
        if (result == ProjectionResult::Applied) ++plan_->applied; else ++plan_->ignored;
        return result;
    }
private:
    RedisConnection& redis_;
    RedisLeaderboardRepository& real_;
    std::shared_ptr<Plan> plan_;
};
struct ThreadScope
{
    sql::Driver* driver = sql::mysql::get_driver_instance();
    ThreadScope() { driver->threadInit(); }
    ~ThreadScope() noexcept { driver->threadEnd(); }
};
class ObservedSession final : public OutboxWorkerSession
{
public:
    ObservedSession(const MySqlRedisOutboxOptions& o, std::shared_ptr<Plan> plan)
        : db_(o.mysqlHost, o.mysqlUser, o.mysqlPassword, o.mysqlSchema, o.mysqlTimeouts),
          redis_(o.redis), realOutbox_(db_), realLeaderboard_(redis_, o.keyPrefix),
          outbox_(db_, realOutbox_, plan), leaderboard_(redis_, realLeaderboard_, plan), plan_(std::move(plan))
    {
        auto mysqlId = scalar(db_.getConnection(), "SELECT CONNECTION_ID()");
        auto redisId = redis_.execute({"CLIENT", "ID"});
        require(redisId->type == REDIS_REPLY_INTEGER, "Missing own Redis client ID");
        std::lock_guard<std::mutex> lock(plan_->mutex);
        plan_->connections.push_back("mysql=" + mysqlId + ";redis=" + std::to_string(redisId->integer));
        ++plan_->sessions;
    }
    ~ObservedSession() noexcept override { ++plan_->destroyed; }
    IOutboxRepository& outbox() override { return outbox_; }
    ILeaderboardRepository& leaderboard() override { return leaderboard_; }
private:
    ThreadScope thread_;
    MySqlConnection db_;
    RedisConnection redis_;
    MySqlOutboxRepository realOutbox_;
    RedisLeaderboardRepository realLeaderboard_;
    ObservedOutbox outbox_;
    ObservedLeaderboard leaderboard_;
    std::shared_ptr<Plan> plan_;
};

// Used only inside the settlement transaction to prove all three writes roll back.
class FailAfterInsert final : public IOutboxRepository
{
public:
    explicit FailAfterInsert(IOutboxRepository& real) : real_(real) {}
    bool inserted = false;
    void insertEvent(const OutboxEvent& e) override
    { real_.insertEvent(e); inserted = true; throw std::runtime_error("T07 synthetic after real Outbox INSERT"); }
    std::vector<OutboxEvent> getPendingEvents(std::int64_t n, int l) override { return real_.getPendingEvents(n,l); }
    bool markCompleted(std::int64_t i, std::int64_t t) override { return real_.markCompleted(i,t); }
    bool scheduleRetry(std::int64_t i, std::int64_t t) override { return real_.scheduleRetry(i,t); }
    bool recordFailure(std::int64_t i,int c,std::int64_t n,std::int64_t t,int m,const std::string& e) override
    { return real_.recordFailure(i,c,n,t,m,e); }
private:
    IOutboxRepository& real_;
};

class Fixture
{
public:
    Fixture(const Config& c, std::string name, std::ofstream& evidence)
        : name(std::move(name)), suffix(uniqueSuffix()), schema(c.prefix + '_' + suffix.substr(0, 26)),
          prefix("gl007_test_t07_" + suffix), redis(c.redis), evidence_(evidence)
    {
        require(schema.size() <= 64, "Test schema name too long");
        sql::ConnectOptionsMap args;
        args["hostName"]=c.host; args["userName"]=c.user; args["password"]=c.password;
        args["OPT_CONNECT_TIMEOUT"]=3; args["OPT_READ_TIMEOUT"]=3; args["OPT_WRITE_TIMEOUT"]=3;
        admin.reset(sql::mysql::get_driver_instance()->connect(args));
        // Never select a schema until CREATE succeeds. No IF NOT EXISTS reuse.
        // Include the per-fixture suffix at the end even when shortening the stamp.
        schema = c.prefix + "_t07_" + suffix.substr(suffix.size() > 24 ? suffix.size()-24 : 0);
        require(schema.size() <= 64, "Test schema name too long");
        execute(*admin, "CREATE DATABASE `" + schema + "`");
        admin->setSchema(schema); script(*admin);
        execute(*admin, "INSERT INTO seasons VALUES (1," + std::to_string(SeasonStart) + ',' +
            std::to_string(SeasonStart+7776000) + ",0)");
        execute(*admin, "INSERT INTO player_season_stats VALUES (100200001,1,2,0,0,NULL,2),(100200002,1,2,0,0,NULL,2)");
        writer=std::make_unique<MySqlConnection>(c.host,c.user,c.password,schema,MySqlConnectionTimeouts{});
        players=std::make_unique<MySqlPlayerRepository>(*writer);
        seasons=std::make_unique<MySqlSeasonRepository>(*writer);
        history=std::make_unique<MySqlMatchSettlementRepository>(*writer);
        outbox=std::make_unique<MySqlOutboxRepository>(*writer);
        options.mysqlHost=c.host; options.mysqlUser=c.user; options.mysqlPassword=c.password;
        options.mysqlSchema=schema; options.redis=c.redis; options.keyPrefix=prefix;
        keys={prefix+":owner",rank(),versions(),prefix+":stage:1:rank",prefix+":stage:1:version"};
        auto exists=redis.execute({"EXISTS",keys[0],keys[1],keys[2],keys[3],keys[4]});
        require(exists->type==REDIS_REPLY_INTEGER && exists->integer==0,"Test namespace preexists");
        auto owner=redis.execute({"SET",keys[0],"t07","NX","EX","600"});
        require(owner->type==REDIS_REPLY_STATUS,"Cannot reserve test namespace");
        owned_=true;
        std::cout << "FIXTURE " << this->name << " schema=" << schema << " redisPrefix=" << prefix << '\n';
    }
    ~Fixture() noexcept
    {
        if (plan) plan->release();
        if (worker) worker->stop();
        if (owned_) try { cleanup(); } catch (...) { std::cerr << "[FAIL] T07 cleanup failed\n"; }
    }
    std::string rank() const { return prefix+":1:rank"; }
    std::string versions() const { return prefix+":1:version"; }
    std::int64_t count(const std::string& table, const std::string& where="1")
    { return std::stoll(scalar(*admin,"SELECT COUNT(*) FROM "+table+" WHERE "+where)); }
    void makeWorker(std::shared_ptr<Plan> p = {}, bool slowRecovery=false)
    {
        if (worker) worker->stop();
        worker.reset(); plan=std::move(p);
        OutboxWorkerOptions o;
        o.idleWait=50ms; o.serviceBackoff=slowRecovery?5s:100ms; o.maxServiceBackoff=o.serviceBackoff;
        if (plan) {
            auto factory=[settings=options, captured=plan] { return std::make_unique<ObservedSession>(settings,captured); };
            worker=std::make_unique<OutboxWorker>(factory,o);
        } else worker=std::make_unique<OutboxWorker>(makeMySqlRedisOutboxSessionFactory(options),o);
    }
    SettlementRequest request(int uid, int seq, bool win) const
    { return {static_cast<std::int64_t>(uid)*100+seq,uid,1,seq,win,SeasonStart+100+seq*100,SeasonStart+120+seq*100}; }
    SettlementResponse settle(const SettlementRequest& r)
    {
        SettlementService service(*players,*seasons,*history,*outbox,[this] { if(worker) worker->notify(); });
        MySqlTransaction tx(*writer); return service.settle(r,tx);
    }
    void success(int uid, int seq, bool win)
    {
        const auto r=request(uid,seq,win);
        settlement_test::responseIs(settle(r),r.matchId,uid,SettlementStatus::Success);
    }
    void completed(int number)
    { eventually([&] { return count("leaderboard_outbox","status=1")==number; },"Worker did not complete expected events"); }
    OutboxEvent event(int uid,int seq)
    {
        std::unique_ptr<sql::Statement> s(admin->createStatement());
        std::unique_ptr<sql::ResultSet> r(s->executeQuery("SELECT id,encoded_score,retry_count,status FROM leaderboard_outbox WHERE uid="+
            std::to_string(uid)+" AND match_sequence="+std::to_string(seq)));
        require(r->next(),"Missing persisted event"); OutboxEvent e{};
        e.id=r->getInt64(1); e.encodedScore=r->getInt64(2); e.retryCount=r->getInt(3);
        e.status=static_cast<OutboxStatus>(r->getInt(4)); e.seasonId=1;e.uid=uid;e.matchSequence=seq;return e;
    }
    static std::int64_t expected(const PlayerSeasonStats& p)
    {
        require(p.totalGames>0 && p.scoreReachedAt.has_value(),"Cannot rank zero-game player");
        const auto rate=(1000LL*p.wins+p.totalGames/2)/p.totalGames;
        const auto elapsed=*p.scoreReachedAt-SeasonStart;
        require(elapsed>=0 && elapsed<=31536000,"Bad test ranking time");
        return encodeRankingScore(p.score,static_cast<int>(rate),static_cast<int>(elapsed));
    }
    void authority(int uid,int score,int wins,int games,int high)
    {
        auto p=players->getPlayerStats(uid,1); require(p.has_value(),"Missing player");
        settlement_test::statsEqual(*p,{uid,1,score,wins,games,
            games ? std::optional<std::int64_t>{request(uid,games,true).endTime}:std::nullopt,high});
    }
    void projection(int uid)
    {
        const auto p=players->getPlayerStats(uid,1); require(p.has_value(),"Missing player");
        auto score=redis.execute({"ZSCORE",rank(),std::to_string(uid)});
        auto version=redis.execute({"HGET",versions(),std::to_string(uid)});
        require(score->type==REDIS_REPLY_STRING && std::stod(std::string(score->str,score->len))==static_cast<double>(expected(*p)),"Projection differs from MySQL authority");
        require(version->type==REDIS_REPLY_STRING && std::string(version->str,version->len)==std::to_string(p->totalGames),"Version differs from MySQL authority");
    }
    void snapshot(const std::string& stage)
    {
        std::ostringstream out;
        out << "{\"scenario\":" << quote(name) << ",\"stage\":" << quote(stage) << ",\"faultModel\":"
            << quote(plan?faultName(plan->fault):"none") << ",\"unixSeconds\":" << nowSeconds()
            << ",\"schema\":" << quote(schema) << ",\"redisPrefix\":" << quote(prefix)
            << ",\"mysqlVersion\":" << quote(scalar(*admin,"SELECT VERSION()")) << ",\"historyCount\":" << count("match_settlements") << ",\"players\":[";
        bool comma=false;
        for(int uid:{Player,Other}) {
            auto p=players->getPlayerStats(uid,1); require(p.has_value(),"Missing player snapshot");
            if(comma) out << ','; comma=true;
            out << "{\"uid\":" << uid << ",\"seasonId\":1,\"score\":" << p->score << ",\"wins\":" << p->wins
                << ",\"games\":" << p->totalGames << ",\"highestScore\":" << p->highestScore << ",\"scoreReachedAt\":"
                << (p->scoreReachedAt?std::to_string(*p->scoreReachedAt):"null") << ",\"expectedEncoded\":"
                << (p->totalGames?std::to_string(expected(*p)):"null") << ",\"redisScore\":"
                << redisValue(redis.execute({"ZSCORE",rank(),std::to_string(uid)})) << ",\"redisVersion\":"
                << redisValue(redis.execute({"HGET",versions(),std::to_string(uid)})) << '}';
        }
        out << "],\"outbox\":["; comma=false;
        std::unique_ptr<sql::Statement> s(admin->createStatement());
        std::unique_ptr<sql::ResultSet> r(s->executeQuery("SELECT id,season_id,uid,encoded_score,match_sequence,status,retry_count,next_retry_at,created_at,completed_at,last_error_code,failed_at FROM leaderboard_outbox ORDER BY id"));
        const char* fields[]={"id","seasonId","uid","encodedScore","matchSequence","status","retryCount","nextRetryAt","createdAt","completedAt","lastErrorCode","failedAt"};
        while(r->next()) {
            if(comma) out << ','; comma=true; out << '{';
            for(unsigned i=1;i<=12;++i) {
                if(i>1) out << ','; out << quote(fields[i-1]) << ':';
                if(r->isNull(i)) out << "null";
                else if(i==11) out << quote(r->getString(i).asStdString());
                else out << r->getString(i).asStdString();
            }
            out << '}';
        }
        out << "],\"rankCard\":" << redis.execute({"ZCARD",rank()})->integer
            << ",\"versionCard\":" << redis.execute({"HLEN",versions()})->integer;
        if(plan) {
            out << ",\"sessions\":" << plan->sessions << ",\"destroyed\":" << plan->destroyed
                << ",\"queries\":" << plan->queries << ",\"emptyQueries\":" << plan->emptyQueries
                << ",\"applied\":" << plan->applied << ",\"ignored\":" << plan->ignored
                << ",\"confirmCalls\":" << plan->confirmations << ",\"failureRecordCalls\":" << plan->failures;
            std::lock_guard<std::mutex> lock(plan->mutex);
            out << ",\"errors\":["; comma=false;
            for(const auto& e:plan->errors) {if(comma) out << ',';comma=true;out << quote(e);}
            out << "],\"connections\":[";comma=false;
            for(const auto& id:plan->connections) {if(comma) out << ',';comma=true;out << quote(id);}
            out << ']';
        }
        out << '}'; evidence_ << out.str() << '\n'; evidence_.flush();
        require(evidence_.good(),"Evidence file write failed");
        std::cout << "EVIDENCE " << name << '/' << stage << '\n';
    }
    void cleanup()
    {
        std::vector<std::string> command{"DEL"};command.insert(command.end(),keys.begin(),keys.end());redis.execute(command);
        command[0]="EXISTS";require(redis.execute(command)->integer==0,"Owned Redis keys remain");owned_=false;
    }
    std::string name,suffix,schema,prefix;
    std::unique_ptr<sql::Connection> admin;
    std::unique_ptr<MySqlConnection> writer;
    std::unique_ptr<MySqlPlayerRepository> players;
    std::unique_ptr<MySqlSeasonRepository> seasons;
    std::unique_ptr<MySqlMatchSettlementRepository> history;
    std::unique_ptr<MySqlOutboxRepository> outbox;
    RedisConnection redis;
    MySqlRedisOutboxOptions options;
    std::shared_ptr<Plan> plan;
    std::unique_ptr<OutboxWorker> worker;
private:
    std::ofstream& evidence_;
    std::vector<std::string> keys;
    bool owned_=false;
};
}
