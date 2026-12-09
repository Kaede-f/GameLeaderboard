#include <iostream>
#include <stdexcept>
#include "MySqlPlayerRepository.h"

namespace
{
std::optional<PlayerSeasonStats> readPlayerStats(sql::ResultSet& result)
{
    // 5. 判断是否查询到记录
    if (!result.next()) return std::nullopt;

    // 6. 将结果转换为 PlayerSeasonStats
    PlayerSeasonStats stats{};

    stats.uid = result.getInt("uid");
    stats.seasonId = result.getInt("season_id");
    stats.score = result.getInt("score");
    stats.wins = result.getInt("wins");
    stats.totalGames = result.getInt("total_games");

    if (result.isNull("score_reached_at"))
    {
        stats.scoreReachedAt = std::nullopt;
    }
    else
    {
        stats.scoreReachedAt = result.getInt64("score_reached_at");
    }

    stats.highestScore = result.getInt("highest_score");

    // 7. 返回结果
    return stats;
}
} // namespace

MySqlPlayerRepository::MySqlPlayerRepository(MySqlConnection& db) : db_(db) {}

std::optional<PlayerSeasonStats> MySqlPlayerRepository::getPlayerStats(int uid, int seasonId)
{
    // 1. 获取数据库连接
    sql::Connection& conn = db_.getConnection();

    // 2. 创建预处理语句
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
        SELECT uid, season_id, score, wins, total_games,
               score_reached_at, highest_score
        FROM player_season_stats
        WHERE uid = ? AND season_id = ?;
    )")
    );

    // 3. 绑定参数
    stmt->setInt(1, uid);
    stmt->setInt(2, seasonId);

    // 4. 执行 SQL 查询
    std::unique_ptr<sql::ResultSet> result(
        stmt->executeQuery()
    );

    return readPlayerStats(*result);
}

std::optional<PlayerSeasonStats> MySqlPlayerRepository::getPlayerStatsForUpdate(int uid, int seasonId)
{
    // 1. 获取数据库连接
    sql::Connection& conn = db_.getConnection();

    // 2. 创建预处理语句
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
        SELECT uid, season_id, score, wins, total_games,
               score_reached_at, highest_score
        FROM player_season_stats
        WHERE uid = ? AND season_id = ?
        FOR UPDATE;
    )")
    );

    // 3. 绑定参数
    stmt->setInt(1, uid);
    stmt->setInt(2, seasonId);

    // 4. 执行 SQL 查询
    std::unique_ptr<sql::ResultSet> result(
        stmt->executeQuery()
    );

    return readPlayerStats(*result);
}

void MySqlPlayerRepository::insertPlayerStats(const PlayerSeasonStats& stats)
{

    // 1. 获取数据库连接
    sql::Connection& conn = db_.getConnection();

    // 2. 创建预处理语句
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
            INSERT INTO player_season_stats
                 (uid, season_id, score, wins, total_games,
                  score_reached_at, highest_score)
            VALUES (?, ?, ?, ?, ?, ?, ?);
            )"
        )
    );

    // 3. 绑定七个字段
    stmt->setInt(1, stats.uid);
    stmt->setInt(2, stats.seasonId);
    stmt->setInt(3, stats.score);
    stmt->setInt(4, stats.wins);
    stmt->setInt(5, stats.totalGames);

    if (stats.scoreReachedAt.has_value())
    {
        stmt->setInt64(6, stats.scoreReachedAt.value());
    }
    else
    {
        stmt->setNull(6, sql::DataType::BIGINT);
    }

    stmt->setInt(7, stats.highestScore);

    // 4. 执行 SQL
    int affectedRows = stmt->executeUpdate();

    if (affectedRows != 1)
    {
        throw std::runtime_error(
            "Expected exactly one inserted row"
        );
    }
}

void MySqlPlayerRepository::updatePlayerStats(const PlayerSeasonStats& stats)
{
    // 1. 获取数据库连接
    sql::Connection& conn = db_.getConnection();

    // 2. 创建 UPDATE 预处理语句
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
            UPDATE player_season_stats
            SET score = ?,
                wins = ?,
                total_games = ?,
                score_reached_at = ?,
                highest_score = ?
            WHERE uid = ? AND season_id = ?;
            )"
        )
    );

    // 3. 绑定参数
    stmt->setInt(1, stats.score);
    stmt->setInt(2, stats.wins);
    stmt->setInt(3, stats.totalGames);

    if (stats.scoreReachedAt.has_value())
    {
        stmt->setInt64(4, stats.scoreReachedAt.value());
    }
    else
    {
        stmt->setNull(4, sql::DataType::BIGINT);
    }

    stmt->setInt(5, stats.highestScore);
    stmt->setInt(6, stats.uid);
    stmt->setInt(7, stats.seasonId);

    // 4. 执行 SQL
    int affectedRows = stmt->executeUpdate();

    if (affectedRows != 1)
    {
        throw std::runtime_error(
            "Expected exactly one matched row"
        );
    }
}