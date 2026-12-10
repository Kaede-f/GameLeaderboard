#pragma once

#include <cstdint>

enum class SettlementStatus
{
	Success,
	InvalidRequest,
	PlayerNotFound,
	SeasonNotFound,
	SeasonArchived,
	UnexpectedSequence,
	DatabaseError,
    RequestConflict // Same (matchId,uid), but one of the five request fields differs.
};

struct SettlementResponse
{
	std::int64_t matchId;
	int uid;
	SettlementStatus status;
};
