#pragma once
#include "service/OutboxWorker.h"
#include "cache/RedisConnection.h"
#include <mysql/jdbc.h>
#include <algorithm>
#include <map>

namespace worker_test
{
enum class Fault { Task, Version, KeyType, Oom, Permission, Transport };
struct State
{
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<OutboxEvent> rows;
    std::map<std::int64_t, std::vector<Fault>> faults;
    std::vector<std::int64_t> projected;
    std::function<void()> queryHook, projectionHook;
    int queries = 0, completions = 0, failureWrites = 0, sessions = 0, destroyed = 0;
    int lastLimit = 0, queryFailures = 0;
    bool ignored = false, completeFalse = false, ackBefore = false, ackAfter = false, failureAckLost = false;
    bool wrongThread = false;
    std::thread::id controller = std::this_thread::get_id();
    template<class Predicate> bool wait(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(3))
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, predicate);
    }
};

class Outbox final : public IOutboxRepository
{
public:
    explicit Outbox(State& state) : s(state) {}
    void insertEvent(const OutboxEvent&) override { throw std::logic_error("Unexpected insert"); }
    std::vector<OutboxEvent> getPendingEvents(std::int64_t now, int limit) override
    {
        std::function<void()> hook;
        std::vector<OutboxEvent> result;
        {
            std::lock_guard lock(s.mutex);
            ++s.queries; s.lastLimit = limit;
            s.cv.notify_all();
            if (s.queryFailures > 0) { --s.queryFailures; throw sql::SQLException("injected", "08006", 2006); }
            for (const auto& row : s.rows)
                if (row.status == OutboxStatus::Pending && row.nextRetryAt <= now) result.push_back(row);
            std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
                return a.nextRetryAt < b.nextRetryAt || (a.nextRetryAt == b.nextRetryAt && a.id < b.id);
            });
            if (result.size() > static_cast<std::size_t>(limit)) result.resize(limit);
            hook = std::move(s.queryHook);
        }
        if (hook) hook();
        return result;
    }
    bool markCompleted(std::int64_t id, std::int64_t time) override
    {
        std::lock_guard lock(s.mutex);
        if (s.completeFalse) { s.completeFalse = false; return false; }
        if (s.ackBefore) { s.ackBefore = false; throw sql::SQLException("injected", "08006", 2013); }
        for (auto& row : s.rows)
            if (row.id == id && row.status == OutboxStatus::Pending)
            {
                row.status = OutboxStatus::Completed; row.completedAt = time; ++s.completions;
                s.cv.notify_all();
                if (s.ackAfter) { s.ackAfter = false; throw sql::SQLException("injected", "08006", 2013); }
                return true;
            }
        return false;
    }
    bool scheduleRetry(std::int64_t, std::int64_t) override { throw std::logic_error("Use guarded failure update"); }
    bool recordFailure(std::int64_t id, int expected, std::int64_t next,
                       std::int64_t time, int maximum, const std::string& code) override
    {
        std::lock_guard lock(s.mutex);
        for (auto& row : s.rows)
            if (row.id == id && row.status == OutboxStatus::Pending && row.retryCount == expected)
            {
                if (row.retryCount < maximum) ++row.retryCount;
                ++s.failureWrites;
                row.nextRetryAt = next; row.lastErrorCode = code;
                if (row.retryCount >= maximum) { row.status = OutboxStatus::Failed; row.failedAt = time; }
                s.cv.notify_all();
                if (s.failureAckLost) { s.failureAckLost = false; throw sql::SQLException("injected", "08006", 2013); }
                return true;
            }
        return false;
    }
private:
    State& s;
};

class Ranking final : public ILeaderboardRepository
{
public:
    explicit Ranking(State& state) : s(state) {}
    ProjectionResult updateRanking(int, int, std::int64_t, int version) override
    {
        std::function<void()> hook;
        std::optional<Fault> fault;
        bool ignored;
        {
            std::lock_guard lock(s.mutex);
            s.projected.push_back(version);
            auto& plan = s.faults[version];
            if (!plan.empty()) { fault = plan.front(); plan.erase(plan.begin()); }
            hook = s.projectionHook;
            ignored = s.ignored;
            s.cv.notify_all();
        }
        if (hook) hook();
        if (fault)
            switch (*fault)
            {
            case Fault::Task: throw std::invalid_argument("Injected invalid event");
            case Fault::Version: throw RedisCommandError("injected", "GL_TASK_VERSION");
            case Fault::KeyType: throw RedisCommandError("injected", "GL_SERVICE_KEY_TYPE");
            case Fault::Oom: throw RedisCommandError("injected", "OOM");
            case Fault::Permission: throw RedisCommandError("injected", "NOPERM");
            case Fault::Transport: throw RedisConnectionError("injected");
            }
        return ignored ? ProjectionResult::Ignored : ProjectionResult::Applied;
    }
private:
    State& s;
};

class Session final : public OutboxWorkerSession
{
public:
    explicit Session(State& state) : s(state), owner(std::this_thread::get_id()), o(state), r(state)
    {
        std::lock_guard lock(s.mutex);
        ++s.sessions;
        s.wrongThread |= owner == s.controller;
        s.cv.notify_all();
    }
    ~Session() override
    {
        std::lock_guard lock(s.mutex);
        ++s.destroyed;
        s.wrongThread |= owner != std::this_thread::get_id();
        s.cv.notify_all();
    }
    IOutboxRepository& outbox() override { return o; }
    ILeaderboardRepository& leaderboard() override { return r; }
private:
    State& s;
    std::thread::id owner;
    Outbox o;
    Ranking r;
};

inline OutboxWorker::SessionFactory factory(State& state)
{ return [&state] { return std::make_unique<Session>(state); }; }

inline OutboxEvent event(int id)
{
    OutboxEvent row;
    row.id = id; row.uid = 100000001; row.seasonId = 1; row.matchSequence = id;
    row.encodedScore = 31536000; row.createdAt = row.nextRetryAt = 1;
    return row;
}
} // namespace worker_test
