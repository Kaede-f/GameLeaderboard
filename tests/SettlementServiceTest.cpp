#include "service/SettlementService.h"
#include "support/FakeSettlementRepositories.h"
#include "support/SettlementTestSupport.h"

#include <algorithm>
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
    SettlementService service{players, seasons};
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
    responseIs(f.service.settle(f.request), f.request.matchId, f.request.uid, expected);
    require(f.seasons.reads == seasonReads && f.players.reads == playerReads,
            "Wrong query count/early return");
    require(f.players.updates == 0 && f.players.inserts == 0, "Rejected request performed a player write");
    std::vector<std::string> expectedTrace;
    if (seasonReads)
        expectedTrace.push_back("season.get");
    if (playerReads)
        expectedTrace.push_back("player.get");
    require(f.trace == expectedTrace, "Unexpected repository call order");
    if (seasonReads)
        require(f.seasons.lastRead == f.request.seasonId, "Wrong season query key");
    if (playerReads)
        require(f.players.lastRead == PlayerKey{f.request.uid, f.request.seasonId}, "Wrong player query key");
    unchanged(f.players.rows, before);
}

void succeeded(Fixture &f, const PlayerSeasonStats &expected)
{
    const auto before = f.players.rows;
    responseIs(f.service.settle(f.request), f.request.matchId, f.request.uid, SettlementStatus::Success);
    require(f.trace == std::vector<std::string>{"season.get", "player.get", "player.update"},
            "Wrong successful call order");
    require(f.seasons.reads == 1 && f.players.reads == 1 && f.players.updates == 1 && f.players.inserts == 0,
            "Expected exactly one read per repository and one update, with no insert");
    require(f.seasons.lastRead == f.request.seasonId &&
                f.players.lastRead == PlayerKey{f.request.uid, f.request.seasonId},
            "Wrong query keys");
    require(f.players.lastUpdate.has_value(), "Missing update payload");
    statsEqual(*f.players.lastUpdate, expected);
    statsEqual(f.players.rows.at({f.request.uid, f.request.seasonId}), expected);
    require(f.players.rows.size() == before.size(), "Success unexpectedly created a player");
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
        rejected(f, SettlementStatus::SeasonNotFound, 1, 0);
    });
    tests.run("season/archived", [&] {
        Fixture f;
        f.seasons.rows[1].status = SeasonStatus::Archived;
        rejected(f, SettlementStatus::SeasonArchived, 1, 0);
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
                    rejected(f, SettlementStatus::InvalidRequest, 1, 0);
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
        rejected(f, SettlementStatus::DatabaseError, 1, 0);
    });
    tests.run("exception/player-query", [&] {
        Fixture f;
        f.players.throwOnRead = true;
        rejected(f, SettlementStatus::DatabaseError, 1, 1);
    });
    for (auto mode :
         {FakePlayerRepository::UpdateFailure::BeforeStore, FakePlayerRepository::UpdateFailure::AfterStore})
        tests.run(mode == FakePlayerRepository::UpdateFailure::BeforeStore ? "exception/update-before-store"
                                                                           : "exception/update-after-store",
                  [&] {
                      Fixture f;
                      const auto before = f.players.rows;
                      f.players.updateFailure = mode;
                      responseIs(f.service.settle(f.request), f.request.matchId, f.request.uid,
                                 SettlementStatus::DatabaseError);
                      require(f.players.updates == 1 && f.players.inserts == 0 && f.seasons.reads == 1 &&
                                  f.players.reads == 1,
                              "Wrong exception call counts");
                      require(f.trace ==
                                  std::vector<std::string>{"season.get", "player.get", "player.update"},
                              "Wrong exception call order");
                      statsEqual(*f.players.lastUpdate, {100000001, 1, 94, 5, 11, 1600, 100});
                      if (mode == FakePlayerRepository::UpdateFailure::BeforeStore)
                          unchanged(f.players.rows, before);
                      else
                          statsEqual(f.row(),
                                     {100000001, 1, 94, 5, 11, 1600, 100}); // No blanket rollback assumption.
                  });
    tests.run("sequence/repeated-success-is-rejected-not-replayed", [&] {
        Fixture f;
        succeeded(f, {100000001, 1, 94, 5, 11, 1600, 100});
        const auto after = f.players.rows;
        responseIs(f.service.settle(f.request), 88, 100000001, SettlementStatus::UnexpectedSequence);
        require(f.players.updates == 1 && f.players.inserts == 0 && f.players.reads == 2 &&
                    f.seasons.reads == 2,
                "Repeat should only read");
        unchanged(f.players.rows, after);
    });
    tests.run("exception/after-store-retry-observes-new-sequence", [&] {
        Fixture f;
        f.players.updateFailure = FakePlayerRepository::UpdateFailure::AfterStore;
        responseIs(f.service.settle(f.request), 88, 100000001, SettlementStatus::DatabaseError);
        const auto after = f.players.rows;
        responseIs(f.service.settle(f.request), 88, 100000001, SettlementStatus::UnexpectedSequence);
        require(f.players.updates == 1, "Ambiguous-write retry must not be described as a successful replay");
        unchanged(f.players.rows, after);
    });
    return tests.finish();
}
