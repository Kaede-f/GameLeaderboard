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
    // already Completed/Failed. Positive id/time; completedAt >= stored createdAt.
    virtual bool markCompleted(std::int64_t id, std::int64_t completedAt) = 0;

    // Pending only; increments retry_count atomically and sets next_retry_at.
    // Legacy scheduling interface; Worker uses guarded recordFailure instead.
    // True for one changed row; false for missing/Completed/Failed. Positive id/time;
    // nextRetryAt >= stored createdAt. INT overflow/DB constraints throw.
    virtual bool scheduleRetry(std::int64_t id, std::int64_t nextRetryAt) = 0;

    // Atomic Pending failure record, guarded by expected retry_count. Increment
    // once below the limit; already-exhausted legacy counts are preserved and
    // terminalized without a new attempt. At maxAttempts become Failed, else remain
    // Pending until nextRetryAt. Fixed uppercase error code (1..64 chars).
    // False: missing/non-Pending/stale count. On unknown write result REQUERY,
    // never blindly repeat an increment. Does not reopen Completed/Failed rows.
    virtual bool recordFailure(std::int64_t id, int expectedRetryCount,
        std::int64_t nextRetryAt, std::int64_t failedAt, int maxAttempts,
        const std::string& errorCode) = 0;

    // Invalid local arguments: invalid_argument; database failures propagate.
    // Unexpected affected-row count or malformed stored status: runtime_error.
};
