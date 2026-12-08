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
	DatabaseError
};

struct SettlementResponse
{
	std::int64_t matchId;
	int uid;
	SettlementStatus status;
};