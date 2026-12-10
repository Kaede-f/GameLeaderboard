#include <cstdio>
#include <exception>
#include <stdexcept>
#include "TransactionGuard.h"

TransactionGuard::TransactionGuard(ITransaction& transaction, TransactionIsolation isolation) : transaction_(transaction)
{
	transaction_.begin(isolation);
}

void TransactionGuard::commit()
{
    if (committed_ || transaction_.state() != TransactionState::Active)
        throw std::logic_error("Transaction guard has no active transaction to commit");
    try
    {
        transaction_.commit();
        committed_ = true;
    }
    catch (...)
    {
        // A COMMIT acknowledgment followed by connection-restoration failure
        // is a confirmed commit, not an instruction to roll back or retry.
        committed_ = transaction_.state() == TransactionState::Committed;
        throw;
    }
}

TransactionGuard::~TransactionGuard() noexcept
{
	if (!committed_ && transaction_.state() == TransactionState::Active)
	{
		try
		{
			transaction_.rollback();
		}
        catch (const std::exception&)
        {
            // Fixed diagnostics avoid leaking credentials/SQL and cannot throw
            // even when iostream exception flags have been enabled by a caller.
            std::fputs("[transaction] guard rollback threw std::exception; cleanup failed\n", stderr);
        }
		catch (...)
		{
            std::fputs("[transaction] guard rollback threw unknown exception; cleanup failed\n", stderr);
		}
	}
}
