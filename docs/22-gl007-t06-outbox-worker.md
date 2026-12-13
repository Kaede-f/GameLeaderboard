# GL-007-T06：Outbox Worker 开发与验证报告

日期：2026-12-13；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`，基线 `af02d9f`。已阅读 Issue、SRS V1.6、ADR-001、T02～T05 工程记录及本地实际实现。T01～T05 和开发库 002/003 已由开发者验收；**本轮为 T06 工程交付，等待独立评审，没有勾选 T06 验收、创建 PR 或进入 T07。**

## 开发者亲手实现与本轮增量

开发者原始 OutboxWorker.h/.cpp 未提交快照保存在本地 `out/gl007-t06-validation/*.developer-original`。保留原有类名、方法和消费骨架，未改成通用调度框架：

| 开发者已有部分 | 保留及完善情况 |
|---|---|
| processEvent：Redis 投影 → MySQL 完成确认 | 顺序保留；Applied/Ignored 均确认；区分任务失败、服务失败和确认 false |
| run：批量查询、逐条串行、每条前检查停止 | 保留；有任务连续消费、空批次才等待；服务故障丢弃批次，任务故障继续下一条 |
| start：创建线程、创建失败时恢复 running | 保留；线程入口增加 catch-all，工厂资源在工作线程创建和释放 |
| stop：停止标志及 join | 补互斥锁设置标志、解锁、主动 notify_all，再无锁 join |
| notify：互斥保护通知标志并唤醒 | 保留，等待前通知也不会丢失；故障退避只响应 stop，普通通知不能绕过 |
| condition_variable + unique_lock + Lambda 谓词等待 | 保留，谓词防虚假唤醒；idle/故障退避分别使用不同谓词 |
| 析构调用 stop 的 RAII | 保留，显式 noexcept、禁止拷贝移动，按外部控制线程串行启停契约回收 |

额外完成 Failed 持久化、分级指数退避、安全错误码、独占连接工厂、提交后通知和测试。保留 main.cpp 全部独立练习内容，不修改、不提交；没有另建正式服务启动器。

## 最终运行链路与生命周期

生产入口使用 `OutboxWorker(SessionFactory, options)`。`makeMySqlRedisOutboxSessionFactory` 返回工厂，在 Worker 线程创建 MySQL/Redis 连接和两 Repository；MySQL threadInit/threadEnd 也在该线程配对，连接销毁先于 threadEnd。每次服务故障释放整个会话，退避结束后新建并重新查询，不复用失效连接或旧批次。

保留原 `OutboxWorker(IOutboxRepository&, ILeaderboardRepository&, options)` 引用入口供 Fake/自管适配器使用；借用资源不能被 Worker 替换，因此此模式遇到服务错误会安全停止，**不提供生产重连保证**。生产代码应使用工厂入口，不把外部结算连接借给 Worker。

```text
独占会话 → Pending 到期批量查询（默认100）
→ 逐条 Redis Lua 版本化投影
→ Applied / Ignored：MySQL markCompleted
→ 确定的任务错误：原子记录失败计数、调度重试或 Failed，继续其他任务
→ 连接/服务/确认错误：停止当前批次，销毁会话，服务级退避，再新建会话查询
→ 空批次：等待通知或500ms轮询
```

start/stop/析构由外部控制线程串行调用；notify 可并发。重复 start 不创建第二线程，重复 stop 可用，stop/join 后可 restart。禁止从 Worker 回调内 stop/析构自身，也不支持多个控制线程并发启停。停止等待当前任务的投影、确认或失败记录完成，然后在下一条前退出，不强制终止线程、不要求处理完整批次。等待互斥锁不覆盖网络调用、资源销毁或 join。

停止能立即唤醒 idle/服务退避，但不能取消已发出的网络操作。生产 Worker 的 MySQL connect/read/write 默认各 3 秒；Redis 沿用可配置的连接/命令超时（默认各 3 秒）。这是单次 I/O 的限制，不是整体 stop 的硬实时 SLA。MySqlConnection 原四参数调用保留驱动默认行为，只有显式传入可选超时的 Worker 会话改变本连接选项；未改全局工具链、数据库/Redis 配置或权限。

线程入口捕获所有异常，防止异常逃出触发 terminate；异常清理后资源仍由该线程释放。未强制注入 OS 线程创建失败或 OS 级虚假唤醒；创建失败恢复逻辑和等待谓词经静态检查，线程内工厂异常、普通通知下谓词保持、停止唤醒已实测。

## 分级异常与计数语义

| 类别 | 真实契约与处理 |
|---|---|
| 任务级 | 投影参数校验的 invalid_argument；Lua 标记的 GL_TASK_ARGUMENT、GL_TASK_VERSION。持久化失败计数，不阻塞其他事件 |
| Redis 服务级 | RedisConnectionError；GL_SERVICE_KEY_TYPE、OOM、NOPERM、未知 RedisCommandError。暂停批次，不增加任务 retry_count |
| MySQL 服务级 | 查询、markCompleted、失败记录写入的异常，以及确认 false/CAS false。释放会话、退避后重查，不当作事件本身错误 |
| 其他异常 | 保守按服务级；不把未知错误消耗到 Failed，不把异常当 Ignored |

RedisCommandError::code() 只提取首个长度不超过64、由大写 ASCII/数字/下划线组成的 token；其余归 ERR，what() 仍为固定文字。Lua 只新增诊断标签，参数检查、版本比较及写入顺序不变。共享 Key 类型错误不会导致整个赛季任务被错误地逐一标 Failed；重连本身不能修复错误 Key、OOM 或权限，仍需人工排查。

服务故障本地连续计数独立于数据库任务计数：1s、2s、4s…最大60s，无重试次数上限；成功处理或健康空查询后重置。steady-clock 条件变量等待只接受停止谓词，通知/虚假唤醒不能缩短退避。进程重启不持久化这个服务计数。

任务默认最大 **10次失败尝试**：retry_count 初始0，首次失败计1，即最多首次失败加9次失败重试；成功投影/确认不增加该计数。持久化间隔为1s、2s、4s…最大60s，达到阈值原子变 Failed。next_retry_at 是 Unix 秒，向上取整后加间隔，避免实际等待少于配置值，存在不足1秒的取整余量及轮询延迟。默认值是本轮建议配置，不是性能验收参数。旧 Pending 已耗尽配置预算时直接 Failed，不再投影或增加原计数，含 INT_MAX 也不溢出。

指数计算饱和、不移位指数或溢出乘法，测试覆盖 INT_MAX 次计数与 int64 上限。batch/等待/退避参数须正数，service/idle等待上限24小时以限制chrono等待范围。

## Failed 数据与 Repository

OutboxStatus 保留 Pending=0、Completed=1，新增 Failed=2；表新增 nullable `last_error_code VARCHAR(64)`、`failed_at BIGINT`，模型对应 optional。诊断只持久化固定类别码，不写密码、SQL、地址或原始 exception.what()。

新表共12字段、10项 CHECK（四表合计27项）：Pending 的 completed_at/failed_at 均 NULL；Completed 的 completed_at>=created_at 且 failed_at NULL；Failed 的 completed_at NULL、failed_at>=created_at、retry_count>0、error code 非空。原有 Pending/Completed 即使 retry_count>0，也允许旧诊断 NULL，不伪造历史失败原因。

```cpp
bool recordFailure(std::int64_t id, int expectedRetryCount,
    std::int64_t nextRetryAt, std::int64_t failedAt, int maxAttempts,
    const std::string& errorCode);
```

单条 Prepared UPDATE 以 `id + status=Pending + expectedRetryCount` 为条件，在一个原子写中记录下次时间、错误码、计数和终态；计数赋值最后，避免 MySQL SET 从左到右求值改变阈值判断。预算已耗尽时保留计数，只补终态和诊断。true 表示匹配一行，false 为不存在/非Pending/旧计数；参数错误和数据库错误抛异常。旧 scheduleRetry 作为兼容接口保留，Worker 不使用它。

MySQL 写入结果未知时，不在连接上重发递增语句；丢弃会话后重新查 Pending。若原更新成功，将看到新计数/未来调度时间或已消失的终态；CAS 也拒绝旧计数重复递增。Redis 成功但 MySQL 确认失败仍保留可恢复性，下次 Lua Applied/Ignored 后再确认。markCompleted false 明确记录 MARK_COMPLETED_FALSE，并按状态异常恢复，不能静默成功。

Failed 不再被 Pending 查询或确认/调度接口取出/重置，事件和最后错误保留。修复前先检查权威状态、任务与 Redis 数据；当前没有自动重开、清理或管理界面。若需人工重开，应停止 Worker、备份及保留诊断审计，审查载荷/版本后设计明确的恢复操作，同时满足 Failed/时间 CHECK；不能伪造更高比赛序号强行覆盖，也不能仅为清队列删除事件。这不等于已实现运维恢复系统。

## 通知与最小组装

SettlementService 增加默认空的可选 `std::function<void()> onCommitted`，保留四 Repository 构造兼容。只有本次确实插入事件且确认 Committed 才通知，包括确认提交后的连接恢复失败路径；历史重放、冲突、回滚、CommitUnknown 均不通知。回调异常捕获并记录，不能改变已提交 Success；持久化查询/500ms轮询兜底，通知不是可靠性存储。

项目没有正式服务入口，使用以下库级组装（options 由调用方运行时安全填充，示例已有结算 Repository 同属 settlementDb）：

```cpp
OutboxWorker worker(makeMySqlRedisOutboxSessionFactory(workerOptions));
MySqlOutboxRepository outbox(settlementDb);
SettlementService service(players, seasons, history, outbox, [&worker] { worker.notify(); });
worker.start();
// 每次调用以 settlementDb 构造新的 Idle MySqlTransaction；Worker 完全不用此连接。
// service.settle(request, transaction);
worker.stop();
```

回调应快速返回且 Worker 的生命周期必须覆盖 Service 调用；外部对象按作用域管理。主程序练习未被覆盖。工厂的真实连接组装与生命周期、提交后回调及回调失败分别有集成/单元测试，不把示例描述为已部署的服务入口。

## 004 手动迁移

仅新增 `sql/migrations/004-outbox-failed-state.sql`；实际开发库没有被本轮访问/修改，不重跑实际库的001/002/003。全新 schema 同步当前结构。004 单次原子 COPY ALTER 添加可空列，替换旧 status/completed CHECK 为新 status_v2/lifecycle，新增 error_code CHECK；索引、旧列和旧值保留。

开发者审查/备份、停止相关写入后，显式选择 schema，先 SHOW CREATE TABLE 确认原002结构、CHECK名称及 Pending/Completed 一致性；若结构/旧数据不符先停止评审，不静默修复。仅执行004，不加 --force，之后核对12列/10 CHECK/原三索引/行数/旧列值/新列NULL。DDL隐式提交不能用外层事务回滚。例（替换占位符，不提交凭据）：

```text
mysql --database=YOUR_SELECTED_SCHEMA --user=YOUR_USER --password
mysql> SHOW CREATE TABLE leaderboard_outbox;
mysql> SOURCE sql/migrations/004-outbox-failed-state.sql;
mysql> SHOW CREATE TABLE leaderboard_outbox;
```

独立新库中使用旧002脚本构造历史夹具，再验证004兼容 Pending/Completed 各含0/2次重试的数据；这不是重新迁移实际开发库。原值逐项不变，新诊断NULL，fresh/migrated定义一致；重复004失败且结构/数据不变。备份恢复和实际开发数据兼容性未代验。

## 实际验证

Windows x64、VS2026 / MSVC14.51.36231、CMake4.3.1-msvc1、C++20 `/utf-8`、Connector/C++ Classic9.7.0、hiredis1.3.0；真实 MySQL8.0.27，Redis为既有SSH隧道后的开发者提供6.2（未另查补丁版本）。无新依赖、无服务端配置/权限变更。

| Debug 目标 | 最新用例数 | 通过 | 失败 | 跳过 |
|---|---:|---:|---:|---:|
| OutboxWorkerTest | 24 | 24 | 0 | 0 |
| OutboxWorkerIntegrationTest | 14 | 14 | 0 | 0 |
| MySqlOutboxRepositoryIntegrationTest | 52 | 52 | 0 | 0 |
| RedisConnectionIntegrationTest | 8 | 8 | 0 | 0 |
| RedisLeaderboardRepositoryIntegrationTest | 34 | 34 | 0 | 0 |
| SettlementServiceTest | 148 | 148 | 0 | 0 |
| SettlementServiceMySqlIntegrationTest | 50 | 50 | 0 | 0 |
| **去重合计** | **330** | **330** | **0** | **0** |

首轮七目标329项一次通过，CTest **105.39s**；后补“等待持久化到期后实际重试”的必要用例，只重跑改动的 Worker 单元目标，24/24通过、**3.23s**。其他六目标未重跑。两个CTest运行 wall time合计 **108.62s**，实际执行353项（含23项重复），上表330为各目标最新版本去重口径。无未运行项被记为通过。

Debug 构建均成功：首次25.62s，补旧计数边界增量14.48s，诊断完善增量9.07s，新增到期重试用例单目标3.80s；配置/构建累计 **52.97s**，无失败构建。所有计时为工具命令实测，不含讨论/等待授权。只执行新增和直接受影响目标，未运行 Release/全量/T07。

单元实测：启停/重复启停/析构回收，串行批量排空，无任务等待，主动通知及等待前通知，完成当前任务后停止，服务退避期间通知不绕过且停止唤醒，Applied/Ignored确认，连接/查询/共享Key/OOM/权限故障恢复且不扣任务计数，任务非阻塞/到期重试/Failed，确认异常/false和失败记录结果未知的重查。时间证据采用回调、条件变量、闩式同步和deadline，不仅靠固定sleep。

真实集成实测：004兼容与约束、CAS计数/终态/INT_MAX、真实Lua错误码；Worker独占真实连接批量处理，版本2的降分覆盖版本1，过时版本Ignored仍确认，损坏玩家版本进入Failed而其他任务继续，MySQL终态与Redis ZSET/Hash一致。只创建全新 gl004_test_ schema与唯一 gl007_test_worker_ Key，数据库保留审计；Redis只清理登记的本次精确Key并核对不存在，未触碰业务/practice数据、FLUSH或全局配置。

可复现命令：配置 GL_TEST_DB_*、GL_TEST_REDIS_HOST/PORT及可选USER/PASSWORD进程环境；缺配置返回77/Skipped，不能算通过。本轮JUnit无跳过。

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard OutboxWorkerTest OutboxWorkerIntegrationTest MySqlOutboxRepositoryIntegrationTest RedisConnectionIntegrationTest RedisLeaderboardRepositoryIntegrationTest SettlementServiceTest SettlementServiceMySqlIntegrationTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^(OutboxWorkerTest|OutboxWorkerIntegrationTest|MySqlOutboxRepositoryIntegrationTest|RedisConnectionIntegrationTest|RedisLeaderboardRepositoryIntegrationTest|SettlementServiceTest|SettlementServiceMySqlIntegrationTest)$' --verbose --no-tests=error
```

原始快照、日志、JUnit、计时在被忽略的 `out/gl007-t06-validation/`；不提交真实连接信息/密码/机器路径。

## 完整文件清单

| 新增 | 职责 |
|---|---|
| src/service/OutboxWorker.h、.cpp | 开发者原实现及增量生命周期、分级退避 |
| src/service/MySqlRedisOutboxSession.h、.cpp | 独占连接与Repository工厂、线程资源顺序 |
| sql/migrations/004-outbox-failed-state.sql | 新增兼容迁移，仅隔离测试已执行 |
| tests/OutboxWorkerTest.cpp | 线程与错误路径单元验证 |
| tests/support/FakeOutboxWorker.h | 同步/可控错误的线程测试替身 |
| tests/OutboxWorkerIntegrationTest.cpp | 迁移、真实Repository及有限消费闭环 |
| docs/22-gl007-t06-outbox-worker.md | 本报告 |

| 修改 | 职责 |
|---|---|
| src/model/OutboxEvent.h | Failed、诊断及失败时间 |
| src/repository/IOutboxRepository.h、MySqlOutboxRepository.h、.cpp | guarded failure API、映射及原子SQL |
| src/repository/MySqlConnection.h、.cpp | Worker可选本连接超时，旧调用默认不变 |
| src/cache/RedisConnection.h、.cpp | 安全错误码，不暴露原始正文 |
| src/repository/RedisLeaderboardRepository.cpp | Lua诊断标签；业务版本逻辑不变 |
| src/service/SettlementService.h、.cpp | 确认提交后的可选尽力通知 |
| sql/schema.sql | 与004一致的新建库结构 |
| CMakeLists.txt | Worker/组装源码、两个新测试和线程链接 |
| tests/MySqlOutboxRepositoryIntegrationTest.cpp | 十二字段、十CHECK及迁移链适配 |
| tests/RedisConnectionIntegrationTest.cpp | 原生WRONGTYPE码验证 |
| tests/SettlementServiceTest.cpp | 提交结果、回调故障、重放不通知 |
| tests/SettlementServiceMySqlIntegrationTest.cpp | 测试装饰器适配新接口 |
| tests/support/FakeSettlementRepositories.h | 不允许Service调用Worker失败调度 |
| README.md、docs/04-mysql-repository.md、docs/17-gl007-t02-redis-connection.md、docs/18-gl007-t03-redis-leaderboard-repository.md、docs/19-gl007-t04-outbox-repository.md、docs/20-gl007-t05-settlement-outbox.md | 当前状态/契约链接，保留阶段实测记录 |

共33个本轮文件；main.cpp原有修改不在提交中。

## 尚未验证与恢复边界

- 未做真实网络分区/COMMIT或确认ACK丢失、进程崩溃、长时资源泄漏、备份恢复、Release/Linux、多进程或规模性能实验。异常结果未知的单元模型不等同真实故障实验。
- 单Worker是契约，不含跨进程独占、Processing、租约、死信队列、自动清理或管理界面。Failed只是保留终态，不是已接入运维告警；日志/数据库诊断也不等于实际监控告警系统。
- Redis全量/部分丢失或Hash版本保留而排名丢失，不能仅靠Pending重试恢复；Ignored仍可能确认，完整重建和对账协调留后续。Lua运行错误不提供回滚，服务错误也不能证明Redis未改动。
- 服务级暂停可能阻塞该Worker其他任务，但不阻塞已提交结算；永久配置/共享数据/权限故障须人工处理。保守默认分类不会自动耗尽所有事件。
- 实际开发库004尚未执行；新代码消费前必须完成审查和手动迁移。原引用构造无连接替换能力，生产须用工厂。启停外部串行、不自析构的契约未扩大。

代码及证据供独立Code Review，未关闭Issue、未标记T06验收；本轮到此，不进入T07。
