#pragma once

#include "ITransaction.h"

class TransactionGuard
{
public:
    // The transaction must outlive this guard; do not reuse it inside the scope.
	explicit TransactionGuard(ITransaction& transaction,
                              TransactionIsolation isolation = TransactionIsolation::Default);

	void commit();
    bool isCommitted() const noexcept
    {
        return committed_ || transaction_.state() == TransactionState::Committed;
    }

	~TransactionGuard() noexcept;

	TransactionGuard(const TransactionGuard&) = delete;

	TransactionGuard& operator=(const TransactionGuard&) = delete;
    TransactionGuard(TransactionGuard&&) = delete;
    TransactionGuard& operator=(TransactionGuard&&) = delete;

private:
	ITransaction& transaction_;
	bool committed_ = false;
};
