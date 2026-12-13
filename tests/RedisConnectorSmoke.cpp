#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

#include <hiredis/hiredis.h>

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string_view>

namespace
{
using Context = std::unique_ptr<redisContext, decltype(&redisFree)>;
using Reply = std::unique_ptr<redisReply, decltype(&freeReplyObject)>;

bool isStatus(const Reply &reply, std::string_view expected)
{
    return reply && reply->type == REDIS_REPLY_STATUS && reply->str &&
           reply->len == expected.size() &&
           std::memcmp(reply->str, expected.data(), expected.size()) == 0;
}

int fail(const char *message)
{
    // Do not print server replies, endpoint, username or password.
    std::cerr << "[FAIL] " << message << '\n'
              << "REDIS_SMOKE_SUMMARY total=1 passed=0 failed=1\n";
    return EXIT_FAILURE;
}
} // namespace

int main()
{
    const char *host = std::getenv("GL_TEST_REDIS_HOST");
    const char *portText = std::getenv("GL_TEST_REDIS_PORT");
    if (!host || !portText)
    {
        std::cout << "[SKIP] Missing GL_TEST_REDIS_HOST or GL_TEST_REDIS_PORT; "
                     "Redis cases executed=0.\n";
        return 77;
    }

    int port = 0;
    const std::string_view portValue(portText);
    const auto parsed = std::from_chars(portValue.data(), portValue.data() + portValue.size(), port);
    if (*host == '\0' || parsed.ec != std::errc{} ||
        parsed.ptr != portValue.data() + portValue.size() || port < 1 || port > 65535)
        return fail("Invalid Redis host or port configuration.");

    const char *user = std::getenv("GL_TEST_REDIS_USER");
    const char *password = std::getenv("GL_TEST_REDIS_PASSWORD");
    if (user && *user && (!password || !*password))
        return fail("Redis ACL username requires a nonempty runtime password.");

    const timeval timeout{3, 0};
    Context context(redisConnectWithTimeout(host, port, timeout), &redisFree);
    if (!context || context->err)
        return fail("Redis connection failed; check runtime settings and tunnel.");
    if (redisSetTimeout(context.get(), timeout) != REDIS_OK)
        return fail("Redis command timeout setup failed.");

    if (password && *password)
    {
        // Binary-safe arguments: credentials are never command format strings.
        Reply auth(user && *user
                       ? static_cast<redisReply *>(redisCommand(context.get(), "AUTH %b %b", user,
                                                               std::strlen(user), password, std::strlen(password)))
                       : static_cast<redisReply *>(redisCommand(context.get(), "AUTH %b", password,
                                                               std::strlen(password))),
                   &freeReplyObject);
        if (!isStatus(auth, "OK"))
            return fail("Redis authentication failed.");
    }

    Reply pong(static_cast<redisReply *>(redisCommand(context.get(), "PING")), &freeReplyObject);
    if (!isStatus(pong, "PONG"))
        return fail("Redis PING did not return the expected status PONG.");

    std::cout << "[PASS] hiredis " << HIREDIS_MAJOR << '.' << HIREDIS_MINOR << '.' << HIREDIS_PATCH
              << ": connected; PING -> PONG; RAII releases reply and connection.\n"
              << "REDIS_SMOKE_SUMMARY total=1 passed=1 failed=0\n";
    return EXIT_SUCCESS;
}
