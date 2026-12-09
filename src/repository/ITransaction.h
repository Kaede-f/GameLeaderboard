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

class ITransaction
{
public:
	virtual void begin() = 0;

	virtual void commit() = 0;

	virtual void rollback() = 0;

    // Outcome of this single-use transaction. Committed/RolledBack remain
    // authoritative even if restoring connection state subsequently throws.
    virtual TransactionState state() const noexcept = 0;

	virtual ~ITransaction() = default;
};
