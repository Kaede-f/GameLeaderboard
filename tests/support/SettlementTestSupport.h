#pragma once

#include "model/PlayerSeasonStats.h"
#include "model/SettlementResponse.h"

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace settlement_test
{
inline void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

inline const char *statusName(SettlementStatus status)
{
    switch (status)
    {
    case SettlementStatus::Success:
        return "Success";
    case SettlementStatus::InvalidRequest:
        return "InvalidRequest";
    case SettlementStatus::PlayerNotFound:
        return "PlayerNotFound";
    case SettlementStatus::SeasonNotFound:
        return "SeasonNotFound";
    case SettlementStatus::SeasonArchived:
        return "SeasonArchived";
    case SettlementStatus::UnexpectedSequence:
        return "UnexpectedSequence";
    case SettlementStatus::DatabaseError:
        return "DatabaseError";
    case SettlementStatus::RequestConflict:
        return "RequestConflict";
    }
    return "Unknown";
}

inline void responseIs(const SettlementResponse &actual, std::int64_t matchId, int uid,
                       SettlementStatus status)
{
    require(actual.matchId == matchId, "Response matchId differs from request");
    require(actual.uid == uid, "Response uid differs from request");
    require(actual.status == status, std::string("Response status expected=") + statusName(status) +
                                         " actual=" + statusName(actual.status));
}

inline std::string describe(const PlayerSeasonStats &row)
{
    std::ostringstream out;
    out << "{uid=" << row.uid << ",season=" << row.seasonId << ",score=" << row.score << ",wins=" << row.wins
        << ",games=" << row.totalGames << ",reached=";
    if (row.scoreReachedAt)
        out << *row.scoreReachedAt;
    else
        out << "NULL";
    out << ",highest=" << row.highestScore << '}';
    return out.str();
}

inline void statsEqual(const PlayerSeasonStats &actual, const PlayerSeasonStats &expected)
{
    require(actual.uid == expected.uid && actual.seasonId == expected.seasonId &&
                actual.score == expected.score && actual.wins == expected.wins &&
                actual.totalGames == expected.totalGames &&
                actual.scoreReachedAt == expected.scoreReachedAt &&
                actual.highestScore == expected.highestScore,
            "Stats expected=" + describe(expected) + " actual=" + describe(actual));
}

class Tests
{
  public:
    explicit Tests(std::string prefix, std::string secret = {})
        : prefix_(std::move(prefix)), secret_(std::move(secret))
    {
    }

    template <class F> bool run(const std::string &name, F &&body)
    {
        ++total_;
        try
        {
            body();
            std::cout << "[PASS] " << name << '\n';
            return true;
        }
        catch (const std::exception &e)
        {
            std::string message = e.what();
            if (!secret_.empty())
                for (std::size_t pos = 0; (pos = message.find(secret_, pos)) != std::string::npos; pos += 10)
                    message.replace(pos, secret_.size(), "<redacted>");
            std::cerr << "[FAIL] " << name << ": " << message << '\n';
        }
        ++failed_;
        return false;
    }

    int finish() const
    {
        std::cout << prefix_ << " total=" << total_ << " passed=" << total_ - failed_ << " failed=" << failed_
                  << " skipped=0\n";
        return failed_ == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

  private:
    std::string prefix_, secret_;
    int total_ = 0, failed_ = 0;
};
} // namespace settlement_test
