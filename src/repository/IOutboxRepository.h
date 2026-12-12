#pragma once

#include "model/OutboxEvent.h"
#include <vector>

class IOutboxRepository
{
public:
    virtual ~IOutboxRepository() = default;

    // New event: id=0, Pending, retryCount=0, completedAt=nullopt. Exactly one
    // inserted row or exception; duplicate keys propagate sql::SQLException.
    // Does not mutate the input or begin/commit/roll back the caller's transaction.
    virtual void insertEvent(const OutboxEvent& event) = 0;

    // Positive now (Unix seconds), limit > 0. Pending and nextRetryAt <= now,
    // ordered by nextRetryAt then id. Ordinary read, not a claim/locking read.
    virtual std::vector<OutboxEvent> getPendingEvents(std::int64_t now, int limit) = 0;

    // Only Pending -> Completed. True for one changed row; false for missing or
    // already Completed. Positive id/time; completedAt must be >= stored createdAt.
    virtual bool markCompleted(std::int64_t id, std::int64_t completedAt) = 0;

    // Pending only; increments retry_count atomically and sets next_retry_at.
    // True for one changed row; false for missing/Completed. Positive id/time;
    // nextRetryAt >= stored createdAt. INT overflow/DB constraints throw.
    virtual bool scheduleRetry(std::int64_t id, std::int64_t nextRetryAt) = 0;

    // Invalid local arguments: invalid_argument; database failures propagate.
    // Unexpected affected-row count or malformed stored status: runtime_error.
};
