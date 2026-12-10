# GL-006：最终回归与交付准备报告

日期：2026-12-10；关联 [Issue #11](https://github.com/Kaede-f/GameLeaderboard/issues/11)、SRS V1.5、ADR-001；分支 `feature/GL-006-reliable-settlement`，本轮基线 `8de05d9`。

## 本轮范围与结论

T01～T06 已完成增量开发与验收；本轮核对代码和 Issue 验收标准，执行双配置完整目标构建/CTest，并新增三篇工程实践文档。唯一测试代码修改是在原跨赛季主键竞争用例中显式断言输方 1062/23000、赢家错误码 0；未增加用例或修改生产逻辑。构建复用现有缓存，没有清空 out 或重新安装依赖。

本报告记录开发、指定场景验证和交付准备，不等于生产级可靠性认证。PR、分支合并、Issue 关闭均留给后续人工流程，本轮不执行这些操作。

## T01～T07 成果与关键提交

| 阶段 | 已实现/实际成果 | 提交与记录 |
|---|---|---|
| T01 | 九字段历史表、正数序列、联合唯一约束；保留主外键；仅旧空表迁移，非空原子拒绝；SRS V1.5 | `acfa1b2` · [结构升级报告](09-gl006-t01-schema-upgrade.md) |
| T02 | 历史值模型、抽象/真实 Repository；参数绑定、RAII、BIGINT/BOOLEAN 映射、普通 INSERT 与完整主键查询 | `2849828` · [历史 Repository](10-gl006-t02-settlement-repository.md) |
| T03 | 开发者 RAII 设计上的状态、连接占用/失效、异常清理与结果区分；禁止拷贝/移动 | `0bc34b4` · [事务管理](11-gl006-t03-transaction-management.md) |
| T04 | 玩家/历史当前读，普通读保留；已有玩家行锁阻塞与释放、RR 旧快照验证 | `d5d0698` · [加锁读](12-gl006-t04-locking-reads.md) |
| T05 | 开发者 Service 核心实现的工程适配；Idle 前置检查、RequestConflict、历史重放、同连接两表提交 | `7752ffe` · [Service 初步验收](13-gl006-t05-settlement-service.md) |
| T06 | 实际复现 RR 1213/40001，结算专用 RC 与原隔离恢复；并发幂等/冲突；跨赛季 1062 回滚后重查分类 | `8de05d9` · [可靠性报告](14-gl006-t06-reliability-validation.md) |
| T07 | 本报告、工程知识文档、README 索引、1062 显式断言和双配置最终回归 | 本轮提交，由 Git 日志记录；不预填尚未生成的提交哈希 |

历史阶段报告保留当时的测试数量、失败与修复记录；不能把 T04～T06 的 Debug 增量数据改写为当时已经做过双配置全量验证。

实际开发库的 T01 迁移由开发者执行并提供记录：历史为 0，备份导出正常结束，旧索引名称对齐后迁移成功、零警告，结构核对符合设计。备份恢复未验证；本轮不重跑实际开发库迁移，也不访问预研数据。

## 与 Issue 验收标准的逐项对应

| 验收点 | 代码与实际证据 | 边界 |
|---|---|---|
| 正常结算，玩家与完整历史一致 | Service 同连接更新/插入，真实测试核对九字段历史与完整排位状态，重连读取 | 不把两条自动提交 SQL 当成事务 |
| 写入失败且未提交时原子回滚 | 实际历史 CHECK 3819、事务内更新后异常、提前返回/异常清理 | 受控案例已测，不将所有数据库异常解释成未提交 |
| 相同请求只产生一次效果 | 串行重放、3 并发重试：1 新提交、2 重放；历史与场次均一次 | 不宣称任意消息系统端到端 exactly-once |
| 历史请求可重放、冲突不覆盖 | 归档/后续状态后重放，五字段比较；同赛季与跨赛季并发冲突 | 当前 ACK 只有 matchId、uid、status；不是完整归档协调 |
| 不同玩家可并行，超前序列拒绝 | 3 并发独立玩家、RC 同间隙插入；原业务序号/整数边界回归 | 有限场景验证，不是吞吐或无死锁证明 |
| 锁与事务正常结束 | 1205 阻塞证据、观察待执行查询、提交/回滚释放；恢复自动提交及隔离级别 | 不允许多线程共用同一个连接 |
| 提交不确定不能误报 | CommitUnknown → DatabaseError 且连接废弃；确认提交后恢复失败仍 Success；旧 Committed 事务拒绝 | 实际会话释放/本地关闭与 Fake 模型，不是真实 ACK 丢失 |
| 保留 GL-005 规则 | 原参数、积分 0/735、赛季开始归属、跨结束边界、首场时间、胜场/总场次/最高积分回归 | 跨赛季排行时间编码仍按 SRS 待确认项处理 |
| 隔离测试与数据保护 | 每个数据库目标新建安全前缀测试库；独立工作连接；只在测试会话设置参数 | 不改开发/预研库、权限或全局隔离级别 |

三个 Repository 和事务必须由调用方接到同一连接；Service 不创建连接，也没有类型级检查任意外部注入对象的连接身份。每次 settle 必须传入新的 Idle 事务对象。这些是调用契约，不能省略。

## T07 最终执行环境与统计口径

Windows x64、Visual Studio 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20、Connector/C++ Classic API 9.7.0、libmysql 8.0.46、真实 MySQL Server 8.0.27。继续使用 vcpkg manifest 与 `mysql::concpp-jdbc-static`，没有新依赖。公共配置最低 CMake 3.24。

构建为两个 preset 的全部目标增量构建，计时包含配置与构建命令；测试计时取 CTest 的实际 wall time。CTest 的目标数与各程序报告的内部用例组数分别统计；Smoke 按一次驱动检查计数，编译期断言不计入运行时组数。JUnit 核对目标失败/跳过，组数取完整 verbose 日志，避免 stdout 截断误计。

| 配置 | 配置及完整构建 | CTest 目标 | 用例组 | 失败 | 跳过 | CTest 实际耗时 |
|---|---:|---:|---:|---:|---:|---:|
| x64-debug | 成功，10.36 秒 | 14/14 | 10025/10025 | 0 | 0 | 241.57 秒 |
| x64-release | 成功，22.58 秒 | 14/14 | 10025/10025 | 0 | 0 | 241.21 秒 |

每种配置各完成一次完整构建与一次全量 CTest，无回归失败，无须修复或重跑。两配置 CTest 实际耗时合计 482.78 秒；配置/构建分别计时，未混为测试耗时。本轮没有生产代码修改。

| CTest 目标 | 内部组数/配置 |
|---|---:|
| RankCalculatorTest | 147 |
| RankingEncoderTest | 9387 |
| MySqlConnectorSmoke | 1 |
| MySqlIntegrationSafetyTest | 17 |
| MySqlPlayerRepositoryIntegrationTest | 123 |
| MySqlSeasonRepositoryIntegrationTest | 22 |
| SettlementServiceTest | 124 |
| SettlementServiceMySqlIntegrationTest | 43 |
| MatchSettlementsMigrationIntegrationTest | 51 |
| MySqlMatchSettlementRepositoryIntegrationTest | 41 |
| TransactionGuardTest | 18 |
| MySqlTransactionIntegrationTest | 25 |
| MySqlLockingReadIntegrationTest | 16 |
| SettlementReliabilityMySqlTest | 10 |
| 合计 | **10025** |

跨赛季竞争的新断言必须实际捕获一个 1062/23000，同时业务为 Success/RequestConflict、输方无部分更新、历史只一行。RR 负对照的预期 1213、受控 3819、关闭/释放连接的诊断不是失败；只有明确匹配预期、数据断言通过才计为成功。

缺少 GL_TEST_DB_* 的集成目标可退出 77 并跳过；CTest 此时仍可能退出 0。因此验收必须同时检查目标数、failure/error/skipped 和内部汇总，不能仅看退出码。

## 工程知识文档与复现入口

- [01 RAII 事务守卫](engineering/01-raii-transaction-guard.md)：手动调用到开发者 RAII、状态与连接恢复；区分学习示例和最终实现。
- [02 MySQL 并发控制](engineering/02-mysql-concurrency-control.md)：MVCC、记录/间隙锁、同玩家串行化、实际 1213 与 RC 取舍。
- [03 业务幂等结算](engineering/03-idempotent-settlement.md)：主键/序号、五字段、重放、原子性、1062 与未知提交后的重试前提。
- [开发环境准备](03-development-environment.md)：VS/CMake/vcpkg 与本机缓存分离方案。

在已准备好环境的 VS x64 Native Tools 终端，运行下列命令；凭据只在当前测试进程环境中提供：

```powershell
$report = Join-Path $PWD 'out/gl006-t07-validation'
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

本地 `out/gl006-t07-validation/` 保留两配置构建/CTest 日志、JUnit、计时和逐目标 JSON。包含环境相关路径的原始日志不提交，公开文档不记录实际账号、密码或连接入口。

## 未验证事项与交付边界

未验证生产级无死锁、百万规模/高并发吞吐、真实网络分区或 COMMIT ACK 丢失、崩溃/断电恢复、长时间泄漏、Linux/x86 或其他 MySQL/Connector 版本。备份导出成功不能代替恢复验证。

RC 仍可能遇到外键/唯一键死锁，没有自动重试循环；DatabaseError 不普遍意味着没写入。只覆盖有限键和同步时序，归档与结算写入协调、取消比赛、全量故障组合尚未实现/穷尽。GL-007 排行投影、Redis、Kafka、连接池及 GL-014 懒初始化都属于未来计划，本轮未实现。

本轮只提交相关断言与文档，保留 main.cpp 原有无关修改；不修改数据库权限或全局配置，不操作开发库/预研库，不创建 PR、不合并分支、不关闭 Issue。
