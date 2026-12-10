# GL-006-T05：事务结算与幂等初步验收

日期：2026-12-10；分支 `feature/GL-006-reliable-settlement`，基线 `d5d0698`。

## 保留设计与实际修改

保留开发者已完成的核心流程：三个 Repository 构造注入，每次 settle(request,transaction) 传入独立事务；参数校验后开启 RAII 事务，锁玩家、当前读历史、比较五字段，再对新请求进行赛季/玩家/序列校验、计算排位、更新玩家、写入九字段历史并提交。重放在归档和新序列校验前识别，不重新计算或覆盖历史。

本轮对该实现的必要修正仅为：

- 将原来放在 catch 中的 Idle 检查移至进入事务之前。原写法先对所有非 Idle 返回 DatabaseError，导致后面的 Committed 分支不可达；若只删除该检查，又可能误把传入旧事务的 Committed 当作本次成功。现在非 Idle 直接拒绝，不查询 Repository，也不结束调用者的旧事务。
- 保留 catch 对本次 Committed 的 Success 判断；提交已确认但连接恢复失败返回 Success，CommitUnknown 及其他异常返回 DatabaseError，不把未知提交视为确定失败或安全回滚。
- 保留追加的 RequestConflict 枚举并完善诊断：记录 matchId、uid 和发生差异的字段标志，不输出凭据或 SQL。比较字段仍为 seasonId、matchSequence、isWin、startTime、endTime。
- 适配现有 FakeRepository、状态名称、构造/调用签名及 CMake 链接源文件；新增 Fake 历史和事务模型，用于验证调用顺序与状态响应。

修改文件：`src/service/SettlementService.h/.cpp`、`src/model/SettlementResponse.h`、`CMakeLists.txt`、`tests/SettlementServiceTest.cpp`、`tests/SettlementServiceMySqlIntegrationTest.cpp`、`tests/MySqlSeasonRepositoryIntegrationTest.cpp`、`tests/support/FakeSettlementRepositories.h`、`tests/support/SettlementTestSupport.h` 及本文，共 10 个文件。

真实测试中每个 Service 的玩家、赛季、历史 Repository 和 MySqlTransaction 均引用同一 MySqlConnection，事务逐次新建；故障替身也包装同一连接。Service 不创建连接，任意外部注入的连接一致性仍由调用方遵守接口契约。没有修改现有 Repository、连接/事务实现或 SQL 表结构，main.cpp 原有无关变更保留。

## Debug 实际验证

环境：Windows x64 Debug / VS 2026 / C++20，Connector/C++ Classic API 9.7.0，真实 MySQL 8.0.27。复用已有隔离测试机制，新建安全 gl004_test_ 前缀数据库，执行原 schema/seed；不访问开发库、预研库或扩大权限。凭据仅由运行时 GL_TEST_DB_* 获取。

| 直接受影响目标 | 实际通过/总数 | 失败 | 跳过 | 耗时 |
|---|---:|---:|---:|---:|
| SettlementServiceTest | 124/124 | 0 | 0 | 0.14 秒 |
| SettlementServiceMySqlIntegrationTest | 43/43 | 0 | 0 | 48.09 秒 |
| 合计 | **167/167** | **0** | **0** | **48.24 秒（CTest 总耗时）** |

原单元测试 108 组的参数、赛季边界、序号/整数极限、积分边界、首次/非首次达成时间、胜场/总场次/最高积分规则保留。更新了新契约引起的调用顺序、重复请求重放，以及事务内写后异常回滚断言；新增 16 组覆盖五字段冲突、归档/后续状态变化后的重放、五种非 Idle 状态、历史读写异常、begin 失败及两类提交异常响应。

真实库逐次成功检查完整九字段历史、玩家状态及其他玩家/赛季隔离，最后重连核对全部成功历史。验证五字段冲突不污染三表、相同请求不重复写入、归档后可重放、事务内更新后抛错能回滚并使用新事务重试，以及旧 Committed 事务不能误报 Success。

通过仅对专用测试会话设置 completion_type=2，让 COMMIT 确认后连接释放，实际验证恢复失败仍返回 Success 且两表已持久化。通过历史插入后、COMMIT 前关闭专用连接，验证 CommitUnknown → DatabaseError、连接失效及该受控案例两表未提交；此实验不等于真实 ACK 丢失。Fake 的未知提交案例另外显式模拟两表已写入但确认未知，返回 DatabaseError 后使用新事务重放 Success，无二次业务效果；这只是单元模型，不是 MySQL 网络故障证明。

主程序、两个测试及赛季 Repository 测试的接口静态检查均编译成功。赛季 Repository 数据库目标未运行；Release、全量回归和 T01–T04 无关目标未运行，不计为通过。

复现（已配置运行时测试环境的 VS x64 Native Tools 终端）：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4 --target GameLeaderboard SettlementServiceTest SettlementServiceMySqlIntegrationTest MySqlSeasonRepositoryIntegrationTest
ctest --test-dir out/build/x64-debug -R '^(SettlementServiceTest|SettlementServiceMySqlIntegrationTest)$' --verbose --no-tests=error
```

缺少数据库环境变量会返回 77 并跳过，必须检查日志/JUnit。原始构建、CTest/JUnit、开发者原始实现及哈希证据保存在 Git 忽略的 `out/gl006-t05-validation/`。

## 待 T06 验证的 RR 间隙锁风险

当前顺序在 RR 下对不存在的历史执行 FOR UPDATE。不同玩家虽然各自持有玩家行锁，但缺失历史键可能落在同一索引间隙；兼容的间隙锁随后可能与双方插入意向发生等待/死锁。因此不能从本轮串行通过推断不同玩家并发插入可靠，也不能把玩家行锁描述为已经消除所有死锁。依据：[InnoDB 间隙锁与插入意向](https://dev.mysql.com/doc/refman/8.0/en/innodb-locking.html)。

本轮记录风险，不提前执行 T06 并发矩阵、不更改隔离级别或重写查询。最小候选方案是评审**仅将结算事务设为 READ COMMITTED**，保留玩家行锁和历史当前读，减少普通缺失键搜索的间隙锁；外键/重复键检查仍可能涉及间隙锁，不能宣称无死锁。参考 [MySQL 隔离级别规则](https://dev.mysql.com/doc/refman/8.0/en/innodb-transaction-isolation-levels.html)。应由 T06 先复现不同玩家同间隙插入，再验证候选方案的并发插入、同玩家重试、冲突响应及隔离设置恢复，不能只把历史查询换成可能过时的普通 RR 快照读。

本次已修复 Idle/Committed 判断缺陷；上述并发风险仍待验证和评审，未宣称已解决。真实提交 ACK 丢失、并发幂等、归档写入协调、死锁重试策略及完整可靠性矩阵留待 T06；Debug/Release 全量回归留待 T07。未引入连接池、Redis、Kafka 或额外生产架构。
