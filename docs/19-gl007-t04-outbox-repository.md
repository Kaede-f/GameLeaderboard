# GL-007-T04：持久化排行榜投影事件

> T04 阶段的十字段、九 CHECK 和两状态说明/测试结果保留为历史记录。T06 新增 Failed、last_error_code/failed_at、原子失败计数及 004 迁移，现行契约见 [T06 报告](22-gl007-t06-outbox-worker.md)；不重跑实际开发库的旧迁移。

日期：2026-12-12；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`，前置提交 `00fe471`。

## 数据模型、表与索引

新增 `OutboxEvent`，逐项对应 InnoDB 表 `leaderboard_outbox` 的十个字段：

| 字段 | 类型与约束 |
|---|---|
| id | BIGINT，自增主键；模型用 int64_t，insertEvent 要求输入为 0 |
| season_id / uid | INT，赛季正数，UID 为 [100000000,199999999] |
| encoded_score | BIGINT，非负 45 位编码，同时校验 GL-003 积分/胜率/反转时间字段范围 |
| match_sequence | INT，正数 |
| status | TINYINT，默认 0；OutboxStatus::Pending=0、Completed=1 |
| retry_count | INT，默认 0，非负 |
| created_at | BIGINT，正数 Unix 秒 |
| next_retry_at | BIGINT，Unix 秒，不早于 created_at |
| completed_at | 可空 BIGINT；Pending 必须为 NULL；Completed 必须非 NULL 且不早于 created_at |

除 completed_at 外均 NOT NULL。九个 CHECK 独立约束赛季、UID、编码、序号、状态、重试计数和时间；完成时间校验显式使用 IS NULL/IS NOT NULL，避免 CHECK 的 UNKNOWN 接受空值。created_at 为正，时间关系同时保证有效 next_retry_at/completed_at 为正。

三个索引：PRIMARY KEY(id)、UNIQUE `uq_outbox_player_sequence(uid,season_id,match_sequence)`、`idx_outbox_pending(status,next_retry_at,id)`。唯一键拒绝同一玩家赛季版本的重复事件，不 UPSERT/覆盖载荷；待执行索引对应过滤与稳定排序。没有添加未要求的外键、Processing 状态或其他索引；事件保存完整投影编码，不依赖读取实时玩家行来重组载荷。

初始化更新在 sql/schema.sql；不变更原有三张表或 seed。SQL CHECK 使用位运算验证 45 位业务字段，C++ insertEvent 同时复用现有 RankingEncoder 中的 decodeRankingScore 与 encodeUid 校验，不仅判断位宽。

## Repository 契约

```cpp
void insertEvent(const OutboxEvent& event);
std::vector<OutboxEvent> getPendingEvents(std::int64_t now, int limit);
bool markCompleted(std::int64_t id, std::int64_t completedAt);
bool scheduleRetry(std::int64_t id, std::int64_t nextRetryAt);
```

- insertEvent 只插入新的 Pending：id=0、retryCount=0、completedAt=nullopt，时间和业务字段合法。必须影响一行；输入对象不变，不返回生成 ID。需要处理任务 ID 时使用查询结果。自增 ID 不要求连续，失败/回滚可能留下间隙。
- getPendingEvents 接受调用方提供的正数 now 和正数 limit，查询 `status=0 AND next_retry_at<=now`，按 next_retry_at、id 升序，最多返回 limit 项。没有自动取系统时间、领取或加锁；空集合表示当前没有符合条件的事件。
- markCompleted 仅 `WHERE id=? AND status=0`；设置 status=1、completed_at。影响一行返回 true；不存在/已完成返回 false，重复完成不会覆盖首次完成时间。
- scheduleRetry 仅 Pending；数据库内执行 `retry_count=retry_count+1` 并设置 next_retry_at。影响一行返回 true，不存在/已完成返回 false；即使下次时间相同也会增加次数。未实现退避算法，由调用者决定下次时间。INT 溢出按数据库异常处理，不回绕、不重置。

本地非法参数抛 invalid_argument；时间小于数据库中已存创建时间由 CHECK 拒绝。约束、唯一冲突和其他数据库错误原样传播 sql::SQLException；异常影响行数/非法数据库状态为 runtime_error。bool 方法若发生异常，不以 false 隐藏错误。CLIENT_FOUND_ROWS 不会把已完成记录视作匹配，因为 WHERE 明确限制 Pending。

沿用现有 MySQL 测试和运行环境的 strict SQL mode 要求，确保越界数值不被静默截断。未验证非 strict 模式下重试计数达到 INT_MAX 的行为；没有修改服务器或会话的 SQL mode。

MySqlOutboxRepository 借用 MySqlConnection，连接必须活得更久；所有 SQL 使用 PreparedStatement 绑定，Statement/ResultSet 使用 unique_ptr。BIGINT 使用 setInt64/getInt64，completed_at 用 optional。Repository 不创建连接，不开启、提交或回滚事务，不自动重试。

后续 T05 应把 Outbox Repository、玩家/历史 Repository 和 MySqlTransaction 注入到同一 MySqlConnection，沿用现有 TransactionGuard，在提交前 insertEvent。这里仅提供能力及真实事务测试，未改 SettlementService。

## 迁移步骤与执行边界

`sql/migrations/002-leaderboard-outbox.sql` 是独立的新表迁移，要求 MySQL 8.0.16+、InnoDB 和强制执行 CHECK。没有 USE、数据库创建、删除/清空、权限变更或历史回填。使用普通 CREATE TABLE，已有同名表时失败（1050），不以 IF NOT EXISTS 掩盖结构差异。

开发者审查/备份并明确目标 schema 后手动执行；不要使用 --force。DDL 隐式提交，外层事务不能撤销已成功的建表。以下是客户端交互示例，须替换占位符、使用自己的连接配置，从项目目录运行：

```text
mysql --database=YOUR_SELECTED_SCHEMA --user=YOUR_USER --password
mysql> SOURCE sql/migrations/002-leaderboard-outbox.sql;
mysql> SHOW CREATE TABLE leaderboard_outbox;
```

核对十字段、九个 CHECK、三个索引与 InnoDB，并确认初始事件为空。本脚本不为既有 GL-005/GL-006 玩家状态伪造事件，也不负责 Redis 全量重建。**本轮未执行 game_leaderboard 或预研库迁移，待开发者手动执行。**

## 测试设计与范围

新增 MySqlOutboxRepositoryIntegrationTest，沿用运行时 GL_TEST_DB_HOST/USER/PASSWORD/SCHEMA、安全 `gl004_test_` 前缀、成功 CREATE 后才选择新库、保留隔离库供审计的规范。新建初始化库和迁移库；迁移库使用原三张表及 seed 的合成旧结构，核对迁移前后旧数据/DDL 不变、新表与初始化一致、重复迁移失败。

测试覆盖十字段及大整数独立 SQL 映射、唯一冲突不覆盖、本地非法输入、数据库 CHECK/NULL 约束、到期等号边界、排序/limit、完成与重试、已完成终态、重连持久化。真实事务中同连接更新合成玩家状态并插入 Outbox，用独立连接检查提交前不可见、提交后一起持久化，以及未提交离开作用域后一起回滚；这不是 SettlementService 接入或后台投递测试。

两项旧测试的全库计数改为限定原三张表，继续验证原来的三个 InnoDB 表、16 个 CHECK 和唯一可空字段，不把新增表约束混入旧断言。新增表由本轮测试单独检查。只运行这两个直接受影响目标及新增目标；未运行 Release、全量回归、Redis 或其他无关测试。

实测环境：Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20 `/utf-8`、Connector/C++ Classic API 9.7.0、真实 MySQL 8.0.27（strict mode）。本轮 Debug 配置和四个目标增量构建一次成功，耗时 **12.46 秒**。

| CTest 目标 | 实际用例组 | 通过 | 失败 | 跳过 |
|---|---:|---:|---:|---:|
| MySqlOutboxRepositoryIntegrationTest | 52 | 52 | 0 | 0 |
| MySqlPlayerRepositoryIntegrationTest | 123 | 123 | 0 | 0 |
| MatchSettlementsMigrationIntegrationTest | 51 | 51 | 0 | 0 |
| 合计 | **226** | **226** | **0** | **0** |

CTest 一次运行，3/3 目标通过，wall time **81.25 秒**（Outbox 目标约 12.27 秒）。预期 1062/3819/1048/1050 等约束异常按明确断言验证，不计为测试失败。缺配置的返回 77 不算通过，本轮 JUnit 核对无 skipped。测试库保留供审计；原始名称、日志、JUnit、计时保存在被忽略的 `out/gl007-t04-validation/`，不公开凭据或实际连接入口。

在已准备环境的 VS x64 Native Tools 终端运行，凭据仅从当前进程环境提供；已打开终端需要重新加载本机设置的变量：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard MySqlOutboxRepositoryIntegrationTest MySqlPlayerRepositoryIntegrationTest MatchSettlementsMigrationIntegrationTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^(MySqlOutboxRepositoryIntegrationTest|MySqlPlayerRepositoryIntegrationTest|MatchSettlementsMigrationIntegrationTest)$' --verbose --no-tests=error
```

## 设计边界

仅支持未来单个后台工作线程。普通查询不提供任务独占权，未实现 Processing、分布式领取、租约、死信、后台线程、退避策略、已完成任务清理、Kafka 或缓存重建。数据库异常不普遍证明写入未发生，通信/提交结果不确定时不能随意重放写入；本轮没有真实网络故障实验。此阶段尚无结算到 Redis 的自动投递链路。

本轮文件包括模型、抽象/真实 Repository、schema/002 迁移、CMake、新测试、两项旧测试的范围调整及本文。main.cpp 的练习修改不修改、不提交。
