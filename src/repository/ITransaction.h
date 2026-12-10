#pragma once

enum class TransactionState
{
    Idle,
    Active,
    Committed,
    RolledBack,
    CommitUnknown,
    Failed
};

enum class TransactionIsolation
{
    Default,
    ReadCommitted
};

class ITransaction
{
public:
    // Default preserves the caller's session isolation. An explicit override
    // must be restored after a confirmed end, or the connection discarded.
	virtual void begin(TransactionIsolation isolation = TransactionIsolation::Default) = 0;

	virtual void commit() = 0;

	virtual void rollback() = 0;

    // Outcome of this single-use transaction. Committed/RolledBack remain
    // authoritative even if restoring connection state subsequently throws.
    virtual TransactionState state() const noexcept = 0;

	virtual ~ITransaction() = default;
};
