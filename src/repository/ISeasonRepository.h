#pragma once

#include "model/Season.h"
#include <optional>

class ISeasonRepository
{
public:
    // Query by primary key, including Settling/Archived seasons. Missing => nullopt.
    // Invalid stored status and database failures throw; neither means "not found".
    // This interface does not decide whether settlement is allowed.
    virtual std::optional<Season> getSeason(int seasonId) = 0;

    virtual ~ISeasonRepository() = default;
};
