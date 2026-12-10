#include "repository/TransactionGuard.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

static_assert(std::has_virtual_destructor_v<ITransaction>);
static_assert(!std::is_copy_constructible_v<TransactionGuard>);
static_assert(!std::is_copy_assignable_v<TransactionGuard>);
static_assert(!std::is_move_constructible_v<TransactionGuard>);
static_assert(!std::is_move_assignable_v<TransactionGuard>);
static_assert(std::is_nothrow_destructible_v<TransactionGuard>);

namespace
{
void require(bool value, const std::string& message)
{
    if (!value) throw std::runtime_error(message);
}

class FakeTransaction : public ITransaction
{
public:
    enum class CommitFailure { None, Active, Unknown, AfterCommit };
    TransactionState current = TransactionState::Idle;
    int begins = 0, commits = 0, rollbacks = 0;
    bool failBegin = false, failRollback = false, unknownRollbackException = false;
    CommitFailure failCommit = CommitFailure::None;
    std::vector<std::string> calls;

    void begin(TransactionIsolation = TransactionIsolation::Default) override
    {
        if (current != TransactionState::Idle) throw std::logic_error("already begun");
        ++begins;
        calls.push_back("begin");
        if (failBegin) { current = TransactionState::Failed; throw std::runtime_error("begin failed"); }
        current = TransactionState::Active;
    }
    void commit() override
    {
        require(current == TransactionState::Active, "inactive fake commit");
        ++commits;
        calls.push_back("commit");
        if (failCommit == CommitFailure::Active) throw std::runtime_error("commit not attempted");
        if (failCommit == CommitFailure::Unknown)
        {
            current = TransactionState::CommitUnknown;
            throw std::runtime_error("commit outcome unknown");
        }
        current = TransactionState::Committed;
        if (failCommit == CommitFailure::AfterCommit) throw std::runtime_error("restore failed after commit");
    }
    void rollback() override
    {
        require(current == TransactionState::Active, "inactive fake rollback");
        ++rollbacks;
        calls.push_back("rollback");
        if (failRollback || unknownRollbackException)
        {
            current = TransactionState::Failed;
            if (unknownRollbackException) throw 7;
            throw std::runtime_error("rollback failed");
        }
        current = TransactionState::RolledBack;
    }
    TransactionState state() const noexcept override { return current; }
};

template <class Exception, class F> void throws(F&& operation)
{
    bool caught = false;
    try { operation(); }
    catch (const Exception&) { caught = true; }
    require(caught, "Expected exception was not propagated");
}

class Tests
{
public:
    template <class F> void run(const std::string& name, F&& test)
    {
        ++total;
        try { test(); std::cout << "[PASS] " << name << '\n'; }
        catch (const std::exception& e) { ++failed; std::cerr << "[FAIL] " << name << ": " << e.what() << '\n'; }
        catch (...) { ++failed; std::cerr << "[FAIL] " << name << ": unexpected non-standard exception\n"; }
    }
    int finish() const
    {
        std::cout << "TRANSACTION_GUARD_SUMMARY total=" << total << " passed=" << total - failed
                  << " failed=" << failed << " skipped=0\n";
        return failed ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    int total = 0, failed = 0;
};
} // namespace

int main()
{
    Tests tests;
    tests.run("guard/begin-on-construction", [] {
        FakeTransaction tx;
        { TransactionGuard guard(tx); require(tx.begins == 1 && tx.state() == TransactionState::Active, "not begun"); }
        require(tx.rollbacks == 1, "cleanup missing");
    });
    tests.run("guard/confirmed-commit-no-rollback", [] {
        FakeTransaction tx;
        { TransactionGuard guard(tx); guard.commit(); require(guard.isCommitted(), "commit flag missing"); }
        require(tx.calls == std::vector<std::string>{"begin", "commit"}, "duplicate cleanup after commit");
    });
    tests.run("guard/scope-exit-rollback", [] {
        FakeTransaction tx;
        { TransactionGuard guard(tx); }
        require(tx.calls == std::vector<std::string>{"begin", "rollback"}, "wrong rollback lifecycle");
    });
    tests.run("guard/early-return-rollback", [] {
        FakeTransaction tx;
        const auto business = [&] { TransactionGuard guard(tx); return 42; };
        require(business() == 42 && tx.rollbacks == 1 && tx.commits == 0, "return leaked transaction");
    });
    tests.run("guard/business-exception-rollback", [] {
        FakeTransaction tx;
        throws<std::runtime_error>([&] { TransactionGuard guard(tx); throw std::runtime_error("business"); });
        require(tx.rollbacks == 1 && tx.commits == 0, "exception leaked transaction");
    });
    tests.run("guard/nonstandard-business-exception-rollback", [] {
        FakeTransaction tx;
        throws<int>([&] { TransactionGuard guard(tx); throw 9; });
        require(tx.rollbacks == 1, "nonstandard unwind failed");
    });
    tests.run("guard/begin-failure-no-destructor-cleanup", [] {
        FakeTransaction tx;
        tx.failBegin = true;
        throws<std::runtime_error>([&] { TransactionGuard guard(tx); });
        require(tx.rollbacks == 0 && tx.commits == 0, "unconstructed guard cleaned up");
    });
    tests.run("guard/commit-failure-still-active-rolls-back", [] {
        FakeTransaction tx;
        tx.failCommit = FakeTransaction::CommitFailure::Active;
        { TransactionGuard guard(tx); throws<std::runtime_error>([&] { guard.commit(); }); }
        require(tx.commits == 1 && tx.rollbacks == 1, "known active transaction was not rolled back");
    });
    tests.run("guard/unknown-commit-no-rollback-or-retry", [] {
        FakeTransaction tx;
        tx.failCommit = FakeTransaction::CommitFailure::Unknown;
        {
            TransactionGuard guard(tx);
            throws<std::runtime_error>([&] { guard.commit(); });
            require(!guard.isCommitted(), "unknown commit reported successful");
            throws<std::logic_error>([&] { guard.commit(); });
        }
        require(tx.commits == 1 && tx.rollbacks == 0, "unknown commit caused unsafe cleanup");
    });
    tests.run("guard/confirmed-commit-restore-failure", [] {
        FakeTransaction tx;
        tx.failCommit = FakeTransaction::CommitFailure::AfterCommit;
        {
            TransactionGuard guard(tx);
            throws<std::runtime_error>([&] { guard.commit(); });
            require(guard.isCommitted(), "confirmed commit lost on restoration error");
            throws<std::logic_error>([&] { guard.commit(); });
        }
        require(tx.commits == 1 && tx.rollbacks == 0, "confirmed commit rolled back");
    });
    tests.run("guard/destructor-standard-rollback-exception", [] {
        FakeTransaction tx;
        tx.failRollback = true;
        { TransactionGuard guard(tx); }
        require(tx.rollbacks == 1 && tx.state() == TransactionState::Failed, "failed cleanup repeated");
    });
    tests.run("guard/destructor-nonstandard-rollback-exception", [] {
        FakeTransaction tx;
        tx.unknownRollbackException = true;
        { TransactionGuard guard(tx); }
        require(tx.rollbacks == 1, "unknown cleanup exception escaped");
    });
    tests.run("guard/unwinding-preserves-original-exception", [] {
        FakeTransaction tx;
        tx.failRollback = true;
        bool original = false;
        try { TransactionGuard guard(tx); throw std::runtime_error("original-business-error"); }
        catch (const std::runtime_error& e) { original = std::string(e.what()) == "original-business-error"; }
        require(original && tx.rollbacks == 1, "destructor replaced business exception");
    });
    tests.run("guard/repeated-commit-rejected", [] {
        FakeTransaction tx;
        { TransactionGuard guard(tx); guard.commit(); throws<std::logic_error>([&] { guard.commit(); }); }
        require(tx.commits == 1 && tx.rollbacks == 0, "commit executed twice");
    });
    tests.run("guard/nested-guard-rejected-without-stealing-owner", [] {
        FakeTransaction tx;
        {
            TransactionGuard first(tx);
            throws<std::logic_error>([&] { TransactionGuard second(tx); });
            require(tx.state() == TransactionState::Active && tx.rollbacks == 0, "first guard disturbed");
            first.commit();
        }
        require(tx.begins == 1 && tx.commits == 1, "guard responsibility duplicated");
    });
    tests.run("guard/external-rollback-no-duplicate-cleanup", [] {
        FakeTransaction tx;
        { TransactionGuard guard(tx); tx.rollback(); throws<std::logic_error>([&] { guard.commit(); }); }
        require(tx.rollbacks == 1 && tx.commits == 0, "ended transaction reused");
    });
    tests.run("guard/external-commit-no-duplicate-cleanup", [] {
        FakeTransaction tx;
        { TransactionGuard guard(tx); tx.commit(); require(guard.isCommitted(), "external commit outcome missing"); }
        require(tx.commits == 1 && tx.rollbacks == 0, "external commit triggered rollback");
    });
    tests.run("guard/logging-survives-throwing-iostream", [] {
        FakeTransaction tx;
        tx.failRollback = true;
        const auto mask = std::cerr.exceptions();
        const auto state = std::cerr.rdstate();
        std::cerr.exceptions(std::ios::badbit);
        try { std::cerr.setstate(std::ios::badbit); } catch (const std::ios_base::failure&) {}
        { TransactionGuard guard(tx); }
        std::cerr.exceptions(std::ios::goodbit);
        std::cerr.clear(state);
        std::cerr.exceptions(mask);
        require(tx.rollbacks == 1, "logging failure interrupted destructor");
    });
    return tests.finish();
}
