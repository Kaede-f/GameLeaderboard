#pragma once

#include "IOutboxRepository.h"
#include "MySqlConnection.h"

class MySqlOutboxRepository : public IOutboxRepository
{
public:
    // Borrowed connection must outlive the repository. To participate in a
    // settlement transaction, inject the SAME connection as all other writes.
    explicit MySqlOutboxRepository(MySqlConnection& db);

    void insertEvent(const OutboxEvent& event) override;
    std::vector<OutboxEvent> getPendingEvents(std::int64_t now, int limit) override;
    bool markCompleted(std::int64_t id, std::int64_t completedAt) override;
    bool scheduleRetry(std::int64_t id, std::int64_t nextRetryAt) override;
    bool recordFailure(std::int64_t id, int expectedRetryCount,
        std::int64_t nextRetryAt, std::int64_t failedAt, int maxAttempts,
        const std::string& errorCode) override;

private:
    MySqlConnection& db_;
};
