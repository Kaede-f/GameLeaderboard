# GL-006-T06：可靠性验证与间隙锁修复

日期：2026-12-10；分支 `feature/GL-006-reliable-settlement`，基线 `7752ffe`。仅 Debug 新增及直接受影响测试，不执行 Release 或全量回归。

## 复现证据与取舍

使用真实 MySQL 8.0.27、Connector/C++ Classic API 9.7.0，复用现有新建 gl004_test_ 隔离库、schema/seed 和事务/Repository 设施。每个工作线程拥有独立连接；观察连接核对两表数据。未访问开发库/预研库、未改权限或服务器全局设置。

可控实验运行完整 SettlementService：两个已有的不同玩家，各自取得玩家记录锁，再查询同一个历史主键索引间隙内的两个不同缺失键。测试历史包装器在双方查询完成后设置有 8 秒超时的 rendezvous，保证双方已经持锁而尚未插入，再同时继续真实 UPDATE/INSERT。没有用固定 sleep 推断并发成立；会话锁等待上限 5 秒，工作结果等待 12–15 秒，整个 CTest 目标上限 120 秒。

| 阶段 | 实际 SQL 结果 | Service 与持久化结果 |
|---|---|---|
| 修复前 RR | 一个插入返回 **1213 / SQLSTATE 40001**，另一个成功 | 一方 DatabaseError 且玩家/历史均无本次变更，另一方 Success 且两表各一次业务效果 |
| 修复前手动会话 RC 候选 | 同一同步时序，双方错误码均 0 | 两个玩家均 Success，各积分/胜场/总场次/历史正确 |
| 修复后 RR 负对照 | 再次为 0、1213 / 40001 | 稳定保留原问题的可重现证据 |
| 修复后生产 RC 路径 | 双方错误码均 0，事务内实际为 READ-COMMITTED | 双方各一次完整提交，结束后服务器与驱动均恢复原 RR |

初始实验在修改生产代码前实际执行 3/3 组，耗时 6.42 秒。修复后的 RR 负对照仅用测试 ITransaction 包装器明确忽略 RC 请求、保留 Default；生产代码不使用此包装器。两个批次分别新建隔离库，未把同一库中重复历史当作初次结算。

根因与 T05 风险判断一致：RR 下兼容的缺失键间隙锁，可阻碍对方后续插入意向，形成死锁。仅锁不同玩家不能消除历史索引上的这一冲突。RC 减少搜索中的间隙锁，但外键、重复键检查仍可能涉及间隙锁，**不保证消除所有死锁**。规则依据：[MySQL 隔离级别](https://dev.mysql.com/doc/refman/8.0/en/innodb-transaction-isolation-levels.html)。

## 最小修复与诊断

- ITransaction::begin 和 TransactionGuard 增加可选 TransactionIsolation 参数：Default 保持原会话级别，ReadCommitted 供本次结算使用；原有无参数调用保持默认行为。没有增加事务工厂、连接池或新依赖。
- Service 仅将守卫初始化改为显式请求 ReadCommitted，保留玩家行锁、历史当前读、五字段幂等比较、校验、积分规则及两表原子写入。
- MySqlTransaction 在开始前读取实际会话级别，设置并核对 RC；确认 COMMIT/ROLLBACK、恢复自动提交后，再恢复并核对原级别。支持原来就是 RC 或 SERIALIZABLE 的连接。恢复失败仍按原规则废弃连接并保留已确认结果；回滚失败或提交未知时不冒险恢复/复用。
- Service 异常日志包含 matchId、uid、事务状态、执行阶段和异常类别。**不原样输出 what()**，避免驱动或业务消息泄露连接信息、SQL、账号或秘密；本轮 SQL 原始错误码/SQLSTATE 由测试 Repository 包装器在重抛前捕获，形成上述证据，不把 Service 耦合到 MySQL 异常类型或引入日志框架。

还复现了一个冲突分类问题：同一历史主键的两个请求指向不同赛季，各自锁住不同玩家赛季记录，历史 INSERT 竞争使输方报 **1062**；原先为一方 Success、一方 DatabaseError。可控实验实际 10 组中 9 通过、此组失败。最小修复为：仅在历史插入异常且本次事务已确认 RolledBack 后，尝试用普通查询重查已提交的不可变历史，复用同一五字段比较来返回重放 Success 或 RequestConflict。此时原事务已结束，不使用旧 RR 快照，也不调用事务外的 FOR UPDATE；若连接恢复失败、重查失败或没有历史，仍返回 DatabaseError。不创建新事务、不重试写入、不引入全局 UID 锁。修复后仍捕获实际 1062，但响应为 Success/RequestConflict，输方赛季玩家数据全部回滚，历史仅一行。

只扩展了一个显式隔离选项及必要的会话恢复检查，未改 Repository 查询、数据库表结构、全局隔离级别或幂等规则。切换、核对和恢复会增加少量数据库往返，本轮没有吞吐量或性能优化结论。

修改文件共 12 个：`CMakeLists.txt`；`ITransaction.h`；`MySqlTransaction.h/.cpp`；`TransactionGuard.h/.cpp`；`SettlementService.cpp`；`tests/SettlementReliabilityMySqlTest.cpp`；两个受影响单元测试及 `tests/support/FakeSettlementRepositories.h`；本文。main.cpp 原有无关变更保留，连接和 Repository 实现、SQL 脚本未修改。

## 实际测试结果

新增目标为 SettlementReliabilityMySqlTest，复用已有 Threads::Threads（系统线程设施），标记 integration/mysql/settlement/reliability。工作线程独占连接并完成驱动线程清理；所有等待有上限。

| 新增真实场景 | 实际验证 |
|---|---|
| 同玩家同请求，3 个并发调用 | 3 个 Success；仅 1 个新提交、2 个历史重放；最终积分 1、胜场 1、总场次 1、历史 1 行 |
| 同主键、胜负载荷冲突，2 个并发调用 | 恰好 1 个 Success、1 个 RequestConflict；玩家与完整历史对应实际胜方，场次/历史均为 1，未覆盖 |
| 同主键、不同赛季/时间载荷，2 个同步调用 | 实际 1062 经确认回滚后的历史重查分类为 RequestConflict；只有赢家赛季增加一场，输方无部分更新，九字段历史对应赢家 |
| 不同玩家，3 个并发调用 | 均 Success，各自积分、胜场、场次、最高积分、达成时间及完整历史正确，无跨玩家污染 |
| 玩家 UPDATE 后历史 INSERT CHECK 失败 | 捕获真实 **3819**；DatabaseError、事务 RolledBack，玩家仍为初始零场次/NULL 时间，历史为 0；新事务重试后仅写入一次 |
| RR 与 RC 同步缺失键插入 | 上表两类实测结果；除状态外逐玩家核对积分/胜场/总场次/最高积分/达成时间及九字段历史 |
| 隔离恢复 | RC 提交及重放/冲突/约束失败回滚后恢复原 RR；原 SERIALIZABLE 和 RC 的独立案例也恢复正确，服务器会话值、驱动缓存及自动提交均核对 |

新增程序最终 **10/10 组通过**（含初始化、两个间隙锁对照及上述业务/恢复场景），其中执行 18 次完整 Service 调用。此前只验证基础行锁的 T04 测试没有重跑。

| 本轮 Debug CTest 目标 | 通过/总数 | 失败 | 跳过 | 耗时 |
|---|---:|---:|---:|---:|
| SettlementServiceTest | 124/124 | 0 | 0 | 0.04 秒 |
| SettlementServiceMySqlIntegrationTest | 43/43 | 0 | 0 | 58.83 秒 |
| TransactionGuardTest | 18/18 | 0 | 0 | 0.06 秒 |
| MySqlTransactionIntegrationTest | 25/25 | 0 | 0 | 28.88 秒 |
| SettlementReliabilityMySqlTest | 10/10 | 0 | 0 | **30.37 秒** |
| 合计 | **220/220** | **0** | **0** | 分批验证，见下文 |

配置、主程序与上述目标构建成功。首轮五目标 219/219 通过，CTest 耗时 114.90 秒；补充跨赛季主键竞争后，新目标一轮为 9/10（1 失败），耗时 30.31 秒，随后修复。最终仅重跑受该 Service 修复影响的三个目标，**177/177 通过，3/3 目标通过，耗时 89.25 秒**；两个事务目标代码未再变更，沿用本轮首轮的 43/43 结果，没有重复运行。这是五个不同目标最后有效结果的 220 组汇总，不是一次全量回归。

加上修改前 RR/RC 实验 6.42 秒，本轮四次 CTest 总用时约 240.88 秒；其中包含上述已修复的失败，未将失败或预实验重复计入最终通过组数。只运行直接受修改影响的目标，不计未运行项为通过。

复现（已配置 GL_TEST_DB_* 进程环境的 VS x64 Native Tools 终端）：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4 --target GameLeaderboard SettlementReliabilityMySqlTest SettlementServiceTest SettlementServiceMySqlIntegrationTest TransactionGuardTest MySqlTransactionIntegrationTest
ctest --test-dir out/build/x64-debug -R '^(SettlementReliabilityMySqlTest|SettlementServiceTest|SettlementServiceMySqlIntegrationTest|TransactionGuardTest|MySqlTransactionIntegrationTest)$' --verbose --no-tests=error
```

数据库环境缺失会退出 77/跳过，须检查日志/JUnit。新目标内部使用安全前缀与随机后缀建库，不复用已有数据库；原始构建、gap-before-fix 实验、最终 verbose/JUnit、逐目标计数、受保护文件哈希保存在 Git 忽略的 `out/gl006-t06-validation/`。

## 未验证事项与剩余风险

本轮有限并发与可控错误不等于生产可靠性认证。未做大规模压力、真实网络故障、COMMIT ACK 丢失、崩溃/断电恢复或长期泄漏实验；Linux、其他 MySQL/Connector 版本未验证。RC 不消除所有外键/唯一键死锁，没有增加自动重试；发生 DatabaseError 时仍不能普遍推断未提交。

只验证了指定请求键与时序的重试/冲突，跨赛季同主键已覆盖一个可控竞争时序，未穷尽所有跨赛季组合、取消比赛、归档与结算并发协调矩阵。隔离恢复成功/失败的既有结算回归已运行；未额外制造“仅隔离恢复语句单独失败”的低概率驱动场景。恢复结果不明确的连接仍须废弃。

Release 和双配置全量回归留待 T07。本轮不创建 PR、不修改数据库权限或全局配置。
