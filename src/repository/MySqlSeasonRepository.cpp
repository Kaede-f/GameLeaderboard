#include "MySqlSeasonRepository.h"
#include "common/TimeRules.h"

#include <stdexcept>
#include <string>

MySqlSeasonRepository::MySqlSeasonRepository(MySqlConnection& db) : db_(db) {}

std::optional<Season> MySqlSeasonRepository::getSeason(int seasonId)
{
    sql::Connection& conn = db_.getConnection();
    std::unique_ptr<sql::PreparedStatement> stmt(
        conn.prepareStatement(R"(
            SELECT season_id, start_time, end_time, status
            FROM seasons
            WHERE season_id = ?;
        )")
    );
    stmt->setInt(1, seasonId);

    std::unique_ptr<sql::ResultSet> result(stmt->executeQuery());
    if (!result->next()) return std::nullopt;

    Season season{};
    season.seasonId = result->getInt("season_id");
    season.startTime = result->getInt64("start_time");
    season.endTime = result->getInt64("end_time");
    if (!TimeRules::validSeasonPeriod(season.startTime, season.endTime))
        throw std::runtime_error("Invalid season time range in database");

    const int status = result->getInt("status");
    switch (status)
    {
    case 0:
        season.status = SeasonStatus::Active;
        break;
    case 1:
        season.status = SeasonStatus::Settling;
        break;
    case 2:
        season.status = SeasonStatus::Archived;
        break;
    default:
        throw std::runtime_error("Invalid season status in database: seasonId="
            + std::to_string(season.seasonId) + ", status=" + std::to_string(status));
    }

    return season;
}
