# 核心源码复习索引

按“事务所有权 → 结算业务 → 异步投影”顺序阅读。本文对应 GL-007 T08，阶段实现与最终回归数据见 [交付报告](../24-gl007-delivery-report.md)。

| 模块 | 源码入口与关键调用链 | 优先阅读的测试 | 工程记录 |
|---|---|---|---|
| TransactionGuard（已实现） | [ITransaction](../../src/repository/ITransaction.h) → [TransactionGuard.h](../../src/repository/TransactionGuard.h)/[.cpp](../../src/repository/TransactionGuard.cpp) → [MySqlTransaction](../../src/repository/MySqlTransaction.cpp) → [MySqlConnection](../../src/repository/MySqlConnection.cpp) | [Fake/RAII 单元测试](../../tests/TransactionGuardTest.cpp)、[真实事务集成](../../tests/MySqlTransactionIntegrationTest.cpp) | [01 RAII 设计演进](01-raii-transaction-guard.md)、[T03](../11-gl006-t03-transaction-management.md) |
| SettlementService（已实现） | [接口](../../src/service/SettlementService.h)、[settle](../../src/service/SettlementService.cpp)：Idle → guard/RC → 玩家锁 → 历史重放/冲突 → 校验 → 玩家/历史/Outbox → commit → 尽力通知 | [Fake 业务单元](../../tests/SettlementServiceTest.cpp)、[真实 MySQL](../../tests/SettlementServiceMySqlIntegrationTest.cpp)、[并发结算](../../tests/SettlementReliabilityMySqlTest.cpp)、[跨存储](../../tests/CrossStorageReliabilityTest.cpp) | [02 并发](02-mysql-concurrency-control.md)、[03 幂等](03-idempotent-settlement.md)、[T05](../20-gl007-t05-settlement-outbox.md)、[时长补充](../21-gl007-t05-duration-boundaries.md) |
| OutboxWorker（已实现） | [接口/配置](../../src/service/OutboxWorker.h)、[start→run→processEvent→stop](../../src/service/OutboxWorker.cpp)、[线程独占会话工厂](../../src/service/MySqlRedisOutboxSession.cpp)、[Lua](../../src/repository/RedisLeaderboardRepository.cpp)、[Outbox CAS](../../src/repository/MySqlOutboxRepository.cpp) | [生命周期/通知/退避 Fake](../../tests/OutboxWorkerTest.cpp)、[真实迁移及 Worker](../../tests/OutboxWorkerIntegrationTest.cpp)、[跨存储故障窗口](../../tests/CrossStorageReliabilityTest.cpp)、[故障装饰器与快照](../../tests/support/CrossStorageTestSupport.h) | [04 投影一致性](04-redis-projection-consistency.md)、[T06 分工记录](../22-gl007-t06-outbox-worker.md)、[T07 实验](../23-gl007-t07-reliability-validation.md) |
| LeaderboardCache（**未实现**） | 尚无该类或源码入口；C++ 内存快照、多级缓存及查询协调属于后续任务 | 没有实现测试，不能以编码器/Redis Repository 测试替代 | [ADR-001 的设计方向](../adr/ADR-001-rank-leaderboard-boundaries.md)，不属于 GL-007 已交付成果 |

## 建议自查的问题

1. TransactionGuard：构造 begin 若抛异常，谁负责失效连接？为什么析构仅处理 Active，且 noexcept、禁止拷贝移动？Committed 后连接恢复失败与 CommitUnknown 为什么不同？
2. SettlementService：为什么四 Repository 必须同连接？为什么先锁玩家再读历史？五字段比较、比赛序号和唯一约束各解决什么？为什么旧历史重放先于新比赛时长上限？通知抛异常能否改变已确认的结算？
3. OutboxWorker：何时连续查询、何时等待？sticky 通知如何避免等待前通知丢失？为什么不能持等待 mutex 做网络 I/O 或 join？为什么服务退避只允许 stop 提前唤醒？写结果未知为什么需要新会话重新查询？

## OutboxWorker 开发者实践与增量完善

开发者亲手写出了 processEvent 的“Redis→MySQL”顺序、run 的批量串行循环和停止检查、start 的线程创建/异常恢复、stop/析构基础回收、notify 的互斥通知标志，以及 unique_lock + condition_variable + Lambda 等待。这些构成最终实现骨架，阅读时可对照原注释理解控制流。

Codex 在此基础上补齐 stop 解锁后 join、线程入口兜底、禁止重复清理的所有权约束、同线程独占连接工厂、服务/任务分级退避、Failed/CAS、状态不匹配诊断及提交后尽力通知；没有改为通用调度框架。T06 报告保存初始快照来源和逐项分工，T07 追加真实存储故障与离线重建实验，T08 主要做回归及文档。

学习阶段的简化 RAII/线程示例应与最终实现区分；本索引指向真实最终代码，不将示例中的省略错误处理当成实际契约，也不把尚未实现的 LeaderboardCache 列为交付。
