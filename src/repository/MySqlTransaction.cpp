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

void MySqlTransaction::begin(TransactionIsolation isolation)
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
        if (isolation == TransactionIsolation::ReadCommitted)
        {
            originalIsolation_ = serverIsolation();
            restoreIsolation_ = originalIsolation_ != sql::TRANSACTION_READ_COMMITTED;
            setIsolationChecked(sql::TRANSACTION_READ_COMMITTED);
        }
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
    restoreConnectionState();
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
    restoreConnectionState();
}

void MySqlTransaction::requireActive() const
{
    if (state_ != TransactionState::Active)
        throw std::logic_error("Transaction is not active");
}

void MySqlTransaction::restoreConnectionState()
{
    try
    {
        setAutoCommitChecked(true);
        if (restoreIsolation_)
        {
            setIsolationChecked(originalIsolation_);
            restoreIsolation_ = false;
        }
        db_.releaseTransaction();
    }
    catch (...)
    {
        // SQL COMMIT/ROLLBACK has already succeeded. Preserve its outcome.
        db_.invalidate();
        std::fputs(state_ == TransactionState::Committed
            ? "[transaction] commit confirmed; connection restore failed; connection invalidated\n"
            : "[transaction] rollback confirmed; connection restore failed; connection invalidated\n", stderr);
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

sql::enum_transaction_isolation MySqlTransaction::serverIsolation()
{
    std::unique_ptr<sql::Statement> stmt(db_.getConnection().createStatement());
    std::unique_ptr<sql::ResultSet> row(stmt->executeQuery("SELECT @@SESSION.transaction_isolation"));
    if (!row->next()) throw std::runtime_error("Cannot verify MySQL session isolation");
    const auto value = row->getString(1);
    if (value == "READ-UNCOMMITTED") return sql::TRANSACTION_READ_UNCOMMITTED;
    if (value == "READ-COMMITTED") return sql::TRANSACTION_READ_COMMITTED;
    if (value == "REPEATABLE-READ") return sql::TRANSACTION_REPEATABLE_READ;
    if (value == "SERIALIZABLE") return sql::TRANSACTION_SERIALIZABLE;
    throw std::runtime_error("Unsupported MySQL session isolation");
}

void MySqlTransaction::setIsolationChecked(sql::enum_transaction_isolation isolation)
{
    db_.getConnection().setTransactionIsolation(isolation);
    if (serverIsolation() != isolation)
        throw std::runtime_error("MySQL session isolation differs from requested state");
}
