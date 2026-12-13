# GL-007：异步排行榜投影交付准备报告

日期：2026-12-13；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`；T08 基线 `12bf5e4a86a9f85d9c9b665e523dac4d45be8a75`，GL-007 起点 `c2cef08`。

T01～T07 已正式验收，开发库 002/003/004 已由开发者完成。本报告记录 T08 的工程交付准备；**不代表 T08 已正式验收、PR 已合并或 Issue 已关闭**。后续由独立 Code Review 决定验收与合并，不进入 GL-008。

## 1. 最终能力及需求追踪

当前库级链路为：结算请求 → MySQL 玩家/历史/Outbox 同事务 → 确认提交 → 尽力通知/轮询 → 单线程 Worker → Redis Lua 版本投影 → MySQL Completed。

| 依据 | 最终实现 | 证据与边界 |
|---|---|---|
| ADR-001 模块化单体 | SettlementService 管权威结算，Redis Repository/Worker 管派生投影；保留原结构 | 不拆微服务、不引入 Kafka；没有正式 HTTP 服务入口 |
| FR-03、NFR-06/07 | 四 Repository 同连接、RAII/RC/玩家行锁、历史五字段重放/冲突；新结算三写原子性 | T05/T07 真 MySQL；未知提交结果不能当作未写入 |
| FR-04、RD-11 | UID 九位字符串、45 位 10+10+25 编码，合法值精确转 double；严格更高版本覆盖完整状态 | 编码器、T03/T07 真 Redis；新版本降分可覆盖，旧版本不能覆盖，前提为版本状态未丢失 |
| RD-18、AC-18 | 最大 364 天赛季/24 小时新比赛，开赛归属、跨界结束、历史优先 | T05 补充真实迁移/边界测试；Q-03 其他可信时间规则未定 |
| NFR-04 | 提交后主动通知和 500ms 轮询兜底，Redis 不在结算事务响应路径中 | 不是 ≤3 秒端到端时效/负载验收，未压测 |
| NFR-06/07、AC-12 中本阶段范围 | Pending 持久化、At-least-once/Lua 幂等消费、分级恢复、Failed 诊断 | T06/T07 的有限故障模型；真实网络分区/ACK 丢失/进程崩溃没有验证 |
| Redis 可重建投影 | 明确三种 Key 丢失限制；从 MySQL 快照恢复的隔离离线实验 | 生产自动检测、在线重建、generation 协调未实现 |

未实现：HTTP API、Top1000/个人排名/分页查询、LeaderboardCache、C++ 内存快照、多级缓存完整读取链路、系统性能压测、完整赛季归档协调、连接池、Kafka、多 Worker 调度。ADR/SRS 中的目标和未来结构不能写成当前成果。

## 2. T01～T08 过程及关键提交

下表保留各阶段当时的真实口径；阶段覆盖重叠，**不能将其相加当作最终独立用例数**。报告中的“未运行 Release”是当时事实，T08 后不倒改历史记录。

| 阶段 / 提交 | 主要结果与真实验证 | 原始阶段记录 |
|---|---|---|
| T01 `bc19c2a` | manifest hiredis 1.3.0、hiredis::hiredis；真 Redis PING，Debug 1/1 组，CTest 0.09s，配置构建 10.13s | [16 依赖接入](16-gl007-t01-redis-integration.md) |
| T02 `421a9d8` | RedisConnection RAII/argv/超时/异常边界；两个 Redis 目标 9/9，CTest 1.32s；Windows max 宏编译失败修复后成功，累计构建 16.21s | [17 连接封装](17-gl007-t02-redis-connection.md) |
| T03 `00fe471` | 保留开发者 Repository/Lua 核心；预校验、严格增版、隔离 Key；真 Redis 34/34，含四连接并发最高版本 9，CTest 8.46s、构建 9.99s | [18 Redis Repository](18-gl007-t03-redis-leaderboard-repository.md) |
| T04 `d32bf57` | Outbox 表/002、模型/Repository；三项 MySQL 测试 226/226，提交回滚/独立连接可见性；CTest 81.25s、构建 12.46s | [19 Outbox](19-gl007-t04-outbox-repository.md) |
| T05 `6e98584` | 开发者完成 Service 核心接入，增量适配四依赖/三写/通知前身；三个结算目标 190/190，CTest 96.00s、构建 17.48s | [20 事务接入](20-gl007-t05-settlement-outbox.md) |
| T05 补充 `af02d9f` | 已确认的时长边界、003、整数安全/重放优先；八目标 9804/9804（含编码器 9387 检查），CTest 182.17s、构建 19.05s | [21 时间边界](21-gl007-t05-duration-boundaries.md) |
| T06 `9414a99` | 开发者线程骨架上的生命周期、工厂、分级退避、Failed/CAS/通知；七目标最新去重 330/330，实际多轮执行 353 项；CTest 累计 108.62s、构建累计 52.97s | [22 Worker 分工与验证](22-gl007-t06-outbox-worker.md) |
| T07 `12bf5e4` | 真实跨存储实验：13 组+1 环境检查全部通过，44 快照、13 新库；三种 Key 丢失和离线恢复；CTest 121.57s。测试辅助类型误用首次构建失败 11.64s，修正后 10.87s 成功 | [23 可靠性实验](23-gl007-t07-reliability-validation.md) |
| T08 本轮 | 双配置完整构建/全量回归、证据保护、工程实践和阅读索引；实际结果见第 6 节 | 本报告及 [04 工程实践](engineering/04-redis-projection-consistency.md) |

T01～T07 已验收来自最新 Issue 和开发者确认；独立评审是否复跑本地实验，以各阶段记录为准，不把静态评审当作新一轮运行。

## 3. 设计决策及原因

- 采用 Transactional Outbox，避免直接 MySQL/Redis 双写的同步意图丢失与回滚后脏投影；Redis 不参与 MySQL 事务提交，接受短暂投影延迟。
- 事件保存完整排名状态，matchSequence 等于结算后 totalGames。Lua 仅接受严格更大版本，允许降分更新；Applied/Ignored 均可完成确认，错误不是 Ignored。
- Redis 双 Key 分别保存排名和版本；参数、Key 类型、已有版本在写前校验。Lua 原子执行不等于出错回滚，版本 Hash 丢失后保护也会丧失。
- Worker 单进程/单后台线程，批量查询串行处理。普通 SELECT 不提供分布式领取、Processing、租约或多消费者互斥。
- 服务故障不消耗任务 retry_count；确定任务错误持久化指数退避，10 次失败尝试达到 Failed。服务退避 1～60 秒且不限次数，任务退避 1～60 秒，不以这些默认值宣称性能达标。
- 连接错误或确认/失败记录结果不确定时丢弃整个独占会话，重建后重新查库，不在旧连接上盲目重发自增。Failed 保留安全错误码和失败时间，不等于已接入告警平台或人工恢复工具。
- 提交后通知是优化，轮询才覆盖通知丢失；回调异常不改变已确认 Success。历史重放不新增 Outbox，不用重放去补造旧任务。

完整运行链路、关键源码摘录、实际实验对照和边界见 [一致性工程实践](engineering/04-redis-projection-consistency.md)。

## 4. 数据库升级与部署事实

以下开发库事实来自开发者和最新 Issue；本轮**没有连接开发库、重复迁移、验证恢复或扩大权限**。本轮集成测试只在新建隔离库执行 schema 和测试所需历史迁移。

| 迁移 | 设计 | 开发者已执行的记录 |
|---|---|---|
| [002](../sql/migrations/002-leaderboard-outbox.sql) | 新建 InnoDB Outbox；id 主键、玩家/赛季/版本唯一键、status/next_retry_at/id 索引 | 2026-12-12；备份退出 0、约 5.6K；迁移 0.03s，十字段、九 CHECK、三索引、0 行，原三表保留，既有账号权限已核对 |
| [003](../sql/migrations/003-season-duration.sql) | seasons 增加最大 364 天 CHECK，DECIMAL 差值防溢出；不改历史比赛记录 | 2026-12-13；备份退出 0、约 7.5K；兼容预检空集 0.01s；开发者执行等价 ALTER 并核对原赛季 1 保留、90 天 |
| [004](../sql/migrations/004-outbox-failed-state.sql) | Failed=2、last_error_code/failed_at、生命周期 CHECK；兼容 Pending/Completed，保留索引 | 2026-12-13；备份退出 0、约 7.7K；迁移 0.05s、Warnings=0；12 字段、10 CHECK、3 索引、InnoDB、行数仍 0 |

全新部署使用 [schema.sql](../sql/schema.sql)，由调用者显式选择 schema；存量仅按已审查的版本升级，不重新执行初始化/旧迁移。DDL 有隐式提交，备份导出成功不代表恢复演练成功。002 前已存在的玩家/历史不会自动生成事件，首次全量投影需要协调重建，不能宣称旧历史重放会补齐 Redis。

## 5. 生产组装方式与源码复习

当前提供库级可测试组装，没有覆盖 main.cpp 的练习，也没有部署正式常驻服务。先从运行时安全配置创建结算连接和 WorkerOptions：

```cpp
// settlementDb 与 workerOptions 由上层按运行时配置创建，不写死账号密码。
OutboxWorker worker(makeMySqlRedisOutboxSessionFactory(workerOptions));
MySqlPlayerRepository players(settlementDb);
MySqlSeasonRepository seasons(settlementDb);
MySqlMatchSettlementRepository history(settlementDb);
MySqlOutboxRepository outbox(settlementDb);
SettlementService service(players, seasons, history, outbox,
                          [&worker] { worker.notify(); });
worker.start();
// 每次请求使用新对象，不复用已结束的事务；四 Repository 均使用 settlementDb。
MySqlTransaction tx(settlementDb);
const auto response = service.settle(request, tx);
// 先停止接收请求、等待请求线程退出，再由外部控制线程 stop/join。
worker.stop();
```

上段为组装片段，不是已实现的请求循环/服务入口。Worker 工厂在它自己的线程创建和释放 MySQL/Redis 连接及 Repository，绝不借用结算线程连接。一个连接由一个线程独占；不同请求如并发，需要各自连接和同连接 Repository/事务组合，不能把这段顺序示例当作连接池或并发服务。

四个复习模块见 [核心源码索引](engineering/README.md)：TransactionGuard、SettlementService、OutboxWorker 已实现，逐项链接源码、测试、工程文档，并记录开发者初始骨架与后续增量。LeaderboardCache 尚未实现，没有虚构源码入口或测试成果。

## 6. T08 最终回归

环境：Windows x64、VS 2026、MSVC 14.51.36231、CMake 4.3.1-msvc1、Ninja，vcpkg manifest hiredis 1.3.0 / MySQL Connector/C++ Classic 9.7.0，triplet x64-windows-static-md。真实服务为 MySQL 8.0.27、Redis 6.2.6。

| 配置 | 完整构建（含配置） | CTest 目标通过/总数 | 内部检查/用例组通过/总数 | 失败 | 跳过 | CTest wall time |
|---|---:|---:|---:|---:|---:|---:|
| Debug | 40.66s | 22/22 | 10220/10220 | 0 | 0 | 412.89s |
| Release | 47.67s | 22/22 | 10220/10220 | 0 | 0 | 399.09s |

两种配置各执行一次完整构建、一次全量 CTest，均首次通过，无本轮构建或测试失败、无跳过、无事后重跑。完整构建包含 GameLeaderboard 主程序及所有测试，不运行练习 main。历史 T02/T07 编译失败保留在第 2 节及原报告，未改写为首次成功。预期约束异常、Worker 故障日志和 RR 1213/40001 是被断言的实验结果，不是测试失败。

15 个 integration 标签目标全部运行，包括所有真实 MySQL、Redis 和跨存储测试。内部分组口径：9387 为编码器检查项，其他多为测试用例组；MySqlConnectorSmoke 没有细分计数，按实际成功的 1 次 smoke 调用计入。不能将 10220 称为 10220 个独立业务场景；两配置运行同一测试集，不合并成新的独立覆盖。

| CTest 目标 | 每配置检查/组数 | Debug 秒 | Release 秒 |
|---|---:|---:|---:|
| RankCalculatorTest | 147 | 0.04 | 0.03 |
| RankingEncoderTest | 9387 | 0.14 | 0.04 |
| MySqlConnectorSmoke | 1 | 0.08 | 0.04 |
| RedisConnectorSmoke | 1 | 0.11 | 0.08 |
| RedisConnectionIntegrationTest | 8 | 1.33 | 1.35 |
| MySqlOutboxRepositoryIntegrationTest | 52 | 13.18 | 12.91 |
| SeasonDurationMigrationIntegrationTest | 13 | 7.55 | 7.19 |
| MySqlIntegrationSafetyTest | 17 | 0.05 | 0.03 |
| MySqlPlayerRepositoryIntegrationTest | 123 | 46.29 | 45.63 |
| MySqlSeasonRepositoryIntegrationTest | 26 | 6.22 | 5.77 |
| SettlementServiceTest | 148 | 0.05 | 0.05 |
| SettlementServiceMySqlIntegrationTest | 50 | 79.01 | 73.65 |
| MatchSettlementsMigrationIntegrationTest | 51 | 30.54 | 28.67 |
| MySqlMatchSettlementRepositoryIntegrationTest | 41 | 14.55 | 14.02 |
| TransactionGuardTest | 18 | 0.04 | 0.04 |
| MySqlTransactionIntegrationTest | 25 | 25.24 | 25.22 |
| CrossStorageReliabilityTest | 14 | 122.66 | 118.25 |
| OutboxWorkerTest | 24 | 3.63 | 3.66 |
| OutboxWorkerIntegrationTest | 14 | 6.09 | 6.10 |
| RedisLeaderboardRepositoryIntegrationTest | 34 | 9.39 | 9.49 |
| MySqlLockingReadIntegrationTest | 16 | 17.78 | 17.56 |
| SettlementReliabilityMySqlTest | 10 | 28.87 | 29.25 |

表中每目标、每配置均全部通过，失败/跳过 0。数据由完整 verbose 原始输出逐目标提取，JUnit 校验状态/跳过并提供目标耗时。CTest 默认会截断成功用例的 JUnit system-out，初次统计脚本因此拒绝生成不完整结果，随后改读未截断的 verbose 日志；该统计问题和修正保存在 statistics-notes.txt，没有重跑测试或补造计数。

实际编译命令逐条核对：两配置各 112 个翻译单元均为 C++20、/utf-8；Debug 全部 /Od、-MDd、无 NDEBUG，Release 全部 /O2、-MD、定义 NDEBUG。现有运行时测试用显式检查和非零返回，不依赖 assert；Release 同样执行了全部检查。配置、CRT 和标准证据分别保存于 compiler-config.json、runtime-config.json、compile_commands.json 及原始构建日志。

两配置的真实 MySQL 均为 8.0.27、Redis 为 6.2.6。每配置独立生成 44 条跨存储快照；实际连接关闭的原生 SQL 错误仍为 code=0/HY000，模拟写后异常仍明确标注 synthetic，不因 Release 通过而扩大故障模型。

Debug evidence SHA-256：`ec6d5fd7fb39c0253f9651a83e8eb9ddaa7fbf2054863f855cd6e388a55cc128`；Release：`5e16f89ca9059e282c858ac69bb01b27c6ec9bff909ec14d1f66a7d10e5007ad`。T07 原 44 条、归档副本及全部归档文件哈希重新核对一致，没有覆盖历史证据。

本轮未发现新的生产代码缺陷，不改 Service/Worker/Repository 业务逻辑。工程修复包括证据路径按构建树分离，以及 SRS 重复验收编号修正；P1 既有 Key 丢失恢复边界仍如第 7 节所述，未将其隐去或擅自扩展成新功能。

### 证据保护与复现

在任何测试前把整个 `out/gl007-t07-validation/` 复制到 `out/gl007-t08-validation/archive/t07-<timestamp>/`，逐文件计算哈希；44 条 evidence.jsonl 的 SHA-256 与 T07 报告一致：`97228e18854d994adba88e8d85f030069039e2cc1e482e0b1d4e851cee02ba75`。原文件也保留不动。

跨存储证据改用 CMake FILEPATH 配置 `GL_CROSS_STORAGE_EVIDENCE_FILE`，默认 `${binaryDir}/validation/cross-storage-evidence.jsonl`；本轮分别指向 `out/gl007-t08-validation/debug/evidence.jsonl`、`release/evidence.jsonl`。各自保存完整构建日志、CTest verbose、JUnit、计时和状态数据，避免 Debug/Release 互相覆盖。

在已准备的 VS x64 Native Tools 环境中运行；GL_TEST_DB_HOST/USER/PASSWORD/SCHEMA 和 GL_TEST_REDIS_HOST/PORT、可选 USER/PASSWORD 只在运行时提供，不能把占位符写入代码或仓库：

```powershell
cmake --preset x64-debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DGL_CROSS_STORAGE_EVIDENCE_FILE="$PWD/out/gl007-t08-validation/debug/evidence.jsonl"
cmake --build out/build/x64-debug --parallel 4
ctest --test-dir out/build/x64-debug --no-tests=error -V --output-on-failure --output-junit "$PWD/out/gl007-t08-validation/debug/junit.xml"
cmake --preset x64-release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DGL_CROSS_STORAGE_EVIDENCE_FILE="$PWD/out/gl007-t08-validation/release/evidence.jsonl"
cmake --build out/build/x64-release --parallel 4
ctest --test-dir out/build/x64-release --no-tests=error -V --output-on-failure --output-junit "$PWD/out/gl007-t08-validation/release/junit.xml"
```

schema 变量仅为安全 gl004_test_ 前缀，所有集成测试新建隔离库，缺配置按 77 跳过但验收门禁拒绝任何跳过。Redis 使用唯一测试前缀，仅删除登记的本次 Key，不执行 FLUSH、改全局配置或访问开发/预研数据。MySQL 测试库保留供审计。

## 7. 可靠性证据的分类及剩余风险

| 分类 | 已有事实 | 不可据此宣称 |
|---|---|---|
| 真实存储实验 | MySQL 三写原子性、有限并发、Redis Lua 版本控制；权威状态/Outbox/Redis 全字段核对 | 高并发性能、所有死锁消除、多节点一致性 |
| 真实连接错误 | 关闭本次专用 MySQL 连接产生 SDK code=0/HY000；Redis QUIT 后实际通信错误、失效连接与新会话恢复 | 真实网络分区、共享服务宕机、半开连接/复杂超时均已验证 |
| 真实存储上的模拟异常 | SQL 确认或重试记录已落库后，由测试装饰器抛 2013；Redis 成功/确认前控制门 | 实际 ACK 在网络上丢失；模拟代码值不是原生故障证据 |
| 正常停止重启 | Worker stop/join、销毁、新 Worker 对象继续消费 Pending | OS 进程 kill、机器断电或崩溃恢复 |
| Redis Key 删除与离线重建实验 | 三种丢失模式复现；暂停读写/Worker、MySQL 一致快照、staging 双 Key 切换、恢复新结算 | 已实现自动探测/生产在线重建、跨赛季/零玩家切换完整协调 |

主要 P1 既有恢复边界：ZSET 丢失但版本保留时重放不能补榜；版本 Hash 丢失后旧事件可被接受；两者丢失且无 Pending 时没有触发全量恢复的来源。Completed 不重开，不依靠“最终有重试”掩盖。上线前需明确人工/受控重建和对账流程；具体方案与实验数据见 [T07](23-gl007-t07-reliability-validation.md) 和 [工程实践 04](engineering/04-redis-projection-consistency.md)。

其他未验证/未实现：Redis Lua 意外错误的部分写入恢复、OOM/ACL 真实注入、真实 ACK 丢失/网络分区/进程崩溃、备份恢复演练、认证/TLS 专项验收、Linux/x86 构建、生产吞吐/P99/时效目标、多 Worker、完整赛季归档、Failed 管理和实际告警、自动重建。不能把日志输出当作告警接入，不能把版本保护当作跨存储分布式事务。

## 8. T08 修改与交付门禁

本轮仅调整跨存储证据输出配置，补工程实践/源码索引/交付报告和 README，纠正 SRS 的重复验收编号（时长条目 AC-17→AC-18，原上游有序条目仍为 AC-17，未改规则）。不改生产业务、数据库结构、依赖或 main.cpp。

| 文件 | T08 职责 |
|---|---|
| `CMakeLists.txt` | 跨存储测试证据 FILEPATH 配置及每构建目录默认输出 |
| `docs/01-requirements.md` | 消除 AC-17 编号冲突，业务内容不变 |
| `docs/engineering/04-redis-projection-consistency.md` | 从实际源码/实验沉淀 Outbox、Worker、版本及恢复边界 |
| `docs/engineering/README.md` | 三个已实现核心模块的阅读链路、测试、分工；标明 LeaderboardCache 未实现 |
| `docs/24-gl007-delivery-report.md` | 任务追踪、迁移事实、最终回归、交付边界 |
| `README.md` | 实际架构、项目进度、结果及文档索引 |

交付前核对全部 diff、仅暂存本轮文件，执行 git diff --cached --check，检查凭据/Token/本机路径/代理、编译/IDE/依赖缓存和临时文件；main.cpp 以任务开始 SHA-256 对照并排除。原始日志、归档、机器环境和凭据不进入 Git。提交后正常推送功能分支，不强推；PR 只供独立评审，不合并、不使用自动关闭 Issue 的正文。

## 9. 可据实用于简历与面试的成果

- 在 C++20 模块化单体中实现 MySQL Transactional Outbox，将玩家状态、结算历史及排名事件置于同一事务；采用 RAII/行锁/唯一约束和历史载荷比较支持可重试结算。
- 基于 hiredis 封装线程独占 RAII 连接，以 45 位精确复合分数和 Lua 序号比较实现版本化 Redis 排名投影，正确处理新版本降分、重复及乱序事件。
- 共同完成单 Worker 生命周期、条件变量通知与轮询、服务/任务分级指数退避、连接重建及持久化 Failed/CAS；真实存储实验验证“Redis 已成功但 MySQL 未确认”窗口的安全重复消费。
- 识别并实测双 Key 丢失后的版本保护边界，在隔离环境验证从 MySQL 一致快照离线重建，而非宣称缓存任意丢失均可自动恢复。

引用时附阶段/最终测试数据和故障模型；不添加未经测量的 QPS、P99、可用性百分比、零丢失或生产级标签。开发者亲手实现与 Codex 增量分工见源码索引和 T06 报告，团队成果应按实际参与范围说明。
