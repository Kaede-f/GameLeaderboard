#include "support/FakeOutboxWorker.h"
#include "support/SettlementTestSupport.h"
#include <future>
#include <limits>
#include <type_traits>

using namespace worker_test;
using settlement_test::require;
static_assert(!std::is_copy_constructible_v<OutboxWorker>);
static_assert(!std::is_move_constructible_v<OutboxWorker>);
static_assert(std::is_nothrow_destructible_v<OutboxWorker>);

int main()
{
    settlement_test::Tests tests("WORKER_UNIT_SUMMARY");
    OutboxWorkerOptions fast;
    fast.idleWait = std::chrono::seconds(10);
    fast.serviceBackoff = std::chrono::milliseconds(150);
    fast.maxServiceBackoff = std::chrono::milliseconds(300);
    tests.run("backoff/default-and-saturation-no-overflow", [&] {
        require(OutboxWorker::backoff(1, 1, 60) == 1 && OutboxWorker::backoff(6, 1, 60) == 32 &&
            OutboxWorker::backoff(7, 1, 60) == 60 && OutboxWorker::backoff((std::numeric_limits<int>::max)(), 1,
            (std::numeric_limits<std::int64_t>::max)()) == (std::numeric_limits<std::int64_t>::max)(), "Bad backoff");
    });
    tests.run("lifecycle/repeated-start-stop-restart-and-owning-thread", [&] {
        State s;
        OutboxWorker w(factory(s), fast);
        w.start(); w.start();
        require(s.wait([&] { return s.queries >= 1; }), "No first query");
        w.stop(); w.stop();
        w.start();
        require(s.wait([&] { return s.sessions == 2; }), "Restart did not recreate session");
        w.stop();
        require(!w.isRunning() && s.destroyed == 2 && !s.wrongThread, "Bad lifecycle/ownership");
    });
    tests.run("lifecycle/destructor-wakes-idle-and-joins", [&] {
        State s;
        const auto started = std::chrono::steady_clock::now();
        { OutboxWorker w(factory(s), fast); w.start(); require(s.wait([&] { return s.queries > 0; }), "No query"); }
        require(s.destroyed == 1 && std::chrono::steady_clock::now() - started < std::chrono::seconds(2), "Destructor blocked idle timeout");
    });
    tests.run("batch/continuous-drain-serial-and-configured-limit", [&] {
        State s;
        for (int i = 1; i <= 7; ++i) s.rows.push_back(event(i));
        auto options = fast; options.batchSize = 3;
        OutboxWorker w(factory(s), options); w.start();
        require(s.wait([&] { return s.completions == 7; }), "Batch drain stalled");
        w.stop();
        require(s.lastLimit == 3 && s.projected == std::vector<std::int64_t>{1,2,3,4,5,6,7}, "Nonserial batch");
    });
    tests.run("notify/wakeup-instead-of-ten-second-idle", [&] {
        State s; OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.queries >= 1; }), "No idle query");
        { std::lock_guard lock(s.mutex); s.rows.push_back(event(1)); }
        w.notify();
        require(s.wait([&] { return s.completions == 1; }), "Notification lost"); w.stop();
    });
    tests.run("notify/received-before-wait-is-sticky", [&] {
        State s; OutboxWorker w(factory(s), fast);
        s.queryHook = [&] { w.notify(); };
        w.start(); require(s.wait([&] { return s.queries >= 2; }), "Pre-wait notification lost"); w.stop();
    });
    for (bool ignored : {false, true}) tests.run(ignored ? "projection/Ignored-confirms" : "projection/Applied-confirms", [&] {
        State s; s.ignored = ignored; s.rows.push_back(event(1));
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.completions == 1; }), "Projection did not confirm"); w.stop();
        require(s.failureWrites == 0 && s.rows[0].status == OutboxStatus::Completed, "Unexpected retry");
    });
    tests.run("stop/completes-current-event-not-full-batch", [&] {
        State s; s.rows = {event(1), event(2)};
        std::mutex mutex; std::condition_variable cv; bool entered = false, released = false;
        s.projectionHook = [&] { std::unique_lock lock(mutex); entered = true; cv.notify_all(); cv.wait(lock, [&] { return released; }); };
        OutboxWorker w(factory(s), fast); w.start();
        bool began;
        { std::unique_lock lock(mutex); began = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered; }); }
        auto stopped = std::async(std::launch::async, [&] { w.stop(); });
        const bool waitsForCurrent = stopped.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout;
        { std::lock_guard lock(mutex); released = true; } cv.notify_all();
        stopped.get();
        require(began && waitsForCurrent && s.completions == 1 && s.projected.size() == 1, "Stop abandoned current task/processed rest");
    });
    for (const auto fault : {Fault::Transport, Fault::KeyType, Fault::Oom, Fault::Permission})
        tests.run("service/recover-without-task-retry/" + std::to_string(static_cast<int>(fault)), [&] {
            State s; s.rows = {event(1), event(2)}; s.faults[1] = {fault};
            OutboxWorker w(factory(s), fast); w.start();
            require(s.wait([&] { return s.completions == 2; }), "Service did not recover"); w.stop();
            require(s.sessions == 2 && s.failureWrites == 0 && s.rows[0].retryCount == 0 &&
                s.projected == std::vector<std::int64_t>{1,1,2}, "Outage consumed retries or continued failed batch");
        });
    tests.run("service/query-failure-caught-and-recreated", [&] {
        State s; s.queryFailures = 1; s.rows.push_back(event(1));
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.completions == 1; }), "Query failure escaped"); w.stop();
        require(s.sessions == 2 && s.failureWrites == 0, "Bad query recovery");
    });
    tests.run("service/connect-failure-thread-boundary-retries", [&] {
        State s; int calls = 0;
        OutboxWorker w([&]() -> std::unique_ptr<OutboxWorkerSession> {
            if (++calls == 1) throw std::runtime_error("Injected connect failure");
            return std::make_unique<Session>(s);
        }, fast);
        w.start(); require(s.wait([&] { return s.queries > 0; }), "Connect failure terminated thread"); w.stop();
        require(calls == 2, "No connect recovery");
    });
    tests.run("service/notify-cannot-bypass-backoff-stop-can", [&] {
        State s; s.queryFailures = 100;
        auto options = fast; options.serviceBackoff = options.maxServiceBackoff = std::chrono::seconds(5);
        OutboxWorker w(factory(s), options); w.start();
        require(s.wait([&] { return s.queries == 1; }), "No outage observed");
        for (int i = 0; i < 10; ++i) w.notify();
        const bool bypassed = s.wait([&] { return s.sessions > 1; }, std::chrono::milliseconds(100));
        const auto stopping = std::chrono::steady_clock::now(); w.stop();
        require(!bypassed && std::chrono::steady_clock::now() - stopping < std::chrono::seconds(1), "Backoff bypassed/not stoppable");
    });
    tests.run("task/nonblocking-persistent-retry-continues-other-task", [&] {
        State s; s.rows = {event(1), event(2)}; s.faults[1] = {Fault::Task};
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.completions == 1; }), "Poison event blocked healthy task"); w.stop();
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        require(s.failureWrites == 1 && s.rows[0].retryCount == 1 && s.rows[0].status == OutboxStatus::Pending &&
            s.rows[0].nextRetryAt >= now && s.rows[1].status == OutboxStatus::Completed, "Bad persistent retry");
    });
    tests.run("task/retry-after-persisted-due-time-then-Failed", [&] {
        State s; s.rows = {event(1)}; s.faults[1] = {Fault::Task, Fault::Task};
        std::vector<std::chrono::steady_clock::time_point> attempts;
        s.projectionHook = [&] { attempts.push_back(std::chrono::steady_clock::now()); };
        auto options = fast; options.maxFailureAttempts = 2; options.idleWait = std::chrono::milliseconds(20);
        OutboxWorker w(factory(s), options); w.start();
        require(s.wait([&] { return s.rows[0].status == OutboxStatus::Failed; }, std::chrono::seconds(4)),
                "Due retry was not attempted");
        w.stop();
        require(attempts.size() == 2 && attempts[1] - attempts[0] >= std::chrono::seconds(1) &&
            s.rows[0].retryCount == 2 && s.failureWrites == 2 && s.completions == 0,
            "Retry bypassed due time or missed terminal count");
    });
    tests.run("task/tenth-failure-enters-Failed-and-retains-diagnostics", [&] {
        State s; s.rows = {event(1)}; s.rows[0].retryCount = 9; s.faults[1] = {Fault::Version};
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.failureWrites == 1; }), "Failure not persisted"); w.stop();
        require(s.rows[0].retryCount == 10 && s.rows[0].status == OutboxStatus::Failed && s.rows[0].failedAt &&
            s.rows[0].lastErrorCode == "GL_TASK_VERSION" && s.completions == 0, "Failed state missing");
    });
    tests.run("task/legacy-exhausted-count-no-new-projection-or-overflow", [&] {
        State s; s.rows = {event(1)}; s.rows[0].retryCount = (std::numeric_limits<int>::max)();
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.failureWrites == 1; }), "Exhausted legacy row not terminalized"); w.stop();
        require(s.projected.empty() && s.rows[0].retryCount == (std::numeric_limits<int>::max)() &&
            s.rows[0].status == OutboxStatus::Failed && s.rows[0].lastErrorCode == "RETRY_LIMIT_REACHED", "Limit overflow/reprojection");
    });
    for (int mode : {0,1,2}) tests.run("mysql/confirmation-failure-or-false/" + std::to_string(mode), [&] {
        State s; s.rows = {event(1)};
        s.ackBefore = mode == 0; s.ackAfter = mode == 1; s.completeFalse = mode == 2;
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.sessions >= 2 && s.completions == 1; }), "Confirmation recovery failed"); w.stop();
        require(s.failureWrites == 0 && s.rows[0].retryCount == 0 && s.completions == 1 &&
            s.projected.size() == (mode == 1 ? 1 : 2), "Confirmation failure consumed task retries/double-confirmed");
    });
    tests.run("mysql/unknown-failure-write-requeries-not-double-increment", [&] {
        State s; s.rows = {event(1)}; s.faults[1] = {Fault::Task}; s.failureAckLost = true;
        OutboxWorker w(factory(s), fast); w.start();
        require(s.wait([&] { return s.sessions >= 2 && s.queries >= 2; }), "No requery after uncertain retry write"); w.stop();
        require(s.failureWrites == 1 && s.rows[0].retryCount == 1, "Unknown write blindly incremented twice");
    });
    return tests.finish();
}
