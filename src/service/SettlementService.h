#pragma once

#include "repository/IPlayerRepository.h"
#include "repository/ISeasonRepository.h"
#include "model/SettlementRequest.h"
#include "model/SettlementResponse.h"

class SettlementService
{
public:
	explicit SettlementService(IPlayerRepository& repository, ISeasonRepository& seasonRepository);

	SettlementResponse settle(const SettlementRequest& request);

private:
	IPlayerRepository& repository_;
	ISeasonRepository& seasonRepository_;
};
