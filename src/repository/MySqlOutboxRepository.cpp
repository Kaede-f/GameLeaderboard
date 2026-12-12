#include "MySqlOutboxRepository.h"
#include "service/RankingEncoder.h"

#include <memory>
#include <stdexcept>

namespace
{
bool changed(int rows)
{
    if (rows < 0 || rows > 1)
        throw std::runtime_error("Unexpected affected outbox row count");
    return rows == 1;
}

OutboxEvent readEvent(sql::ResultSet& row)
{
    OutboxEvent event;
    event.id = row.getInt64("id");
    event.seasonId = row.getInt("season_id");
    event.uid = row.getInt("uid");
    event.encodedScore = row.getInt64("encoded_score");
    event.matchSequence = row.getInt("match_sequence");
    const int status = row.getInt("status");
    if (status != 0 && status != 1)
        throw std::runtime_error("Invalid stored outbox status");
    event.status = static_cast<OutboxStatus>(status);
    event.retryCount = row.getInt("retry_count");
    event.nextRetryAt = row.getInt64("next_retry_at");
    event.createdAt = row.getInt64("created_at");
    if (!row.isNull("completed_at"))
        event.completedAt = row.getInt64("completed_at");
    return event;
}
} // namespace

MySqlOutboxRepository::MySqlOutboxRepository(MySqlConnection& db) : db_(db) {}

void MySqlOutboxRepository::insertEvent(const OutboxEvent& event)
{
    if (event.id != 0 || event.status != OutboxStatus::Pending || event.retryCount != 0 || event.completedAt ||
        event.seasonId <= 0 || encodeUid(event.uid).empty() || event.matchSequence <= 0 ||
        decodeRankingScore(event.encodedScore).score == -1 || event.createdAt <= 0 ||
        event.nextRetryAt < event.createdAt)
        throw std::invalid_argument("Invalid new Pending outbox event");

    auto& connection = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(connection.prepareStatement(R"(
        INSERT INTO leaderboard_outbox
            (season_id, uid, encoded_score, match_sequence, status, retry_count,
             next_retry_at, created_at, completed_at)
        VALUES (?, ?, ?, ?, 0, 0, ?, ?, NULL)
    )"));
    stmt->setInt(1, event.seasonId);
    stmt->setInt(2, event.uid);
    stmt->setInt64(3, event.encodedScore);
    stmt->setInt(4, event.matchSequence);
    stmt->setInt64(5, event.nextRetryAt);
    stmt->setInt64(6, event.createdAt);
    if (stmt->executeUpdate() != 1)
        throw std::runtime_error("Expected exactly one inserted outbox row");
}

std::vector<OutboxEvent> MySqlOutboxRepository::getPendingEvents(std::int64_t now, int limit)
{
    if (now <= 0 || limit <= 0)
        throw std::invalid_argument("Outbox query time and limit must be positive");
    auto& connection = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(connection.prepareStatement(R"(
        SELECT id, season_id, uid, encoded_score, match_sequence, status, retry_count,
               next_retry_at, created_at, completed_at
        FROM leaderboard_outbox
        WHERE status = 0 AND next_retry_at <= ?
        ORDER BY next_retry_at ASC, id ASC
        LIMIT ?
    )"));
    stmt->setInt64(1, now);
    stmt->setInt(2, limit);
    std::unique_ptr<sql::ResultSet> rows(stmt->executeQuery());
    std::vector<OutboxEvent> events;
    while (rows->next()) events.push_back(readEvent(*rows));
    return events;
}

bool MySqlOutboxRepository::markCompleted(std::int64_t id, std::int64_t completedAt)
{
    if (id <= 0 || completedAt <= 0)
        throw std::invalid_argument("Outbox id and completion time must be positive");
    auto& connection = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(connection.prepareStatement(R"(
        UPDATE leaderboard_outbox SET status = 1, completed_at = ? WHERE id = ? AND status = 0
    )"));
    stmt->setInt64(1, completedAt);
    stmt->setInt64(2, id);
    return changed(stmt->executeUpdate());
}

bool MySqlOutboxRepository::scheduleRetry(std::int64_t id, std::int64_t nextRetryAt)
{
    if (id <= 0 || nextRetryAt <= 0)
        throw std::invalid_argument("Outbox id and retry time must be positive");
    auto& connection = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(connection.prepareStatement(R"(
        UPDATE leaderboard_outbox SET retry_count = retry_count + 1, next_retry_at = ?
        WHERE id = ? AND status = 0
    )"));
    stmt->setInt64(1, nextRetryAt);
    stmt->setInt64(2, id);
    return changed(stmt->executeUpdate());
}
