#include "MySqlMatchSettlementRepository.h"

#include <memory>
#include <stdexcept>

namespace
{
std::optional<MatchSettlement> readSettlement(sql::ResultSet& result)
{
    if (!result.next()) return std::nullopt;

    MatchSettlement settlement{};
    settlement.matchId = result.getInt64("match_id");
    settlement.uid = result.getInt("uid");
    settlement.seasonId = result.getInt("season_id");
    settlement.matchSequence = result.getInt("match_sequence");
    settlement.isWin = result.getBoolean("is_win");
    settlement.startTime = result.getInt64("start_time");
    settlement.endTime = result.getInt64("end_time");
    settlement.scoreBefore = result.getInt("score_before");
    settlement.scoreAfter = result.getInt("score_after");
    return settlement;
}
} // namespace

MySqlMatchSettlementRepository::MySqlMatchSettlementRepository(MySqlConnection& db) : db_(db) {}

std::optional<MatchSettlement> MySqlMatchSettlementRepository::getSettlement(std::int64_t matchId, int uid)
{
    sql::Connection& conn = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
            SELECT match_id, uid, season_id, match_sequence, is_win,
                   start_time, end_time, score_before, score_after
            FROM match_settlements
            WHERE match_id = ? AND uid = ?;
        )")
    );
    stmt->setInt64(1, matchId);
    stmt->setInt(2, uid);

    std::unique_ptr<sql::ResultSet> result(stmt->executeQuery());
    return readSettlement(*result);
}

std::optional<MatchSettlement> MySqlMatchSettlementRepository::getSettlementForUpdate(std::int64_t matchId, int uid)
{
    sql::Connection& conn = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
            SELECT match_id, uid, season_id, match_sequence, is_win,
                   start_time, end_time, score_before, score_after
            FROM match_settlements
            WHERE match_id = ? AND uid = ?
            FOR UPDATE;
        )")
    );
    stmt->setInt64(1, matchId);
    stmt->setInt(2, uid);
    std::unique_ptr<sql::ResultSet> result(stmt->executeQuery());
    return readSettlement(*result);
}

void MySqlMatchSettlementRepository::insertSettlement(const MatchSettlement& settlement)
{
    sql::Connection& conn = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
            INSERT INTO match_settlements
                (match_id, uid, season_id, match_sequence, is_win,
                 start_time, end_time, score_before, score_after)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);
        )")
    );
    stmt->setInt64(1, settlement.matchId);
    stmt->setInt(2, settlement.uid);
    stmt->setInt(3, settlement.seasonId);
    stmt->setInt(4, settlement.matchSequence);
    stmt->setBoolean(5, settlement.isWin);
    stmt->setInt64(6, settlement.startTime);
    stmt->setInt64(7, settlement.endTime);
    stmt->setInt(8, settlement.scoreBefore);
    stmt->setInt(9, settlement.scoreAfter);

    if (stmt->executeUpdate() != 1)
    {
        throw std::runtime_error("Expected exactly one inserted settlement row");
    }
}
