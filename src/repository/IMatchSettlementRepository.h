#pragma once

#include "model/MatchSettlement.h"
#include <optional>

class IMatchSettlementRepository
{
public:
    // Query by the complete primary key. Missing => nullopt; database failures throw.
    virtual std::optional<MatchSettlement> getSettlement(std::int64_t matchId, int uid) = 0;

    // Current/locking read by the same complete primary key. Use within an
    // active transaction, AFTER locking the player, on the SAME connection.
    // Commit/rollback releases locks. Missing => nullopt; database errors throw.
    virtual std::optional<MatchSettlement> getSettlementForUpdate(std::int64_t matchId, int uid) = 0;

    // Append one immutable history row. Constraint/database failures propagate;
    // an unexpected affected-row count throws. The caller owns the transaction.
    virtual void insertSettlement(const MatchSettlement& settlement) = 0;

    virtual ~IMatchSettlementRepository() = default;
};
