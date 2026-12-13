#pragma once

#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <functional>
#include <memory>

#include "repository/IOutboxRepository.h"
#include "repository/ILeaderboardRepository.h"

class OutboxWorkerSession
{
public:
    virtual ~OutboxWorkerSession() = default;
    virtual IOutboxRepository& outbox() = 0;
    virtual ILeaderboardRepository& leaderboard() = 0;
};

struct OutboxWorkerOptions
{
    int batchSize = 100;
    std::chrono::milliseconds idleWait{500};
    std::chrono::milliseconds serviceBackoff{1000};
    std::chrono::milliseconds maxServiceBackoff{60000};
    int taskBackoffSeconds = 1;
    int maxTaskBackoffSeconds = 60;
    int maxFailureAttempts = 10; // Each deterministic task failure increments once.
};

class OutboxWorker
{
public:
    using SessionFactory = std::function<std::unique_ptr<OutboxWorkerSession>()>;
    // Retains the developer's borrowed-repository entry for fakes/custom adapters.
    // No connection replacement is possible here: service errors stop this mode.
    OutboxWorker(IOutboxRepository& outboxRepository, ILeaderboardRepository& leaderboardRepository,
                 OutboxWorkerOptions options = {});
    // Production: create AND destroy each exclusive session on the worker thread.
    explicit OutboxWorker(SessionFactory factory, OutboxWorkerOptions options = {});

    void start();
    void stop();

    void notify();

    ~OutboxWorker() noexcept;
    bool isRunning() const noexcept { return running_.load(); }
    static std::int64_t backoff(int failures, std::int64_t base, std::int64_t maximum);

    // External control thread serializes start/stop/destruction; never self-join.
    OutboxWorker(const OutboxWorker&) = delete;
    OutboxWorker& operator=(const OutboxWorker&) = delete;
    OutboxWorker(OutboxWorker&&) = delete;
    OutboxWorker& operator=(OutboxWorker&&) = delete;

private:
    void processEvent(const OutboxEvent& event);
    void run();
    void validateOptions() const;
    void recordTaskFailure(const OutboxEvent& event, const std::string& code);
    void log(const char* category, int retry, std::int64_t delay, const char* code = "") const noexcept;


    IOutboxRepository* outboxRepository_ = nullptr;
    ILeaderboardRepository* leaderboardRepository_ = nullptr;
    SessionFactory factory_;
    std::unique_ptr<OutboxWorkerSession> session_;
    OutboxWorkerOptions options_;
    const char* phase_ = "idle";
    OutboxEvent current_{}; // Only primitive identity fields are copied for logs.

    std::atomic<bool> running_{ false };
    std::thread worker_;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool notified_{ false };
};
