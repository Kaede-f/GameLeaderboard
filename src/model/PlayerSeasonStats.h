#pragma once

#include <optional>
#include <cstdint>

struct PlayerSeasonStats
{
	int uid;
	int seasonId;
	int score;
	int wins;
	int totalGames;
	std::optional<std::int64_t> scoreReachedAt;
	int highestScore;
};