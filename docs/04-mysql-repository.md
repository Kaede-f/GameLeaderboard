# GL-004：数据模型、Repository 契约与集成测试

本轮基于 `feature/GL-004-mysql-repository`。开发者实现的连接、模型与 Repository 代码保持原样；测试直接编译这些实际源文件。`main.cpp` 恢复为返回 0 的入口，启动主程序不会再访问或修改开发库。

## 数据模型与约束

唯一结构来源为 `sql/schema.sql`；独立样本为 `sql/seed.sql`。三表均为 InnoDB。SQL 不创建、选择、清空或删除 schema，执行者必须先选择目标库。`CREATE TABLE IF NOT EXISTS` 保留已有表，不能作为已有表结构迁移或验证工具；seed 使用普通 INSERT 和事务，重复主键报错，不覆盖原记录。

| 表 | 键、索引与关联 | 约束 |
| --- | --- | --- |
| `seasons` | 正数 `season_id` 主键 | `start_time>0`、`end_time>start_time`；status 默认 0，只允许 0/1/2 |
| `player_season_stats` | `(uid,season_id)` 联合主键；season_id 辅助索引及外键 | UID `[100000000,199999999]`；score `[0,735]`；`0<=wins<=total_games`；`score<=highest_score<=735` |
| `match_settlements` | `(match_id,uid)` 联合主键；`(uid,season_id)` 联合外键；`(uid,season_id,match_sequence)` 唯一索引 | match_id 为正 BIGINT；match_sequence 为正 INT；is_win 只能 0/1；`end_time>start_time>0`；前后积分均 `[0,735]` |

时间为 BIGINT 秒级 Unix 时间戳。仅 `score_reached_at` 可为 NULL：零场次必须 NULL；有场次必须非 NULL 且大于 0。CHECK 显式包含 `IS NOT NULL`，避免 SQL UNKNOWN 使非法 NULL 通过。GL-006-T01 后其他 19 个字段均 NOT NULL；积分、胜场、场次、最高积分默认 0。CHECK 共 16 个，外键共 2 个，不设置级联行为。唯一索引以 `(uid,season_id)` 为左前缀，同时支撑联合外键和原查询，移除冗余普通索引；它不保证序列连续。迁移方法与实测见 [GL-006-T01 报告](09-gl006-t01-schema-upgrade.md)。

要求真实 MySQL >=8.0.16，以强制执行 CHECK。测试还要求严格 SQL 模式，防止类型错误被隐式转换为合法值。测试仅检查会话模式，不修改服务器配置。参考：[MySQL CHECK 约束](https://dev.mysql.com/doc/refman/8.0/en/create-table-check-constraints.html)。本轮不新增比赛结算业务，match_settlements 仅验证 DDL 与约束。

## Repository 接口与异常

| 接口 | 成功及不存在时的行为 | 非法写入或失败 |
| --- | --- | --- |
| `getPlayerStats(uid,seasonId)` | 按联合键返回完整值对象；没有记录返回 `std::nullopt`；SQL NULL 映射 `std::optional<int64_t>` 空值 | 数据库故障以 `sql::SQLException` 向调用者传播；非法查询键一般查不到记录，不承诺独立参数异常 |
| `insertPlayerStats(stats)` | 写入全部七列，正常影响一行，返回 void | 主键、CHECK、外键错误向外传播 SQLException；非一行结果抛 runtime_error |
| `updatePlayerStats(stats)` | uid、seasonId 仅作为 WHERE 键；更新其余五列；找到记录且数据相同也算成功，返回 void | 不存在记录抛 `runtime_error("Expected exactly one matched row")`；数据约束失败传播 SQLException |

非法 uid/seasonId 用于 UPDATE 时属于未匹配的查询键，不会改写主键，因此按不存在记录处理。输入合法性由当前数据库约束兜底，Repository 不新增业务校验或自动修复数据。SQL 错误按类型、错误号和 SQLSTATE 判定，不能将任意异常视为预期的非法数据拒绝。

本环境外键父记录不存在返回 `1216 / 23000`；另一些权限/服务器环境返回 `1452 / 23000`。两者都是合法的外键拒绝诊断，测试兼容两者，仍验证三张表的写入前后快照完全一致；不会为了获得 1452 增加账户权限。参考：[MySQL 错误号说明](https://dev.mysql.com/doc/mysql-errors/8.0/en/server-error-reference.html)。

## RAII、预处理及事务边界

`MySqlConnection` 用 unique_ptr 独占 sql::Connection；构造时 connect、选择 schema，析构时自动释放。驱动对象由 Connector 管理，不由业务 delete。即使选择 schema 时抛异常，已经取得的连接仍随成员销毁。Repository 持有 MySqlConnection 引用，因此连接对象必须比 Repository 活得更久。

每次调用用 unique_ptr 管理 PreparedStatement 和 ResultSet；结果集先于语句销毁，异常展开同样释放资源。所有业务值均通过 `?` 和 setInt / setInt64 / setNull 绑定，没有字符串拼接业务输入；可选时间按 BIGINT 绑定，避免 32 位时间截断。新集成测试确认 5,000,000,000 及 INT64_MAX 均能往返。

测试动态 schema 名属于不能参数化的标识符：先严格验证小写 ASCII 前缀，再附加时间戳和随机数，最后使用反引号。测试其他动态 SQL 仅来自固定测试数据和固定脚本。

当前 Repository 不开启跨语句事务、不重试、不吞异常，也不管理连接池或线程同步。此次测试验证默认 autocommit=true 下单语句的持久化与约束拒绝，不代表比赛结算事务、并发写入或故障恢复已经实现。持久化测试先销毁写连接，再建立全新读连接验证 INSERT 与 UPDATE 的数据仍可见，不涉及服务器重启或断电实验。

## CLIENT_FOUND_ROWS 回归契约

`MySqlConnection` 已显式设置 `options["CLIENT_FOUND_ROWS"] = true`，UPDATE 因而返回 WHERE 匹配行数，Repository 据此判断目标是否存在。本轮不修改此实现。

| 单行 UPDATE 情况 | Connector 默认 | 显式 false | 显式 true |
| --- | --- | --- | --- |
| 值发生变化 | 1 | 1 | 1 |
| 全部相同 | 0 | 0 | 1 |
| 记录不存在 | 0 | 0 | 0 |

测试使用三条独立的真实驱动连接，实际调用 PreparedStatement::executeUpdate()，逐项记录 expected/actual；另直接检查业务 MySqlConnection 的相同值 UPDATE 返回 1，并通过 Repository 连续两次重复更新成功、不存在更新抛异常验证完整调用链。若以后移除此连接选项，回归应失败，不能把相同数据误报为记录不存在。参考：[MySQL affected-rows 规则](https://dev.mysql.com/doc/c-api/8.0/en/mysql-affected-rows.html)。

## 运行与隔离

凭据仅通过运行时环境变量提供，不放入源码、CMakeCache、命令行参数或日志：

| 环境变量 | 约定 |
| --- | --- |
| `GL_TEST_DB_HOST` | Connector Classic host URL，包含协议、主机及端口 |
| `GL_TEST_DB_USER` | 已有测试账户 |
| `GL_TEST_DB_PASSWORD` | 对应密码；不要粘贴到聊天或提交文件 |
| `GL_TEST_DB_SCHEMA` | 测试库**前缀**，以 `gl004_test_` 开头，最多 32 个小写 ASCII 字母、数字、下划线 |

账号须对生成的测试库已有建库、建表、必要外键、SELECT、INSERT、UPDATE 权限。本轮不执行 GRANT/CREATE USER/ALTER USER。没有权限则报告失败，请由用户自行协调现有授权或隔离测试服务，不扩大现有账户权限。

每次运行生成 `<前缀>_<毫秒时间戳>_<随机编号>`，执行没有 IF NOT EXISTS 的 CREATE DATABASE。若重名或无权限，立即失败，不进入已有库。开发库 game_leaderboard、系统库及不符合规则的名字在连接前即被拒绝。成功创建后才选择该 schema，所有业务 SQL 均作用于新库；测试不执行 DROP、DELETE、TRUNCATE。运行后保留测试库供审计，需要时由用户另行管理这些明确命名的测试库。

CTest 分类：`unit` 为原有两个纯函数测试及新库名保护检查；`smoke;no_database` 为 Connector 初始化检查；`integration;mysql` 为真实 Repository 集成测试。缺少任一环境变量时只跳过集成目标（退出码 77），打印数据库用例执行 0；跳过不是验收通过。已配置但无连接/建库权限时返回非零失败。

```powershell
# 在已有的 VS C++ 开发环境中构建（不要删除共享依赖缓存）
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4
cmake --preset x64-release
cmake --build out/build/x64-release --parallel 4

# 不需要数据库的回归
ctest --test-dir out/build/x64-debug -LE integration --verbose --output-on-failure
ctest --test-dir out/build/x64-release -LE integration --verbose --output-on-failure

# 真实数据库验收：先安全配置上述环境变量，再执行
./tests/RunMySqlIntegrationTests.ps1
# 若 ctest 不在 PATH，使用 -CTestPath 指向本机 VS 的 ctest.exe
```

辅助脚本仅读取进程变量；Windows 下缺失时从用户变量补充到当前进程，避免已打开的终端环境过旧。不会修改持久环境。脚本额外检查 CTest 的 skip，避免 CTest 总退出码为 0 却没有执行数据库测试。VS Test Explorer/CTest 同样在运行时读取 IDE 进程环境，用户变量刚变动时应重新打开 IDE，或使用该脚本。

测试覆盖 SELECT 完整字段、不存在、NULL/非 NULL；INSERT/UPDATE 正常与非法边界、重复键、不存在及失败后恢复；跨赛季隔离、销毁连接后的持久化、原三表当前 17 项 CHECK、19 项 NOT NULL、主外键、索引和默认值、脚本重跑不覆盖，以及三种 CLIENT_FOUND_ROWS 模式。GL-004 历史报告中的 15/18 对应当时结构；GL-006-T01 新增一列及一项 CHECK，GL-007-T05 补充赛季时长 CHECK。Outbox 在 GL-007-T06 扩展为十项 CHECK，由独立测试验证，不混入原三表计数；Failed 与 004 迁移见 T06 报告。每次拒绝写入都比较三张表的完整快照。SQL 脚本执行器仅支持本项目当前逐句 SQL 和整行注释；未来加入存储过程、DELIMITER 或字符串内分号时需调整测试执行方式。

真实执行数量、首轮测试问题、修复后的结果和未验证范围见 [本轮验收报告](05-gl004-validation-report.md)，原始日志位于 `out/gl004-repository-validation/`。
