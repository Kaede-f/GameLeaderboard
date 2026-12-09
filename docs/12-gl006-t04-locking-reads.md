# GL-006-T04：加锁查询

日期：2026-12-09；分支 `feature/GL-006-reliable-settlement`，基线 `0bc34b4`。

## 接口与改动

- 保留开发者的 `getPlayerStatsForUpdate(uid,seasonId)` 和原有 `FOR UPDATE` SQL，补充调用契约。
- 为 IMatchSettlementRepository / MySqlMatchSettlementRepository 增加 `getSettlementForUpdate(matchId,uid)`，按完整联合主键执行 `SELECT ... FOR UPDATE`。
- 两个 Repository 各自内部复用字段映射，保留普通查询 SQL，不改变其一致性快照读行为；缺记录返回 nullopt，数据库异常传播。
- 适配现有 FakePlayerRepository 和真实库测试的 FaultingPlayerRepository。Fake 只满足接口与记录调用，不模拟数据库锁。
- CMake 注册独立 MySqlLockingReadIntegrationTest，复用既有隔离库配置、schema/seed、事务类与错误检查机制；Threads::Threads 使用系统线程设施，不增加第三方依赖。

加锁查询的前置条件是：调用方已在同一连接开启有效事务，相关 Repository 使用该连接；T05 应先锁玩家，再以历史加锁查询读取当前记录。方法不自行开启或结束事务，锁由提交/回滚释放；不能依赖 autocommit 模式下语句结束即释放的锁保护后续业务。

普通 SELECT 仍为一致性读，RR 已有快照不会因加锁查询而被替换。加锁查询为当前读，可在取得玩家锁后读取后来提交的历史；本轮只提供能力，不实现 T05 的调用顺序或幂等业务判断。

## 验证方法

新目标仅在新建的 `gl004_test_` 前缀隔离库执行，运行时读取 GL_TEST_DB_*；不访问开发/预研库，不扩权。每个并发参与方使用独立连接；工作线程独占自己的连接并完成驱动线程清理。

锁成立的证据包含：持锁时竞争查询收到服务器 1205；另以观察连接的 SHOW FULL PROCESSLIST 确认 B 的实际 FOR UPDATE 尚在执行，再让 A 提交/回滚，检查同一待执行查询恢复后的数据。轮询间隔不是判定依据，不以固定 sleep 推断阻塞。只观察本测试账号的查询，不要求管理员权限。

超时：竞争证明查询的会话锁等待 1 秒，异步竞争查询 5 秒，观察窗口 3 秒，恢复等待 7 秒，整个目标 CTest 超时 90 秒。普通 SELECT 和不同玩家加锁也设置锁等待上限，错误加锁会明确失败。

16 组新增测试涵盖：初始化；玩家完整字段及 NULL/非 NULL 时间、缺玩家/赛季；历史九字段及真假 BOOLEAN/BIGINT、缺历史/UID；普通玩家/历史 SELECT 不被排他锁阻塞；不同已有玩家独立加锁；玩家及历史行的 1205 锁等待证据；提交后待执行查询返回最新值；回滚后待执行查询返回原值；RR 旧快照继续不可见、历史当前读可见后来提交记录，且不改变原快照。

## 实际结果

真实环境为 MySQL 8.0.27、Connector/C++ Classic API 9.7.0、VS 2026 x64 Debug / C++20。针对性配置、构建成功，5/5 CTest 通过，失败 0、跳过 0，合计 321/321 组用例；测试总耗时 **106.13 秒**，其中新增锁测试 **19.49 秒**。

| Debug 目标 | 实际通过/总数 |
|---|---:|
| MySqlLockingReadIntegrationTest | 16/16 |
| MySqlPlayerRepositoryIntegrationTest | 123/123 |
| MySqlMatchSettlementRepositoryIntegrationTest | 41/41 |
| SettlementServiceTest | 108/108 |
| SettlementServiceMySqlIntegrationTest | 33/33 |

两类行锁竞争均实际得到 1205；提交/回滚测试观察到 B 的待执行 FOR UPDATE 后才释放 A，B 同一查询随即取得相应最新/原始玩家数据。普通 SELECT 和不同已有玩家查询未被阻塞。RR 测试中普通历史查询持续返回原快照的不存在结果，而先锁玩家再读取历史的加锁查询返回后来提交的完整历史，普通查询快照保持不变。

未发现本轮未解决问题。开发者的玩家加锁 SQL 与修改前一致；SettlementService、事务实现、连接实现、SQL 脚本和 main.cpp 未被本轮修改。仅复用现有测试设施运行上述目标，没有额外全量或跨配置验证。

复现（VS x64 Native Tools 环境，配置运行时数据库环境变量后）：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4 --target GameLeaderboard MySqlLockingReadIntegrationTest MySqlPlayerRepositoryIntegrationTest MySqlMatchSettlementRepositoryIntegrationTest SettlementServiceTest SettlementServiceMySqlIntegrationTest
ctest --test-dir out/build/x64-debug -R '^(MySqlLockingReadIntegrationTest|MySqlPlayerRepositoryIntegrationTest|MySqlMatchSettlementRepositoryIntegrationTest|SettlementServiceTest|SettlementServiceMySqlIntegrationTest)$' --verbose --no-tests=error
```

缺少数据库环境变量会退出 77 并跳过；应检查日志/JUnit，不能将此视为通过。本地原始记录位于 Git 忽略的 `out/gl006-t04-validation/`。

## 未验证事项

按增量要求，仅 Debug 新增与直接受影响目标；未执行 Release、全量回归和 T01–T03 无关验证，留待 T07。未接入 SettlementService、未实现 T05；未做缺失记录范围锁、死锁恢复或生产并发吞吐验证，不把已有记录的有限测试推广为这些能力。main.cpp 原有无关变更保持不动。
