#include <optional>
#include <algorithm>
#include <exception>

#include "SettlementService.h"
#include "RankCalculator.h"

SettlementService::SettlementService(IPlayerRepository& repository, ISeasonRepository& seasonRepository)
    : repository_(repository), seasonRepository_(seasonRepository) {}

SettlementResponse SettlementService::settle(const SettlementRequest& request)
{
    SettlementResponse response{};
	response.matchId = request.matchId;
	response.uid = request.uid;

    if (request.matchId <= 0 ||
        request.uid < 100000000 ||
        request.uid > 199999999 ||
        request.seasonId <= 0 ||
        request.matchSequence <= 0 ||
        request.startTime <= 0 ||
        request.endTime <= request.startTime)
    {
        response.status = SettlementStatus::InvalidRequest;
        return response;
    }

    try
    {
        std::optional<Season> season = seasonRepository_.getSeason(request.seasonId);

        if (!season.has_value())
        {
            response.status = SettlementStatus::SeasonNotFound;
            return response;
        }

        const auto& seasonStat = season.value();

        if (seasonStat.status == SeasonStatus::Archived)
        {
            response.status = SettlementStatus::SeasonArchived;
            return response;
        }

        if (request.startTime < seasonStat.startTime || request.startTime >= seasonStat.endTime)
        {
            response.status = SettlementStatus::InvalidRequest;
            return response;
        }
    }
    catch (const std::exception& e)
    {
        response.status = SettlementStatus::DatabaseError;
        return response;
    }

    std::optional<PlayerSeasonStats> playerStats;

    try
    {
        playerStats = repository_.getPlayerStats(request.uid, request.seasonId);
    }
    catch (const std::exception& e)
    {
        response.status = SettlementStatus::DatabaseError;
        return response;
    }

    if (!playerStats.has_value())
    {
        response.status = SettlementStatus::PlayerNotFound;
        return response;
    }

    PlayerSeasonStats playerSeasonStats = playerStats.value();

    if (playerSeasonStats.totalGames != request.matchSequence - 1)
    {
        response.status = SettlementStatus::UnexpectedSequence;
        return response;
    }

    int oldScore = playerSeasonStats.score;

    playerSeasonStats.score = calculateNewScore(playerSeasonStats.score, request.isWin);
    playerSeasonStats.wins += request.isWin ? 1 : 0;
    playerSeasonStats.highestScore = std::max(playerSeasonStats.score, playerSeasonStats.highestScore);

    if (playerSeasonStats.totalGames == 0 || playerSeasonStats.score != oldScore)
    {
        playerSeasonStats.scoreReachedAt = request.endTime;
    }

    playerSeasonStats.totalGames += 1;

    try
    {
        repository_.updatePlayerStats(playerSeasonStats);
    }
    catch (const std::exception& e)
    {
        response.status = SettlementStatus::DatabaseError;
        return response;
    }

    response.status = SettlementStatus::Success;
    return response;
}