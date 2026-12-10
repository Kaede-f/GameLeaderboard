#include <optional>
#include <algorithm>
#include <exception>
#include <cstdio>

#include "SettlementService.h"
#include "RankCalculator.h"
#include "repository/TransactionGuard.h"

SettlementService::SettlementService(
    IPlayerRepository& repository,
    ISeasonRepository& seasonRepository,
    IMatchSettlementRepository& matchSettlementRepository)
    : repository_(repository), seasonRepository_(seasonRepository), matchSettlementRepository_(matchSettlementRepository) {}

SettlementResponse SettlementService::settle(const SettlementRequest& request, ITransaction& transaction)
{
    SettlementResponse response{};
	response.matchId = request.matchId;
	response.uid = request.uid;

    // 1. 参数合法性检验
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

    // Only this invocation's transaction outcome may determine its response.
    // Do not begin/clean up or interpret a transaction left over from a caller.
    if (transaction.state() != TransactionState::Idle)
    {
        response.status = SettlementStatus::DatabaseError;
        return response;
    }

    try
    {
        // 2. 开启事务
        TransactionGuard guard(transaction);

        // 3. 加锁读取玩家数据
        auto playerStats = repository_.getPlayerStatsForUpdate(request.uid, request.seasonId);

        // 4. 查询结算历史
        auto settlement = matchSettlementRepository_.getSettlementForUpdate(request.matchId, request.uid);

        if (settlement.has_value())
        {
            // 比较历史记录与当前请求

            const MatchSettlement& matchSettlement = settlement.value();

            // 不一致：返回 RequestConflict
            if (matchSettlement.seasonId != request.seasonId ||
                matchSettlement.matchSequence != request.matchSequence ||
                matchSettlement.isWin != request.isWin ||
                matchSettlement.startTime != request.startTime ||
                matchSettlement.endTime != request.endTime)
            {
                std::fprintf(stderr,
                    "[settlement] RequestConflict matchId=%lld uid=%d mismatches: season=%d sequence=%d win=%d start=%d end=%d\n",
                    static_cast<long long>(request.matchId), request.uid,
                    matchSettlement.seasonId != request.seasonId,
                    matchSettlement.matchSequence != request.matchSequence,
                    matchSettlement.isWin != request.isWin,
                    matchSettlement.startTime != request.startTime,
                    matchSettlement.endTime != request.endTime);
                response.status = SettlementStatus::RequestConflict;
                return response;
            }
            // 一致：返回 Success
            else
            {
                response.status = SettlementStatus::Success;
                return response;
            }
        }

        // 5. 赛季校验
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

        // 6. 玩家存在性校验
        if (!playerStats.has_value())
        {
            response.status = SettlementStatus::PlayerNotFound;
            return response;
        }

        // 7. 比赛序号校验
        PlayerSeasonStats playerSeasonStats = playerStats.value();

        if (playerSeasonStats.totalGames != request.matchSequence - 1)
        {
            response.status = SettlementStatus::UnexpectedSequence;
            return response;
        }

        // 8. 计算新玩家状态
        int oldScore = playerSeasonStats.score;

        playerSeasonStats.score = calculateNewScore(playerSeasonStats.score, request.isWin);
        playerSeasonStats.wins += request.isWin ? 1 : 0;
        playerSeasonStats.highestScore = std::max(playerSeasonStats.score, playerSeasonStats.highestScore);

        if (playerSeasonStats.totalGames == 0 || playerSeasonStats.score != oldScore)
        {
            playerSeasonStats.scoreReachedAt = request.endTime;
        }

        playerSeasonStats.totalGames += 1;

        // 9. 更新玩家数据与写入历史
        repository_.updatePlayerStats(playerSeasonStats);

        MatchSettlement matchSettlement{};

        matchSettlement.matchId = request.matchId;
        matchSettlement.uid = request.uid;
        matchSettlement.seasonId = request.seasonId;
        matchSettlement.matchSequence = request.matchSequence;
        matchSettlement.isWin = request.isWin;
        matchSettlement.startTime = request.startTime;
        matchSettlement.endTime = request.endTime;
        matchSettlement.scoreBefore = oldScore;
        matchSettlement.scoreAfter = playerSeasonStats.score;

        matchSettlementRepository_.insertSettlement(matchSettlement);

        // 10. 提交事务
        guard.commit();

        response.status = SettlementStatus::Success;
        return response;

    }
    catch (...)
    {
        // Committed means this call received COMMIT confirmation, even if
        // restoring the connection failed. CommitUnknown must never be Success.
        if (transaction.state() == TransactionState::Committed)
        {
            response.status = SettlementStatus::Success;
        }
        else
        {
            response.status = SettlementStatus::DatabaseError;
        }

        return response;
    }
}
