#pragma once

#include "MySqlConnection.h"
#include "IMatchSettlementRepository.h"

class MySqlMatchSettlementRepository : public IMatchSettlementRepository
{
public:
    // The supplied connection must outlive this repository. No connection or
    // transaction is created/committed/rolled back by this repository.
    explicit MySqlMatchSettlementRepository(MySqlConnection& db);

    std::optional<MatchSettlement> getSettlement(std::int64_t matchId, int uid) override;
    std::optional<MatchSettlement> getSettlementForUpdate(std::int64_t matchId, int uid) override;
    void insertSettlement(const MatchSettlement& settlement) override;

private:
    MySqlConnection& db_;
};
