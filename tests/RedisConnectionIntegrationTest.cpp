#include "cache/RedisConnection.h"

#include <charconv>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string_view>
#include <type_traits>

static_assert(!std::is_copy_constructible_v<RedisConnection>);
static_assert(!std::is_copy_assignable_v<RedisConnection>);
static_assert(!std::is_move_constructible_v<RedisConnection>);
static_assert(!std::is_move_assignable_v<RedisConnection>);
static_assert(std::is_nothrow_destructible_v<RedisConnection>);

namespace
{
using namespace std::string_literals;

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

bool text(const RedisConnection::Reply& reply, int type, std::string_view expected)
{
    return reply && reply->type == type && reply->str &&
           std::string_view(reply->str, reply->len) == expected;
}

bool integer(const RedisConnection::Reply& reply, long long expected)
{
    return reply && reply->type == REDIS_REPLY_INTEGER && reply->integer == expected;
}

std::string uniquePrefix()
{
    std::random_device random;
    std::ostringstream result;
    result << "gl007_test_" << std::hex
           << std::chrono::high_resolution_clock::now().time_since_epoch().count() << '_';
    for (int i = 0; i < 4; ++i)
        result << std::setw(8) << std::setfill('0') << random();
    return result.str();
}

class TestKeys {
public:
    explicit TestKeys(RedisConnection& connection) : connection_(connection)
    {
        const auto prefix = uniquePrefix();
        zset = prefix + ":zset";
        hash = prefix + ":hash";
        marker_ = prefix + ":owner";
        require(text(connection_.execute({"SET", marker_, "owned", "NX", "EX", "120"}),
                     REDIS_REPLY_STATUS, "OK"), "Unique namespace reservation failed");
        if (!integer(connection_.execute({"EXISTS", zset, hash}), 0))
        {
            connection_.execute({"DEL", marker_});
            throw std::runtime_error("Namespace collision: existing data was left untouched");
        }
        owned_ = true;
    }

    ~TestKeys() noexcept
    {
        if (!owned_)
            return;
        try { cleanup(); }
        catch (...) { std::cerr << "[FAIL] Redis test-key cleanup failed; only this run's keys may remain.\n"; }
    }

    void cleanup()
    {
        connection_.execute({"DEL", zset, hash, marker_});
        require(integer(connection_.execute({"EXISTS", zset, hash, marker_}), 0),
                "Test keys remain after cleanup");
        owned_ = false;
    }

    TestKeys(const TestKeys&) = delete;
    TestKeys& operator=(const TestKeys&) = delete;

    std::string zset, hash;

private:
    RedisConnection& connection_;
    std::string marker_;
    bool owned_ = false;
};
} // namespace

int main()
{
    const char* host = std::getenv("GL_TEST_REDIS_HOST");
    const char* portText = std::getenv("GL_TEST_REDIS_PORT");
    if (!host || !portText)
    {
        std::cout << "[SKIP] Missing GL_TEST_REDIS_HOST or GL_TEST_REDIS_PORT; Redis cases executed=0.\n";
        return 77;
    }

    int total = 0, passed = 0;
    const auto run = [&](const char* name, auto&& body) {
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
                "Invalid runtime Redis port");
        if (const char* user = std::getenv("GL_TEST_REDIS_USER"))
            options.username = user;
        if (const char* password = std::getenv("GL_TEST_REDIS_PASSWORD"))
            options.password = password;
        RedisConnection connection(options);
        TestKeys keys(connection);

        run("PING returns STATUS PONG", [&] {
            require(text(connection.execute({"PING"}), REDIS_REPLY_STATUS, "PONG"), "PING mismatch");
        });
        run("ZSET binary-safe write, score and ordered member read", [&] {
            const auto member = "uid\0 space%"s;
            require(integer(connection.execute({"ZADD", keys.zset, "42.5", member}), 1), "ZADD mismatch");
            require(integer(connection.execute({"EXPIRE", keys.zset, "120"}), 1), "ZSET expiry failed");
            require(text(connection.execute({"ZSCORE", keys.zset, member}), REDIS_REPLY_STRING, "42.5"),
                    "ZSCORE mismatch");
            const auto reply = connection.execute({"ZRANGE", keys.zset, "0", "-1"});
            require(reply->type == REDIS_REPLY_ARRAY && reply->elements == 1 &&
                        reply->element[0]->type == REDIS_REPLY_STRING && reply->element[0]->str &&
                        std::string_view(reply->element[0]->str, reply->element[0]->len) == member,
                    "ZRANGE binary member mismatch");
        });
        run("Hash binary-safe field/value write, read and NIL", [&] {
            const auto field = "field\0 %"s;
            const auto value = "value\0 with spaces%"s;
            require(integer(connection.execute({"HSET", keys.hash, field, value}), 1), "HSET mismatch");
            require(integer(connection.execute({"EXPIRE", keys.hash, "120"}), 1), "Hash expiry failed");
            require(text(connection.execute({"HGET", keys.hash, field}), REDIS_REPLY_STRING, value),
                    "HGET binary value mismatch");
            require(connection.execute({"HGET", keys.hash, "absent"})->type == REDIS_REPLY_NIL,
                    "Missing Hash field must return NIL");
        });
        run("Server command error preserves usable connection and data", [&] {
            bool rejected = false;
            try { connection.execute({"HSET", keys.zset, "field", "value"}); }
            catch (const RedisCommandError& error) { rejected = error.code() == "WRONGTYPE"; }
            require(rejected && connection.isUsable(), "WRONGTYPE must be a command error");
            require(text(connection.execute({"PING"}), REDIS_REPLY_STATUS, "PONG"), "Connection not reusable");
            require(integer(connection.execute({"ZCARD", keys.zset}), 1), "Wrong-type command polluted ZSET");
        });
        run("Reply ownership survives connection destruction", [&] {
            RedisConnection::Reply reply;
            { RedisConnection temporary(options); reply = temporary.execute({"PING"}); }
            require(text(reply, REDIS_REPLY_STATUS, "PONG"), "Reply lifetime tied to connection");
        });
        run("Invalid local arguments/options rejected without poisoning connection", [&] {
            bool emptyRejected = false, portRejected = false, timeoutRejected = false;
            try { connection.execute({}); }
            catch (const std::invalid_argument&) { emptyRejected = true; }
            auto invalid = options;
            invalid.port = 0;
            try { RedisConnection unused(invalid); }
            catch (const std::invalid_argument&) { portRejected = true; }
            invalid = options;
            invalid.commandTimeout = std::chrono::milliseconds{0};
            try { RedisConnection unused(invalid); }
            catch (const std::invalid_argument&) { timeoutRejected = true; }
            require(emptyRejected && portRejected && timeoutRejected && connection.isUsable(),
                    "Local validation contract failed");
        });
        run("Peer close invalidates connection and subsequent commands are rejected", [&] {
            RedisConnection closed(options);
            require(text(closed.execute({"QUIT"}), REDIS_REPLY_STATUS, "OK"), "QUIT mismatch");
            bool failed = false, reuseRejected = false;
            try { closed.execute({"PING"}); }
            catch (const RedisConnectionError&) { failed = true; }
            require(failed && !closed.isUsable(), "Communication failure must invalidate connection");
            try { closed.execute({"PING"}); }
            catch (const RedisConnectionError&) { reuseRejected = true; }
            require(reuseRejected && !closed.isUsable(), "Invalid connection was reused");
        });
        run("Only this run's keys removed and absence verified", [&] { keys.cleanup(); });
    }
    catch (const std::exception& error)
    {
        if (total == passed)
            ++total; // Configuration/fixture failure is an executed failed setup check.
        std::cerr << "[FAIL] " << error.what() << '\n';
    }
    std::cout << "REDIS_CONNECTION_SUMMARY total=" << total << " passed=" << passed
              << " failed=" << total - passed << '\n';
    return total == passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
