#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

#include "RedisConnection.h"

#include <limits>
#include <string_view>

namespace
{
timeval toTimeval(std::chrono::milliseconds duration)
{
    timeval result{};
    const auto seconds = duration.count() / 1000;
    if (duration.count() <= 0 || seconds > (std::numeric_limits<decltype(result.tv_sec)>::max)())
        throw std::invalid_argument("Redis timeout must be positive and fit timeval");
    result.tv_sec = static_cast<decltype(result.tv_sec)>(seconds);
    result.tv_usec = static_cast<decltype(result.tv_usec)>((duration.count() % 1000) * 1000);
    return result;
}
} // namespace

void RedisConnection::ReplyDeleter::operator()(redisReply* reply) const noexcept
{
    freeReplyObject(reply);
}

void RedisConnection::ContextDeleter::operator()(redisContext* context) const noexcept
{
    redisFree(context);
}

RedisConnection::RedisConnection(const RedisConnectionOptions& options)
{
    if (options.host.empty() || options.host.find('\0') != std::string::npos ||
        options.port < 1 || options.port > 65535)
        throw std::invalid_argument("Invalid Redis host or port");
    if (!options.username.empty() && options.password.empty())
        throw std::invalid_argument("Redis ACL username requires a nonempty password");

    const auto connectTimeout = toTimeval(options.connectTimeout);
    const auto commandTimeout = toTimeval(options.commandTimeout);
    connection_.reset(redisConnectWithTimeout(options.host.c_str(), options.port, connectTimeout));
    if (!connection_ || connection_->err)
        throw RedisConnectionError("Redis connection failed");
    if (redisSetTimeout(connection_.get(), commandTimeout) != REDIS_OK)
        throw RedisConnectionError("Redis command timeout setup failed");

    if (!options.password.empty())
    {
        auto reply = options.username.empty()
            ? execute({"AUTH", options.password})
            : execute({"AUTH", options.username, options.password});
        if (reply->type != REDIS_REPLY_STATUS || !reply->str ||
            std::string_view(reply->str, reply->len) != "OK")
            throw RedisConnectionError("Unexpected Redis authentication response");
    }
}

RedisConnection::Reply RedisConnection::execute(const std::vector<std::string>& arguments)
{
    if (!isUsable())
        throw RedisConnectionError("Redis connection is invalid and cannot be reused");
    if (arguments.empty() || arguments.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
        throw std::invalid_argument("Redis command requires a supported nonzero argument count");

    std::vector<const char*> argv;
    std::vector<std::size_t> lengths;
    argv.reserve(arguments.size());
    lengths.reserve(arguments.size());
    for (const auto& argument : arguments)
    {
        argv.push_back(argument.data());
        lengths.push_back(argument.size());
    }

    Reply reply(static_cast<redisReply*>(redisCommandArgv(
        connection_.get(), static_cast<int>(argv.size()), argv.data(), lengths.data())));
    if (!reply || connection_->err)
    {
        connection_.reset();
        throw RedisConnectionError("Redis communication failed; command outcome may be unknown");
    }
    if (reply->type == REDIS_REPLY_ERROR)
    {
        std::string code;
        const std::string_view message(reply->str ? reply->str : "", reply->str ? reply->len : 0);
        const auto token = message.substr(0, message.find(' '));
        if (!token.empty() && token.size() <= 64 &&
            token.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string_view::npos)
            code = token;
        throw RedisCommandError("Redis server rejected command", code.empty() ? "ERR" : code);
    }
    return reply;
}
