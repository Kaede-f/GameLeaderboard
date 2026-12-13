#pragma once

#include "model/Season.h"
#include <optional>

class ISeasonRepository
{
public:
    // Query by primary key, including Settling/Archived seasons. Missing => nullopt.
    // Invalid stored status/time range and database failures throw, not "not found".
    // Future creation paths must use TimeRules::validSeasonPeriod and the DB
    // CHECK: positive Unix start, positive duration <=364 days. No creation API yet.
    // This interface does not decide whether settlement is allowed.
    virtual std::optional<Season> getSeason(int seasonId) = 0;

    virtual ~ISeasonRepository() = default;
};
