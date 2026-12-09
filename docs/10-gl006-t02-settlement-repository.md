# GL-006-T02：结算历史 Repository

日期：2026-12-09。关联：[Issue #11](https://github.com/Kaede-f/GameLeaderboard/issues/11)、SRS V1.5、ADR-001；基线为已验收的 T01 提交 `acfa1b2`，分支 `feature/GL-006-reliable-settlement`。

## 文件与接口

| 文件 | 职责 |
|---|---|
| `src/model/MatchSettlement.h` | 与 `match_settlements` 对应的九字段值模型 |
| `src/repository/IMatchSettlementRepository.h` | 查询、插入接口，包含虚析构和异常/事务归属契约 |
| `src/repository/MySqlMatchSettlementRepository.h` | 通过构造函数引用现有 MySqlConnection |
| `src/repository/MySqlMatchSettlementRepository.cpp` | 参数化 SELECT/INSERT、九字段映射及插入行数检查 |
| `tests/MySqlMatchSettlementRepositoryIntegrationTest.cpp` | 独立真实 MySQL 测试，不依赖第三方框架 |
| `CMakeLists.txt` | 主程序编译新实现，注册独立 MySQL 集成目标 |
| 本文 | 设计、验证和后续接入说明 |

```cpp
std::optional<MatchSettlement> getSettlement(std::int64_t matchId, int uid);
void insertSettlement(const MatchSettlement& settlement);
```

`getSettlement` 按完整联合主键 `(match_id,uid)` 查询，成功返回完整值对象；无记录返回 `std::nullopt`，数据库故障抛出原始 `sql::SQLException`，不能把异常解释为不存在。查询不另做业务参数校验，也不校验赛季准入、序列连续性或幂等载荷。

`insertSettlement` 使用普通单行 INSERT，成功必须影响一行，否则抛出 `std::runtime_error`。约束、连接和执行异常直接向调用方传播。不提供 UPDATE、DELETE、INSERT IGNORE、UPSERT 或重试，重复键不会被转换为成功、忽略或覆盖。接口只提供查询与追加，不代表禁止其他数据库客户端修改表。

| C++ 字段 | SQL 字段/类型 | 绑定与读取 |
|---|---|---|
| `std::int64_t matchId` | `match_id BIGINT` | `setInt64` / `getInt64` |
| `int uid` | `uid INT` | `setInt` / `getInt` |
| `int seasonId` | `season_id INT` | `setInt` / `getInt` |
| `int matchSequence` | `match_sequence INT` | `setInt` / `getInt` |
| `bool isWin` | `is_win BOOLEAN`（受 CHECK 限制为 0/1） | `setBoolean` / `getBoolean` |
| `std::int64_t startTime` | `start_time BIGINT` | `setInt64` / `getInt64` |
| `std::int64_t endTime` | `end_time BIGINT` | `setInt64` / `getInt64` |
| `int scoreBefore` | `score_before INT` | `setInt` / `getInt` |
| `int scoreAfter` | `score_after INT` | `setInt` / `getInt` |

所有字段均不可为 NULL，SQL 明确列出列名。BIGINT 不经过 double 或 32 位中间值。PreparedStatement 为输入参数绑定值，不拼接输入生成 SQL；Statement、ResultSet 使用 `std::unique_ptr`，返回的值对象不依赖结果集寿命。

## 连接与后续事务接入

Repository 保存 `MySqlConnection&`，连接必须比 Repository 活得更久；每次操作都从该对象取同一连接。不创建连接，不修改 schema/autocommit，不开启、提交或回滚事务，不做行锁查询。

调用方式示意（变量由调用者提供，连接配置不进入源码）：

```cpp
MySqlConnection connection(host, user, password, schema);
MySqlPlayerRepository players(connection);
MySqlMatchSettlementRepository history(connection);
IMatchSettlementRepository& settlements = history;

auto existing = settlements.getSettlement(matchId, uid);
// insertSettlement(value) 只负责追加；何时调用由后续结算业务决定。
```

T03–T05 应由 Service 决定事务边界，基础设施管理事务，并把本次事务的同一连接提供给玩家和历史 Repository。并发事务使用独立连接。提交、回滚、连接状态恢复、锁内读取顺序、幂等比对和响应重放均由后续任务实现，本轮未接入 SettlementService。

测试中仅由调用方显式设置 autocommit=false、插入、触发重复键并回滚，以验证本 Repository 不擅自提交/回滚或改变连接状态；没有新增事务管理器，也没有验证跨 Repository 的原子结算。SQL 异常不能普遍等同于未写入，尤其不能据连接中断推断提交结果；本轮的失败后数据保护结论仅针对实际执行的约束拒绝场景。

## 测试设计

新目标为 `MySqlMatchSettlementRepositoryIntegrationTest`，标签 `integration;mysql;settlement;history`，复用 `gl004_mysql` 资源锁，串行执行，超时 180 秒。全部检查使用显式异常/非零退出码，在 Release 的 NDEBUG 下仍有效。

凭据只从运行时 `GL_TEST_DB_HOST`、`GL_TEST_DB_USER`、`GL_TEST_DB_PASSWORD` 获取；`GL_TEST_DB_SCHEMA` 是安全的 `gl004_test_` 前缀，最大 32 个小写 ASCII 字母、数字或下划线。测试追加时间和随机后缀，新建标准数据测试库和缺表异常夹具库。CREATE DATABASE 不带 IF NOT EXISTS，只有成功创建之后才选库；重名直接失败，不访问已有开发库/预研库，不改变权限，不清理既有测试库。

标准库运行现有 `schema.sql`、`seed.sql` 后，另外创建合成玩家/赛季夹具。历史记录均为新库内的显式测试数据，不是 GL-005 既有玩家累计状态的历史回填。测试库保留审计；本轮不修改初始化、迁移或 seed 脚本。

41 组测试覆盖：

| 类别 | 组数 | 内容 |
|---|---:|---|
| 初始化、连接和正常映射 | 7 | schema/seed、默认连接状态、胜负两种 BOOLEAN、独立 SQL 写入读取、同比赛不同玩家、同序列不同赛季 |
| 无记录与只读保护 | 7 | 6 种不存在的联合键/无匹配输入，以及读取前后三表快照一致 |
| 整数、时间和积分边界 | 5 | matchId 为 1、INT32_MAX+1、2^53+1、INT64_MAX；时间至 INT64_MAX，序列 INT_MAX，积分 0/735 |
| 重复与外键拒绝 | 6 | 原样/冲突载荷重复主键、玩家赛季序列唯一键、3 种无父记录外键 |
| CHECK 拒绝 | 12 | 非正 matchId、非正序列、非法前后积分、非法开始/结束时间 |
| 数据库异常传播 | 2 | 缺表、已关闭连接；每组均验证查询与插入抛出 sql::SQLException |
| 重连持久化 | 1 | 写入连接析构后，新建读取连接获取完整记录 |
| 调用方事务归属 | 1 | 重复键不回滚之前的待提交行；调用方回滚后行消失，原有数据不变 |
| 合计 | **41** | 编译期另检查接口抽象性、虚析构和关键字段类型，不计入运行时组数 |

正常写入不仅做往返，还通过独立 SQL 条件核对九字段，防止读写映射错误互相抵消。约束拒绝必须保持三张表完整快照一致，并重新读取原历史；主键/唯一键错误必须为 1062 / 23000，外键兼容受限账号下 1216 或 1452 / 23000，CHECK 为 3819 / HY000，不扩大权限以获得更详细诊断。

## 构建与回归结果

实际环境：Windows x64、Visual Studio 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20、Connector/C++ Classic API 9.7.0（`mysql::concpp-jdbc-static` / `x64-windows-static-md`）、真实 MySQL 8.0.27。新实现及测试的 Debug/Release 编译命令均保留 `/utf-8`；复用已有 vcpkg 依赖，无新增依赖或全局配置变更。

2026-12-09 实际配置与构建均成功，完整回归结果如下。Smoke 按一个独立驱动检查计数；其余均为测试程序实际报告的运行时用例组，未将编译期断言、缺环境跳过或未运行项计为通过。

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
| MySqlMatchSettlementRepositoryIntegrationTest | 41 / 41 / 0 / 0 | 41 / 41 / 0 / 0 |
| 合计 | **9930 / 9930 / 0 / 0** | **9930 / 9930 / 0 / 0** |

两种配置均为 **10/10 CTest 目标成功**，完整耗时分别 123.06 / 123.35 秒。新目标分别 16.29 / 16.61 秒；此前 Debug 独立预跑也为 41/41，耗时 16.71 秒，不重复计入上表。每次新目标使用两个全新隔离库；所有库保留审计。真实约束拒绝、缺表和已关闭连接均触发预期的原始 SQL 异常，约束失败后原数据保持不变。未发现本次范围内未解决的 P0/P1/P2 缺陷。

本地原始证据位于 Git 忽略的 `out/gl006-t02-validation/`：两种构建日志、完整 CTest verbose 日志/JUnit、逐目标 `results.json`、独立预跑及受保护文件哈希。哈希核对确认 SettlementService、MySqlConnection、既有 MySQL Repository、SQL 初始化/seed/迁移脚本和原有 main.cpp 均未被本轮修改。提交范围仅含上述七个文件，不包含凭据、编译/IDE/依赖缓存或本地日志。

## 复现命令

在已配置 C++20/vcpkg 的 VS x64 Native Tools 命令环境中，从项目根目录运行。数据库环境变量须在当前进程中配置，不在命令行或公开报告中写入凭据。Windows 已启动终端需要刷新用户环境时，可仅用 `[Environment]::GetEnvironmentVariable(name,'User')` 读取并设置当前 Process 环境，不能打印值。

```powershell
$report = Join-Path $PWD 'out/gl006-t02-validation'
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

仅执行本轮目标使用 `ctest --test-dir out/build/x64-debug -R '^MySqlMatchSettlementRepositoryIntegrationTest$' --verbose`；无数据库回归用 `-LE integration`。缺少变量时新目标退出 77，实际数据库用例为 0，CTest 可能仍退出 0，因此必须检查 skipped。完整用例计数以 verbose 日志为准，JUnit stdout 可能截断。

## 未验证与范围边界

未实现或验证 Service 事务整合、玩家行锁、锁内历史读取、并发结算、幂等/冲突业务判断、重放或提交结果不确定性的恢复策略。没有验证真实网络中断、MySQL 崩溃/重启恢复、生产规模和吞吐、Linux 或其他 MySQL 版本；顺序测试不构成生产可靠性保证。

普通单行 INSERT 的异常影响行数分支经过代码检查，未通过伪造驱动强制制造非一行的成功结果。未使用泄漏检测工具或模拟分配失败；RAII 正常与异常路径由实际连接/语句测试和代码检查覆盖，不等于完整内存安全证明。本轮未改 SettlementService、既有 Repository、MySqlConnection、SQL 表结构或数据库权限，`src/main.cpp` 原有无关变更保留。
