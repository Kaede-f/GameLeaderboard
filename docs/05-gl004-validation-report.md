# GL-004 Repository 测试验收报告

- 执行日期：2026-12-04，Asia/Shanghai。
- 分支：`feature/GL-004-mysql-repository`。本轮未 commit、push 或创建 PR。
- 结果：Debug / Release 均构建成功；最终每个配置全部 5 个 CTest 目标通过，失败 0、跳过 0。每个配置实际运行 122 项真实数据库验证，均通过。

## 环境与数据安全

| 项目 | 实测值 |
| --- | --- |
| 开发工具 | Visual Studio Community 2026 18.10.2；MSVC 14.51.36231；CMake 4.3.1-msvc1；Ninja；Windows x64 |
| 编译 | C++20、`/utf-8`；Debug `/MDd`，Release `/MD` 且保留 NDEBUG；测试使用显式检查，不依赖 assert |
| Connector | MySQL Connector/C++ Classic API 9.7.0；`mysql::concpp-jdbc-static`；`x64-windows-static-md` |
| 实际数据库服务 | MySQL Community Server - GPL 8.0.27 |
| 连接入口 | 环境变量 `<GL_TEST_DB_HOST>`；账户 `<GL_TEST_DB_USER>`；密码未打印、未写入文件 |
| 会话 SQL 模式 | ONLY_FULL_GROUP_BY, STRICT_TRANS_TABLES, NO_ZERO_IN_DATE, NO_ZERO_DATE, ERROR_FOR_DIVISION_BY_ZERO, NO_ENGINE_SUBSTITUTION |
| Repository 会话 | 默认 autocommit=true；显式 CLIENT_FOUND_ROWS=true |

用户在本机配置四个 GL_TEST_DB_* 环境变量后才开始真实数据库验证。本轮成功使用已有权限建库、建表、读写，不执行账户或授权变更，不修改服务器设置。

实际新建的三个测试库均保留供审计，未删除或清空；公开文档使用占位符，确切名称仅保存在本地验证记录：

| 用途 | 测试库 |
| --- | --- |
| 首轮 Debug（测试断言兼容问题） | `<TEST_SCHEMA_FIRST_DEBUG>` |
| 最终 Debug | `<TEST_SCHEMA_DEBUG>` |
| 最终 Release | `<TEST_SCHEMA_RELEASE>` |

测试每次先创建全新名字，CREATE 不带 IF NOT EXISTS；存在同名库或权限不足就失败。只在创建成功的新库中执行 schema、seed 和测试。没有对开发库 `game_leaderboard` 发出 SQL，也没有读取或清理其数据。每个非法写入场景通过比较三张测试表的完整前后快照确认没有污染；不是通过查询开发库推断安全。

## 最终结果与计数口径

| 验证项 | Debug 通过/总数 | Release 通过/总数 | 最终失败 |
| --- | --- | --- | --- |
| RankCalculatorTest | 147/147 | 147/147 | 0 |
| RankingEncoderTest | 9,387/9,387 | 9,387/9,387 | 0 |
| 测试库名称保护（独立无数据库目标） | 17/17 | 17/17 | 0 |
| Connector Smoke（独立目标） | 1/1 | 1/1 | 0 |
| 真实 MySQL 集成验证 | 122/122 | 122/122 | 0 |
| CTest 目标总数 | 5/5 | 5/5 | 0 |

每个配置合计 9,674 个案例/检查（含一个 Smoke 检查）；这不是 9,674 个 CTest 目标。122 项数据库验证包含环境前提和初始化，不全部视为独立业务接口用例。Debug 一次运行全量 CTest；Release 先执行 `-LE integration` 的 4 个目标，再通过 `tests/RunMySqlIntegrationTests.ps1` 执行 `-L integration` 的 1 个目标，合计全部 5 个目标，无跳过。真实数据库目标分别耗时约 49.70 秒、49.52 秒。

122 项真实验证细分：

| 类别 | 数量（每个配置） |
| --- | --- |
| 环境前提、真实 schema/seed 初始化 | 2 |
| 三表结构、主外键、索引、默认值、15 个 CHECK、18 个 NOT NULL、脚本重跑及非法数据拒绝 | 55 |
| Repository 会话/schema 前提 | 1 |
| SELECT 专项（其他写用例也读取全部七列） | 4 |
| INSERT 正常、边界、重复键及非法数据 | 26 |
| UPDATE 正常、相同、不存在、非法及 NULL 双向转换 | 19 |
| 跨赛季数据隔离 | 2 |
| 销毁写连接、重建读连接后的持久化 | 1 |
| 非法写入后继续正常写入、跨连接可见 | 1 |
| CLIENT_FOUND_ROWS 三种配置九个返回值及业务连接直接检查 | 10 |
| 最终种子数据保持原样 | 1 |
| 合计 | 122 |

额外进行两个端到端防护探测（每个配置各执行一次，不计入上述 CTest 案例数）：缺少连接环境时返回 77、打印数据库案例执行 0；指定 `game_leaderboard` 时在连接前返回 1。两个配置的主程序也分别运行并返回 0，不访问数据库。

## CLIENT_FOUND_ROWS 实测

Debug / Release 两次结果一致，以下为真实 executeUpdate() 返回值：

| 场景 | 默认 | 显式 false | 显式 true |
| --- | --- | --- | --- |
| 数据发生变化 | 1 | 1 | 1 |
| 数据完全相同 | 0 | 0 | 1 |
| 目标不存在 | 0 | 0 | 0 |

另验证业务 MySqlConnection 的相同值原始 UPDATE 返回 1；Repository 连续相同更新均成功，而不存在的目标抛出约定 runtime_error。由此验证当前 updatePlayerStats 所依赖的连接选项仍生效；没有修改该核心实现。

## 问题分级与首轮失败记录

在本次已执行范围内，未发现 P0、P1 或 P2 核心业务缺陷。未擅自修复或重构连接、模型和 Repository；八个受保护核心/SQL 文件的前后 SHA-256 一致。

**P2（新增测试的兼容性问题，已修复）：** 首轮 Debug 实际执行 122 项，117 通过、5 失败。五项均为外键拒绝断言，预期只允许错误号 1452，但该受限测试账户实际收到 1216、SQLSTATE 23000。两者都是 MySQL 合法的“父记录不存在”外键错误；原始写入正确失败，不是 Repository 或约束失效。测试现兼容两种错误号并验证 SQLSTATE 23000，之后继续检查三表快照；未增加账户权限，也未放宽为捕获任意异常即通过。

首轮失败日志完整保留；修正的只有测试断言。修复后重新编译并实际执行 Debug / Release，均为 122/122，通过数量不包含首轮失败。错误号语义见 [MySQL 官方错误说明](https://dev.mysql.com/doc/mysql-errors/8.0/en/server-error-reference.html)。

## 证据文件

相对于项目根目录，原始记录均在 `out/gl004-repository-validation/`（Git 忽略）：

- `x64-debug-build.log`、`x64-release-build.log`：实际配置与构建。
- `x64-debug-ctest.log`、`x64-debug-ctest.xml`：最终 Debug 全量测试。
- `x64-release-offline-ctest.log/.xml`：Release 无数据库回归。
- `x64-release-integration-ctest.log/.xml`、`x64-release-runner.log`：Release 真实数据库与辅助脚本验证。
- `x64-debug-first-attempt-ctest.log`：首轮 117 通过、5 失败的原始记录。
- `results.json`：最终计数、数据库名、九项原始行数及首轮结果。
- `protected-before.json`、`protected-after.json`：开发者核心文件、schema 和 seed 保持不变的证据。
- `compile-verification.json`：实际编译命令的 C++20、UTF-8 和 CRT 检查。
- `guard-probes.json`：缺少环境及保护开发库的进程退出码。

## 未验证范围

未执行并发更新、锁竞争/死锁、跨语句比赛结算事务、幂等结算、服务器重启/断电、连接中断与重试、海量数据性能、Linux 构建，也未进行运行时内存泄漏工具检测。RAII 的资源关系已静态检查，连接销毁/重建路径已实际运行，但不能据此宣称所有异常或泄漏路径通过。数据库服务器操作系统、硬件和持久化配置未专项验收。

本次不实现 Repository 以外的业务功能、不接入 Redis。测试库保留会占用少量空间，应由用户根据本地记录中的确切名称自行决定后续清理；测试程序不自动清理现有库。
