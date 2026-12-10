# GL-006-T03：事务管理与 RAII 守卫

日期：2026-12-09。分支 `feature/GL-006-reliable-settlement`，基线为 T02 提交 `2849828`；关联 [Issue #11](https://github.com/Kaede-f/GameLeaderboard/issues/11)、SRS V1.5、ADR-001。

## 开发者原始实现与本轮修改

保留开发者设计的 `ITransaction::begin/commit/rollback`、`MySqlTransaction(MySqlConnection&)`、守卫构造开启事务、显式 commit、未提交析构回滚、提交标记和禁止拷贝。没有引入连接池、事务工厂、回调框架或分布式事务。

| 文件 | 本轮职责与修改 |
|---|---|
| `src/repository/ITransaction.h` | 保留三个操作与虚析构，增加单次事务的只读 `state() noexcept` 契约 |
| `src/repository/MySqlTransaction.h/.cpp` | 修正 `ITransaciton` 拼写；状态检查、连接占用、确认结果与恢复失败区分；失败连接废弃；补全禁止拷贝/移动 |
| `src/repository/TransactionGuard.h/.cpp` | 保留 RAII 核心；按状态决定清理，禁止重复提交及移动；记录已确认提交，析构捕获标准/非标准异常并安全记录日志 |
| `src/repository/MySqlConnection.h/.cpp` | 必要的连接失效标记与事务占用；禁止移动连接包装，防止 Repository/事务持有的引用失效；失效后拒绝取用底层连接 |
| `tests/TransactionGuardTest.cpp` | FakeTransaction 单元测试，不连接数据库，也不链接 MySQL 驱动 |
| `tests/MySqlTransactionIntegrationTest.cpp` | 新建隔离库，验证真实玩家/历史同事务与关键故障路径 |
| `CMakeLists.txt` | 注册新源码以及独立单元/集成 CTest 目标 |
| 本文 | 设计取舍、接口、实测和未验证事项 |

共 11 个文件。没有修改 SettlementService、现有 Repository 实现或 SQL 表结构；保留 main.cpp 的既有无关工作区变更。开发者原始五个事务文件另存于 Git 忽略的本地验证目录，便于与完善后的实现对照。

## 接口与生命周期

```cpp
virtual void begin() = 0;
virtual void commit() = 0;
virtual void rollback() = 0;
virtual TransactionState state() const noexcept = 0;
```

`TransactionGuard` 继续在构造时调用 begin，提供 `commit()` 和 `isCommitted() noexcept`；析构为 noexcept。连接必须比事务对象活得更久，事务对象必须比守卫活得更久。正常使用示意：

```cpp
MySqlTransaction transaction(connection);
TransactionGuard guard(transaction);
MySqlPlayerRepository players(connection);
MySqlMatchSettlementRepository history(connection);
// 同一个 connection 上执行玩家更新与成功历史插入。
guard.commit();
```

事务对象按单次使用设计；成功 begin 后不可再次 begin，结束后不可再次 commit/rollback。下一次事务创建一个新的轻量 MySqlTransaction，复用已确认健康的连接。这样不会出现旧守卫析构清理同一对象后来开启的新事务，也不需要引入事务代数或复杂所有权协议。

| 状态/路径 | 含义与处理 |
|---|---|
| Idle | 尚未成功开启。重复所有权/已有手动事务的前置检查失败不破坏原事务，仍可保持 Idle |
| Active | 该对象持有本连接的事务占用；只有此状态可以 commit/rollback |
| Committed | COMMIT 已获得驱动成功确认；即使后续连接状态恢复失败，也保留此结果 |
| RolledBack | ROLLBACK 已获得服务器成功确认；恢复失败不改写为回滚未知 |
| CommitUnknown | commit 抛出，保守视为结果未知；禁止复用连接、重试提交或自动回滚 |
| Failed | 开启/检查/回滚失败，或裸事务对象被放弃；连接废弃，不能声称回滚成功 |

正常结束后恢复原先要求的 autocommit=true，核对服务器会话状态，然后释放连接占用。若连接原本已关闭自动提交，拒绝接管，不擅自提交、回滚或恢复它；包括通过原生 SQL 关闭自动提交而驱动缓存仍为 true 的情况。

同一 MySqlConnection 同时只能有一个本实现的事务所有者，第二个管理对象或嵌套守卫会被拒绝而不影响第一对象。连接与事务/守卫均禁止拷贝及移动，不转移清理责任。事务析构时若仍 Active，表示缺少正常守卫清理，此时仅废弃并尽力关闭连接，避免脏连接被后续隐式提交；正常 RAII 回滚仍由 TransactionGuard 负责。

## 异常安全与驱动兼容

MySQL 将自动提交从 0 切至 1 会隐式提交未完成事务，因此**回滚失败后绝不尝试开启自动提交**。参考 [MySQL autocommit 规则](https://dev.mysql.com/doc/refman/8.0/en/server-system-variables.html#sysvar_autocommit)。

本轮真实故障验证发现，已安装 Connector/C++ Classic API **9.7.0** 的 `jdbc/driver/mysql_connection.cpp` 中，`rollback()` 调用底层代理但不检查布尔返回值；`setAutoCommit()` 同样不检查返回值并更新本地缓存，而 `commit()` 检查底层错误。这是必要的适配依据，不假设所有 void API 在网络错误时都会抛异常。

因此保留 begin/commit/rollback 设计，具体采用：

- COMMIT 继续调用会检查底层返回值的驱动 commit；返回后立即记录 Committed，再恢复连接状态。
- ROLLBACK 使用 RAII Statement 执行固定 SQL `ROLLBACK`，检查服务器执行结果；确认成功后才记录 RolledBack 并恢复状态。
- 自动提交切换先调用 setAutoCommit 保持驱动缓存一致，再通过独立查询 `SELECT @@SESSION.autocommit` 核对实际状态；查询失败或值不符即废弃连接，不把缓存更新当作服务器成功。
- 开启/提交/回滚/恢复失败均不会返回“健康可复用”的连接。`isUsable()` 只是本地复用许可，不是网络存活检测；失效后 getConnection 抛出异常，并尽力关闭底层连接，即使 close 本身失败也不放开复用。

当前 Connector/C++ 9.7.0 与所链接 libmysql 8.0.46 源码均默认关闭自动重连，本项目不启用它，也不调用 reconnect。试验中显式设置已弃用的 OPT_RECONNECT=false 会输出底层弃用警告，最终实现保留默认关闭行为，不额外传入该选项；升级驱动时需复核这些行为。本轮不修改依赖版本或工具链。

调用方可以用 `state()` 区分结果：**Committed + 连接不可用** 是提交确认后恢复失败，不应自动当作未提交重试；**CommitUnknown** 是结果不明确，不能声称成功或确定回滚。异常仍向显式调用方传播，不增设复杂异常层级。后续 T05 必须根据结果与连接状态制定业务响应，本轮不接入结算服务。

守卫仅在仍 Active 且未确认提交时回滚。已提交、已回滚、失败或未知状态都不会被重复结束。析构分别捕获 std::exception 和非标准异常，日志只记录固定的阶段/结果，不直接输出可能含凭据的异常文本。日志用 C stderr 输出，避免 std::cerr 开启异常标志后再次抛出；日志写入失败本身不作为数据库操作成功的证据。

## 测试设计与边界

FakeTransaction 的 **18 组**测试覆盖构造开启、提交后不回滚、作用域/提前 return/标准与非标准业务异常回滚、begin 失败、仍 Active 的提交异常、提交未知、提交确认后恢复失败、两类析构回滚异常、异常展开时保留原业务异常、重复提交、嵌套守卫拒绝、外部已结束状态及 iostream 错误状态下的安全日志。编译期另验证接口虚析构、守卫不可拷贝/移动及 noexcept 析构，不计入运行时组数。

真实 MySQL 目标 **25 组**：

| 类别 | 组数 | 内容 |
|---|---:|---|
| 新库初始化 | 1 | 执行原 schema/seed，独立观察连接使用 autocommit=true |
| 正常原子写入与连接再用 | 8 | 显式回滚、守卫提交、离开作用域、提前 return、业务异常、历史 CHECK 失败、提交/回滚后开启下一事务 |
| 状态与占用冲突 | 8 | 开启前结束、重复开启、两种结束后的重复操作、同连接第二管理对象/嵌套守卫、拒绝接管两种手动事务 |
| 关闭/放弃连接 | 5 | 开启前关闭、commit 抛出、rollback 抛出、析构回滚异常、裸 Active 对象被放弃 |
| 结果确认后恢复失败 | 3 | 提交确认、回滚确认及守卫析构回滚确认后恢复失败 |
| 合计 | **25** | 另外编译期检查 MySqlTransaction/MySqlConnection 的拷贝移动约束 |

每个业务夹具在全新隔离库创建独立玩家；两个真实 Repository 共用被测连接，独立观察连接核对玩家全部排位字段和历史九字段，检查一起提交或一起回滚。测试不调用 SettlementService，也不把基础设施合成夹具当作已通过赛季/幂等业务校验的比赛。

缺省连接关闭测试用实际本地 close 触发驱动错误，验证保守未知状态与复用拒绝；不冒充真实“服务器已提交但 ACK 丢失”的网络故障。恢复失败通过仅对被测会话设置 `completion_type=2`（RELEASE），由真实 COMMIT/ROLLBACK 成功确认后关闭连接，后续核对查询实际报错。未使用 KILL、管理员权限或服务器全局变量；没有修改开发库、预研库或账号权限。

数据库配置仍由运行时 `GL_TEST_DB_HOST/USER/PASSWORD/SCHEMA` 提供；schema 变量为安全 `gl004_test_` 前缀，附加时间与随机后缀。CREATE DATABASE 不带 IF NOT EXISTS，创建成功后才选库，不复用已有库；保留新测试库审计，不清理其他库。

## 构建、回归与证据

2026-12-09 实际环境：Windows x64、Visual Studio 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20、Connector/C++ Classic API 9.7.0、libmysql 8.0.46、真实 MySQL Server 8.0.27。复用原有 vcpkg 缓存和 `mysql::concpp-jdbc-static`，不新增依赖；Debug/Release 新源码编译命令均保留 `/utf-8`。

两种配置的配置/构建成功，完整 CTest 均为 **12/12 通过、0 失败、0 跳过**，耗时分别 152.92 / 152.72 秒。以下为程序实际报告的运行时用例组，Smoke 按一个独立驱动检查计数：

| 目标 | Debug 总数/通过/失败/跳过 | Release 总数/通过/失败/跳过 |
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
| TransactionGuardTest | 18 / 18 / 0 / 0 | 18 / 18 / 0 / 0 |
| MySqlTransactionIntegrationTest | 25 / 25 / 0 / 0 | 25 / 25 / 0 / 0 |
| 合计 | **9973 / 9973 / 0 / 0** | **9973 / 9973 / 0 / 0** |

新真实事务目标分别耗时 28.92 / 28.78 秒。真实数据库已验证两表同连接一起提交/回滚、受控约束错误不会留下玩家的单边更新、提前退出和异常的析构回滚、重复/冲突事务拒绝，以及失效连接无法通过包装或新事务继续访问。提交确认后恢复失败保留 Committed，独立观察连接可读到两表已提交；回滚确认后恢复失败保留 RolledBack，两表没有本次业务变更。正常结束后既检查驱动标志，也检查服务器 autocommit，并开启下一事务验证连接可用。

开发期首轮单元 18/18；真实库实际 24 组，21 通过、3 失败。三个失败均为 RELEASE 后驱动未抛出预期恢复错误，暴露了前述驱动底层返回值未检查的问题，而非把测试跳过或放宽为成功。补齐检查和原生 SQL 自动提交冲突用例后，独立补跑单元 18/18、集成 25/25，通过；最终移除多余弃用选项并完成上表全量回归，两种最终日志均无 OPT_RECONNECT 弃用警告。

本轮解决的主要问题为：编译类名拼写；重复事务操作及连接占用冲突；驱动静默失败可能导致错误恢复/复用（P1）；提交确认后的恢复失败与提交未知混淆（P1）；析构错误日志和移动清理责任风险。没有本次范围内未解决的 P0/P1/P2 缺陷；范围外与未实测能力见下节。

本地 `out/gl006-t03-validation/`（Git 忽略）保留原始五个事务文件、受保护文件哈希、两种构建日志、完整 CTest/JUnit、逐目标 results.json、首轮失败和补跑证据。测试凭据、真实连接入口、个人路径、编译/IDE/依赖缓存及这些原始日志不进入提交。

新目标分别标记 `unit;no_database;transaction` 与 `integration;mysql;transaction`；单元超时 10 秒，集成超时 180 秒，与既有数据库目标共用 `gl004_mysql` 资源锁并串行执行。测试使用显式检查和非零退出码，不受 Release 的 NDEBUG 影响。缺少环境变量时集成目标退出 77，实际数据库组数为 0，必须检查 CTest 跳过情况。

在已配置 vcpkg 的 VS x64 Native Tools 环境中，从项目根目录复现；GL_TEST_DB_* 仅通过当前进程环境提供，不写入源码或命令行参数：

```powershell
$report = Join-Path $PWD 'out/gl006-t03-validation'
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

仅运行守卫单元测试可用 `ctest --test-dir out/build/x64-debug -R '^TransactionGuardTest$' --verbose`；真实事务测试使用 `-R '^MySqlTransactionIntegrationTest$'`，全部无数据库回归用 `-LE integration`。完整组数取自 verbose 日志，JUnit 用于核对目标结果/失败/跳过，其 stdout 可能被截断。

## 未验证事项与后续使用约定

连接只允许单一执行上下文使用；本地占用标记不是跨线程互斥锁，不支持并发共享一个连接。所有业务 Repository 必须通过同一个包装访问本次事务的连接；不得缓存底层引用后绕过失效检查、手工重连、执行 DDL/START TRANSACTION 或在守卫内自行改变事务边界。本实现不拦截任意原生 SQL 引发的隐式提交，也不提供嵌套事务/保存点语义。

未实现 T04 行锁、T05 幂等与事务整合、连接池或分布式事务。未验证真实 ACK 丢失、网络分区、服务器崩溃/断电恢复、压力吞吐、长时间泄漏检测、Linux 或其他 MySQL/Connector 版本。连接关闭和受控会话释放测试不等于完整故障模型或生产可靠性证明。已经确认提交后的网络/响应问题由后续业务处理，不自动安全重试。
