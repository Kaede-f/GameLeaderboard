# GL-007-T05：结算事务接入 Outbox

日期：2026-12-12；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`，前置提交 `d32bf57`。

本文原 T05 实测对应提交 `6e98584`。后续时长规则已由开发者评审确认，现行约束及 003 迁移见 [T05 时长补充报告](21-gl007-t05-duration-boundaries.md)；下文原 190 组数据保留为阶段记录，不冒充补充任务结果。

## 实现与工程适配

以开发者已完成的 SettlementService 为基础，保留四 Repository 构造注入、排名编码、任务时间及提交前插入的实现。本轮生产代码仅增加编码非法返回值检查、更新“四个 Repository 使用同一连接”的注释并清除行尾空白；没有重写核心结算流程。

```cpp
SettlementService(IPlayerRepository&, ISeasonRepository&,
                  IMatchSettlementRepository&, IOutboxRepository&);
SettlementResponse settle(const SettlementRequest&, ITransaction&);
```

实际调用方均以同一个 MySqlConnection 构造四个真实 Repository 和本次独立的 MySqlTransaction；测试装饰器也只包裹该连接上的 Repository。Service 不创建连接、不校验任意外部注入对象的连接身份；同连接、连接线程独占及每次 Idle 事务仍是调用契约。

新结算保留 RC 事务、玩家加锁读、历史当前读、赛季/序号检查及既有积分规则，依次执行：

```text
更新 player_season_stats
→ 插入 match_settlements
→ 构造完整排名事件并插入 leaderboard_outbox
→ COMMIT
```

编码、Outbox 插入或已知提交前步骤失败，由现有 TransactionGuard 回滚所有待提交写入。已确认 Committed 但恢复连接失败仍按原规则返回 Success；CommitUnknown 返回 DatabaseError，不推断一定没有写入。原异常日志保留 matchId/uid/事务状态/phase/异常类型，不记录自由格式异常正文。没有向 Service 或单元测试目标引入 Redis 依赖。

## 事件字段来源

| 字段 | 来源 |
|---|---|
| seasonId / uid | 已验证结算请求 |
| encodedScore 的积分 | 结算后的 playerSeasonStats.score |
| 胜率编码 | calculateWinRate(结算后 wins, totalGames) |
| 相对达成时间 | 结算后 scoreReachedAt 减赛季 startTime，秒级，校验范围后转换 int |
| matchSequence | 本次已验证请求序号，等于结算后的总场次 |
| createdAt | 本次构造事件时 system_clock 的 Unix 秒，不是比赛时间 |
| nextRetryAt | 等于 createdAt，初始可立即获取 |
| id / status / retryCount / completedAt | 新模型默认 0 / Pending / 0 / nullopt，主键由 MySQL 生成 |

首场比赛即使 0 分失败或 735 分获胜，仍以比赛结束时间设置达成时间；后续边界积分不变时保留原达成时间，但胜率与版本仍按新状态编码。降分的新版本照常生成事件。本轮未改变这些既有规则。

## 重放、冲突与原子性

匹配历史的五字段重放先于赛季/序号和新写入步骤，返回 Success，不新增 Outbox。冲突、非法参数和异常序号也不新增任务。跨赛季历史主键竞争的回滚后重查逻辑不变；只有胜者产生有效历史和事件。同玩家并发仍以玩家行锁串行化，并由数据库历史/Outbox 唯一约束兜底。

适配 FakeOutboxRepository，并把 Fake 事务的快照/回滚扩展到玩家、历史和事件三份存储。Fake 的提交后结果未知模型可以保留已写三份数据，用于验证安全重试不新增事件；它不是网络故障实证。

真实 MySQL 测试比较四表快照（含 Outbox），核对每次新结算的事件数量、完整编码和秒级初始元数据；复用首场、上下限、降分、连续比赛和赛季隔离案例。通过隔离库内预置同版本 Outbox 触发真实唯一冲突，验证玩家/历史全部回滚且原事件未覆盖；随后仅删除该合成冲突夹具。提交前关闭连接的故障点移动到真实 Outbox INSERT 之后，确保三次写入均已执行，再验证未提交写入没有持久化。该可控关闭不等同于 COMMIT ACK 丢失。

已提交响应丢弃的测试先忽略一次返回值，再读取三份持久化结果，使用新事务重试并比较快照不变；没有注入真实网络丢包。原可靠性测试增加并发相同请求、冲突、不同玩家与跨赛季胜负双方的 Outbox 数量/载荷断言。

## 365 天编码与已确认的时长规则

原 T05 时 SRS V1.5 尚未确定超范围政策。现 SRS V1.6 已确认赛季最长 364 天、新比赛最长 24 小时，仍按开始时间归属且允许跨越赛季结束。整数秒下最大合法相对时间为 31535999，原 `[0,31536000]` 编码范围和 45 位结构保持不变。

新比赛超出 24 小时在历史重放/冲突处理之后、业务写入之前返回 InvalidRequest；旧成功历史即使比赛超长仍可重放 Success，载荷不同仍冲突。赛季时长由新 CHECK、Repository 和结算入口校验；未来赛季创建入口应复用 TimeRules::validSeasonPeriod。接收延迟不改变持续时间或积分达成时间。

保留相对时间范围和编码 -1 检查作为异常旧状态的防御：异常持久化达成时间仍可导致 DatabaseError 并完整回滚，不能静默截断或修复。原依赖超长新比赛的技术边界测试改用合成保留时间和独立编码器边界测试。Q-03 仅关闭编码越界这一子项，时间认证、时钟偏差及未来时间等可信校验仍待确认；超长旧赛季必须审查处理后才能安装 003，不能宣称所有既有数据都兼容。

## 开发库迁移事实与验证范围

根据开发者本轮确认：002 已在开发库手动迁移，字段、约束、索引及账号权限均已核对。此为开发者提供的事实，**本轮未访问开发库、未重复迁移、未修改权限**；只在新建安全前缀隔离测试库中执行 schema/seed。

编译/测试范围是 Debug 主程序、三项直接受影响结算测试；另编译 MySqlSeasonRepositoryIntegrationTest 以验证四依赖构造的 static_assert，未运行其数据库测试。CMake 增加 RankingEncoder 和真实 Outbox 源文件依赖；现有 MySQL 结算测试的旧三表 CHECK 数量断言限定到原三表，避免把 T04 新表混入原断言。未运行 Release、全量回归或重复 T01～T04 的无关测试。

本轮文件：SettlementService.h/.cpp、CMake、FakeSettlementRepositories.h、三项结算测试、赛季构造检查测试与本文。main.cpp 的本地练习代码不修改、不提交。

## 原 T05 阶段测试结果与复现（6e98584）

Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20 `/utf-8`、Connector/C++ Classic API 9.7.0、真实 MySQL 8.0.27。Debug 配置及五个目标增量构建一次成功，耗时 **17.48 秒**。

| 目标 | 用例组 | 通过 | 失败 | 跳过 | 目标耗时 |
|---|---:|---:|---:|---:|---:|
| SettlementServiceTest | 133 | 133 | 0 | 0 | 0.05 秒 |
| SettlementServiceMySqlIntegrationTest | 47 | 47 | 0 | 0 | 67.34 秒 |
| SettlementReliabilityMySqlTest | 10 | 10 | 0 | 0 | 28.60 秒 |
| 合计 | **190** | **190** | **0** | **0** | CTest wall time **96.00 秒** |

每项目仅执行一次，JUnit 核对 3/3 目标通过、无失败/跳过。单元测试沿用原 124 组并增加 9 组，真实 MySQL 结算测试沿用原 43 组并增加 4 组；并发测试沿用 10 组并扩展 Outbox 断言。故障注入产生的预期异常日志不是测试失败。

原 RR 负对照实际捕获 1213/40001；RC 两请求均提交并恢复原隔离级别；跨赛季主键竞争实际捕获 1062，只有胜者保留历史与事件。对“已提交但结果未知”的 Fake 模型，三份数据可保留，重试不得新增事件；这与“确认回滚后没有新事件”不同，不能把任何 DatabaseError 都描述成写入一定未发生。

在已准备好 VS x64 Native Tools、配置 GL_TEST_DB_* 进程环境并具有现有隔离测试库创建权限后：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard SettlementServiceTest SettlementServiceMySqlIntegrationTest SettlementReliabilityMySqlTest MySqlSeasonRepositoryIntegrationTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^(SettlementServiceTest|SettlementServiceMySqlIntegrationTest|SettlementReliabilityMySqlTest)$' --verbose --no-tests=error
```

测试中新建安全 gl004_test_ 前缀的独立数据库，缺配置按既有返回 77/Skipped 规范处理；本轮未跳过。原始日志、JUnit、计时及开发者原实现快照保存在被忽略的 `out/gl007-t05-validation/`；不提交凭据、实际连接入口或机器路径。

## 尚未实现或验证

T05 阶段尚无后台线程或 Redis 自动投影；T06 已新增 Worker 和确认提交后的可选尽力通知，详见 [T06 报告](22-gl007-t06-outbox-worker.md)，不改变本报告的阶段实测记录。迁移前已经存在的历史重放不会补建事件，不能据此保证旧状态已投影。Kafka、完整重建、真实网络中断/提交 ACK 丢失、崩溃恢复、生产吞吐及所有死锁场景未验证。既有 RR 负对照/RC 测试仅为受控场景，RC 不保证消除全部死锁。
