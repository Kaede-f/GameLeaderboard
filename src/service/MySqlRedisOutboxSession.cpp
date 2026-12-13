#include "MySqlRedisOutboxSession.h"
#include "repository/MySqlOutboxRepository.h"
#include "repository/RedisLeaderboardRepository.h"

namespace
{
struct MySqlThreadScope
{
    sql::Driver* driver = sql::mysql::get_driver_instance();
    MySqlThreadScope() { driver->threadInit(); }
    ~MySqlThreadScope() noexcept { driver->threadEnd(); }
};

class Session final : public OutboxWorkerSession
{
public:
    explicit Session(const MySqlRedisOutboxOptions& options)
        : db_(options.mysqlHost, options.mysqlUser, options.mysqlPassword, options.mysqlSchema, options.mysqlTimeouts),
          redis_(options.redis), outbox_(db_), leaderboard_(redis_, options.keyPrefix) {}
    IOutboxRepository& outbox() override { return outbox_; }
    ILeaderboardRepository& leaderboard() override { return leaderboard_; }
private:
    MySqlThreadScope thread_; // Construct first, destroy after both connections.
    MySqlConnection db_;
    RedisConnection redis_;
    MySqlOutboxRepository outbox_;
    RedisLeaderboardRepository leaderboard_;
};
}

OutboxWorker::SessionFactory makeMySqlRedisOutboxSessionFactory(MySqlRedisOutboxOptions options)
{
    return [options = std::move(options)] { return std::make_unique<Session>(options); };
}
