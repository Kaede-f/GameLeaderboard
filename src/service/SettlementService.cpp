#include <optional>
#include <algorithm>
#include <exception>
#include <cstdio>
#include <typeinfo>
#include <chrono>
#include <stdexcept>

#include "SettlementService.h"
#include "RankCalculator.h"
#include "RankingEncoder.h"
#include "model/OutboxEvent.h"
#include "common/TimeRules.h"
#include "repository/TransactionGuard.h"

namespace
{
bool matchesRequest(const MatchSettlement& row, const SettlementRequest& request) noexcept
{
    return row.seasonId == request.seasonId && row.matchSequence == request.matchSequence &&
        row.isWin == request.isWin && row.startTime == request.startTime && row.endTime == request.endTime;
}
} // namespace

SettlementService::SettlementService(
    IPlayerRepository& repository,
    ISeasonRepository& seasonRepository,
    IMatchSettlementRepository& matchSettlementRepository,
    IOutboxRepository& outboxRepository,
    std::function<void()> onCommitted)
    : repository_(repository),
    seasonRepository_(seasonRepository),
    matchSettlementRepository_(matchSettlementRepository),
    outboxRepository_(outboxRepository), onCommitted_(std::move(onCommitted)) {}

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
        std::fprintf(stderr, "[settlement] matchId=%lld uid=%d transaction_state=%d phase=precondition error=non_idle_transaction\n",
            static_cast<long long>(request.matchId), request.uid, static_cast<int>(transaction.state()));
        response.status = SettlementStatus::DatabaseError;
        return response;
    }

    const char* phase = "begin";
    bool insertingHistory = false;
    bool insertedEvent = false;
    const auto notifyCommitted = [&]() noexcept {
        if (!insertedEvent || !onCommitted_) return;
        try { onCommitted_(); }
        catch (...) {
            std::fprintf(stderr, "[settlement] matchId=%lld uid=%d phase=notify error=callback_failure polling_fallback=1\n",
                static_cast<long long>(request.matchId), request.uid);
        }
    };
    try
    {
        // 2. 开启事务
        TransactionGuard guard(transaction, TransactionIsolation::ReadCommitted);

        // 3. 加锁读取玩家数据
        phase = "player-lock";
        auto playerStats = repository_.getPlayerStatsForUpdate(request.uid, request.seasonId);

        // 4. 查询结算历史
        phase = "history-current-read";
        auto settlement = matchSettlementRepository_.getSettlementForUpdate(request.matchId, request.uid);

        if (settlement.has_value())
        {
            // 比较历史记录与当前请求

            const MatchSettlement& matchSettlement = settlement.value();

            // 不一致：返回 RequestConflict
            if (!matchesRequest(matchSettlement, request))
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

        // Apply the NEW upper limit only after immutable history replay/conflict.
        // Basic validation already established end > start > 0: no int64 overflow.
        if (request.endTime - request.startTime > TimeRules::MaxMatchDurationSeconds)
        {
            response.status = SettlementStatus::InvalidRequest;
            return response;
        }

        // 5. 赛季校验
        phase = "season-read";
        std::optional<Season> season = seasonRepository_.getSeason(request.seasonId);

        if (!season.has_value())
        {
            response.status = SettlementStatus::SeasonNotFound;
            return response;
        }

        const auto& seasonStat = season.value();
        if (!TimeRules::validSeasonPeriod(seasonStat.startTime, seasonStat.endTime))
            throw std::runtime_error("Invalid season time range");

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
        phase = "player-update";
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

        phase = "history-insert";
        insertingHistory = true;
        matchSettlementRepository_.insertSettlement(matchSettlement);
        insertingHistory = false;

        // 构造并插入 OutboxEvent
        phase = "outbox-insert";

        OutboxEvent event{};

        event.seasonId = request.seasonId;
        event.uid = request.uid;

        int winRateCode = calculateWinRate(
            playerSeasonStats.wins,
            playerSeasonStats.totalGames
        );

        // Reject malformed historical state before subtracting (including INT64_MIN).
        if (!playerSeasonStats.scoreReachedAt || *playerSeasonStats.scoreReachedAt < seasonStat.startTime)
            throw std::runtime_error("Invalid ranking reached time");
        std::int64_t elapsedSeconds =
            playerSeasonStats.scoreReachedAt.value()
            - seasonStat.startTime;

        if (elapsedSeconds < 0 || elapsedSeconds > TimeRules::MaxRankingElapsedSeconds)
        {
            throw std::runtime_error("Invalid ranking elapsed time");
        }

        event.encodedScore = encodeRankingScore(
            playerSeasonStats.score,
            winRateCode,
            static_cast<int>(elapsedSeconds)
        );

        if (event.encodedScore < 0)
            throw std::runtime_error("Invalid ranking encoding");

        event.matchSequence = request.matchSequence;

        auto now = std::chrono::system_clock::now();

        event.createdAt =
            std::chrono::duration_cast<std::chrono::seconds>(
                now.time_since_epoch()
            ).count();

        event.nextRetryAt = event.createdAt;

        outboxRepository_.insertEvent(event);
        insertedEvent = true;

        // 10. 提交事务
        phase = "commit";
        guard.commit();
        notifyCommitted();

        response.status = SettlementStatus::Success;
        return response;

    }
    catch (...)
    {
        // Do not log what(): driver/free-form messages can contain endpoint,
        // account, SQL or application secrets. Phase and exception type are safe.
        const char* exceptionType = "non_standard_exception";
        try { throw; }
        catch (const std::exception& error) { exceptionType = typeid(error).name(); }
        catch (...) {}
        std::fprintf(stderr, "[settlement] matchId=%lld uid=%d transaction_state=%d phase=%s error_type=%s\n",
            static_cast<long long>(request.matchId), request.uid, static_cast<int>(transaction.state()), phase, exceptionType);
        if (insertingHistory && transaction.state() == TransactionState::RolledBack)
        {
            // Different request seasons lock different player rows. A concurrent
            // immutable history row can therefore win the shared primary key.
            // Only after a confirmed rollback/restoration is a fresh ordinary
            // read safe here: no failed-transaction snapshot or pending writes.
            try
            {
                const auto committed = matchSettlementRepository_.getSettlement(request.matchId, request.uid);
                if (committed)
                {
                    response.status = matchesRequest(*committed, request)
                        ? SettlementStatus::Success : SettlementStatus::RequestConflict;
                    std::fprintf(stderr, "[settlement] matchId=%lld uid=%d transaction_state=%d phase=history-recheck result=%s\n",
                        static_cast<long long>(request.matchId), request.uid, static_cast<int>(transaction.state()),
                        response.status == SettlementStatus::Success ? "Success" : "RequestConflict");
                    return response;
                }
            }
            catch (...) {} // Preserve DatabaseError if connection restoration/read failed.
        }
        // Committed means this call received COMMIT confirmation, even if
        // restoring the connection failed. CommitUnknown must never be Success.
        if (transaction.state() == TransactionState::Committed)
        {
            notifyCommitted();
            response.status = SettlementStatus::Success;
        }
        else
        {
            response.status = SettlementStatus::DatabaseError;
        }

        return response;
    }
}
