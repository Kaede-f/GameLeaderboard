# GL-007-T03：版本化 Redis 排行榜 Repository

> T06 保留 Lua 版本与写入逻辑，仅把可预见错误标记为 GL_TASK_ARGUMENT、GL_TASK_VERSION、GL_SERVICE_KEY_TYPE，供 Worker 保守分类；未知 Redis 错误不视作单任务错误。现行重试语义见 [T06 报告](22-gl007-t06-outbox-worker.md)。T03 当时未定的时间边界现按 SRS V1.6，历史实测数字不改写。

日期：2026-12-12；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`，前置提交 `421a9d8`。开始时三个 Repository 文件为开发者未跟踪的实现，main.cpp 有独立练习改动；本轮不修改或提交 main.cpp。

## 接口与本轮增量修改

```cpp
ProjectionResult ILeaderboardRepository::updateRanking(
    int seasonId, int uid, std::int64_t encodedScore, int matchSequence);

explicit RedisLeaderboardRepository(
    RedisConnection& connection, const std::string& keyPrefix = "gl:leaderboard");
```

保留开发者原有参数检查、Key 生成、Lua 版本比较、EVAL 调用和整数响应解析。补充必要的 string/stdexcept 引用及接口注释，缓存一次 encodeUid 结果供校验和命令使用；增加默认值不变的 Key 前缀参数，以及 Lua 所有写入之前的校验。抽象接口保留虚析构，具体类通过 public 继承并 override，测试包含相应编译期断言。

Repository 借用 RedisConnection，连接必须比 Repository 活得更久，一个连接由一个线程独占；不创建连接、不重连、不自动重发。继续使用 hiredis 1.3.0 和现有 GL-003 编解码函数，不新增依赖或修改 MySQL 业务代码。

## Key、数值及版本契约

| 内容 | 默认规则 |
|---|---|
| 排名 ZSET | `gl:leaderboard:<seasonId>:rank` |
| 版本 Hash | `gl:leaderboard:<seasonId>:version` |
| member / Hash field | 固定九位 UID，范围 [100000000,199999999]，首位 1 |
| ZSET score | 合法 GL-003 45 位编码，包括各业务字段范围；小于 2^45，可精确转为 double |
| Hash value | matchSequence 的规范十进制正整数，范围 [1,INT_MAX] |

seasonId 和 matchSequence 必须为正；非法 C++ 参数抛 std::invalid_argument，EVAL 前拒绝。Key 前缀非空且不可含 NUL；默认命名不变，测试使用全新独立前缀。

只接受严格大于当前版本的完整状态更新。无已有版本或版本较大时 ZADD/HSET 后返回整数 1，映射 Applied；相等/较小时返回 0，映射 Ignored。版本可以跳跃，较新版本即使分值降低也必须覆盖。相同版本的不同分值仍按已确认版本规则 Ignored，本接口不做请求载荷冲突判断。

## Lua 写入前校验与原子性边界

保留同一 EVAL 中的版本读取、比较和两次写入；其他客户端不能在脚本中间插入命令。新增校验依次检查：

1. 两个不同 Key、三个参数；UID 格式、正整数版本、非负 45 位整数编码。
2. 编码拆分后的积分不超过 735、胜率编码不超过 1000、反转时间不超过 31536000。使用除法/取模，不使用仅支持 32 位的 bit 运算处理完整 45 位值。
3. rank 必须不存在或为 ZSET，version 必须不存在或为 Hash。
4. 目标玩家已有版本必须为规范正整数且不超过 INT_MAX；拒绝垃圾、0、负数、小数、溢出、科学计数法和前导零。

这些校验在 ZADD/HSET 之前完成，也在重复/过时判断之前完成。可预见的参数、类型和版本损坏以 Redis ERROR 终止，不误返回 Ignored。RedisConnection 将其转为 RedisCommandError，服务端命令错误不会主动废弃连接；通信失败为 RedisConnectionError 且连接废弃。未预期的响应类型/整数仍抛 runtime_error。

**Redis Lua 不提供异常回滚。** 原子执行表示无其他客户端交错，不表示第一条写入后发生错误会撤销之前的写入。前置校验解决本轮可预见的类型/参数/版本错误，不保证 OOM、权限差异、服务中断等所有故障下无部分效果。通信异常也不能被解释为脚本未执行或 Ignored。

这是可重建投影的写入接口，不是跨 MySQL/Redis 事务。若仅 ZSET 丢失而版本 Hash 保留，相同版本会被忽略，无法靠重复投递自行补回排名；反之丢失版本也不能凭排名推导最新序号。损坏/部分丢失需要上层基于 MySQL 权威完整状态设计协调重建；本轮不自动删除版本、重置数据或实现完整恢复机制。

## 真实 Redis 测试

新增 RedisLeaderboardRepositoryIntegrationTest，复用 T02 运行时 `GL_TEST_REDIS_HOST/PORT` 和可选 `GL_TEST_REDIS_USER/PASSWORD`。缺 host/port 返回 77 并由 CTest 标记跳过；存在配置但连接/校验失败计失败。标签 `integration;redis;leaderboard`，超时 60 秒。

独立命名空间为 `gl007_test_leaderboard_` 加时间和随机值，SET NX 保留带 TTL 的 owner key；每个赛季测试前确认本次两个 Key 不存在，再登记用于清理。只 DEL 本次登记的精确 Key 并核对不存在；异常时尝试清理。不访问业务 `gl:leaderboard:*` 或练习 `gl007:practice:*`，不执行 FLUSHALL/FLUSHDB、不更改服务端配置。强制终止/断网后的残留清理不作保证。

| 测试类别 | 实际通过组数 |
|---|---:|
| 首写、增版、降分、重复/过时、跳跃、合法极值、玩家/赛季隔离 | 9 |
| 非法 season/UID/sequence、负数/超位宽及非法编码业务字段 | 11 |
| rank 错类型两种、version 错类型两种，含重复版本仍报错 | 4 |
| 非法已有版本七种、已有版本损坏且 rank 缺失时不创建 rank | 8 |
| 四独立连接并发同玩家，最终最高版本及其分值/两边条数正确 | 1 |
| 清理并确认本次精确 Key 不存在 | 1 |
| **合计** | **34** |

重复/过时/拒绝路径比较两 Key 的 DUMP 前后字节，检查内容未变；正常路径核对 ZSCORE、HGET 及相关 ZCARD/HLEN。非法业务参数通过真实 Repository 的 C++ 入口拒绝，没有为测试暴露 Lua 或绕过接口注入参数；Lua 对入参的重复防线已静态核对。错误 Key 类型/已有版本则在真实 Lua 执行中验证。

并发使用 latch：四个线程各自建立连接，全部完成连接准备后统一放行，线程结束后再读取最终状态。版本为 3/9/5/7，高版本对应较低分值，最终必须为版本 9 及其编码；不依赖固定 sleep，不把有限并发检查描述为吞吐压测。

环境：Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20 `/utf-8`、hiredis 1.3.0；既有 SSH 隧道连接开发者提供的 Docker Redis 6.2，未另行核对补丁版本、未配置认证。Debug 主程序与新增测试配置/增量构建一次成功，**9.99 秒**；CTest 一次运行，**1/1 目标、34/34 组通过，失败 0、跳过 0**，测试进程 8.44 秒、CTest wall time **8.46 秒**。

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard RedisLeaderboardRepositoryIntegrationTest --parallel 4
# 按 T01/T02 文档在当前进程提供 Redis 测试环境变量。
ctest --test-dir out/build/x64-debug -R '^RedisLeaderboardRepositoryIntegrationTest$' --verbose --no-tests=error
```

原始日志、JUnit、计时和开发者原实现快照保存在被忽略的 `out/gl007-t03-validation/`。仅运行新增测试，不重复 T01/T02 验证；未运行 Release、全量回归、认证/ACL/OOM/真实网络故障、强制终止恢复、Cluster 或性能压测。跨赛季编码的待确认规则没有在此定稿。

本轮提交包含开发者三个 Repository 文件及上述增量修改、CMake 注册、新增集成测试和本文。main.cpp 的独立练习改动保留在工作区；Outbox、后台线程、排行榜查询、Kafka 及完整缓存重建均未实现。
