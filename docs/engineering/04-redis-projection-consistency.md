# 工程实践 04：MySQL 权威结算与 Redis 异步投影

本文对应 [Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)、[SRS V1.6](../01-requirements.md)、[ADR-001](../adr/ADR-001-rank-leaderboard-boundaries.md)。以 GL-007 已提交代码和真实实验为依据；最终双配置数据见 [交付报告](../24-gl007-delivery-report.md)，完整故障模型与状态快照说明见 [T07](../23-gl007-t07-reliability-validation.md)。排行榜查询、C++ 内存快照、HTTP API 和生产在线重建尚未实现。

## 1. 为什么没有直接双写

SettlementService 负责 MySQL 中的权威排位状态，Redis 仅负责可重建的排名投影。若事务提交后直接 ZADD，MySQL 成功、Redis 失败会丢失同步意图；若先写 Redis，再提交 MySQL，回滚又可能留下不存在的排位。把网络重试放在结算线程还会把 Redis 可用性带入响应路径。

本项目在原有结算事务中同时更新玩家、插入不可变历史、插入 Outbox，成功后才做尽力通知。通知丢失不等于事件丢失，Worker 的持久化查询兜底；Redis 失败不撤销已经确认的结算。MySQL 与 Redis 之间没有跨存储事务，因此保留短暂不一致窗口，而不是宣称两者瞬间原子提交。

```mermaid
flowchart LR
    R[结算请求] --> S[SettlementService]
    S --> T[同一 MySQL 事务]
    T --> P[玩家状态]
    T --> H[结算历史]
    T --> O[Pending Outbox]
    T --> C[确认 COMMIT]
    C -.尽力通知.-> W[单 Worker]
    O --> W
    W --> L[Redis Lua 比较版本并投影]
    L --> A[MySQL 完成确认]
```

## 2. 权威事务：先保证结算，再派生排名

入口为 [SettlementService::settle](../../src/service/SettlementService.cpp)。四个 Repository 与每次新建的 Idle MySqlTransaction 必须使用同一个 MySqlConnection；Worker 自己另建连接。

调用顺序是：基本参数与 Idle 检查 → TransactionGuard 以 RC 开事务 → 玩家 FOR UPDATE → 历史当前读 → 历史重放/冲突 → 新请求时长、赛季和序号检查 → 计算玩家状态 → 三份写入 → COMMIT → 通知。关键写入摘录：

```cpp
repository_.updatePlayerStats(playerSeasonStats);
matchSettlementRepository_.insertSettlement(matchSettlement);
// 从同一份结算后状态构造 event，校验相对时间和编码结果。
outboxRepository_.insertEvent(event);
guard.commit();
notifyCommitted();
```

历史业务键为 `(matchId,uid)`，对比 seasonId、matchSequence、isWin、startTime、endTime 五字段。相同历史返回 Success，不加分、不新增事件、不通知；载荷不同为 RequestConflict。玩家赛季内序号必须等于已成功总场次+1；Outbox 唯一键 `(uid,season_id,match_sequence)` 进一步阻止重复事件。事务和唯一约束的职责不同，均予保留。

RC 是 GL-006 实验复现 RR 间隙锁死锁后的结算局部选择，保留玩家行锁，结束后恢复原会话隔离级别；没有改全局隔离级别，也不保证消除所有死锁。详见 [并发控制实践](02-mysql-concurrency-control.md)。

事务状态决定异常响应：CommitUnknown 不能等同回滚；Confirmed Committed 后恢复连接失败仍为业务成功，失效连接丢弃。历史重试用于消除业务重复，不保证外部请求从不收到不确定结果。参见 [RAII 实践](01-raii-transaction-guard.md)、[幂等实践](03-idempotent-settlement.md)。

## 3. 完整状态事件、45 位编码与双 Key

[OutboxEvent](../../src/model/OutboxEvent.h) 保存的是可直接投影的完整排名状态，不是“积分加一”增量。版本较新的降分也必须覆盖旧状态。

| 数据 | 来源与契约 |
|---|---|
| seasonId / uid | 请求及对应权威玩家记录 |
| matchSequence | 本次成功序号，等于结算后的 totalGames，正 INT |
| encodedScore | 结算后的积分、胜率编码、相对积分达成时间 |
| status / retryCount | Pending=0 / 0 |
| createdAt / nextRetryAt | 初始均为创建时 Unix 秒 |
| completedAt / lastErrorCode / failedAt | 初始 NULL |

[RankingEncoder](../../src/service/RankingEncoder.cpp) 的结构保持为 `10+10+25` 位：

```text
[44..35] score | [34..25] winRateCode | [24..0] 31536000-elapsedSeconds
```

score 为 0～735，胜率为 0～1000，elapsedSeconds 为 0～31536000。合法整数小于 2^45，转换为 Redis double score 不损失整数精度。按编码降序得到积分降序、胜率降序、达成时间升序。member 是固定九位十进制 UID，可在同编码下按 Redis member 字典序处理 UID 兜底；正式查询接口仍未实现。

赛季最长 364 天、新比赛最长 24 小时，归属由开始时间 `[start,end)` 判定，允许跨赛季结束。末秒开赛的极端相对时间为 31535999；不截断、不重置时间、不以接收时间代替结束时间。历史重放先于新时长上限，以保留已成功旧历史的契约。异常持久化达成时间仍应编码失败并回滚；Q-03 的可信时间认证、偏差、未来时间校验细则没有因此解决。

默认 Key：`gl:leaderboard:<seasonId>:rank` 是 ZSET；`gl:leaderboard:<seasonId>:version` 是 Hash，field 同 member、value 为已投影序号。测试可注入独立前缀，零场次不入榜。

## 4. Lua 保证什么，以及不保证什么

[RedisLeaderboardRepository](../../src/repository/RedisLeaderboardRepository.cpp) 用 redisCommandArgv/EVAL 传入两个 Key 和三个参数，预检查参数个数、UID、合法编码、版本、Key 类型和该 UID 的已有版本，再执行：

```lua
if currentVersion >= newVersion then return 0 end
-- 所有可预见校验在写入前完成。
redis.call('ZADD', KEYS[1], ARGV[2], ARGV[1])
redis.call('HSET', KEYS[2], ARGV[1], ARGV[3])
return 1
```

上段为省略前置校验后的核心摘录，不能独立作为完整脚本。1 映射 Applied，0 映射 Ignored；异常不映射 Ignored。执行期间其他客户端不能插入“比较版本”和“写入”之间，但 Redis Lua **没有运行错误回滚**：ZADD 已执行后 HSET 若发生未预见错误，前写不会自动撤销。类型与版本预检查减少可预见的部分写入，不能替代 OOM/ACL/持久化故障后的恢复设计。RedisConnection 通信失败会失效，不自动重发可能已经执行的写命令。

T03 的真实独立连接并发最终保留最高版本；T07 的可控乱序先投影 v3，v1/v2 随后均 Ignored 且被确认，新版本降分被保留。这不依赖分数单调递增，也不是传输层 exactly-once。

## 5. OutboxWorker 完整运行链路

阅读 [OutboxWorker.h](../../src/service/OutboxWorker.h)、[OutboxWorker.cpp](../../src/service/OutboxWorker.cpp)，再看 [MySqlRedisOutboxSession](../../src/service/MySqlRedisOutboxSession.cpp)：

1. 外部控制线程 start；线程入口 catch-all，工厂在 Worker 线程创建独占 MySQL/Redis 会话、Repository 和 MySQL threadInit/threadEnd 作用域。
2. 查询 Pending 且 next_retry_at<=now，按 next_retry_at、id 排序，默认每批 100。普通 SELECT，不是分布式领取或租约。
3. 批内逐条串行执行，先 Redis 投影，再 MySQL markCompleted。Applied/Ignored 都可确认；确认 false 是状态异常，不能静默成功。
4. 有可执行任务继续查询；空批次才 condition_variable 等待通知或默认 500ms 轮询。
5. 任务错误持久化失败计数和下次时间，继续其他事件；服务错误停止本批次，释放整个会话、退避、重建后重新查询。
6. stop 设置停止标志并通知，等当前事件处理流程结束，在下一条前退出；join 后允许再次 start，析构自动回收。

这是一条单进程、单 Worker 链路。借用 Repository 的构造入口保留给测试/自管适配器，不能替换连接，遇到服务错误会安全停止；生产重连应使用工厂入口。

### 开发者骨架与后续增量的分工

依据 [T06 开发记录](../22-gl007-t06-outbox-worker.md)，不是把最终所有代码都归给自动化工具：

| 开发者亲手完成的初始部分 | 保留与后续完善 |
|---|---|
| processEvent：Redis 后 MySQL | 保留执行顺序，完善 Applied/Ignored、任务分类、确认 false |
| run：批量、串行、逐条停止检查 | 保留骨架，补服务级恢复、非阻塞任务退避、持久化终态 |
| start：建线程及异常恢复 | 保留，补线程入口 catch-all 与同线程会话工厂生命周期 |
| stop 与析构 RAII | 补加锁停止、解锁后通知/join、禁止拷贝移动和自身 join 契约 |
| notify 的互斥通知标志 | 保留，普通通知不允许绕过服务故障退避 |
| unique_lock、condition_variable、Lambda 谓词 | 保留 idle 等待，另设只接受停止的服务退避谓词 |

T06 初始快照保存在本机忽略目录，历史报告记录其来源；Git 中最终代码由开发者基础实现和 Codex 增量共同形成。T07 只新增真实故障窗口和重建实验，T08 未改 Worker 生产实现。

### 条件变量与生命周期复习要点

通知是受同一 mutex 保护的 sticky flag：先通知后等待仍可由谓词观察；虚假唤醒不会产生任务或缩短服务退避。notify 在解锁后唤醒，stop 解锁后 join；不持等待 mutex 执行数据库网络调用、销毁连接或 join，避免阻止通知和死锁。

外部控制线程串行调用 start/stop/析构；notify 可并发。重复 start 不创建第二线程，重复 stop 安全；禁止 Worker 自己的回调 stop/析构自身。连接各由一个线程独占。停止能提前唤醒 idle/退避，但不能取消已发出的 I/O，连接默认各 3 秒超时不等于整体 stop 的硬实时保证。

## 6. 两类重试与三种状态

| 异常来源 | 处理与计数 |
|---|---|
| 确定事件错误：invalid_argument、GL_TASK_ARGUMENT、GL_TASK_VERSION | 持久化 retry_count；到期后再投递；达到预算 Failed |
| RedisConnectionError、共享 Key 类型、OOM、NOPERM、未知命令错误 | 服务级暂停/重连，不消耗事件预算；重连不代表错误配置已修复 |
| MySQL 查询、确认、失败记录异常及影响行数不符 | 服务级丢弃会话、重新查询；不把数据库服务问题判为坏事件 |
| 未知异常 | 保守服务级；线程入口兜底，不能逃逸触发 terminate |

默认服务退避 1、2、4…60 秒，没有次数上限，健康处理/空查询重置本地计数；只有 stop 可缩短等待。任务退避同样 1…60 秒，以 Unix 秒持久化 next_retry_at，向上取整会有不足一秒余量。任务默认最多 10 次失败尝试，包含首次失败；retry_count 0→1 是第一次，不是额外允许 10 次重试。饱和翻倍算法避免移位/乘法溢出，测试含 INT_MAX。

```mermaid
stateDiagram-v2
    [*] --> Pending: 同结算事务插入
    Pending --> Pending: 任务失败，原子CAS计数和下次时间
    Pending --> Completed: Redis Applied或Ignored后确认
    Pending --> Failed: 达失败预算，保留错误码和failed_at
```

Completed/Failed 均不再被 Pending 查询取出，API 不会把它们重置。recordFailure 以 id、Pending、expectedRetryCount 为条件，将次数、诊断、时间、终态放入单条原子 UPDATE；受影响行数检查/CAS 防止旧计数重复递增。SQL SET 中计数赋值最后，避免左到右求值改变状态阈值。

写结果不确定时重新查询，不盲目重发自增。记录失败写已成功但调用报错时，下次看到 retry_count=1 和未来执行时间；确认已成功则任务不再出现。Failed 保留固定安全错误码，未接入实际告警、管理界面、自动重开或死信队列；修复需审查权威状态并制定人工恢复操作，不伪造更高版本覆盖。

## 7. Redis 成功、MySQL 确认失败的窗口

T07 在真实 Redis 写入后、实际确认前关闭 Worker 自己的 MySQL 连接。窗口为 Redis score=136665182884/version=1、MySQL Pending/retry=0，原生 SDK 报 code=0/HY000。Worker 丢弃会话后新建连接，重查同一事件；Lua 返回 Ignored，再确认 Completed。观察 Applied=1、Ignored=1、确认调用=2，权威玩家/历史/事件各保持一次效果。

另一个实验先实际确认到 Completed，再由装饰器抛模拟 2013，新查询为空，Applied=1、确认调用=1，没有重新投影。实际 recordFailure 落库后再抛模拟错误也只保留一次计数。后两者是**真实存储上的模拟调用结果异常**，不是实际 ACK 丢失。

Worker 正常 stop 并销毁后，新对象也能继续处理 Pending。专用 Redis QUIT 后触发真实通信错误并恢复连接，属于正常对端关闭诱发的 SDK 错误；没有停止共享服务，也没有证明真实网络分区或进程崩溃恢复。

## 8. 双 Key 丢失：版本保护的前提失效

T07 各模式均先有三条 Completed，A=4 分/v2，B=1 分/v1，随后只删本次独立命名空间的 Key：

| 丢失模式 | 实测结果 |
|---|---|
| 仅 ZSET 丢失，Hash 保留 | Pending 为空；重投 A 的 v1 被 Ignored，缺榜未恢复 |
| 仅 Hash 丢失，ZSET 保留 | 旧 v1 被 Applied，A 从最新编码 171024921152 降回旧编码 136665182884 |
| 两者都丢失 | 旧事件可 Applied，但只补回旧 A，B 仍缺失，不能恢复全集 |

因此“Outbox 可重试”不等于“Completed 数据可自动重建”，Hash 丢失还会失去拒绝旧版本的依据。没有将复现这些预期恢复限制的测试通过误写成系统自动恢复成功。

实际最小离线实验：暂停写入、Worker 和读取 → 从 MySQL 玩家/赛季一致快照生成排名和 totalGames 版本 → 写入唯一 staging 双 Key → 逐项和基数核对 → 同次 EVAL 预检查后 RENAME 双 Key → 核对 → 新 Worker 恢复并结算新比赛。三种模式均恢复到 A v2/B v1，后续 A 第三场降分为 v3，旧 v2 被拒绝。Completed 元数据未被重开或改写。

实验控制线程保证无并发生产者/读者，测试专用切换只覆盖非空单赛季、同 Redis 实例，不是已交付的在线重建模块。生产离线方案需要真正的写入/读取闸门、运行中 Worker 排空、一致快照、完整成员/分数/版本对账、诊断和恢复流程；不停写在线方案还需 generation 路由、快照/增量边界、切换追赶及故障补偿。跨赛季、零玩家及切换过程 OOM/断网等仍待单独设计和验证。

## 9. 证据与适用边界

T01～T07 的阶段数据和原始失败均保留在阶段报告，不把不同基线的用例数相加当成最终数量。T07 为 13 组实验加 1 组环境检查、44 条状态快照；T08 对最终代码做双配置完整回归，具体数据见 [正式交付准备报告](../24-gl007-delivery-report.md)。

当前验证支持：同事务权威三写、有限并发结算正确性、Lua 版本保护、串行 Worker 分级恢复和隔离离线重建实验。尚不支持声称：端到端 exactly-once、所有缓存故障自动恢复、真实网络 ACK 丢失或进程崩溃恢复通过、生产吞吐/P99/投影滞后达标、多 Worker 或多节点可靠性、完整赛季归档协调。SRS 的 ≤3 秒投影时效是目标，默认 500ms 轮询不是该目标的压测证据。

复习入口统一见 [核心源码阅读索引](README.md)。
