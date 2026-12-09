#include "MySqlTransaction.h"

#include <cstdio>
#include <stdexcept>

MySqlTransaction::MySqlTransaction(MySqlConnection& db) : db_(db) {}

MySqlTransaction::~MySqlTransaction() noexcept
{
    // Guard normally performs rollback first. A naked abandoned transaction
    // must not leave a dirty connection available for later implicit commits.
    if (state_ == TransactionState::Active)
    {
        state_ = TransactionState::Failed;
        db_.invalidate();
        std::fputs("[transaction] active transaction abandoned; connection invalidated\n", stderr);
    }
}

void MySqlTransaction::begin()
{
    if (state_ != TransactionState::Idle)
        throw std::logic_error("Transaction is single-use; begin already called");
    db_.claimTransaction(); // A conflict must not disturb the existing owner.
    bool autoCommit;
    try
    {
        // Check both the driver's cached flag and the actual session. Direct
        // SQL may otherwise have disabled autocommit without updating the cache.
        autoCommit = db_.getConnection().getAutoCommit() && serverAutoCommit();
    }
    catch (...)
    {
        state_ = TransactionState::Failed;
        db_.invalidate();
        std::fputs("[transaction] initial connection state check failed; connection invalidated\n", stderr);
        throw;
    }
    if (!autoCommit)
    {
        db_.releaseTransaction();
        throw std::logic_error("Cannot adopt a connection with autocommit disabled");
    }
    try
    {
        setAutoCommitChecked(false);
        state_ = TransactionState::Active;
    }
    catch (...)
    {
        state_ = TransactionState::Failed;
        db_.invalidate();
        std::fputs("[transaction] begin failed; connection invalidated\n", stderr);
        throw;
    }
}

void MySqlTransaction::commit()
{
    requireActive();
    try
    {
        db_.getConnection().commit();
    }
    catch (...)
    {
        state_ = TransactionState::CommitUnknown;
        db_.invalidate();
        std::fputs("[transaction] commit failed; outcome unknown; connection invalidated\n", stderr);
        throw;
    }
    state_ = TransactionState::Committed;
    restoreAutoCommit();
}

void MySqlTransaction::rollback()
{
    requireActive();
    try
    {
        // Connector/C++ 9.7.0's Connection::rollback() ignores the native
        // return value. Statement::execute checks the server acknowledgment.
        std::unique_ptr<sql::Statement> stmt(db_.getConnection().createStatement());
        stmt->execute("ROLLBACK");
    }
    catch (...)
    {
        state_ = TransactionState::Failed;
        db_.invalidate();
        std::fputs("[transaction] rollback failed; autocommit NOT restored; connection invalidated\n", stderr);
        throw;
    }
    state_ = TransactionState::RolledBack;
    restoreAutoCommit();
}

void MySqlTransaction::requireActive() const
{
    if (state_ != TransactionState::Active)
        throw std::logic_error("Transaction is not active");
}

void MySqlTransaction::restoreAutoCommit()
{
    try
    {
        setAutoCommitChecked(true);
        db_.releaseTransaction();
    }
    catch (...)
    {
        // SQL COMMIT/ROLLBACK has already succeeded. Preserve its outcome.
        db_.invalidate();
        std::fputs(state_ == TransactionState::Committed
            ? "[transaction] commit confirmed; autocommit restore failed; connection invalidated\n"
            : "[transaction] rollback confirmed; autocommit restore failed; connection invalidated\n", stderr);
        throw;
    }
}

bool MySqlTransaction::serverAutoCommit()
{
    std::unique_ptr<sql::Statement> stmt(db_.getConnection().createStatement());
    std::unique_ptr<sql::ResultSet> result(stmt->executeQuery("SELECT @@SESSION.autocommit"));
    if (!result->next())
        throw std::runtime_error("Cannot verify MySQL session autocommit");
    return result->getBoolean(1);
}

void MySqlTransaction::setAutoCommitChecked(bool enabled)
{
    // Keep the driver's cached flag in sync, but never trust this void API
    // alone: 9.7.0 also ignores the native autocommit return value.
    db_.getConnection().setAutoCommit(enabled);
    if (serverAutoCommit() != enabled)
        throw std::runtime_error("MySQL session autocommit differs from requested state");
}
