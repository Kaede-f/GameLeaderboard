#include "repository/RedisLeaderboardRepository.h"
#include "service/RankingEncoder.h"

#include <array>
#include <charconv>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <latch>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <string_view>
#include <thread>
#include <type_traits>

static_assert(std::is_base_of_v<ILeaderboardRepository, RedisLeaderboardRepository>);
static_assert(!std::is_abstract_v<RedisLeaderboardRepository>);
static_assert(std::has_virtual_destructor_v<ILeaderboardRepository>);

namespace
{
void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

bool integer(const RedisConnection::Reply& reply, long long value)
{
    return reply->type == REDIS_REPLY_INTEGER && reply->integer == value;
}

std::string bulk(const RedisConnection::Reply& reply)
{
    require(reply->type == REDIS_REPLY_STRING && reply->str, "Expected bulk string reply");
    return {reply->str, reply->len};
}

std::optional<std::string> dump(RedisConnection& connection, const std::string& key)
{
    auto reply = connection.execute({"DUMP", key});
    if (reply->type == REDIS_REPLY_NIL)
        return std::nullopt;
    return bulk(reply);
}

std::string uniquePrefix()
{
    std::random_device random;
    std::ostringstream result;
    result << "gl007_test_leaderboard_" << std::hex
           << std::chrono::high_resolution_clock::now().time_since_epoch().count() << '_';
    for (int i = 0; i < 4; ++i)
        result << std::setw(8) << std::setfill('0') << random();
    return result.str();
}

struct SeasonKeys {
    int season;
    std::string rank, version;
};

class TestNamespace {
public:
    explicit TestNamespace(RedisConnection& connection) : prefix(uniquePrefix()), connection_(connection)
    {
        const auto marker = prefix + ":owner";
        const auto reply = connection_.execute({"SET", marker, "owned", "NX", "EX", "300"});
        require(reply->type == REDIS_REPLY_STATUS && reply->str &&
                    std::string_view(reply->str, reply->len) == "OK", "Namespace reservation failed");
        keys_.push_back(marker);
    }

    ~TestNamespace() noexcept
    {
        if (keys_.empty())
            return;
        try { cleanup(); }
        catch (...) { std::cerr << "[FAIL] This run's leaderboard-key cleanup failed.\n"; }
    }

    SeasonKeys fresh(int season = 0)
    {
        if (season == 0)
            season = ++nextSeason_;
        const std::string base = prefix + ":" + std::to_string(season);
        SeasonKeys result{season, base + ":rank", base + ":version"};
        require(integer(connection_.execute({"EXISTS", result.rank, result.version}), 0),
                "Namespace collision; existing keys must remain untouched");
        keys_.push_back(result.rank);
        keys_.push_back(result.version);
        return result;
    }

    void cleanup()
    {
        std::vector<std::string> command{"DEL"};
        command.insert(command.end(), keys_.begin(), keys_.end());
        connection_.execute(command);
        command[0] = "EXISTS";
        require(integer(connection_.execute(command), 0), "This run's keys remain after cleanup");
        keys_.clear();
    }

    TestNamespace(const TestNamespace&) = delete;
    TestNamespace& operator=(const TestNamespace&) = delete;
    const std::string prefix;

private:
    RedisConnection& connection_;
    std::vector<std::string> keys_;
    int nextSeason_ = 0;
};

void state(RedisConnection& connection, const SeasonKeys& keys, int uid,
           std::int64_t encoded, int sequence)
{
    const auto member = encodeUid(uid);
    const auto score = bulk(connection.execute({"ZSCORE", keys.rank, member}));
    require(std::stod(score) == static_cast<double>(encoded), "Rank score mismatch");
    require(bulk(connection.execute({"HGET", keys.version, member})) == std::to_string(sequence),
            "Stored version mismatch");
}

template<class Error, class Body> void rejects(Body&& body)
{
    bool rejected = false;
    try { body(); }
    catch (const Error&) { rejected = true; }
    require(rejected, "Expected exception was not propagated");
}

template<class Body> void unchanged(RedisConnection& connection, const SeasonKeys& keys, Body&& body)
{
    const auto rank = dump(connection, keys.rank), version = dump(connection, keys.version);
    body();
    require(dump(connection, keys.rank) == rank && dump(connection, keys.version) == version,
            "Rejected/ignored update changed key contents");
}
} // namespace

int main()
{
    const char* host = std::getenv("GL_TEST_REDIS_HOST");
    const char* portText = std::getenv("GL_TEST_REDIS_PORT");
    if (!host || !portText)
    {
        std::cout << "[SKIP] Missing GL_TEST_REDIS_HOST or GL_TEST_REDIS_PORT; leaderboard cases executed=0.\n";
        return 77;
    }
    int total = 0, passed = 0;
    const auto run = [&](const std::string& name, auto&& body) {
        ++total;
        body();
        ++passed;
        std::cout << "[PASS] " << name << '\n';
    };
    try
    {
        RedisConnectionOptions options;
        options.host = host;
        const std::string_view portValue(portText);
        const auto parsed = std::from_chars(portValue.data(), portValue.data() + portValue.size(), options.port);
        require(parsed.ec == std::errc{} && parsed.ptr == portValue.data() + portValue.size(),
                "Invalid Redis port configuration");
        if (const char* user = std::getenv("GL_TEST_REDIS_USER")) options.username = user;
        if (const char* password = std::getenv("GL_TEST_REDIS_PASSWORD")) options.password = password;
        RedisConnection connection(options);
        TestNamespace fixture(connection);
        RedisLeaderboardRepository repository(connection, fixture.prefix);
        ILeaderboardRepository& abstract = repository;
        const auto keys = fixture.fresh();
        constexpr int uid = 100000001;
        const auto first = encodeRankingScore(100, 500, 1000);
        const auto higher = encodeRankingScore(200, 600, 1001);
        const auto lower = encodeRankingScore(90, 400, 1002);

        run("First write through abstract interface creates rank and version", [&] {
            require(abstract.updateRanking(keys.season, uid, first, 1) == ProjectionResult::Applied,
                    "First update not Applied");
            state(connection, keys, uid, first, 1);
        });
        run("Strictly higher version replaces complete score", [&] {
            require(repository.updateRanking(keys.season, uid, higher, 2) == ProjectionResult::Applied,
                    "Higher version not Applied");
            state(connection, keys, uid, higher, 2);
        });
        run("Higher version may lower ranking score", [&] {
            require(repository.updateRanking(keys.season, uid, lower, 3) == ProjectionResult::Applied,
                    "Score decrease was incorrectly ignored");
            state(connection, keys, uid, lower, 3);
        });
        run("Duplicate version with different score is Ignored without writes", [&] {
            unchanged(connection, keys, [&] {
                require(repository.updateRanking(keys.season, uid, higher, 3) == ProjectionResult::Ignored,
                        "Duplicate version not Ignored");
            });
            state(connection, keys, uid, lower, 3);
        });
        run("Stale version is Ignored without writes", [&] {
            unchanged(connection, keys, [&] {
                require(repository.updateRanking(keys.season, uid, higher, 1) == ProjectionResult::Ignored,
                        "Stale version not Ignored");
            });
        });
        run("Jumping version is accepted", [&] {
            require(repository.updateRanking(keys.season, uid, first, 15) == ProjectionResult::Applied,
                    "Jump version not Applied");
            state(connection, keys, uid, first, 15);
        });
        run("INT_MAX season/version, upper UID and maximum legal encoding", [&] {
            const auto boundary = fixture.fresh((std::numeric_limits<int>::max)());
            const auto score = encodeRankingScore(735, 1000, 0);
            require(repository.updateRanking(boundary.season, 199999999, score,
                                             (std::numeric_limits<int>::max)()) == ProjectionResult::Applied,
                    "Legal boundaries rejected");
            state(connection, boundary, 199999999, score, (std::numeric_limits<int>::max)());
            require(repository.updateRanking(boundary.season, 199999999, 0,
                                             (std::numeric_limits<int>::max)()) == ProjectionResult::Ignored,
                    "INT_MAX duplicate not Ignored");
        });
        run("Different players retain independent versions and scores", [&] {
            require(repository.updateRanking(keys.season, 100000002, higher, 1) == ProjectionResult::Applied,
                    "Different player not Applied");
            state(connection, keys, uid, first, 15);
            state(connection, keys, 100000002, higher, 1);
            require(integer(connection.execute({"ZCARD", keys.rank}), 2) &&
                        integer(connection.execute({"HLEN", keys.version}), 2), "Player cardinality mismatch");
        });
        run("Same player in separate seasons remains independent", [&] {
            const auto other = fixture.fresh();
            require(repository.updateRanking(other.season, uid, higher, 1) == ProjectionResult::Applied &&
                        repository.updateRanking(keys.season, uid, lower, 16) == ProjectionResult::Applied,
                    "Season update failed");
            state(connection, other, uid, higher, 1);
            state(connection, keys, uid, lower, 16);
        });

        struct InvalidInput { const char* name; int season, player; std::int64_t score; int sequence; };
        for (const auto& input : std::vector<InvalidInput>{
                 {"zero season", 0, uid, first, 1}, {"negative season", -1, uid, first, 1},
                 {"low UID", keys.season, 99999999, first, 1},
                 {"high UID", keys.season, 200000000, first, 1},
                 {"negative encoding", keys.season, uid, -1, 1},
                 {"46-bit encoding", keys.season, uid, std::int64_t{1} << 45, 1},
                 {"invalid score field", keys.season, uid, std::int64_t{736} << 35, 1},
                 {"invalid win-rate field", keys.season, uid, std::int64_t{1001} << 25, 1},
                 {"invalid time field", keys.season, uid, 31536001, 1},
                 {"zero sequence", keys.season, uid, first, 0},
                 {"negative sequence", keys.season, uid, first, -1}})
            run(std::string("Reject invalid input: ") + input.name, [&] {
                unchanged(connection, keys, [&] {
                    rejects<std::invalid_argument>([&] {
                        repository.updateRanking(input.season, input.player, input.score, input.sequence);
                    });
                });
            });

        for (const auto& kind : {"rank string", "rank hash", "version string", "version zset"})
            run(std::string("Reject wrong key type before any write: ") + kind, [&] {
                const auto bad = fixture.fresh();
                repository.updateRanking(bad.season, uid, first, 1);
                const bool rank = std::string_view(kind).starts_with("rank");
                const auto& target = rank ? bad.rank : bad.version;
                connection.execute({"DEL", target});
                if (std::string_view(kind).ends_with("string"))
                    connection.execute({"SET", target, "sentinel"});
                else if (rank)
                    connection.execute({"HSET", target, "sentinel", "value"});
                else
                    connection.execute({"ZADD", target, "1", "sentinel"});
                unchanged(connection, bad, [&] {
                    // Even a duplicate must validate corruption, not return Ignored.
                    for (int sequence : {2, 1})
                        rejects<RedisCommandError>([&] {
                            repository.updateRanking(bad.season, uid, higher, sequence);
                        });
                });
                require(connection.isUsable(), "Server validation error invalidated transport");
            });

        for (const auto& invalid : {"garbage", "0", "-1", "1.5", "2147483648", "1e2", "01"})
            run(std::string("Reject noncanonical/out-of-range stored version: ") + invalid, [&] {
                const auto bad = fixture.fresh();
                repository.updateRanking(bad.season, uid, first, 1);
                connection.execute({"HSET", bad.version, encodeUid(uid), invalid});
                unchanged(connection, bad, [&] {
                    rejects<RedisCommandError>([&] { repository.updateRanking(bad.season, uid, higher, 2); });
                });
            });
        run("Invalid version with absent rank cannot partially create rank", [&] {
            const auto bad = fixture.fresh();
            connection.execute({"HSET", bad.version, encodeUid(uid), "invalid"});
            unchanged(connection, bad, [&] {
                rejects<RedisCommandError>([&] { repository.updateRanking(bad.season, uid, higher, 2); });
            });
        });

        run("Four independent connections converge to maximum version", [&] {
            const auto concurrent = fixture.fresh();
            constexpr std::size_t count = 4;
            const std::array<int, count> versions{3, 9, 5, 7};
            std::array<ProjectionResult, count> results{};
            std::array<std::exception_ptr, count> errors{};
            std::latch ready(count), start(1);
            std::vector<std::jthread> workers;
            for (std::size_t i = 0; i < count; ++i)
                workers.emplace_back([&, i] {
                    std::unique_ptr<RedisConnection> own;
                    try { own = std::make_unique<RedisConnection>(options); }
                    catch (...) { errors[i] = std::current_exception(); }
                    ready.count_down();
                    start.wait();
                    if (!own) return;
                    try {
                        RedisLeaderboardRepository local(*own, fixture.prefix);
                        results[i] = local.updateRanking(concurrent.season, uid,
                            encodeRankingScore(300 - versions[i], 500, versions[i]), versions[i]);
                    }
                    catch (...) { errors[i] = std::current_exception(); }
                });
            ready.wait();
            start.count_down();
            for (auto& worker : workers) worker.join();
            int applied = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                if (errors[i]) std::rethrow_exception(errors[i]);
                require(results[i] == ProjectionResult::Applied || results[i] == ProjectionResult::Ignored,
                        "Invalid concurrent result");
                if (results[i] == ProjectionResult::Applied) ++applied;
            }
            require(applied >= 1, "No concurrent update was applied");
            state(connection, concurrent, uid, encodeRankingScore(291, 500, 9), 9);
            require(integer(connection.execute({"ZCARD", concurrent.rank}), 1) &&
                        integer(connection.execute({"HLEN", concurrent.version}), 1),
                    "Concurrent final cardinality mismatch");
        });
        run("Only this test namespace's exact keys removed and checked", [&] { fixture.cleanup(); });
    }
    catch (const std::exception& error)
    {
        if (total == passed) ++total;
        std::cerr << "[FAIL] " << error.what() << '\n';
    }
    std::cout << "REDIS_LEADERBOARD_SUMMARY total=" << total << " passed=" << passed
              << " failed=" << total - passed << '\n';
    return total == passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
