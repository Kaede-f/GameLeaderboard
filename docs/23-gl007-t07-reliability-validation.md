# GL-007-T07：真实跨存储可靠性验证

日期：2026-12-13；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`；基线 `9414a993dcf59ccd88916fab25e636f9517eede1`。

已阅读最新 Issue、SRS V1.6、ADR-001、T05/T06 记录和实际实现。T01～T06 已正式验收。开发者已确认开发库 002/003/004 迁移完成；004 耗时 0.05 秒、警告 0，迁移后 Outbox 为 12 字段、10 CHECK、3 索引、0 行。这些是开发者提供的部署记录，本轮没有连接开发库复核或重复迁移。

本轮仅完成 T07 工程交付，等待独立 Code Review，未标记验收、未进入 T08、未创建 PR 或关闭 Issue。

## 修改范围与方法

| 文件 | 职责 |
|---|---|
| `tests/CrossStorageReliabilityTest.cpp` | 13 组跨存储实验、离线重建实验及环境检查入口 |
| `tests/support/CrossStorageTestSupport.h` | 独立库/Key 夹具、真实连接装饰器、可控故障同步门、状态快照 |
| `CMakeLists.txt` | 注册独立 `CrossStorageReliabilityTest`，链接实际 Service、Worker 和各 Repository |
| `docs/23-gl007-t07-reliability-validation.md` | 实验模型、结果、证据和恢复边界 |
| `README.md` | 更新已验收进度与报告入口 |

没有修改生产代码、schema、迁移脚本或依赖。保留开发者实现的 SettlementService、OutboxWorker 和 Lua 版本保护；未修改、暂存 main.cpp 的本地练习变更。没有发现需要最小修复的新生产代码回归。

正常链路使用真实 `SettlementService`、四个同连接 MySQL Repository、`MySqlTransaction`、生产 Worker 会话工厂和 Redis Repository。故障场景的测试工厂也在 Worker 线程创建/销毁独占真实连接；装饰器只在指定操作前后关闭自己的连接、阻塞控制点或抛出明确标记的模拟异常，不替换数据库结果。

同步门由 condition_variable 控制，等待上限 15 秒；观察实际 SQL 状态的轮询间隔 20ms、截止 15 秒，不能只凭 sleep 判定成功。Worker 测试配置为空闲 50ms、服务故障退避 100ms；正常停止/重新创建实验使用 5 秒故障退避，以建立可控窗口。任务退避仍为默认首次 1 秒，下一次执行时间按 Worker 的秒级规则生成。这些是缩短实验时间的配置，不是性能参数验收。

## 环境、隔离与证据

- Windows x64、Visual Studio 2026、MSVC 14.51.36231、CMake 4.3.1-msvc1、Ninja、C++20、`/utf-8`、Debug、`x64-windows-static-md`。
- 实际依赖：MySQL Connector/C++ Classic API 9.7.0、hiredis 1.3.0；实际服务：MySQL **8.0.27**，Redis INFO 返回 **6.2.6**。
- MySQL 从 `GL_TEST_DB_HOST/USER/PASSWORD/SCHEMA` 读取运行时配置。schema 变量仅用作安全 `gl004_test_` 前缀，实验创建 **13 个全新库**，CREATE 成功后才选库，不复用已有库。使用仓库最新 `schema.sql`，写入实验自己的赛季和玩家，不执行开发库迁移。
- Redis 从 `GL_TEST_REDIS_HOST/PORT` 及可选 `GL_TEST_REDIS_USER/PASSWORD` 读取配置。每个场景使用唯一 `gl007_test_t07_...` 命名空间，预检查 Key 不存在；正常退出明确 DEL 并确认本次 owner、rank、version、staging Key 全部不存在。没有执行 FLUSH、扫描/清理其他命名空间或修改服务配置。
- 测试库保留供审计；完整名称仅在本地日志内。没有访问开发/预研库业务数据、修改权限或停止共享服务。
- 原始证据位于被 Git 忽略的 `out/gl007-t07-validation/`：`build.log`、`build-corrected.log`、两次构建结果 JSON、`ctest.log`、`test-result.json`、`evidence.jsonl`、`summary.json`，以及本机运行脚本。原始文件未混入提交。
- `evidence.jsonl` 共 **44 条快照**，SHA-256：`97228e18854d994adba88e8d85f030069039e2cc1e482e0b1d4e851cee02ba75`。每条记录包括场景/阶段、故障模型、玩家完整权威状态、历史行数、Outbox 全部 12 字段、Redis 分数/版本和双 Key 基数；故障场景另含错误码、实际连接 ID、应用/忽略/确认/失败记录次数。

实验统一使用赛季 1（起点 1795564800，时长 90 天）、玩家 A=100200001、B=100200002，初始积分 2、胜场/总场次 0、达成时间 NULL、最高分 2。比赛结束时间为赛季起点 +120+100×序号。分数预期为独立的胜场比例整数四舍五入加 GL-003 编码，逐项对照权威状态；不是只检查 Worker 返回值。

## A：完整链路与事务回滚

| 场景 / 故障模型 | 预期 | 实际结果 / 结论 |
|---|---|---|
| Worker 未启动时真实结算提交 | 玩家、历史、Outbox 同时可见，Redis 尚未更新 | A=3 分、1 胜/1 场；历史 1；事件 Pending/retry=0；双 Key 不存在。启动生产 Worker 后 Completed，Redis score=136665182884、version=1 |
| 相同请求历史重放；同主键修改胜负 | 重放 Success、冲突 RequestConflict，不新建事件或加分 | 两种响应正确，仍仅 1 次有效结算、1 条历史、1 条事件 |
| 后续胜、负、胜，提交后通知 Worker | 每次消费后的分数/版本匹配，允许高版本降分 | 第 3 场降为 3 分，编码 125491556828/version=3；第 4 场最终 4 分、3 胜/4 场、最高分 4、达成时间 1795565320，编码 162636312952/version=4；历史 4、Completed 4、retry 均 0 |
| **模拟异常**：同一真实事务内 Outbox INSERT 已执行，提交前抛异常 | 三个业务写入整体回滚，无可投影事件 | 已确认 INSERT 到达数据库，事务为 RolledBack；玩家恢复 2 分/0 场/NULL，历史 0、Outbox 0；实际 Worker 查询空集，双 Key 不存在 |

以上验证真实事务回滚和异步投影，不构成提交响应真实丢失或进程崩溃实验。

## B：重复与乱序

在独立库先结算 A 的第 1/2/3 场（胜、胜、负）。仅调整本次测试事件的 next_retry_at，使 v3 先到期；观察 v3 已 Completed 后再放行 v1/v2。

- v3 首先 Applied，A 的 Redis 为 3 分、2 胜/3 场对应编码 **125491556828**、version=3。
- v1/v2 均 Ignored，仍被正常标记 Completed；再次直接执行同一 v3 两次也均 Ignored。
- 再结算 B 的首场失败，B 编码 **34391274148**、version=1，不影响 A。
- 最终历史 4、Completed 4、retry 全 0，ZSET/Hash 均 2 个成员；Worker 观察 Applied=2、Ignored=2。直接重复执行不会新增 MySQL 业务记录。

这是单 Worker 的可控乱序投递实验，不是多 Worker 或吞吐压测。

## C：故障窗口与恢复

每行独立建库，先完成 A 的一次真实结算。统一权威结果应为 3 分、1 胜/1 场、最高分 3、达成时间 1795565020、历史/事件各 1。最终 Redis 应为 score=136665182884/version=1，事件 Completed。

| 场景 / 实施模型 | 故障窗口实测 | 恢复实测及结论 |
|---|---|---|
| Redis 专用连接执行 QUIT，再调用实际 Repository | SDK 抛真实 RedisConnectionError，连接不可复用；Pending/retry=0，无排名 | 丢弃会话、新建连接、重查后 Applied=1、确认 1，Completed/retry=0。属于正常对端关闭诱发的通信错误，**不是共享网络中断** |
| 查询前关闭 Worker 自己的 MySQL 连接 | 实际 SDK SQLException，code=0/SQLState=HY000；Pending/retry=0，无排名 | 新会话查询、Applied=1、确认 1；retry=0。没有硬编码预期 2006/2013 |
| Redis 成功后，确认前关闭该 MySQL 连接 | 实际 SDK code=0/HY000；Redis 已正确，事件仍 Pending/retry=0 | 新会话重查，重投 Ignored=1 后确认；累计 Applied=1、Ignored=1、确认调用 2，retry=0 |
| Redis 成功、实际确认前抛**模拟**异常；停止并销毁旧 Worker | Redis 已正确，Pending/retry=0；旧会话丢弃后在退避中正常 stop | 新建 Worker 对象及连接后继续消费；Applied=1、Ignored=1、确认调用 2，最终 retry=0。验证正常停止重建对象，**未实施进程崩溃** |
| 实际 markCompleted 已成功，再由适配器抛**模拟** 2013 | 真实数据库已 Completed/retry=0，Redis 已正确 | 新会话查询为空，不再次投影；Applied=1、Ignored=0、确认调用 1。验证“写已落库而调用报错”的恢复分支，**不是实际 ACK 丢失** |
| 本次测试 UID 的版本字段置为非法值，实际 Lua 报 GL_TASK_VERSION；记录失败前关闭 MySQL | 实际 SDK code=0/HY000；事件 Pending/retry=0，无排名 | 控制门内仅修复本次测试 Hash 字段；新会话重查投影成功，retry=0，失败记录调用 1。MySQL 服务错误未消耗任务预算 |
| 同样的真实 Lua 任务错误；实际 recordFailure 成功后抛**模拟** 2013 | Pending/retry=1，last_error_code=GL_TASK_VERSION，next_retry_at 已持久化，无排名 | 修复测试字段后，新会话重新读取 count=1，等待到期再消费；Completed/retry=1，失败记录调用仍为 1，没有盲目重复加计数 |

七个场景均实际创建、销毁 **2 个 Worker 会话**，原始快照保留了不同 MySQL/Redis 连接 ID；所有恢复后玩家及历史/事件行数不变。前三个关闭连接场景调用真实 SDK；标注“模拟”的异常明确由测试装饰器产生，即使使用了 2013 数值也不能归入真实网络错误。

服务级故障本身不增加 retry_count；最后一行的 1 次来自真实的任务级版本错误。查询、确认及记录失败结果不确定时，都丢弃批次和会话重新查询；没有在旧连接上直接重发确认/自增操作。

## D：数据丢失边界与最小离线重建

每种丢失模式都独立生成 Completed 数据：A 两胜（4 分、2 场，score=171024921152/version=2），B 首败（1 分、1 场，score=34391274148/version=1）。停止 Worker 后只删除本次实验指定 Key，再启动并观察一次真实空 Pending 查询，之后停止。

| 故障模型 | Pending 轮询后的实际状态 | 直接重投 A 的旧 v1：预期及实测 |
|---|---|---|
| 仅 rank Key 丢失 | rank 基数 0，version 基数 2；MySQL 仍为 3 条 Completed | Ignored；Hash 保留 v2，排名依然缺失，不能补回 |
| 仅 version Hash 丢失 | rank 基数 2，version 基数 0 | Applied；A 被旧编码 136665182884/v1 覆盖，与权威 v2 不一致 |
| 两个 Key 同时丢失 | 双 Key 基数 0 | Applied；仅重建旧事件中的 A（双 Key 基数 1），未恢复 B，也未恢复 A 的最新状态 |

以上是**预期的现有恢复限制被成功复现**。测试用例通过不代表这些状态能自动恢复。Completed 已排除在 getPendingEvents 之外；Lua 版本保护依赖版本 Hash，没有独立持久化的 Redis generation。即使还有少量 Pending，也不能由此保证全部已完成玩家恢复；盲目重放旧历史可能放大不一致。

三个场景随后均实际验证同一最小离线方案（仅测试程序提供）：

1. 暂停结算写入、Worker 和读取。本实验由控制线程保证无并发生产者/读者，没有实现生产请求闸门。
2. 同一 MySQL 事务读取玩家与赛季的一致快照，只对 total_games>0 的玩家编码；版本取 total_games，时间取持久化 score_reached_at - season.start_time。
3. 在唯一 staging ZSET/Hash 中写入 2 位玩家；验证每个分数、版本和双 Key 基数。
4. 测试专用 EVAL 预检查 staging 类型，再在同一次执行内 RENAME 两个 staging Key 覆盖本次测试活动 Key。隔离暂停期间切换，无读者看到中间状态；Redis Lua **不提供出错回滚**，没有把两次 RENAME 当作跨故障事务。
5. 核对活动双 Key 与 MySQL 一致；原 3 条 Outbox 仍 Completed/retry=0，不重开或伪造历史。
6. 新建 Worker，恢复 A 的第 3 场失败：A=3 分、2 胜/3 场、最高分 4，score=125491556828/version=3；B 不变；Completed 共 4 条。再重投 A 的 v2，Ignored，双 Key 基数均为 2。

三种模式全部完成上述验证。未实现自动损坏探测、零玩家赛季切换分支、跨赛季协调或生产在线重建组件。

### 后续具体重建与对账方案（设计，尚未接入生产）

运维入口先隔离该赛季投影及读取，并暂停其结算写入；确认正在处理的 Worker 事件结束后建立 MySQL 一致快照。逐 uid 校验双 Key 成员集合、分数、版本与权威状态，不能仅比较基数；异常时间/编码或 Failed 事件应输出清单交人工处理，不静默改历史。

生成全新 generation 的 staging 双 Key，完成逐项校验后受控切换，保留旧 generation 便于诊断，再恢复 Worker/写入并对最新权威状态二次对账。已有 Pending 可能落后于快照版本，允许被 Ignored 后确认，不能把 Hash 重置为 0。若希望不停写、持续读取，则还需要可持久化快照/增量边界、generation 感知的读写路由、切换期间增量追赶及故障补偿；本轮没有实现或验证这些协调。

本轮切换仅验证非空单赛季、无并发读写、同一 Redis 实例下的逻辑执行；没有验证 RENAME 过程真实断网、OOM、持久化丢失或跨节点原子性。

## 问题、修复与尚未验证事项

| 等级 | 结果 / 处置 |
|---|---|
| P0 | 本轮没有发现 |
| P1：已有恢复边界 | Key 丢失会缺榜，Hash 丢失会丢版本保护；已真实复现并验证隔离离线恢复。未扩展为自动生产恢复，不宣称仅靠 Pending 或 Lua 即可解决 |
| P2：本轮测试代码编译问题，已修复 | 初次把 SDK 的 getSQLState()（std::string）误作 SQLString 调用 asStdString；只修正测试辅助代码后编译、全部新增实验通过 |

没有修改既有业务规则、事务、行锁、幂等或 Lua 协议。没有进行真实网络分区/ACK 丢失、进程 kill/崩溃恢复、MySQL/Redis 服务重启、Redis 持久化丢失、多进程/多 Worker、吞吐压测、故障切换、生产在线重建或告警系统验收。Failed 任务人工恢复和长期保留仍沿用 T06 边界。Release 和全量回归留待 T08；本轮未运行的旧测试不能算进通过数。

## 实际构建与测试结果

| 操作 | 实际结果 | 实际耗时 |
|---|---|---|
| 首次配置及 Debug 增量构建 | 新增辅助代码编译失败，尚未执行测试 | 11.64 秒 |
| 修正后配置及 Debug 增量构建 | 成功，目标 CrossStorageReliabilityTest；含 CMake 配置约 4.1 秒 | 10.87 秒 |
| 新增 CTest 目标 | 1/1 通过，失败 0、跳过 0 | CTest 121.57 秒；外部计时 121.61 秒 |
| 内部用例 | **14/14 通过、失败 0、跳过 0**：环境检查 1、A=2、B=1、C=7、D=3 | 与上述 CTest 同一次运行 |

只执行了一次真实实验集；没有运行 Release 或全量回归。44 条 JSONL 已解析校验；13 个数据库保留，Redis 本次 Key 已逐场景清理并断言不存在。main.cpp 实验前后 SHA-256 一致，未混入提交。

在配置好的 VS x64 Native Tools 终端复现（最低 CMake 3.24，凭据只在运行环境中设置）：

```powershell
# GL_TEST_DB_HOST / USER / PASSWORD / SCHEMA：已授权测试账号及 gl004_test_ 前缀
# GL_TEST_REDIS_HOST / PORT，可选 GL_TEST_REDIS_USER / PASSWORD
# 不将开发库名作为 GL_TEST_DB_SCHEMA；不需要开发库迁移权限。
cmake --preset x64-debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build out/build/x64-debug --target CrossStorageReliabilityTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^CrossStorageReliabilityTest$' -V --output-on-failure
```

CTest 标签为 integration/mysql/redis/outbox/reliability，超时 600 秒、沿用 MySQL RESOURCE_LOCK/RUN_SERIAL。缺必需环境变量返回 77，应报告跳过而不是业务通过；配置齐全后连接、建库、认证或 INFO 失败均为实际失败。证据写入 `out/gl007-t07-validation/evidence.jsonl`，重新运行会覆盖该文件，应先归档上一次证据。
