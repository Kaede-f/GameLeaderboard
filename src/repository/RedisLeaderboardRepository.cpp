#include "RedisLeaderboardRepository.h"
#include "service/RankingEncoder.h"

#include <string>
#include <stdexcept>

RedisLeaderboardRepository::RedisLeaderboardRepository(RedisConnection& connection, const std::string& keyPrefix)
    : connection_(connection), keyPrefix_(keyPrefix)
{
    if (keyPrefix_.empty() || keyPrefix_.find('\0') != std::string::npos)
        throw std::invalid_argument("Invalid leaderboard key prefix");
}


ProjectionResult RedisLeaderboardRepository::updateRanking(
    int seasonId,
    int uid,
    std::int64_t encodedScore,
    int matchSequence
)
{
    if (seasonId <= 0 || matchSequence <= 0)
    {
        throw std::invalid_argument("Invalid season or sequence");
    }

    const std::string member = encodeUid(uid);
    if (member.empty() || decodeRankingScore(encodedScore).score == -1)
    {
        throw std::invalid_argument("Invalid ranking data");
    }

    // 1. 根据 seasonId 拼接两个 Redis Key
    std::string key1 = keyPrefix_ + ":" + std::to_string(seasonId) + ":rank";
    std::string key2 = keyPrefix_ + ":" + std::to_string(seasonId) + ":version";

    // 2. 准备命令参数
    std::string score = std::to_string(encodedScore);
    std::string sequence = std::to_string(matchSequence);

    // 3. 定义 Lua 脚本
    static const std::string script = R"(
        -- Lua is atomic with respect to other clients, but errors do not roll
        -- back preceding writes. Validate predictable failures before ZADD.
        if #KEYS ~= 2 or #ARGV ~= 3 or KEYS[1] == KEYS[2] then
            return redis.error_reply('GL_TASK_ARGUMENT Invalid projection arguments')
        end
        local function positiveInt(value)
            if not string.match(value, '^[1-9]%d*$') or #value > 10 then
                return nil
            end
            local number = tonumber(value)
            if not number or number > 2147483647 then return nil end
            return number
        end
        local newVersion = positiveInt(ARGV[3])
        local encoded = tonumber(ARGV[2])
        if not string.match(ARGV[1], '^1%d%d%d%d%d%d%d%d$') or
           not newVersion or not string.match(ARGV[2], '^%d+$') or
           #ARGV[2] > 14 or not encoded or encoded > 35184372088831 or
           encoded % 1 ~= 0 then
            return redis.error_reply('GL_TASK_ARGUMENT Invalid projection fields')
        end
        if math.floor(encoded / 34359738368) > 735 or
           math.floor(encoded / 33554432) % 1024 > 1000 or
           encoded % 33554432 > 31536000 then
            return redis.error_reply('GL_TASK_ARGUMENT Invalid ranking encoding')
        end
        local rankType = redis.call('TYPE', KEYS[1]).ok
        local versionType = redis.call('TYPE', KEYS[2]).ok
        if (rankType ~= 'none' and rankType ~= 'zset') or
           (versionType ~= 'none' and versionType ~= 'hash') then
            return redis.error_reply('GL_SERVICE_KEY_TYPE Invalid projection key type')
        end
        local oldVersion = redis.call('HGET', KEYS[2], ARGV[1])
        if oldVersion then
            local currentVersion = positiveInt(oldVersion)
            if not currentVersion then
                return redis.error_reply('GL_TASK_VERSION Invalid stored projection version')
            end
            if currentVersion >= newVersion then return 0 end
        end

        redis.call('ZADD', KEYS[1], ARGV[2], ARGV[1])
        redis.call('HSET', KEYS[2], ARGV[1], ARGV[3])

        return 1
    )";

    // 4. 执行 EVAL 命令
    auto reply = connection_.execute({
        "EVAL",
        script,
        "2",
        key1,
        key2,
        member,
        score,
        sequence
        });

    // 5. 处理返回结果
    if (reply->type == REDIS_REPLY_INTEGER)
    {
        if (reply->integer == 1)
            return ProjectionResult::Applied;

        if (reply->integer == 0)
            return ProjectionResult::Ignored;
    }

    throw std::runtime_error("Unexpected projection response");
}
