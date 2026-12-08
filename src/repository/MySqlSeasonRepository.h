#pragma once

#include "ISeasonRepository.h"
#include "MySqlConnection.h"

class MySqlSeasonRepository : public ISeasonRepository
{
public:
    // db must outlive this repository. Uses the caller's existing connection.
    explicit MySqlSeasonRepository(MySqlConnection& db);

    // Unknown keys (including non-positive IDs) return nullopt.
    // Unknown persisted status throws std::runtime_error; sql::SQLException propagates.
    std::optional<Season> getSeason(int seasonId) override;

private:
    MySqlConnection& db_;
};
