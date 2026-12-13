#include "service/SettlementService.h"
#include "support/FakeSettlementRepositories.h"
#include "support/SettlementTestSupport.h"
#include "service/RankingEncoder.h"
#include "common/TimeRules.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <limits>
#include <tuple>

using namespace settlement_test;

namespace
{
struct Fixture
{
    std::vector<std::string> trace;
    FakePlayerRepository players{trace};
    FakeSeasonRepository seasons{trace};
    FakeMatchSettlementRepository history{trace};
    FakeOutboxRepository outbox{trace};
    SettlementService service{players, seasons, history, outbox};
    FakeSettlementTransaction::CommitFailure commitFailure = FakeSettlementTransaction::CommitFailure::None;
    TransactionState lastState = TransactionState::Idle;
    SettlementResponse settle()
    {
        FakeSettlementTransaction transaction(trace, players, history, outbox);
        transaction.failure = commitFailure;
        auto result = service.settle(request, transaction);
        if (transaction.state() != TransactionState::Idle)
            require(transaction.lastIsolation == TransactionIsolation::ReadCommitted, "Service must request RC");
        lastState = transaction.state();
        return result;
    }
    SettlementRequest request{88, 100000001, 1, 11, true, 1500, 1600};
    Fixture()
    {
        seasons.rows.emplace(1, Season{1, 1000, 2000, SeasonStatus::Active});
        players.rows.emplace(PlayerKey{100000001, 1}, PlayerSeasonStats{100000001, 1, 93, 4, 10, 1100, 100});
    }
    PlayerSeasonStats &row()
    {
        return players.rows.at({request.uid, request.seasonId});
    }
};

void unchanged(const std::map<PlayerKey, PlayerSeasonStats> &actual,
               const std::map<PlayerKey, PlayerSeasonStats> &before)
{
    require(actual.size() == before.size(), "Player record count changed");
    for (const auto &[key, value] : before)
        statsEqual(actual.at(key), value);
}

void rejected(Fixture &f, SettlementStatus expected, int seasonReads, int playerReads)
{
    const auto before = f.players.rows;
    responseIs(f.settle(), f.request.matchId, f.request.uid, expected);
    require(f.seasons.reads == seasonReads && f.players.reads == playerReads,
            "Wrong query count/early return");
    require(f.players.updates == 0 && f.players.inserts == 0, "Rejected request performed a player write");
    require(f.outbox.inserts == 0 && f.outbox.rows.empty(), "Rejected request inserted an outbox event");
    std::vector<std::string> expectedTrace;
    if (playerReads)
    {
        expectedTrace.push_back("tx.begin");
        expectedTrace.push_back("player.get");
        if (!f.players.throwOnRead) expectedTrace.push_back("history.get");
    }
    if (seasonReads) expectedTrace.push_back("season.get");
    if (playerReads) expectedTrace.push_back("tx.rollback");
    require(f.trace == expectedTrace, "Unexpected repository call order");
    require(f.players.lockingReads == playerReads && f.history.inserts == 0, "Incorrect locking/write path");
    if (seasonReads)
        require(f.seasons.lastRead == f.request.seasonId, "Wrong season query key");
    if (playerReads)
        require(f.players.lastRead == PlayerKey{f.request.uid, f.request.seasonId}, "Wrong player query key");
    unchanged(f.players.rows, before);
}

void succeeded(Fixture &f, const PlayerSeasonStats &expected)
{
    const auto before = f.players.rows;
    const auto beforeSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    responseIs(f.settle(), f.request.matchId, f.request.uid, SettlementStatus::Success);
    require(f.trace == std::vector<std::string>{"tx.begin", "player.get", "history.get", "season.get",
                                               "player.update", "history.insert", "outbox.insert", "tx.commit"},
            "Wrong successful call order");
    require(f.seasons.reads == 1 && f.players.reads == 1 && f.players.updates == 1 && f.players.inserts == 0,
            "Expected exactly one read per repository and one update, with no insert");
    require(f.seasons.lastRead == f.request.seasonId &&
                f.players.lastRead == PlayerKey{f.request.uid, f.request.seasonId},
            "Wrong query keys");
    require(f.players.lastUpdate.has_value(), "Missing update payload");
    statsEqual(*f.players.lastUpdate, expected);
    statsEqual(f.players.rows.at({f.request.uid, f.request.seasonId}), expected);
    require(f.players.lockingReads == 1 && f.history.lockingReads == 1 &&
                f.history.inserts == 1 && f.lastState == TransactionState::Committed, "Missing transactional history");
    const auto& history = f.history.rows.at({f.request.matchId, f.request.uid});
    require(history.matchId == f.request.matchId && history.uid == f.request.uid &&
                history.seasonId == f.request.seasonId && history.matchSequence == f.request.matchSequence &&
                history.isWin == f.request.isWin && history.startTime == f.request.startTime &&
                history.endTime == f.request.endTime && history.scoreBefore == before.at({expected.uid, expected.seasonId}).score &&
                history.scoreAfter == expected.score, "Incomplete or incorrect history payload");
    require(f.players.rows.size() == before.size(), "Success unexpectedly created a player");
    require(f.outbox.inserts == 1 && f.outbox.rows.size() == 1, "Expected exactly one new event");
    const auto& event = f.outbox.rows.front();
    const auto encoded = decodeRankingScore(event.encodedScore);
    const auto afterSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    require(event.seasonId == expected.seasonId && event.uid == expected.uid &&
            event.matchSequence == expected.totalGames && encoded.score == expected.score &&
            encoded.winRateCode == (1000LL * expected.wins + expected.totalGames / 2) / expected.totalGames &&
            encoded.elapsedSeconds == *expected.scoreReachedAt - f.seasons.rows.at(expected.seasonId).startTime &&
            event.id == 0 && event.status == OutboxStatus::Pending && event.retryCount == 0 && !event.completedAt &&
            event.createdAt >= beforeSeconds && event.createdAt <= afterSeconds &&
            event.nextRetryAt == event.createdAt, "Outbox full state or Unix-second metadata mismatch");
    for (const auto &[key, row] : before)
        if (key != PlayerKey{f.request.uid, f.request.seasonId})
            statsEqual(f.players.rows.at(key), row);
}
} // namespace

int main()
{
    Tests tests("SETTLEMENT_UNIT_SUMMARY");
    using Change = std::function<void(SettlementRequest &)>;
    const std::vector<std::pair<std::string, Change>> bad{
        {"match-zero", [](auto &x) { x.matchId = 0; }},
        {"match-negative", [](auto &x) { x.matchId = -1; }},
        {"match-min", [](auto &x) { x.matchId = std::numeric_limits<std::int64_t>::min(); }},
        {"uid-zero", [](auto &x) { x.uid = 0; }},
        {"uid-negative", [](auto &x) { x.uid = -1; }},
        {"uid-below", [](auto &x) { x.uid = 99999999; }},
        {"uid-above", [](auto &x) { x.uid = 200000000; }},
        {"uid-min", [](auto &x) { x.uid = std::numeric_limits<int>::min(); }},
        {"uid-max", [](auto &x) { x.uid = std::numeric_limits<int>::max(); }},
        {"season-zero", [](auto &x) { x.seasonId = 0; }},
        {"season-negative", [](auto &x) { x.seasonId = -1; }},
        {"season-min", [](auto &x) { x.seasonId = std::numeric_limits<int>::min(); }},
        {"sequence-zero", [](auto &x) { x.matchSequence = 0; }},
        {"sequence-negative", [](auto &x) { x.matchSequence = -1; }},
        {"sequence-min", [](auto &x) { x.matchSequence = std::numeric_limits<int>::min(); }},
        {"start-zero", [](auto &x) { x.startTime = 0; }},
        {"start-negative", [](auto &x) { x.startTime = -1; }},
        {"start-min", [](auto &x) { x.startTime = std::numeric_limits<std::int64_t>::min(); }},
        {"end-equal", [](auto &x) { x.endTime = x.startTime; }},
        {"end-before", [](auto &x) { x.endTime = x.startTime - 1; }},
        {"end-zero", [](auto &x) { x.endTime = 0; }},
        {"end-negative", [](auto &x) { x.endTime = -1; }},
        {"end-min", [](auto &x) { x.endTime = std::numeric_limits<std::int64_t>::min(); }}};
    for (const auto &[name, change] : bad)
        tests.run("basic-invalid/" + name, [&] {
            Fixture f;
            change(f.request);
            f.seasons.throwOnRead = f.players.throwOnRead = true;
            rejected(f, SettlementStatus::InvalidRequest, 0, 0);
        });

    for (const int uid : {100000000, 199999999})
        tests.run("basic-valid/uid/" + std::to_string(uid), [&] {
            Fixture f;
            auto row = f.row();
            f.players.rows.clear();
            f.request.uid = row.uid = uid;
            f.players.rows[{uid, 1}] = row;
            succeeded(f, {uid, 1, 94, 5, 11, 1600, 100});
        });
    for (const auto id : {std::int64_t{1}, std::numeric_limits<std::int64_t>::max()})
        tests.run("basic-valid/match/" + std::to_string(id), [&] {
            Fixture f;
            f.request.matchId = id;
            succeeded(f, {100000001, 1, 94, 5, 11, 1600, 100});
        });
    tests.run("basic-valid/season-int-max", [&] {
        Fixture f;
        auto row = f.row();
        const int id = std::numeric_limits<int>::max();
        f.request.seasonId = row.seasonId = id;
        f.players.rows.clear();
        f.players.rows[{row.uid, id}] = row;
        f.seasons.rows.clear();
        f.seasons.rows[id] = {id, 1000, 2000, SeasonStatus::Active};
        succeeded(f, {row.uid, id, 94, 5, 11, 1600, 100});
    });
    tests.run("basic-valid/min-positive-time", [&] {
        Fixture f;
        f.request.startTime = 1;
        f.request.endTime = 2;
        f.seasons.rows[1] = {1, 1, 3, SeasonStatus::Active};
        succeeded(f, {100000001, 1, 94, 5, 11, 2, 100});
    });
    tests.run("basic-valid/int64-time-max", [&] {
        Fixture f;
        const auto limit = std::numeric_limits<std::int64_t>::max();
        f.request.startTime = limit - 1;
        f.request.endTime = limit;
        f.seasons.rows[1] = {1, limit - 2, limit, SeasonStatus::Active};
        succeeded(f, {100000001, 1, 94, 5, 11, limit, 100});
    });
    tests.run("season/missing", [&] {
        Fixture f;
        f.seasons.rows.clear();
        rejected(f, SettlementStatus::SeasonNotFound, 1, 1);
    });
    tests.run("season/archived", [&] {
        Fixture f;
        f.seasons.rows[1].status = SeasonStatus::Archived;
        rejected(f, SettlementStatus::SeasonArchived, 1, 1);
    });
    for (const auto status : {SeasonStatus::Active, SeasonStatus::Settling})
    {
        const auto name = status == SeasonStatus::Active ? "active" : "settling";
        for (const auto &[label, start, ok] :
             std::vector<std::tuple<std::string, std::int64_t, bool>>{{"at-start", 1000, true},
                                                                      {"before-start", 999, false},
                                                                      {"last-second", 1999, true},
                                                                      {"at-end", 2000, false},
                                                                      {"after-end", 2001, false}})
            tests.run(std::string("season/") + name + '/' + label, [&] {
                Fixture f;
                f.seasons.rows[1].status = status;
                f.request.startTime = start;
                f.request.endTime = start + 10;
                if (ok)
                    succeeded(f, {100000001, 1, 94, 5, 11, start + 10, 100});
                else
                    rejected(f, SettlementStatus::InvalidRequest, 1, 1);
            });
        tests.run(std::string("season/") + name + "/end-exactly-boundary", [&] {
            Fixture f;
            f.seasons.rows[1].status = status;
            f.request.endTime = 2000;
            succeeded(f, {100000001, 1, 94, 5, 11, 2000, 100});
        });
        tests.run(std::string("season/") + name + "/cross-boundary", [&] {
            Fixture f;
            f.seasons.rows[1].status = status;
            f.request.endTime = 3000;
            succeeded(f, {100000001, 1, 94, 5, 11, 3000, 100});
        });
    }
    tests.run("player/missing-no-initialization", [&] {
        Fixture f;
        f.players.rows.clear();
        rejected(f, SettlementStatus::PlayerNotFound, 1, 1);
    });
    tests.run("player/different-season-is-missing", [&] {
        Fixture f;
        auto row = f.row();
        f.players.rows.clear();
        row.seasonId = 2;
        f.players.rows[{row.uid, 2}] = row;
        rejected(f, SettlementStatus::PlayerNotFound, 1, 1);
    });
    for (int sequence : {1, 9, 10, 12, std::numeric_limits<int>::max()})
        tests.run("sequence/reject/" + std::to_string(sequence), [&] {
            Fixture f;
            f.request.matchSequence = sequence;
            rejected(f, SettlementStatus::UnexpectedSequence, 1, 1);
        });
    tests.run("sequence/full-count-rejects-without-overflow", [&] {
        Fixture f;
        f.row().totalGames = std::numeric_limits<int>::max();
        f.request.matchSequence = std::numeric_limits<int>::max();
        rejected(f, SettlementStatus::UnexpectedSequence, 1, 1);
    });
    for (bool win : {false, true})
        tests.run(std::string("sequence/int-max-safe/") + (win ? "win" : "loss"), [&] {
            Fixture f;
            const int max = std::numeric_limits<int>::max();
            f.request.matchSequence = max;
            f.request.isWin = win;
            f.row().totalGames = f.row().wins = max - 1;
            succeeded(f, {100000001, 1, win ? 94 : 92, win ? max : max - 1, max, 1600, 100});
        });
    // Expected scores are literal business examples, not calls to RankCalculator.
    for (const auto &[score, win, next] : std::vector<std::tuple<int, bool, int>>{
             {0, false, 0},     {0, true, 1},      {1, false, 0},     {1, true, 2},      {24, false, 23},
             {24, true, 25},    {25, false, 24},   {25, true, 26},    {174, false, 173}, {174, true, 175},
             {175, false, 174}, {175, true, 176},  {234, false, 233}, {234, true, 235},  {235, false, 234},
             {235, true, 236},  {500, false, 499}, {500, true, 501},  {734, false, 733}, {734, true, 735},
             {735, false, 734}, {735, true, 735}})
        for (bool first : {false, true})
            tests.run(
                "calculation/score=" + std::to_string(score) + (win ? "/win" : "/loss") +
                    (first ? "/first" : "/existing"),
                [&] {
                    Fixture f;
                    f.request.isWin = win;
                    const int games = first ? 0 : 10;
                    const int wins = first ? 0 : 4;
                    const int oldHigh = std::max(score, 500);
                    f.row() = {100000001, 1,     score,
                               wins,      games, first ? std::nullopt : std::optional<std::int64_t>{1100},
                               oldHigh};
                    f.request.matchSequence = games + 1;
                    const auto reached = first || next != score ? std::int64_t{1600} : std::int64_t{1100};
                    succeeded(f, {100000001, 1, next, wins + (win ? 1 : 0), games + 1, reached,
                                  std::max(oldHigh, next)});
                });
    tests.run("calculation/highest-historical-preserved", [&] {
        Fixture f;
        f.row().highestScore = 735;
        succeeded(f, {100000001, 1, 94, 5, 11, 1600, 735});
    });
    tests.run("isolation/other-players-and-seasons", [&] {
        Fixture f;
        f.players.rows[{100000002, 1}] = {100000002, 1, 200, 3, 5, 1200, 200};
        f.players.rows[{100000001, 2}] = {100000001, 2, 25, 0, 0, std::nullopt, 25};
        succeeded(f, {100000001, 1, 94, 5, 11, 1600, 100});
    });
    tests.run("exception/season-query", [&] {
        Fixture f;
        f.seasons.throwOnRead = true;
        rejected(f, SettlementStatus::DatabaseError, 1, 1);
    });
    tests.run("exception/player-query", [&] {
        Fixture f;
        f.players.throwOnRead = true;
        rejected(f, SettlementStatus::DatabaseError, 0, 1);
    });
    for (auto mode :
         {FakePlayerRepository::UpdateFailure::BeforeStore, FakePlayerRepository::UpdateFailure::AfterStore})
        tests.run(mode == FakePlayerRepository::UpdateFailure::BeforeStore ? "exception/update-before-store"
                                                                           : "exception/update-after-store",
                  [&] {
                      Fixture f;
                      const auto before = f.players.rows;
                      f.players.updateFailure = mode;
                      responseIs(f.settle(), f.request.matchId, f.request.uid,
                                 SettlementStatus::DatabaseError);
                      require(f.players.updates == 1 && f.players.inserts == 0 && f.seasons.reads == 1 &&
                                  f.players.reads == 1,
                              "Wrong exception call counts");
                      require(f.trace ==
                                  std::vector<std::string>{"tx.begin", "player.get", "history.get", "season.get",
                                                           "player.update", "tx.rollback"},
                              "Wrong exception call order");
                      statsEqual(*f.players.lastUpdate, {100000001, 1, 94, 5, 11, 1600, 100});
                      unchanged(f.players.rows, before); // Fake transaction restores its modeled stores.
                      require(f.history.rows.empty(), "Failed update left a history row");
                  });
    tests.run("idempotency/repeated-success-replays-without-write", [&] {
        Fixture f;
        succeeded(f, {100000001, 1, 94, 5, 11, 1600, 100});
        const auto after = f.players.rows;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
        require(f.players.updates == 1 && f.players.inserts == 0 && f.players.reads == 2 &&
                    f.seasons.reads == 1 && f.history.inserts == 1 &&
                    f.outbox.inserts == 1 && f.outbox.rows.size() == 1,
                "Repeat should only read");
        unchanged(f.players.rows, after);
    });
    tests.run("exception/rolled-back-write-can-be-retried", [&] {
        Fixture f;
        f.players.updateFailure = FakePlayerRepository::UpdateFailure::AfterStore;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
        require(f.row().totalGames == 10 && f.history.rows.empty(), "Fake rollback missing");
        f.players.updateFailure = FakePlayerRepository::UpdateFailure::None;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
        require(f.players.updates == 2 && f.history.inserts == 1, "Fresh retry did not settle once");
    });

    for (const auto& [field, change] : std::vector<std::pair<std::string, Change>>{
             {"season", [](auto& r) { ++r.seasonId; }}, {"sequence", [](auto& r) { ++r.matchSequence; }},
             {"win", [](auto& r) { r.isWin = !r.isWin; }}, {"start", [](auto& r) { ++r.startTime; }},
             {"end", [](auto& r) { ++r.endTime; }}})
        tests.run("idempotency/conflict/" + field, [&] {
            Fixture f;
            responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
            const auto before = f.players.rows;
            const auto original = f.history.rows.at({88, 100000001});
            change(f.request);
            responseIs(f.settle(), 88, 100000001, SettlementStatus::RequestConflict);
            unchanged(f.players.rows, before);
            require(f.players.updates == 1 && f.history.inserts == 1 && f.seasons.reads == 1,
                    "Conflict performed new business validation/writes");
            require(f.outbox.inserts == 1 && f.outbox.rows.size() == 1, "Conflict generated another event");
            require(f.history.rows.at({88, 100000001}).endTime == original.endTime, "Conflict overwrote history");
        });
    tests.run("idempotency/replay-precedes-archive-and-sequence-validation", [&] {
        Fixture f;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
        f.seasons.rows[1].status = SeasonStatus::Archived;
        f.seasons.throwOnRead = true;
        f.row().score = 200;
        f.row().totalGames = 99;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
        require(f.row().score == 200 && f.row().totalGames == 99 && f.players.updates == 1, "Replay changed latest state");
    });
    for (const auto state : {TransactionState::Active, TransactionState::Committed, TransactionState::RolledBack,
                             TransactionState::CommitUnknown, TransactionState::Failed})
        tests.run("transaction/reject-non-idle/" + std::to_string(static_cast<int>(state)), [&] {
            Fixture f;
            FakeSettlementTransaction tx(f.trace, f.players, f.history, f.outbox);
            tx.current = state;
            responseIs(f.service.settle(f.request, tx), 88, 100000001, SettlementStatus::DatabaseError);
            require(tx.state() == state && f.trace.empty(), "Reused transaction was touched or treated as Success");
        });
    tests.run("exception/history-query", [&] {
        Fixture f;
        f.history.throwOnRead = true;
        rejected(f, SettlementStatus::DatabaseError, 0, 1);
    });
    tests.run("exception/history-insert-rolls-back-player", [&] {
        Fixture f;
        const auto before = f.players.rows;
        f.history.throwOnInsert = true;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
        unchanged(f.players.rows, before);
        require(f.history.rows.empty() && f.lastState == TransactionState::RolledBack, "Partial fake commit");
    });
    tests.run("transaction/begin-failure", [&] {
        Fixture f;
        FakeSettlementTransaction tx(f.trace, f.players, f.history, f.outbox);
        tx.failBegin = true;
        responseIs(f.service.settle(f.request, tx), 88, 100000001, SettlementStatus::DatabaseError);
        require(f.players.reads == 0 && f.history.reads == 0, "Queried after begin failed");
    });
    for (const bool unknown : {false, true})
        tests.run(unknown ? "transaction/unknown-commit-not-success" : "transaction/confirmed-commit-restore-error-success", [&] {
            Fixture f;
            f.commitFailure = unknown ? FakeSettlementTransaction::CommitFailure::UnknownAfterWrite
                                      : FakeSettlementTransaction::CommitFailure::RestoreAfterCommit;
            responseIs(f.settle(), 88, 100000001, unknown ? SettlementStatus::DatabaseError : SettlementStatus::Success);
            require(f.lastState == (unknown ? TransactionState::CommitUnknown : TransactionState::Committed), "Outcome lost");
            require(f.history.rows.size() == 1 && f.row().score == 94, "Modeled committed records lost");
            require(f.outbox.rows.size() == 1, "Modeled committed event lost");
            f.commitFailure = FakeSettlementTransaction::CommitFailure::None;
            responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
            require(f.players.updates == 1 && f.history.inserts == 1, "Retry duplicated modeled commit");
            require(f.outbox.inserts == 1 && f.outbox.rows.size() == 1, "Lost-response retry duplicated event");
        });
    for (bool afterInsert : {false, true})
        tests.run(afterInsert ? "outbox/failure-after-store-rolls-back-all" : "outbox/insert-failure-rolls-back-all", [&] {
            Fixture f;
            const auto before = f.players.rows;
            f.outbox.throwOnInsert = !afterInsert;
            f.outbox.throwAfterInsert = afterInsert;
            responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
            unchanged(f.players.rows, before);
            require(f.history.rows.empty() && f.outbox.rows.empty() && f.outbox.inserts == 1 &&
                    f.lastState == TransactionState::RolledBack, "Three-store rollback missing");
        });
    tests.run("outbox/pre-commit-failure-rolls-back-all", [&] {
        Fixture f;
        const auto before = f.players.rows;
        f.commitFailure = FakeSettlementTransaction::CommitFailure::BeforeCommit;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
        unchanged(f.players.rows, before);
        require(f.history.rows.empty() && f.outbox.rows.empty() && f.outbox.inserts == 1 &&
                f.lastState == TransactionState::RolledBack, "Failed commit left event/history/player write");
    });
    for (const auto elapsed : {std::int64_t{-1}, std::int64_t{0}, std::int64_t{31536000},
                               std::int64_t{31536001}, (std::numeric_limits<std::int64_t>::max)() - 1000})
        tests.run("outbox/elapsed-boundary/" + std::to_string(elapsed), [&] {
            Fixture f;
            // Synthetic retained historical timestamp, not an overlong new match.
            f.row().score = 0;
            f.request.isWin = false;
            f.row().scoreReachedAt = 1000 + elapsed;
            if (elapsed >= 0 && elapsed <= 31536000)
            {
                succeeded(f, {100000001, 1, 0, 4, 11, 1000 + elapsed, 100});
            }
            else
            {
                const auto before = f.players.rows;
                responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
                unchanged(f.players.rows, before);
                require(f.history.rows.empty() && f.outbox.rows.empty() && f.outbox.inserts == 0 &&
                        f.lastState == TransactionState::RolledBack, "Unencodable time left partial data");
            }
        });
    tests.run("outbox/encoder-invalid-result-rejected-before-insert", [&] {
        Fixture f;
        f.row().wins = -2; // Malformed fake read: impossible under the real table CHECK.
        const auto before = f.players.rows;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
        unchanged(f.players.rows, before);
        require(f.outbox.inserts == 0 && f.history.rows.empty(), "Encoder sentinel was persisted");
    });
    for (const auto duration : {std::int64_t{86400}, std::int64_t{86401},
                                (std::numeric_limits<std::int64_t>::max)() - 1500})
        tests.run("duration/new-match/" + std::to_string(duration), [&] {
            Fixture f;
            f.request.endTime = f.request.startTime + duration;
            if (duration <= TimeRules::MaxMatchDurationSeconds)
                succeeded(f, {100000001, 1, 94, 5, 11, f.request.endTime, 100});
            else rejected(f, SettlementStatus::InvalidRequest, 0, 1);
        });
    for (const auto duration : {std::int64_t{31449600}, std::int64_t{31449601}, std::int64_t{0}, std::int64_t{-1}})
        tests.run("duration/season/" + std::to_string(duration), [&] {
            Fixture f;
            f.seasons.rows[1].endTime = 1000 + duration;
            if (duration == TimeRules::MaxSeasonDurationSeconds)
                succeeded(f, {100000001, 1, 94, 5, 11, 1600, 100});
            else rejected(f, SettlementStatus::DatabaseError, 1, 1);
        });
    tests.run("duration/last-second-maximum-season-plus-24-hours", [&] {
        Fixture f;
        f.seasons.rows[1].endTime = 1000 + TimeRules::MaxSeasonDurationSeconds;
        f.request.startTime = f.seasons.rows[1].endTime - 1;
        f.request.endTime = f.request.startTime + TimeRules::MaxMatchDurationSeconds;
        succeeded(f, {100000001, 1, 94, 5, 11, f.request.endTime, 100});
        require(decodeRankingScore(f.outbox.rows[0].encodedScore).elapsedSeconds == 31535999,
                "Last-second boundary encoded incorrectly");
    });
    tests.run("duration/delayed-arrival-uses-trusted-end-not-receipt", [&] {
        Fixture f;
        succeeded(f, {100000001, 1, 94, 5, 11, 1600, 100});
        require(f.outbox.rows[0].createdAt > f.request.endTime && f.row().scoreReachedAt == 1600,
                "Receipt time replaced ranking time");
    });
    tests.run("duration/legacy-overlong-history-replay-and-conflict-precede-new-checks", [&] {
        Fixture f;
        f.request.endTime = f.request.startTime + TimeRules::MaxMatchDurationSeconds + 1;
        f.history.rows[{88, 100000001}] = {88, 100000001, 1, 11, true,
            f.request.startTime, f.request.endTime, 93, 94};
        f.seasons.throwOnRead = true;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::Success);
        f.request.isWin = false;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::RequestConflict);
        require(f.seasons.reads == 0 && f.players.updates == 0 && f.outbox.inserts == 0,
                "Legacy replay/conflict performed new work");
    });
    tests.run("duration/corrupt-int64-min-reached-time-rolls-back-without-overflow", [&] {
        Fixture f;
        f.row().score = 0;
        f.row().scoreReachedAt = (std::numeric_limits<std::int64_t>::min)();
        f.request.isWin = false;
        const auto before = f.players.rows;
        responseIs(f.settle(), 88, 100000001, SettlementStatus::DatabaseError);
        unchanged(f.players.rows, before);
        require(f.history.rows.empty() && f.outbox.rows.empty(), "Corrupt timestamp left partial writes");
    });
    tests.run("notify/confirmed-new-commit-only-and-callback-failure-isolated", [&] {
        Fixture f;
        int calls = 0;
        bool afterCommit = false;
        SettlementService service(f.players, f.seasons, f.history, f.outbox, [&] {
            ++calls;
            afterCommit = f.trace.back() == "tx.commit";
            throw std::runtime_error("Injected notification failure");
        });
        FakeSettlementTransaction first(f.trace, f.players, f.history, f.outbox);
        responseIs(service.settle(f.request, first), 88, 100000001, SettlementStatus::Success);
        FakeSettlementTransaction repeat(f.trace, f.players, f.history, f.outbox);
        responseIs(service.settle(f.request, repeat), 88, 100000001, SettlementStatus::Success);
        require(calls == 1 && afterCommit && f.outbox.rows.size() == 1, "Replay notified or callback preceded/changed commit");
    });
    for (auto failure : {FakeSettlementTransaction::CommitFailure::BeforeCommit,
                         FakeSettlementTransaction::CommitFailure::UnknownAfterWrite,
                         FakeSettlementTransaction::CommitFailure::RestoreAfterCommit})
        tests.run("notify/transaction-outcome/" + std::to_string(static_cast<int>(failure)), [&] {
            Fixture f;
            int calls = 0;
            SettlementService service(f.players, f.seasons, f.history, f.outbox, [&] { ++calls; });
            FakeSettlementTransaction tx(f.trace, f.players, f.history, f.outbox);
            tx.failure = failure;
            const bool committed = failure == FakeSettlementTransaction::CommitFailure::RestoreAfterCommit;
            responseIs(service.settle(f.request, tx), 88, 100000001,
                       committed ? SettlementStatus::Success : SettlementStatus::DatabaseError);
            require(calls == (committed ? 1 : 0), "Notification misclassified transaction outcome");
        });
    return tests.finish();
}
