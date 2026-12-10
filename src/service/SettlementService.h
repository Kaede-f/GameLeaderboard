#pragma once

#include "repository/IPlayerRepository.h"
#include "repository/ISeasonRepository.h"
#include "model/SettlementRequest.h"
#include "model/SettlementResponse.h"
#include "repository/ITransaction.h"
#include "repository/IMatchSettlementRepository.h"
#include "repository/TransactionGuard.h"

class SettlementService
{
public:
	explicit SettlementService(
		IPlayerRepository& repository,
		ISeasonRepository& seasonRepository,
		IMatchSettlementRepository& matchSettlementRepository);

    // Supply a fresh Idle transaction using the SAME connection as all three
    // repositories. A non-Idle transaction is rejected without touching it.
	SettlementResponse settle(
		const SettlementRequest& request,
		ITransaction& transaction);

private:
	IPlayerRepository& repository_;
	ISeasonRepository& seasonRepository_;
	IMatchSettlementRepository& matchSettlementRepository_;
};
