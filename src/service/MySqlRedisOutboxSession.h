#pragma once

#include "OutboxWorker.h"
#include "cache/RedisConnection.h"
#include "repository/MySqlConnection.h"

struct MySqlRedisOutboxOptions
{
    std::string mysqlHost, mysqlUser, mysqlPassword, mysqlSchema;
    MySqlConnectionTimeouts mysqlTimeouts;
    RedisConnectionOptions redis;
    std::string keyPrefix = "gl:leaderboard";
};

// Runtime credentials only. The returned factory is invoked on the Worker
// thread, never the settlement/control thread. Each recovery gets a new session.
OutboxWorker::SessionFactory makeMySqlRedisOutboxSessionFactory(MySqlRedisOutboxOptions options);
