# GL-005：赛季数据访问模块开发报告

日期：2026-12-05；分支：feature/GL-005-settlement-service；关联 Issue #9。本轮只增加赛季数据访问基础设施和构造依赖注入，没有实现赛季合法性校验或 GL-006 功能。

## 阅读依据与边界

已阅读 SRS V1.3、sql/schema.sql、现有玩家 Repository、MySqlConnection 和开发者当前 SettlementService。工作区未找到 ADR-001，本轮通过 GitHub 连接器读取了 [开发分支的 ADR-001](https://github.com/Kaede-f/GameLeaderboard/blob/feature/GL-005-settlement-service/docs/adr/ADR-001-rank-leaderboard-boundaries.md)，没有 pull、合并或复制覆盖本地文档。

遵循模块化单体边界：Repository 负责 MySQL 数据访问，结算服务负责业务决策。只为未来校验提供赛季元数据，不将赛季状态、时间范围或接收结算的策略埋入 SQL 查询。

开发前保存 settle() 的字节快照，完成后逐字节比较一致。SettlementRequest、SettlementResponse、main.cpp、MySqlConnection、MySqlPlayerRepository、schema.sql、seed.sql 也与本轮开始时相同。没有保存或替换开发者的其他代码，没有执行 commit、push 或 PR 合并。

## 文件清单

| 文件 | 变化及职责 |
| --- | --- |
| src/model/Season.h | 新增；SeasonStatus 强类型枚举及 Season 值对象 |
| src/repository/ISeasonRepository.h | 新增；纯抽象赛季查询接口及返回/错误约定 |
| src/repository/MySqlSeasonRepository.h/.cpp | 新增；复用 MySqlConnection 的参数化只读查询、字段映射及状态值检查 |
| src/service/SettlementService.h | 在原 IPlayerRepository 引用之外增加 ISeasonRepository 引用及构造参数 |
| src/service/SettlementService.cpp | 仅更新构造函数和成员初始化；settle() 保持原始字节 |
| CMakeLists.txt | 编译新增 Repository 及当前 SettlementService，注册独立赛季集成目标 |
| tests/MySqlSeasonRepositoryIntegrationTest.cpp | 新增；真实 MySQL 查询、异常数据及数据库异常测试，附构造签名编译检查 |
| docs/07-gl005-season-repository.md | 本报告及后续接入说明 |

上表中 SettlementService 与请求/响应文件本来由开发者创建，本轮未替代其实现；请求/响应模型没有修改。其他旧测试没有改动。

## 模型与接口

```cpp
enum class SeasonStatus : int { Active = 0, Settling = 1, Archived = 2 };

struct Season {
    int seasonId;
    std::int64_t startTime;
    std::int64_t endTime;
    SeasonStatus status;
};

virtual std::optional<Season> getSeason(int seasonId) = 0;

SettlementService(IPlayerRepository& repository,
                  ISeasonRepository& seasonRepository);
```

映射对应 seasons 的 season_id、start_time、end_time、status。时间为 BIGINT 对应的 int64_t Unix 秒数，使用 getInt64，避免 2038 或更大整数截断。枚举编号与数据库 0/1/2 一致，不引入默认 Invalid 状态。

| 查询结果 | 行为 |
| --- | --- |
| 主键存在，状态 0/1/2 | 返回 Season；Active、Settling、Archived 均可被读取 |
| 主键不存在，包括非正数键 | 返回 std::nullopt；查询不把不存在当作数据库错误 |
| 数据库记录的状态编号非法 | 抛 std::runtime_error，诊断包含 seasonId 和原始 status；不静默转枚举、不返回 nullopt |
| 驱动或 SQL 失败 | 原 sql::SQLException 向外传播，保留错误号与 SQLSTATE |

Repository 只执行 SELECT，WHERE 中仅绑定 season_id，不根据当前时间或状态过滤记录。不主动创建赛季、修改状态、加锁或启动事务，也不把查询结果作为结算准入结论。

调用方式（config 来自调用方运行时配置，示例不含凭据）：

```cpp
MySqlConnection db(config.host, config.user, config.password, config.schema);
MySqlPlayerRepository players(db);
MySqlSeasonRepository seasons(db);
SettlementService service(players, seasons);

auto season = seasons.getSeason(seasonId);
```

连接必须比两个 Repository 活得更久，Repository 必须比 SettlementService 活得更久。服务保留原 repository_，新增 seasonRepository_；当前 settle() 还没有调用新依赖，构造函数没有隐式查询。

## 设计决策与重点阅读

1. ISeasonRepository 不依赖 MySQL 头文件，服务可以注入替身；具体实现保持现有 MySqlConnection 引用模式，不新增连接池或跨模块网络边界。
2. 查询固定列名并使用 PreparedStatement::setInt 绑定主键。PreparedStatement、ResultSet 由 unique_ptr 管理，结果集先于语句释放，异常展开同样释放资源。
3. 持久化状态通过显式 switch 映射，只接受 0/1/2。数据库 CHECK 是写入保护，读取端仍防御异常或旧数据。重点阅读 MySqlSeasonRepository.cpp 的 getSeason 及 switch。
4. 不存在、非法数据、数据库失败是三种不同结果，不能都转成 nullopt。后续业务应分别处理；重点阅读 ISeasonRepository.h 的契约。
5. 不增加旧单参构造重载；调用方显式传入玩家和赛季 Repository。重点阅读 SettlementService.h/.cpp 的构造函数与成员声明，原 settle() 不受替换。

## 测试隔离与故障数据

使用现有 GL_TEST_DB_HOST / USER / PASSWORD / SCHEMA 环境变量和已有账户权限，沿用 gl004_test_ 前缀规则，避免为了新模块扩大测试账号授权。每次以时间戳和随机后缀创建全新库，CREATE 不带 IF NOT EXISTS；命名不安全或重名时失败，不进入已有库。

每个赛季测试运行使用两个新库：标准库按现有 schema.sql 和 seed.sql 初始化；异常 fixture 库最初为空，用来验证缺表 SQL 错误，之后只在该新库创建一张专门容纳非法状态的测试表。没有 ALTER 或关闭标准表约束，没有修改 sql/schema.sql 或开发/预研库。

非法状态覆盖 -1、3、-128、127。异常 fixture 每次恢复为合法值，标准库前后快照保持不变。数据库异常覆盖真实缺表错误 1146/42S02、错误后恢复查询和已关闭连接异常；不是仅捕获任意异常就算通过。测试库保留供审计，确切名字仅存放在被忽略的本地验证记录。

新目标标签为 integration;mysql;season，和原 MySQL 目标使用相同测试资源锁、串行策略及 120 秒超时。环境缺失退出 77，表示跳过；本次有完整环境，实际回归没有跳过。附加命令行探测已确认缺少环境退出 77、指定开发库名称在连接前退出 1，这些探测不计入下表的 22 项。

## 实际构建与回归结果

环境：Windows x64、VS Community 2026 18.10.2、MSVC 14.51.36231、CMake 4.3.1-msvc1、Ninja、MySQL Community Server 8.0.27、Connector/C++ Classic API 9.7.0、x64-windows-static-md。新增 Repository 和 SettlementService 的实际编译命令确认 C++20、/utf-8、Debug /MDd、Release /MD。

| 目标/检查 | Debug | Release |
| --- | --- | --- |
| 配置及编译链接 | 通过 | 通过 |
| 新赛季 Repository | 22/22 | 22/22 |
| 原玩家 Repository | 122/122 | 122/122 |
| RankCalculator | 147/147 | 147/147 |
| RankingEncoder | 9,387/9,387 | 9,387/9,387 |
| 原测试库名称保护 | 17/17 | 17/17 |
| Connector Smoke | 1/1 | 1/1 |
| 全部 CTest 目标 | 6/6 | 6/6 |
| 最终失败 / 跳过 | 0 / 0 | 0 / 0 |

22 项包含 2 项初始化/fixture 设置、6 项正常状态/大整数读取、5 项缺失键、1 项返回值独立性、4 项非法状态、3 项数据库错误/恢复、1 项快照完整性。新增数据库目标耗时约 5.52 秒、5.43 秒。强类型枚举编号及双依赖构造签名另有 static_assert 编译检查，不计作运行案例。

在就绪的 VS 开发命令行中重跑：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4
ctest --test-dir out/build/x64-debug --verbose --output-on-failure --no-tests=error

cmake --preset x64-release
cmake --build out/build/x64-release --parallel 4
ctest --test-dir out/build/x64-release --verbose --output-on-failure --no-tests=error
```

只跑新目标可用 -R MySqlSeasonRepositoryIntegrationTest 或 -L season；不连接数据库用 -LE integration。运行集成测试前须将已有测试环境变量传入当前进程，避免已打开终端/IDE 使用旧环境；不得将缺环境的跳过视为验收通过。

原始证据在 out/gl005-season-validation：两种配置的 build.log、ctest.log、JUnit XML、results.json、protected-before/after.json、settle-before.bin、isolation-guard-probes.json；这些属于本地验证产物，不进入仓库。

## 留给开发者的后续接口与未验证事项

后续可在 settle() 中调用 seasonRepository_.getSeason(request.seasonId)，使用 seasonId、startTime、endTime、status 决定业务响应。需要区分无记录、异常状态和数据库错误；Active/Settling/Archived 的准入、开赛时间与赛季边界、跨赛季尾部时间规则均由开发者按已确认契约实现，本轮未新增这些判断。

本次没有验证或宣称完成 SettlementService 的完整业务行为，也未实现 GL-006 的事务、幂等、并发控制、锁、重试或响应重放。没有 Linux 构建、服务器重启/断电、压力测试或内存泄漏工具检测；没有重新执行 IDE 交互调试。所列通过仅对应本轮真实执行的编译和测试。
