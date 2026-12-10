# GL-006-T01：结算历史表结构升级与验证

日期：2026-12-09。依据：[Issue #11](https://github.com/Kaede-f/GameLeaderboard/issues/11)、SRS V1.5、ADR-001；分支 `feature/GL-006-reliable-settlement`。范围仅为初始化 DDL、旧空表迁移和测试，不包含结算历史 Repository、事务、并发控制或幂等重放。

## 文件与设计

| 文件 | 职责 |
|---|---|
| `sql/schema.sql` | 新库初始化，增加序列列、正数 CHECK 和玩家赛季序列唯一索引 |
| `sql/migrations/001-match-settlements-sequence.sql` | 对调用者明确选择的旧空历史表执行一次性迁移；非空拒绝 |
| `tests/fixtures/gl005-schema.sql` | 冻结升级前 DDL，仅用于新建隔离库复现旧结构，不用于部署 |
| `tests/MatchSettlementsMigrationIntegrationTest.cpp` | 初始化、迁移、约束及拒绝后结构/数据完整性测试 |
| `tests/MySqlPlayerRepositoryIntegrationTest.cpp` | 原约束测试适配新增字段和 16 个 CHECK，增加该字段的 NOT NULL 检查 |
| `tests/SettlementServiceMySqlIntegrationTest.cpp` | 当前 CHECK 数量从 15 调整为 16，保留原结算验证含义 |
| `CMakeLists.txt` | 注册独立 `MatchSettlementsMigrationIntegrationTest`，标记 `integration;mysql;migration` |
| `docs/01-requirements.md` | SRS V1.5，确认 ID/序列类型、作用域和升级边界 |
| `docs/04-mysql-repository.md` | 同步当前表、索引与约束数量；旧验收报告保留当时实测结果 |
| 本文 | 迁移操作、实测结果和未验证事项 |

`match_sequence` 为有符号 `INT NOT NULL`，无默认值，增加命名约束 `chk_match_settlements_sequence CHECK(match_sequence>0)` 和唯一索引 `uq_match_settlements_player_sequence(uid,season_id,match_sequence)`。保留联合主键 `(match_id,uid)`、联合外键及全部原业务字段。三张表合计 16 个强制 CHECK、19 个 NOT NULL 字段和 2 个外键，仍只有 `score_reached_at` 允许 NULL。

旧普通索引 `idx_match_settlements_player_season(uid,season_id)` 被删除。新唯一索引以相同两列为左前缀，可支撑原联合外键和该前缀查询，保留旧索引会增加存储和写入维护成本。没有删除 `player_season_stats` 的 `season_id` 索引。参考 [MySQL 外键的索引要求](https://dev.mysql.com/doc/refman/8.0/en/create-table-foreign-keys.html)。本轮未做查询性能基准。

`matchId` 是上游生成的全局正 `std::int64_t` / MySQL `BIGINT`，不随赛季重置，也不要求连续。同一比赛可以为不同玩家留下多条记录，因此不能把 `match_id` 单列改成唯一键。`matchSequence` 是每个 `(uid,season_id)` 内从 1 开始的连续有效比赛序列，正 `INT`，上限 2147483647。数据库的正数/唯一约束不保证起点和连续性，测试特意证明有缺口的正序列仍可写入；后续业务代码需要继续校验顺序。

SRS 保留相同 `(match_id,uid)` 的原始结果重放、冲突拒绝和上游持久化有序发送契约。本轮没有实现这些能力，也没有把现有重复序列拒绝机制称为完整幂等。`SettlementRequest.h` / `SettlementResponse.h` 的现有字段无需更改。

## 迁移方法与安全边界

初始化脚本 `CREATE TABLE IF NOT EXISTS` 不会升级旧表。迁移脚本不包含 `USE`、建库、数据删除、回填、授权或全局变量修改；必须由调用者明确选择目标 schema。`seed.sql` 保持原样，不添加任何结算历史。

迁移先输出是否存在历史行的诊断，再执行一条 `ALTER TABLE`，同时添加列、CHECK、唯一索引并删除旧索引，显式使用 `ALGORITHM=COPY, LOCK=EXCLUSIVE`。预查询仅用于提示，不能单独承担防护：复制旧行时新 NOT NULL INT 的隐式值 0 不满足新正数 CHECK，非空旧表因此必须失败；InnoDB 原子 DDL 保留原结构和数据。没有给历史行分配任何可提交的伪造序号。参考 [ALTER TABLE](https://dev.mysql.com/doc/refman/8.0/en/alter-table.html) 和 [MySQL 原子 DDL](https://dev.mysql.com/doc/refman/8.0/en/atomic-ddl.html)。

这是一次性、面向当前标准旧结构的迁移，不是任意版本的自动修复工具。再次执行会因重复定义失败（本次 MySQL 先报告重复 CHECK 名称 3822）；结构不符、权限不足或缺表应停止并检查，不应跳过错误。DDL 成功会隐式提交，不能依赖外围 `ROLLBACK` 撤销成功迁移。执行前应停写、备份并检查原表定义；不要使用客户端 `--force` 或绕过约束。账号须已有对应库的迁移权限；权限不足应交由已有授权人员执行，本任务不会扩权。

通用手工迁移流程（原自动化验收阶段未执行实际开发库迁移；后续执行情况见下文「实际开发数据库迁移记录」）：

1. 在维护窗口停写并备份，核对目标库名、`SHOW CREATE TABLE match_settlements` 和 `SELECT COUNT(*) FROM match_settlements`。
2. 如果非空，停止并评审真实历史数据的迁移方案。不得根据 GL-005 累计场次、积分或达成时间拼造历史，也不能清空历史来绕过限制。
3. 如果确认是标准旧结构且为空，用 MySQL 客户端显式选库；下列大写字符串均为需自行替换的占位符，`--password` 交互输入，不把密码写入命令或脚本：

```sh
mysql --host="MYSQL_HOST" --port=3306 --user="MYSQL_USER" --password --database="TARGET_SCHEMA"
```

```sql
SELECT DATABASE();
SELECT COUNT(*) AS settlement_rows FROM match_settlements;
SHOW CREATE TABLE match_settlements;
SOURCE sql/migrations/001-match-settlements-sequence.sql;
SHOW CREATE TABLE match_settlements;
SHOW INDEX FROM match_settlements;
```

从项目根目录启动客户端，以便 `SOURCE` 解析相对路径。遇到 STOP 提示或任何错误应停止操作。成功后确认新列、正数 CHECK、唯一索引、原主外键均存在，再恢复写入。新库使用 `schema.sql`；`seed.sql` 是独立开发样例，不应对已有库重复灌入。

## 测试设计与复现

新集成目标复用 `GL_TEST_DB_HOST`、`GL_TEST_DB_USER`、`GL_TEST_DB_PASSWORD` 和 `GL_TEST_DB_SCHEMA` 环境变量。schema 变量是最多 32 位的安全 `gl004_test_` 前缀，不是目标库名；测试附加时间和随机后缀生成四个新库（全新初始化、旧空表、严格模式旧非空表、非严格模式旧非空表）。`CREATE DATABASE` 不带 `IF NOT EXISTS`，重名即失败，在成功创建之前绝不选择该库。新库保留供审计，不删除开发库、预研库或先前测试库。

所有拒绝场景核对 SQL 错误码，并比较三张表的完整数据快照和 `SHOW CREATE TABLE`。外键失败兼容受限账号下 MySQL 的 1216/1452，但必须为 SQLSTATE 23000；不为取得更详细错误而增加权限。非严格模式只在新库测试连接中临时设置会话 `sql_mode`，随后恢复，不修改全局设置。

覆盖全新建表/原 seed、旧空表升级并与初始化 DDL 完全一致、重复迁移安全失败、旧非空表两种模式下原子拒绝、新列类型/非空/无默认值、序列 1/INT_MAX、0/负数/INT_MIN/NULL/溢出/缺失、联合唯一、不同玩家/赛季隔离、BIGINT 正数边界、原主键及两个外键。用于历史表拒绝测试的行仅是新隔离库内明确构造的 DDL 夹具，不是现有 GL-005 玩家历史的回填。

从已配置 C++20/vcpkg 的 VS x64 Native Tools 命令环境运行，凭据仅在当前测试进程环境中提供：

```powershell
$report = Join-Path $PWD 'out/gl006-t01-validation'
New-Item -ItemType Directory -Force $report | Out-Null
foreach ($preset in 'x64-debug','x64-release') {
    cmake --preset $preset -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    if ($LASTEXITCODE -ne 0) { throw 'Configure failed' }
    cmake --build "out/build/$preset" --parallel 4
    if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
    $xml = Join-Path $report "$preset-ctest.xml"
    ctest --test-dir "out/build/$preset" --verbose --no-tests=error --output-junit $xml
    if ($LASTEXITCODE -ne 0) { throw 'CTest failed' }
    [xml]$junit = Get-Content -LiteralPath $xml -Raw
    if ($junit.SelectNodes('//testcase/skipped | //testcase/failure | //testcase/error').Count -gt 0) {
        throw 'Failed or skipped tests: acceptance incomplete'
    }
}
```

只运行本轮目标可使用 `ctest --test-dir out/build/x64-debug -R '^MatchSettlementsMigrationIntegrationTest$' --verbose`。缺少环境变量返回 77，数据库用例实际执行 0；CTest 退出 0 也可能包含跳过，必须检查日志/JUnit。该目标与现有数据库目标共用资源锁、串行执行，超时 180 秒；不依赖数据库的目标仍可用 `-LE integration` 单独运行。

## 实测结果

环境：Windows x64、Visual Studio 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20、MySQL Connector/C++ Classic API 9.7.0（`mysql::concpp-jdbc-static`，`x64-windows-static-md`）；真实 MySQL Server 8.0.27。复用已有依赖和本地缓存，没有新增依赖、修改全局配置或扩大账号权限。Debug/Release 编译命令均保留 `/utf-8`。

2026-12-09 最终配置、构建均成功；两种配置完整 CTest 均为 9/9 成功、0 失败、0 跳过，分别耗时 106.53 / 106.99 秒。以下数量为各测试程序报告的用例组，Smoke 按一个独立驱动编译/链接检查计数；用例数量取自完整 verbose 日志，JUnit 用于核对目标状态及失败/跳过，不能依赖其可能被截断的 stdout 推算组数。

| CTest 目标 | Debug 总数/通过/失败/跳过 | Release 总数/通过/失败/跳过 |
|---|---|---|
| RankCalculatorTest | 147 / 147 / 0 / 0 | 147 / 147 / 0 / 0 |
| RankingEncoderTest | 9387 / 9387 / 0 / 0 | 9387 / 9387 / 0 / 0 |
| MySqlConnectorSmoke | 1 / 1 / 0 / 0 | 1 / 1 / 0 / 0 |
| MySqlIntegrationSafetyTest | 17 / 17 / 0 / 0 | 17 / 17 / 0 / 0 |
| MySqlPlayerRepositoryIntegrationTest | 123 / 123 / 0 / 0 | 123 / 123 / 0 / 0 |
| MySqlSeasonRepositoryIntegrationTest | 22 / 22 / 0 / 0 | 22 / 22 / 0 / 0 |
| SettlementServiceTest | 108 / 108 / 0 / 0 | 108 / 108 / 0 / 0 |
| SettlementServiceMySqlIntegrationTest | 33 / 33 / 0 / 0 | 33 / 33 / 0 / 0 |
| MatchSettlementsMigrationIntegrationTest | 51 / 51 / 0 / 0 | 51 / 51 / 0 / 0 |
| 合计 | **9889 / 9889 / 0 / 0** | **9889 / 9889 / 0 / 0** |

玩家 Repository 测试从 122 增至 123 是新增列的 NOT NULL 检查；原核心业务回归用例保留。迁移目标 51 组包括全新路径 23 组、空表升级及重复执行 2 组、升级后约束 22 组、两个非空模式的夹具/拒绝 4 组。两种最终运行各创建 4 个独立迁移测试库，均保留审计；现有集成目标也沿用各自的新建隔离库机制。

关键实测：

| 验证 | 实际结果 |
|---|---|
| 全新 schema + 原 seed | 成功，结算历史仍为 0 行 |
| 旧空表升级 | 成功；三张表 SHOW CREATE 与全新初始化完全一致，原 seed 数据不变 |
| 非空旧表，严格/非严格会话模式 | 输出 STOP，错误 3819 / HY000，指向新正数 CHECK；三张表数据和 DDL 与迁移前相同，新列未留下 |
| 重复迁移 | 错误 3822，重复 CHECK 名称；所有表数据与 DDL 不变 |
| 序列 0/负数/INT_MIN | 3819，明确命中新序列正数 CHECK |
| 序列 NULL/缺失/超 INT_MAX | 分别为 1048 / 1364 / 1264；均未污染数据 |
| 相同玩家赛季序列、不同 matchId | 1062，命中新增唯一索引 |
| 相同序列，不同玩家或赛季 | 接受，作用域正确；同一 matchId 不同玩家可存在 |
| 原联合主键重复 | 1062，命中 PRIMARY |
| 原联合外键/父赛季外键 | 受限账号返回 1216 / 23000，拒绝写入，约束定义和快照均保持 |
| 序列 1/INT_MAX、matchId 1/INT64_MAX | 接受；有缺口正序列也被接受，确认 DDL 不负责连续性 |

开发期试运行保留原始失败记录，不计为最终通过：新目标首轮实际 24 组（19 通过、5 失败），原因是外键错误码兼容和逐句执行器不能解析诊断字符串中的分号；第一次完整 Debug 中，新目标实际 24 组（23 通过、1 失败），预检查结果集未消费导致 Classic API 2014，后续迁移用例未执行；之后单独补跑实际 51 组（50 通过、1 失败），剩余问题为重复迁移应预期 3822 而非 1060。均已修正测试/诊断处理，并完成上述两种最终全量回归。早退时未执行的用例不视为通过；没有发现需修改结算业务实现的缺陷。

文件哈希核对确认 SettlementService 源/头文件、两个请求/响应模型、MySqlConnection、两个 MySQL Repository、`seed.sql` 均未改变。工作区原有 `src/main.cpp` 修改完整保留，本轮未编辑。改动文件未检出配置中的密码、真实连接入口/账户、个人绝对路径或 Token 模式；`git diff --check`、`git diff --cached --check` 均通过。未暂存、提交、推送或创建 PR。

本地原始证据保存在 Git 忽略的 `out/gl006-t01-validation/`：最终两套 build.log、完整 ctest.log/JUnit、results.json、失败试运行记录、冻结前 DDL、受保护文件前后哈希。公开文档不包含实际连接入口、账号、密码或个人路径。

## 实际开发数据库迁移记录（2026-12-09）

以下记录由开发者提供，本次仅补充文档，未重新连接数据库或再次执行迁移；与上文自动化隔离库验收分别记录。

| 项目 | 实际执行记录 |
|---|---|
| 目标数据库 | `game_leaderboard` |
| 迁移前历史记录数 | `match_settlements` 为 0 行，满足空表迁移条件 |
| 迁移前备份 | 使用 `mysqldump` 完成备份；宿主机路径 `/root/gl006-backup.sql`，大小约 5.4 KB，导出正常结束；**未验证恢复** |
| 旧索引名称差异 | 实际旧索引名为 `uid`，与仓库旧版 `schema.sql` 的 `idx_match_settlements_player_season` 不一致 |
| 索引名称对齐 | 执行下列 `RENAME INDEX` 成功，耗时 0.01 秒 |
| 执行原迁移脚本 | 使用 `SOURCE` 执行原脚本成功，耗时 0.05 秒，`Warnings: 0`；迁移脚本未修改 |
| 迁移后结构核对 | 通过 `SHOW CREATE TABLE` 确认新增字段、CHECK、联合唯一索引及原有主外键均符合设计要求，冗余普通索引已移除 |

实际执行的索引名称对齐与迁移命令如下，仅作部署记录，不要求再次执行：

```sql
ALTER TABLE match_settlements
    RENAME INDEX uid TO idx_match_settlements_player_season;
SOURCE sql/migrations/001-match-settlements-sequence.sql;
SHOW CREATE TABLE match_settlements;
```

本次通过先对齐实际旧索引名称，再执行已验证的原迁移脚本完成升级；没有为此修改迁移脚本。备份导出正常结束仅证明导出过程完成，不能视为恢复验证通过。

## 未验证与后续操作

原自动化验收未操作实际开发库和预研库；开发者后续已完成 `game_leaderboard` 的空表迁移，执行记录见上一节，备份恢复仍未验证。本次文档补录不再次操作数据库。已有历史非空时没有自动升级路线，不得伪造历史。未验证其他 MySQL 版本、MariaDB、Linux、生产规模、服务器崩溃/断电恢复或迁移期间并发写入；部署时必须停写。默认支持要求仍为 MySQL 8.0.16+ / InnoDB，实际证据以本报告记录版本为限。

结算历史 Repository、事务边界、同玩家锁、并发结算、幂等重放与写入结果不确定性处理由 GL-006 后续任务实现。没有提前实现或验证这些能力。跨赛季时间编码处置仍按 SRS Q-03 保留待确认。测试的有限顺序执行结果不能视为生产级可靠性保证。
