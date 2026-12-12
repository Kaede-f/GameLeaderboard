#pragma once

#include "repository/IPlayerRepository.h"
#include "repository/ISeasonRepository.h"
#include "model/SettlementRequest.h"
#include "model/SettlementResponse.h"
#include "repository/ITransaction.h"
#include "repository/IMatchSettlementRepository.h"
#include "repository/TransactionGuard.h"
#include "repository/IOutboxRepository.h"

class SettlementService
{
public:
	explicit SettlementService(
		IPlayerRepository& repository,
		ISeasonRepository& seasonRepository,
		IMatchSettlementRepository& matchSettlementRepository,
		IOutboxRepository& outboxRepository);

    // Supply a fresh Idle transaction using the SAME connection as all four
    // repositories. A non-Idle transaction is rejected without touching it.
	SettlementResponse settle(
		const SettlementRequest& request,
		ITransaction& transaction);

private:
	IPlayerRepository& repository_;
	ISeasonRepository& seasonRepository_;
	IMatchSettlementRepository& matchSettlementRepository_;
	IOutboxRepository& outboxRepository_;
};
