#include "service/OutboxWorker.h"
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>
#include <mutex>
#include <cstdio>
#include <limits>
#include "cache/RedisConnection.h"
#include "service/RankingEncoder.h"
#include <mysql/jdbc.h>

namespace
{
std::int64_t nowSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
}

OutboxWorker::OutboxWorker(
    IOutboxRepository& outboxRepository,
    ILeaderboardRepository& leaderboardRepository,
    OutboxWorkerOptions options
)
    : outboxRepository_(&outboxRepository),
    leaderboardRepository_(&leaderboardRepository), options_(options)
{
    validateOptions();
}

OutboxWorker::OutboxWorker(SessionFactory factory, OutboxWorkerOptions options)
    : factory_(std::move(factory)), options_(options)
{
    if (!factory_) throw std::invalid_argument("Worker session factory is required");
    validateOptions();
}

void OutboxWorker::validateOptions() const
{
    if (options_.batchSize <= 0 || options_.idleWait.count() <= 0 || options_.serviceBackoff.count() <= 0 ||
        options_.maxServiceBackoff < options_.serviceBackoff || options_.taskBackoffSeconds <= 0 ||
        options_.maxTaskBackoffSeconds < options_.taskBackoffSeconds || options_.maxFailureAttempts <= 0 ||
        options_.maxServiceBackoff > std::chrono::hours(24) || options_.idleWait > std::chrono::hours(24))
        throw std::invalid_argument("Invalid Outbox Worker options");
}

std::int64_t OutboxWorker::backoff(int failures, std::int64_t base, std::int64_t maximum)
{
    if (failures <= 0 || base <= 0 || maximum < base) throw std::invalid_argument("Invalid backoff");
    auto value = base;
    while (--failures > 0 && value < maximum)
    {
        if (value > maximum - value) return maximum;
        value += value;
    }
    return value;
}

void OutboxWorker::log(const char* category, int retry, std::int64_t delay, const char* code) const noexcept
{
    std::fprintf(stderr, "[outbox-worker] id=%lld season=%d uid=%d version=%d phase=%s category=%s retry=%d delay_ms=%lld code=%s\n",
        static_cast<long long>(current_.id), current_.seasonId, current_.uid, current_.matchSequence,
        phase_, category, retry, static_cast<long long>(delay), code);
}

void OutboxWorker::recordTaskFailure(const OutboxEvent& event, const std::string& code)
{
    phase_ = "failure-write";
    if (event.retryCount < 0)
        throw std::runtime_error("Unrepresentable failure count");
    const auto attempts = event.retryCount >= options_.maxFailureAttempts ? event.retryCount : event.retryCount + 1;
    const auto delay = backoff(attempts, options_.taskBackoffSeconds, options_.maxTaskBackoffSeconds);
    const auto wall = std::chrono::system_clock::now();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(wall.time_since_epoch()).count();
    const auto nextSecond = std::chrono::ceil<std::chrono::seconds>(wall.time_since_epoch()).count();
    if (now <= 0 || nextSecond > (std::numeric_limits<std::int64_t>::max)() - delay)
        throw std::runtime_error("Invalid retry clock");
    if (!outboxRepository_->recordFailure(event.id, event.retryCount, nextSecond + delay, now,
                                          options_.maxFailureAttempts, code))
    {
        log("state-mismatch", event.retryCount, 0, "FAILURE_COUNT_MISMATCH");
        throw std::runtime_error("Outbox failure record state mismatch");
    }
    log(attempts >= options_.maxFailureAttempts ? "FAILED" : "task-retry", attempts, delay * 1000, code.c_str());
}

void OutboxWorker::processEvent(const OutboxEvent& event)
{
    if (event.retryCount >= options_.maxFailureAttempts)
    { recordTaskFailure(event, "RETRY_LIMIT_REACHED"); return; }
    // Preserve developer ordering: project first, confirm in MySQL second.
    phase_ = "projection";
    try
    {
        auto result = leaderboardRepository_->updateRanking(
            event.seasonId,
            event.uid,
            event.encodedScore,
            event.matchSequence
        );
        if (result != ProjectionResult::Applied && result != ProjectionResult::Ignored)
            throw std::runtime_error("Unexpected projection result");
    }
    catch (const std::invalid_argument&)
    { recordTaskFailure(event, "INVALID_EVENT"); return; }
    catch (const RedisCommandError& error)
    {
        if (error.code() != "GL_TASK_ARGUMENT" && error.code() != "GL_TASK_VERSION") throw;
        recordTaskFailure(event, error.code());
        return;
    }
    phase_ = "complete";
    if (!outboxRepository_->markCompleted(event.id, nowSeconds()))
    {
        log("state-mismatch", event.retryCount, 0, "MARK_COMPLETED_FALSE");
        throw std::runtime_error("Failed to mark event as completed");
    }
}

void OutboxWorker::run()
{
    int serviceFailures = 0;
    // 1. 是否正在运行
    while (running_)
    {
        try
        {
            current_ = {};
            if (factory_ && !session_)
            {
                phase_ = "connect";
                session_ = factory_();
                if (!session_) throw std::runtime_error("Empty worker session");
                outboxRepository_ = &session_->outbox();
                leaderboardRepository_ = &session_->leaderboard();
            }
            // 2. 批量查询可执行任务
            auto now = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()
            ).count();

            phase_ = "query";
            auto events = outboxRepository_->getPendingEvents(now, options_.batchSize);

            // 3. 有任务则逐条处理
            if (!events.empty())
            {
                for (const auto& event : events)
                {
                    if (!running_.load()) return;
                    current_.id = event.id; current_.seasonId = event.seasonId;
                    current_.uid = event.uid; current_.matchSequence = event.matchSequence;
                    current_.retryCount = event.retryCount;
                    processEvent(event);
                    serviceFailures = 0;
                }
            }
            else
            {
                serviceFailures = 0;
                // 1. 获取互斥锁
                std::unique_lock<std::mutex> lock(mutex_);

                // 2. 调用 wait_for()，等待通知、停止指令或超时
                cv_.wait_for(
                    lock,
                    options_.idleWait,
                    [this]() {
                        return notified_ || !running_.load();
                    });

                // 3. 等待结束后，将 notified_ 恢复为 false
                notified_ = false;

                // 4. 离开 else 作用域，自动释放锁
            }
        }
        catch (...)
        {
            if (serviceFailures < (std::numeric_limits<int>::max)()) ++serviceFailures;
            const auto delay = backoff(serviceFailures, options_.serviceBackoff.count(),
                                       options_.maxServiceBackoff.count());
            try { throw; }
            catch (const RedisCommandError& error) { log("redis-command-service", serviceFailures, delay, error.code().c_str()); }
            catch (const RedisConnectionError&) { log("redis-transport", serviceFailures, delay); }
            catch (const sql::SQLException& error)
            {
                char code[32]; std::snprintf(code, sizeof(code), "%d", error.getErrorCode());
                log("mysql-service", serviceFailures, delay, code);
            }
            catch (...) { log("service", serviceFailures, delay); }
            // Discard the batch and BOTH connections after uncertain operations.
            // Never replay markCompleted/recordFailure blindly on the old session.
            if (!factory_) { running_.store(false); return; }
            session_.reset(); outboxRepository_ = nullptr; leaderboardRepository_ = nullptr;
            std::unique_lock<std::mutex> lock(mutex_);
            // Notifications cannot shorten outage backoff; only stop can.
            cv_.wait_for(lock, std::chrono::milliseconds(delay), [this] { return !running_.load(); });
        }
    }
}

void OutboxWorker::start()
{
    if (worker_.joinable()) return;

    running_.store(true);

    try
    {
        worker_ = std::thread([this] {
            try { run(); }
            catch (...) { log("thread-boundary", 0, 0); }
            session_.reset(); // All production resources die on their owning thread.
            if (factory_) { outboxRepository_ = nullptr; leaderboardRepository_ = nullptr; }
            running_.store(false);
        });
    }
    catch (...)
    {
        running_.store(false);
        throw;
    }
}

void OutboxWorker::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_.store(false);
    }
    cv_.notify_all();
    // External-control serialization contract; do not call from worker callbacks.
    if (worker_.joinable()) worker_.join();
}

void OutboxWorker::notify()
{
    // 1. 获取 mutex_ 的锁
    std::unique_lock<std::mutex> lock(mutex_);

    // 2. 将 notified_ 设置为 true
    notified_ = true;

    // 3. 释放锁
    lock.unlock();

    // 4. 调用 cv_.notify_one() 唤醒 Worker
    cv_.notify_one();
}

OutboxWorker::~OutboxWorker() noexcept
{
    stop();
}
