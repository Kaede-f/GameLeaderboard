#pragma once

#include <cstdint>

struct SettlementRequest
{
	std::int64_t matchId;
	int uid;
	int seasonId;
	int matchSequence;
	bool isWin;
	// Trusted Unix seconds. New matches last (0,24h]; ownership uses startTime.
	// Existing successful history is replayed before applying the new upper limit.
	std::int64_t startTime;
	std::int64_t endTime;
};
