#pragma once

#include <hiredis/hiredis.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>

class RedisCommandError : public std::runtime_error {
public:
    explicit RedisCommandError(const std::string& message, std::string code = "ERR")
        : std::runtime_error(message), code_(std::move(code)) {}
    const std::string& code() const noexcept { return code_; }
private:
    std::string code_;
};

class RedisConnectionError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct RedisConnectionOptions {
    std::string host;
    int port = 6379;
    std::string username;
    std::string password;
    std::chrono::milliseconds connectTimeout{3000};
    std::chrono::milliseconds commandTimeout{3000};
};

// One connection is exclusively owned by one thread; no internal synchronization.
class RedisConnection {
public:
    struct ReplyDeleter {
        void operator()(redisReply* reply) const noexcept;
    };
    using Reply = std::unique_ptr<redisReply, ReplyDeleter>;

    // Connects and optionally authenticates. Invalid options: invalid_argument.
    // Transport failure: RedisConnectionError; AUTH server error: RedisCommandError.
    explicit RedisConnection(const RedisConnectionOptions& options);

    // Arguments retain their full lengths, including NUL bytes. No format parsing.
    // Owns the reply independently of this connection; NIL is a valid reply.
    // Server errors throw RedisCommandError without invalidation. Communication
    // errors throw RedisConnectionError and permanently invalidate this object.
    // Never retries: a failed write may already have executed on the server.
    Reply execute(const std::vector<std::string>& arguments);

    // Local permission to reuse, not a network health probe.
    bool isUsable() const noexcept { return connection_ != nullptr; }

    RedisConnection(const RedisConnection&) = delete;
    RedisConnection& operator=(const RedisConnection&) = delete;
    RedisConnection(RedisConnection&&) = delete;
    RedisConnection& operator=(RedisConnection&&) = delete;

private:
    struct ContextDeleter {
        void operator()(redisContext* context) const noexcept;
    };
    std::unique_ptr<redisContext, ContextDeleter> connection_;
};
