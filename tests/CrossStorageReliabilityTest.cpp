#include "support/CrossStorageTestSupport.h"

using namespace cross_storage_test;

namespace
{
void faultExperiment(const Config& c, std::ofstream& evidence, Fault fault)
{
    Fixture f(c,faultName(fault),evidence);
    auto plan=std::make_shared<Plan>(fault);
    f.makeWorker(plan,fault==Fault::BeforeConfirm);
    f.success(Player,1,true);
    const bool retryFault=fault==Fault::BeforeRetry || fault==Fault::AfterRetry;
    if(retryFault) f.redis.execute({"HSET",f.versions(),std::to_string(Player),"invalid-version"});
    f.snapshot("committed-before-worker");
    f.worker->start(); plan->awaitGate();
    f.snapshot("controlled-fault-window");
    f.authority(Player,3,1,1,3);
    require(f.count("match_settlements")==1 && f.count("leaderboard_outbox")==1,"Business write count changed");
    const auto event=f.event(Player,1);
    require(event.status==(fault==Fault::AfterConfirm?OutboxStatus::Completed:OutboxStatus::Pending),"Unexpected state at fault window");
    require(event.retryCount==(fault==Fault::AfterRetry?1:0),"Unexpected retry budget at fault window");
    if(fault==Fault::BeforeConfirm || fault==Fault::AfterConfirm || fault==Fault::ConfirmClosed) f.projection(Player);
    else require(f.redis.execute({"ZSCORE",f.rank(),std::to_string(Player)})->type==REDIS_REPLY_NIL,"Projection occurred before expected stage");
    if(retryFault) f.redis.execute({"HDEL",f.versions(),std::to_string(Player)}); // Repair only our injected field.
    plan->release();
    if(fault==Fault::BeforeConfirm) {
        eventually([&] {return plan->destroyed.load()>=1;},"Old session was not discarded");
        f.worker->stop(); f.worker.reset();
        require(f.event(Player,1).status==OutboxStatus::Pending,"Old worker confirmed after simulated pre-confirm failure");
        f.snapshot("normal-stop-before-new-worker-object");
        f.makeWorker(plan); f.worker->start();
    }
    f.completed(1);
    eventually([&] {return plan->sessions.load()>=2 && plan->emptyQueries.load()>=1;},"Recovery did not requery on a new session");
    f.worker->stop();
    f.authority(Player,3,1,1,3);f.projection(Player);
    require(f.event(Player,1).retryCount==(fault==Fault::AfterRetry?1:0),"Service error consumed/doubled task retry budget");
    require(f.count("leaderboard_outbox")==1 && f.count("match_settlements")==1,"Recovery duplicated business rows");
    require(plan->sessions==plan->destroyed,"Recovered sessions not reclaimed");
    require(plan->connections.size()==2 && plan->connections[0]!=plan->connections[1],"Session connections did not change");
    if(fault==Fault::BeforeConfirm || fault==Fault::ConfirmClosed)
        require(plan->applied==1 && plan->ignored==1 && plan->confirmations==2,"Redis success/SQL failure was not safely redelivered");
    if(fault==Fault::AfterConfirm)
        require(plan->applied==1 && plan->ignored==0 && plan->confirmations==1,"Confirmed event was projected again");
    if(retryFault) require(plan->failures==1,"Uncertain failure record was blindly repeated");
    f.snapshot("recovered-and-stopped");f.cleanup();
}

// Test-only OFFLINE rebuild. No settlements, Worker or external readers run
// during the SQL snapshot/staging/cutover. Not an online recovery subsystem.
void offlineRebuild(Fixture& f)
{
    f.worker->stop();
    MySqlTransaction tx(*f.writer);TransactionGuard guard(tx);
    struct Row {int uid,version;std::int64_t encoded;};
    std::vector<Row> snapshot;
    std::unique_ptr<sql::Statement> s(f.writer->getConnection().createStatement());
    std::unique_ptr<sql::ResultSet> rows(s->executeQuery(
        "SELECT p.uid,p.score,p.wins,p.total_games,p.score_reached_at,s.start_time "
        "FROM player_season_stats p JOIN seasons s ON s.season_id=p.season_id "
        "WHERE p.season_id=1 AND p.total_games>0 ORDER BY p.uid"));
    while(rows->next()) {
        const auto elapsed=rows->getInt64(5)-rows->getInt64(6);
        require(!rows->isNull(5) && elapsed>=0 && elapsed<=31536000,"Invalid authoritative snapshot time");
        const int games=rows->getInt(4);
        const int rate=static_cast<int>((1000LL*rows->getInt(3)+games/2)/games);
        const auto encoded=encodeRankingScore(rows->getInt(2),rate,static_cast<int>(elapsed));
        require(encoded>=0,"Invalid authoritative snapshot encoding");
        snapshot.push_back({rows->getInt(1),games,encoded});
    }
    rows.reset();s.reset();guard.commit();
    require(snapshot.size()==2,"Expected two ranked players in rebuild fixture");
    RedisLeaderboardRepository staging(f.redis,f.prefix+":stage");
    const std::string rank=f.prefix+":stage:1:rank",version=f.prefix+":stage:1:version";
    require(f.redis.execute({"EXISTS",rank,version})->integer==0,"Staging namespace preexists");
    for(const auto& p:snapshot)
        require(staging.updateRanking(1,p.uid,p.encoded,p.version)==ProjectionResult::Applied,"Staging write ignored");
    require(f.redis.execute({"ZCARD",rank})->integer==2 && f.redis.execute({"HLEN",version})->integer==2,"Incomplete staging cardinality");
    for(const auto& p:snapshot) {
        const auto score=f.redis.execute({"ZSCORE",rank,std::to_string(p.uid)});
        const auto ver=f.redis.execute({"HGET",version,std::to_string(p.uid)});
        require(score->type==REDIS_REPLY_STRING && std::stod(std::string(score->str,score->len))==static_cast<double>(p.encoded),"Staging score differs");
        require(ver->type==REDIS_REPLY_STRING && std::string(ver->str,ver->len)==std::to_string(p.version),"Staging version differs");
    }
    const std::string cutover=R"lua(
        if redis.call('TYPE',KEYS[3]).ok~='zset' or redis.call('TYPE',KEYS[4]).ok~='hash' then
            return redis.error_reply('T07_INVALID_STAGING')
        end
        redis.call('RENAME',KEYS[3],KEYS[1])
        redis.call('RENAME',KEYS[4],KEYS[2])
        return 1
    )lua";
    require(f.redis.execute({"EVAL",cutover,"4",f.rank(),f.versions(),rank,version})->integer==1,"Offline cutover failed");
    f.projection(Player);f.projection(Other);
    require(f.count("leaderboard_outbox","status=1 AND retry_count=0")==3,"Offline rebuild changed Outbox");
    f.snapshot("offline-snapshot-staging-pair-cutover");
}

void keyLossExperiment(const Config& c,std::ofstream& evidence,int loss)
{
    Fixture f(c,loss==1?"rank-key-loss":loss==2?"version-key-loss":"both-keys-loss",evidence);
    auto plan=std::make_shared<Plan>();f.makeWorker(plan);
    f.success(Player,1,true);f.success(Player,2,true);f.success(Other,1,false);
    f.worker->start();f.completed(3);f.worker->stop();
    f.authority(Player,4,2,2,4);f.authority(Other,1,0,1,2);
    f.projection(Player);f.projection(Other);f.snapshot("healthy-completed");
    if(loss&1) f.redis.execute({"DEL",f.rank()});
    if(loss&2) f.redis.execute({"DEL",f.versions()});
    int emptyBefore=plan->emptyQueries;
    f.worker->start();
    eventually([&] {return plan->emptyQueries.load()>emptyBefore;},"Worker did not observe empty Pending set");
    f.worker->stop();f.snapshot("missing-key-not-restored-by-pending-poll");
    require(f.count("leaderboard_outbox","status=1")==3,"Completed rows were reopened");
    const auto old=f.event(Player,1);
    RedisLeaderboardRepository ranking(f.redis,f.prefix);
    const auto replay=ranking.updateRanking(1,Player,old.encodedScore,old.matchSequence);
    if(loss==1) {
        require(replay==ProjectionResult::Ignored,"Retained version did not reject duplicate");
        require(f.redis.execute({"ZCARD",f.rank()})->integer==0,"Rank missing but replay unexpectedly repaired it");
    } else {
        require(replay==ProjectionResult::Applied,"Missing version did not expose old-event acceptance boundary");
        auto score=f.redis.execute({"ZSCORE",f.rank(),std::to_string(Player)});
        require(score->type==REDIS_REPLY_STRING && std::stod(std::string(score->str,score->len))==static_cast<double>(old.encodedScore),"Expected stale payload was not applied");
        require(old.encodedScore!=Fixture::expected(*f.players->getPlayerStats(Player,1)),"Boundary fixture does not differ from authority");
    }
    f.snapshot("direct-old-event-replay-exposes-recovery-boundary");
    offlineRebuild(f);
    // New worker object and a new settlement after the isolated offline cutover.
    f.makeWorker();f.worker->start();f.success(Player,3,false);f.completed(4);f.worker->stop();
    f.authority(Player,3,2,3,4);f.projection(Player);f.projection(Other);
    require(ranking.updateRanking(1,Player,f.event(Player,2).encodedScore,2)==ProjectionResult::Ignored,"Post-rebuild stale overwrite");
    require(f.redis.execute({"ZCARD",f.rank()})->integer==2 && f.redis.execute({"HLEN",f.versions()})->integer==2,"Post-rebuild player isolation failed");
    f.snapshot("resumed-new-settlement-and-old-version-rejected");f.cleanup();
}
}

int main(int argc,char** argv)
{
    Config c;std::string port;
    for(auto [name,target]:std::vector<std::pair<const char*,std::string*>>{
        {"GL_TEST_DB_HOST",&c.host},{"GL_TEST_DB_USER",&c.user},{"GL_TEST_DB_PASSWORD",&c.password},
        {"GL_TEST_DB_SCHEMA",&c.prefix},{"GL_TEST_REDIS_HOST",&c.redis.host},{"GL_TEST_REDIS_PORT",&port}}) {
        const char* value=std::getenv(name);
        if(!value) {std::cout << "[SKIP] Missing " << name << "; executed=0\n";return 77;}
        *target=value;
    }
    if(const char* v=std::getenv("GL_TEST_REDIS_USER"))c.redis.username=v;
    if(const char* v=std::getenv("GL_TEST_REDIS_PASSWORD"))c.redis.password=v;
    settlement_test::Tests tests("CrossStorageReliabilityTest",c.password);
    std::ofstream evidence;
    if(!tests.run("setup/runtime-config-and-evidence",[&] {
        require(c.prefix.starts_with("gl004_test_") && c.prefix.size()<=32 && std::all_of(c.prefix.begin(),c.prefix.end(),[](unsigned char ch) {
            return (ch>='a' && ch<='z') || (ch>='0' && ch<='9') || ch=='_';}),"Unsafe test schema prefix");
        std::size_t end=0;c.redis.port=std::stoi(port,&end);require(end==port.size() && c.redis.port>0 && c.redis.port<=65535,"Invalid Redis port");
        require(argc==3 && std::string(argv[1])=="--evidence-file","Expected --evidence-file path");
        const std::filesystem::path path(argv[2]);std::filesystem::create_directories(path.parent_path());
        evidence.open(path,std::ios::trunc);require(evidence.good(),"Cannot create evidence file");
        RedisConnection probe(c.redis);
        auto info=probe.execute({"INFO","server"});
        require(info->type==REDIS_REPLY_STRING,"Missing Redis server information");
        const std::string server(info->str,info->len);
        const auto pos=server.find("redis_version:");require(pos!=std::string::npos,"Missing Redis version");
        std::cout << "Redis " << server.substr(pos,server.find('\r',pos)-pos) << '\n';
    })) return tests.finish();
    tests.run("A1/full-commit-replay-conflict-notify-and-sequential-drop",[&] {
        Fixture f(c,"full-settlement-projection",evidence);f.makeWorker();
        f.success(Player,1,true);f.authority(Player,3,1,1,3);f.snapshot("committed-before-start");
        require(f.event(Player,1).status==OutboxStatus::Pending,"Event not Pending before Worker");
        require(f.redis.execute({"EXISTS",f.rank(),f.versions()})->integer==0,"Redis changed without Worker");
        f.success(Player,1,true);
        auto conflict=f.request(Player,1,false);
        settlement_test::responseIs(f.settle(conflict),conflict.matchId,Player,SettlementStatus::RequestConflict);
        require(f.count("leaderboard_outbox")==1 && f.count("match_settlements")==1,"Replay/conflict duplicated business writes");
        f.worker->start();f.completed(1);f.projection(Player);f.snapshot("first-event-projected");
        f.success(Player,2,true);f.completed(2);f.projection(Player);
        f.success(Player,3,false);f.completed(3);f.projection(Player);f.snapshot("lower-score-projected");
        f.success(Player,4,true);f.completed(4);f.worker->stop();
        f.authority(Player,4,3,4,4);f.projection(Player);
        require(f.count("match_settlements")==4 && f.count("leaderboard_outbox","status=1 AND retry_count=0")==4,"Unexpected final row counts");
        f.snapshot("final-authority-and-projection");f.cleanup();
    });
    tests.run("A2/three-real-writes-rollback-no-projection",[&] {
        Fixture f(c,"rollback-before-commit",evidence);auto plan=std::make_shared<Plan>();f.makeWorker(plan);
        FailAfterInsert fail(*f.outbox);SettlementService service(*f.players,*f.seasons,*f.history,fail);
        auto request=f.request(Player,1,true);MySqlTransaction tx(*f.writer);
        settlement_test::responseIs(service.settle(request,tx),request.matchId,Player,SettlementStatus::DatabaseError);
        require(fail.inserted && tx.state()==TransactionState::RolledBack,"Real insert/rollback was not observed");
        f.authority(Player,2,0,0,2);
        require(f.count("match_settlements")==0 && f.count("leaderboard_outbox")==0,"Rollback leaked history/Outbox");
        f.worker->start();eventually([&] {return plan->emptyQueries.load()>0;},"No real empty query observed");f.worker->stop();
        require(f.redis.execute({"EXISTS",f.rank(),f.versions()})->integer==0,"Rolled back event projected");
        f.snapshot("after-real-rollback-and-worker-query");f.cleanup();
    });
    tests.run("B/out-of-order-duplicate-and-player-isolation",[&] {
        Fixture f(c,"newest-before-old-events",evidence);auto plan=std::make_shared<Plan>();f.makeWorker(plan);
        f.success(Player,1,true);f.success(Player,2,true);f.success(Player,3,false);
        execute(*f.admin,"UPDATE leaderboard_outbox SET next_retry_at="+std::to_string(nowSeconds()+60)+" WHERE match_sequence<3");
        f.worker->start();f.completed(1);
        require(f.event(Player,3).status==OutboxStatus::Completed,"Highest version was not delivered first");
        f.projection(Player);f.snapshot("highest-version-completed-first");
        execute(*f.admin,"UPDATE leaderboard_outbox SET next_retry_at=created_at WHERE status=0");f.worker->notify();f.completed(3);
        require(plan->applied==1 && plan->ignored==2,"Old events were not Ignored and confirmed");
        RedisLeaderboardRepository ranking(f.redis,f.prefix);auto e=f.event(Player,3);
        for(int i=0;i<2;++i)require(ranking.updateRanking(1,Player,e.encodedScore,3)==ProjectionResult::Ignored,"Direct duplicate not Ignored");
        f.success(Other,1,false);f.completed(4);f.worker->stop();
        f.authority(Player,3,2,3,4);f.authority(Other,1,0,1,2);f.projection(Player);f.projection(Other);
        require(f.count("match_settlements")==4 && f.count("leaderboard_outbox","status=1 AND retry_count=0")==4,"Unexpected reordered row counts");
        require(f.redis.execute({"ZCARD",f.rank()})->integer==2 && f.redis.execute({"HLEN",f.versions()})->integer==2,"Players overwrite each other");
        f.snapshot("all-acknowledged-and-player-isolation");f.cleanup();
    });
    for(auto fault:{Fault::RedisQuit,Fault::QueryClosed,Fault::ConfirmClosed,Fault::BeforeConfirm,Fault::AfterConfirm,Fault::BeforeRetry,Fault::AfterRetry})
        tests.run(std::string("C/")+faultName(fault),[&] {faultExperiment(c,evidence,fault);});
    for(int loss:{1,2,3}) tests.run("D/key-loss-and-offline-rebuild-"+std::to_string(loss),[&] {keyLossExperiment(c,evidence,loss);});
    return tests.finish();
}
