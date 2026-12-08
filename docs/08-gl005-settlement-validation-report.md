# GL-005-T05：完整结算服务测试与回归验证报告

日期：2026-12-08；分支：feature/GL-005-settlement-service；关联 GitHub Issue #9。结论只适用于本轮实际执行的顺序业务测试和隔离数据库测试，不代表生产级可靠性验收。

## 依据、实现检查与修改范围

阅读本地源码、需求、Repository/SQL，并通过只读 GitHub 接口读取 [SRS V1.4](https://github.com/Kaede-f/GameLeaderboard/blob/feature/GL-005-settlement-service/docs/01-requirements.md)、[ADR-001](https://github.com/Kaede-f/GameLeaderboard/blob/feature/GL-005-settlement-service/docs/adr/ADR-001-rank-leaderboard-boundaries.md)及 [Issue #9](https://github.com/Kaede-f/GameLeaderboard/issues/9)。本地需求文件仍为 V1.3，ADR 文件本地缺失；本轮按远程 V1.4 和用户指定范围验收，不 pull、不改需求版本号，不编辑远程 Issue。

已确认实现具有：基础参数先验、赛季查询与归档拒绝、按开赛时间判断归属、玩家查询、连续序列判断、积分/计数/最高积分/达成时间更新及异常映射。对所有新增用例均检查响应 matchId、uid、status。当前响应模型只有这三个字段；不把未返回的段位/胜率字段说成已经验证，既有纯函数回归继续覆盖计算函数。

**整个 SettlementService.cpp/.h 与本轮开始时逐字节一致。** 请求/响应模型、main.cpp、现有 Repository 实现和两份 SQL 也未改变。没有实现 GL-006 事务、并发、历史记录或重放，没有修改全局配置或数据库权限，未暂存、commit、push 或合并 PR。

| 本轮文件 | 职责 |
| --- | --- |
| tests/support/FakeSettlementRepositories.h | FakePlayerRepository、FakeSeasonRepository，按真实键查找，记录调用次数、顺序和参数；支持读取异常、写前异常、写后异常 |
| tests/support/SettlementTestSupport.h | 显式 require、完整状态/响应断言、具名案例统计与日志脱敏，不依赖 assert/NDEBUG |
| tests/SettlementServiceTest.cpp | 新增纯业务单元测试，直接编译开发者的 SettlementService 与 RankCalculator |
| tests/SettlementServiceMySqlIntegrationTest.cpp | 新增隔离 MySQL 连续结算、持久化、隔离与受控异常验证 |
| CMakeLists.txt | 仅为本轮追加上述两个测试目标、标签、超时和测试资源锁；此前已有修改保留 |
| docs/08-gl005-settlement-validation-report.md | 本报告 |

工作区原有未跟踪的开发文件及 main.cpp 修改保持原状；不将它们误列为本轮新实现。

## 单元测试设计：108 项

Fake 按 (uid,seasonId) / seasonId 返回值副本，避免无条件返回同一记录掩盖参数错误。每个校验失败用例核对玩家数据快照、update/insert 次数为 0；基础非法输入同时启用读取异常注入，确保根本不进入 Repository。成功路径要求严格的 season.get → player.get → player.update 顺序，各一次，不自动创建玩家。

预期积分使用独立的字面量业务样例表，不调用被测 RankCalculator 生成期望值。比较完整七字段更新载荷、保存值及其他玩家/赛季值，失败输出 expected/actual。每个用例多项断言仍只计一个案例。

| 分组 | 用例数 | 内容 |
| --- | ---: | --- |
| basic-invalid | 23 | matchId、uid、seasonId、matchSequence、start/end 的零、负数、越界及整数最小值；非法输入不访问任何 Repository |
| basic-valid | 7 | UID 两端、matchId 1/INT64_MAX、seasonId INT_MAX、最小正时间和 INT64_MAX 时间字段 |
| season | 16 | 不存在、归档、Active/Settling；开赛时间等于开始、早于开始、最后一秒、等于结束、晚于结束；结束时间恰好边界及跨界 |
| player | 2 | 玩家不存在、同 UID 在其他赛季存在；拒绝时不初始化 |
| sequence | 9 | 重复/旧序列、超前、INT_MAX；INT_MAX-1 到 INT_MAX 的安全结算；已满计数拒绝且不溢出 |
| calculation | 45 | 分数边界及段位区间边缘，胜负、首场/非首场，0 分失败、735 分获胜，时间更新/保留、胜场/场次与历史最高积分 |
| isolation | 1 | 同一玩家其他赛季和其他玩家不受影响 |
| exception | 5 | 赛季查询、玩家查询、写前异常、写后异常、写后异常再请求 |
| 合计 | 108 | 所有返回路径核对 matchId、uid、status |

赛季归属检查覆盖当前 [startTime,endTime) 开赛区间。结束时间跨界仍保留原 seasonId 和原 endTime；没有调用 RankingEncoder，也没有确定跨赛季尾部超过编码范围的处理方案。可信时间上限、编码截断/重置均不在本轮验收范围。

INT_MAX 场景使用预置合法计数，不运行数十亿场：旧 totalGames=INT_MAX-1 时最大序列可成功，获胜后的 wins/totalGames 可恰好等于 INT_MAX；旧 totalGames=INT_MAX 时可表示的序列被拒绝，不执行加法更新。

## 真实 MySQL 测试：33 项

复用现有 GL_TEST_DB_HOST、GL_TEST_DB_USER、GL_TEST_DB_PASSWORD、GL_TEST_DB_SCHEMA。只允许 gl004_test_ 开头的安全前缀，附加时间戳/随机后缀并 CREATE 全新 schema，不带 IF NOT EXISTS。继续使用既有授权，不扩大权限。密码不放入源码、CMakeCache、命令行参数或报告；确切库名仅存本地忽略目录。

每次运行按原 schema.sql/seed.sql 初始化，再插入测试专用的玩家及赛季。没有 ALTER、DROP、TRUNCATE 或开发/预研数据操作。测试库保留供审计，未自动清理。

| 分组 | 用例数 | 验证 |
| --- | ---: | --- |
| 初始化 | 1 | 原脚本与已初始化玩家、Active/Settling/Archived 测试赛季 |
| 玩家 A 连续十场 | 10 | 累计分数、胜场、总场次、达成时间；跨过历史最高积分并在失败后保留最高值 |
| 其他玩家 | 2 | 第二玩家连续结算，A 不受影响 |
| 其他赛季 | 2 | 同 UID 在 Settling 赛季独立结算，合法开赛后结束跨界 |
| 积分上下界 | 4 | 0 分首场/非首场失败，735 分首场/非首场获胜；首场设时间，非首场保留时间 |
| 校验失败 | 7 | 归档、缺赛季、缺玩家、开赛位于结束边界、基础非法、超前、重复序列；三表前后快照不变 |
| 已知写前故障 | 3 | 赛季/玩家关闭连接；玩家更新前关闭连接，引发真实 Connector 异常 |
| 写后故障与再次请求 | 2 | 真实更新成功后注入异常，返回 DatabaseError 但数据已写入；再次请求被序列拒绝 |
| 重连持久化 | 1 | 销毁所有业务写连接，再用新连接核对全部八条玩家/赛季记录，包括未改动种子数据 |
| 约束/范围 | 1 | 15 个 CHECK 仍 enforced，match_settlements 没有本轮新增历史记录 |
| 合计 | 33 | 成功更新均检查其他玩家/赛季快照不变 |

### 数据库异常的正确解释

写前不变断言只用于明确在执行 SQL 前关闭连接的受控故障，不能推广到所有数据库异常。另一个测试装饰器先调用真实 MySqlPlayerRepository 完成 autocommit 更新，再抛出确认失败异常：服务返回 DatabaseError，重新连接仍读到已变化的数据。这是受控的提交后异常模拟，不是实际网络断开或丢包实验。

此时相同请求再次发送会返回 UnexpectedSequence，不会重放原始 Success。普通重复序列测试也仅证明当前顺序拒绝路径不再次更新。两者都不是完整幂等，更不是可靠重试方案；原始结果、事务和并发控制仍由 GL-006 实现。本轮未用测试装饰器替代生产实现。

## 实测环境与结果

环境：Windows x64，VS Community 2026 工具环境，MSVC 19.51.36260.0（工具集 14.51.36231）、CMake 4.3.1-msvc1、Ninja、MySQL Community Server 8.0.27、Connector/C++ Classic API 9.7.0、x64-windows-static-md。实际编译命令确认 C++20、/utf-8、Debug /MDd、Release /MD，Release 保留 NDEBUG。

| 目标/检查 | 每配置用例数 | Debug 通过/失败/跳过 | Release 通过/失败/跳过 |
| --- | ---: | --- | --- |
| SettlementServiceTest | 108 | 108 / 0 / 0 | 108 / 0 / 0 |
| SettlementServiceMySqlIntegrationTest | 33 | 33 / 0 / 0 | 33 / 0 / 0 |
| RankCalculatorTest | 147 | 147 / 0 / 0 | 147 / 0 / 0 |
| RankingEncoderTest | 9,387 | 9,387 / 0 / 0 | 9,387 / 0 / 0 |
| MySqlIntegrationSafetyTest | 17 | 17 / 0 / 0 | 17 / 0 / 0 |
| MySqlConnectorSmoke | 1 | 1 / 0 / 0 | 1 / 0 / 0 |
| MySqlPlayerRepositoryIntegrationTest | 122 | 122 / 0 / 0 | 122 / 0 / 0 |
| MySqlSeasonRepositoryIntegrationTest | 22 | 22 / 0 / 0 | 22 / 0 / 0 |
| 案例/检查合计 | 9,837 | 9,837 / 0 / 0 | 9,837 / 0 / 0 |
| CTest 目标合计 | 8 | 8 / 0 / 0 | 8 / 0 / 0 |

Smoke 作为一个检查计数，9,837 不是 CTest 目标数。新 MySQL 目标分别约 20.32 秒、20.48 秒；每个配置完整 CTest 约 76 秒。表按每配置的最终用例清单计数，不重复累计预跑/补跑。Debug 单元曾直接预跑 108 项；补充显式标准库 include 后增量重建，并对新 MySQL 目标补跑 33 项（20.30 秒），全部通过，日志分别保留。

一次额外增量编译命令没有初始化 MSVC 的 INCLUDE 环境，出现 C1083（找不到标准库 map），退出 2；未修改源码或重装依赖，改用已有 VsDevCmd 初始化脚本后增量编译返回 0，随后补跑通过。该执行环境错误已闭环，不作为源码缺陷，也未隐藏失败日志。

## 问题分级及开发者评审事项

- **业务 P0 / P1 / P2：本轮已运行范围内均未复现。** 因此没有擅自修复 settle()，也不能由此断言未测路径或并发正确。
- **P2 资料版本漂移：** 位置 docs/01-requirements.md 第 3 行及本地缺少的 docs/adr/ADR-001-rank-leaderboard-boundaries.md。复现为查看本地文件与远程开发分支：任务要求 V1.4，远程为 V1.4，实际本地为 V1.3 且没有 ADR。本轮只读使用远程版本校准，测试未阻塞；建议开发者提交前同步一致的需求基线和 ADR，不要仅修改版本号。本轮不代为 pull/merge 或覆盖本地文件。
- 更新已发生却返回 DatabaseError、重复序列不能重放原成功结果是明确记录的 GL-005 阶段边界，不将 GL-006 的未实现内容伪装成已解决，也不擅自补做历史表、事务或重试。

没有需要开发者修复的已确认业务失败用例；如后续修改核心逻辑，请保留这些断言并重新运行。GL-006 实现原始结果重放后，应同步调整本轮对当前重复拒绝行为的阶段性记录。

## 可复现命令与跳过判定

先按 docs/03-development-environment.md 准备 CMake 3.24+ 和依赖，使用 x64 Native Tools / Developer PowerShell（加载 MSVC/SDK 环境）；普通 PowerShell 直接调用缓存中的 cl.exe 不保证标准库路径正确。测试数据库权限由用户预先提供，禁止通过增加账户权限绕过失败。

若当前 Windows 终端还没有读取用户环境，可只补充当前进程，不打印值：

```powershell
foreach ($name in 'GL_TEST_DB_HOST','GL_TEST_DB_USER','GL_TEST_DB_PASSWORD','GL_TEST_DB_SCHEMA') {
    if ($null -eq [Environment]::GetEnvironmentVariable($name,'Process')) {
        $value = [Environment]::GetEnvironmentVariable($name,'User')
        if ($null -eq $value) { throw "Missing $name; integration tests cannot be accepted" }
        [Environment]::SetEnvironmentVariable($name,$value,'Process')
    }
}
```

```powershell
$report = Join-Path $PWD 'out/gl005-t05-validation'
New-Item -ItemType Directory -Force $report | Out-Null
foreach ($preset in 'x64-debug','x64-release') {
    cmake --preset $preset -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    if ($LASTEXITCODE -ne 0) { throw 'Configure failed' }
    cmake --build "out/build/$preset" --parallel 4
    if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
    $xml = Join-Path $report "$preset-ctest.xml"
    ctest --test-dir "out/build/$preset" --verbose --output-on-failure --no-tests=error --output-junit $xml
    if ($LASTEXITCODE -ne 0) { throw 'CTest failed' }
    [xml]$junit = Get-Content -LiteralPath $xml -Raw
    if ($junit.SelectNodes('//testcase/skipped | //testcase/failure | //testcase/error').Count -gt 0) {
        throw 'Failed or skipped cases: integration acceptance incomplete'
    }
}
```

只运行新业务单元测试可用 ctest --test-dir out/build/x64-debug -R '^SettlementServiceTest$' --verbose；不需要数据库服务或凭据。只运行新集成目标用 -R '^SettlementServiceMySqlIntegrationTest$'；全部无数据库回归用 -LE integration。新目标分别标记 unit;no_database;settlement 和 integration;mysql;settlement，集成目标使用已有资源锁、串行执行和 180 秒超时。

缺少 GL_TEST_DB_* 时集成目标退出 77 并跳过，数据库案例执行 0；CTest 此时可能整体退出 0，所以必须检查 skipped。当前表格对应实际配置完整环境的运行，跳过数确实为 0，不把缺环境时的结果当作通过。

## 未实现或未验证

未实现或验证 GL-006 事务、并发控制、结算历史、原始结果幂等重放、安全重试；未验证真实网络丢包、服务器断连/重启/断电及恢复、压力吞吐、长时间运行和泄漏工具检测、Linux 或 x86。未连接 Redis，没有校验未来排行投影一致性。

未确定可信时间限制、跨赛季尾部超过 45 位编码时间范围的处置，也未截断/重置时间。当前响应只核对已有三个字段，不新增最终协议或 UI 行为。此前单独的赛季 Repository 报告属于其当时范围，不能替代本轮结算服务验收。

测试只覆盖已初始化玩家的单线程顺序调用。所有通过均是有限输入和受控故障的证据，不是生产可靠性、完整业务幂等或任意故障模型下的数据一致性保证。

## 原始证据

本地 out/gl005-t05-validation（Git 忽略）保留两种配置的 build.log、完整 ctest.log/JUnit、Debug 单元预跑与 MySQL 补跑、增量失败及修正日志、results.json、SRS-V1.4.reference.md、protected-before.json、原始 SettlementService.before.cpp。最终完整性与敏感信息检查记录也保存在同目录；公开报告不记录真实连接入口、账户、密码或个人路径。
