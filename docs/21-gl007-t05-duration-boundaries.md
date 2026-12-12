# GL-007-T05 补充：赛季与比赛时长边界

日期：2026-12-12；基线 `6e98584`；分支 `feature/GL-007-redis-projection`；关联 [Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)、[SRS V1.6](01-requirements.md)、[T05 原阶段记录](20-gl007-t05-settlement-outbox.md)。

## 决策与影响

开发者已评审确认：赛季通常三个月，最大 364 天（31449600 秒）；新比赛最长 24 小时（86400 秒），二者均持续时间严格为正。比赛按 `[season.startTime,season.endTime)` 的开始时间归属，允许在赛季结束后完成；排名时间仍用可信比赛结束时间，接收延迟不计入持续时间。

最长赛季末秒开赛，加 24 小时后结束，相对时间为 `31449600-1+86400=31535999`。因此保留 `[0,31536000]`、10+10+25 位布局、胜率及 UID 协议，不截断、不重置时间、不改用接收时间。Q-03 的编码越界子项已解决；认证、时钟偏差、未来时间等可信校验细则仍未确认。旧异常状态并不因此自动兼容或修复。

生产 C++ 常量集中在 `src/common/TimeRules.h`，并有 `364天+24小时=365天` 静态断言。RankingEncoder 仅改为引用同值常量，位运算协议未变。SQL 使用版本化字面值，隔离测试以明确边界核对 SQL/C++ 一致性。

## 校验入口与执行顺序

- 新赛季写入由 seasons CHECK 保证持续时间 (0,364天]；MySqlSeasonRepository 读取也拒绝非法存量时间，异常向上层传播。模型/接口记录契约；未来创建模块应复用 `TimeRules::validSeasonPeriod`，本轮没有创建该模块。
- SettlementService 保留既有基础参数检查和 Idle 前提。事务中先锁玩家、读历史，命中时先重放/判断冲突；只有无历史的新请求才判断比赛是否超过 24 小时，超出返回 InvalidRequest。非法新请求不写玩家、历史或 Outbox。
- 新结算对赛季时间段再次校验，防止其他 Repository 实现返回非法状态，按 DatabaseError 完整回滚。赛季开始相等可开赛、赛季结束相等拒绝；归属/积分计算/行锁/事务/异常日志和 Outbox 三写入机制保持。
- 先检查正数和 `end>start` 再相减，不采用可能溢出的 `start+limit`。计算排名相对时间前检查 optional 和达成时间下界，避免包括 INT64_MIN 的异常旧值在相减时溢出；保留范围和非法编码结果检查，窄化仅发生在范围校验之后。

不对 match_settlements 增加 24 小时 CHECK：该表包含已成功的不可变旧历史，新上限不应拒绝这些记录或破坏重放。本轮通过真实隔离库中的旧长比赛历史验证一致载荷 Success、不同载荷 RequestConflict、没有新 Outbox；原有基础非法参数语义不变。新历史必须经结算业务入口，不能绕过 Service 用直接 SQL 代替业务验证。

## 003 数据库迁移

全新初始化的 schema.sql 增加 `chk_seasons_duration`，seasons 共五项 CHECK，原三表共 17 项，含 Outbox 时共 26 项。独立脚本 `sql/migrations/003-season-duration.sql` 仅添加该 CHECK：

```sql
CAST(end_time AS DECIMAL(20,0)) - CAST(start_time AS DECIMAL(20,0)) BETWEEN 1 AND 31449600
```

DECIMAL 差值避免 BIGINT 极值相减/加法溢出。保留原有开始/结束正序约束。脚本先 SELECT 报告不兼容赛季，再执行单次原子、强制验证的 COPY ALTER；若有超长赛季，ALTER 失败且原定义与数据保留。不静默截断日期、不删除或回填历史，不修改账号权限；重复执行因重复 CHECK 失败。DDL 隐式提交，外层事务不能撤销成功。

**开发者待执行，当前未访问开发库。** 002 已由开发者确认完成，本轮不重复执行实际库的 001/002。操作顺序：

1. 审查/备份目标库并停止赛季写入，确认 MySQL 8.0.16+、InnoDB。显式选择自己的 schema，不使用 --force。
2. 先运行脚本中的 SELECT，检查正数、顺序和持续时间；本轮只静态核查仓库 seed/夹具及隔离库，不能代替真实开发数据预检。若返回任何行，停止并由开发者按业务评审确定处理方案，不直接修正/删除日期。
3. 预检无不兼容数据后手动 SOURCE 003；核对 SHOW CREATE TABLE、CHECK 为 ENFORCED 及行数/数据不变。无需重跑初始化或旧迁移。已有成功历史原样保留。

```text
mysql --database=YOUR_SELECTED_SCHEMA --user=YOUR_USER --password
mysql> SELECT season_id,start_time,end_time FROM seasons WHERE start_time<=0 OR end_time<=start_time OR CAST(end_time AS DECIMAL(20,0))-CAST(start_time AS DECIMAL(20,0))>31449600;
mysql> SOURCE sql/migrations/003-season-duration.sql;
mysql> SHOW CREATE TABLE seasons;
```

脚本的 SELECT 是诊断，真正的竞态保护是随后验证全部行的 ALTER；即使预检与 ALTER 间数据改变，也不能绕过约束。旧长赛季会阻塞迁移，这属于需要人工评审的兼容性，不将其称为自动兼容。

## 测试设计与工程调整

新增 SeasonDurationMigrationIntegrationTest，在独立安全前缀新库验证初始化、364 天/超限/零/负、近 INT64_MAX、跨符号极值、兼容迁移保留三表和旧长比赛历史、重复迁移失败、不兼容迁移原子失败。赛季 Repository 的独立无 CHECK 错误夹具新增四类异常时间读取测试，不关闭正式表约束。

结算测试保留原覆盖，新增最大赛季末秒开赛加 24 小时、超一天、开始等于结束边界、延迟到达、旧长历史重放/冲突及 INT64_MIN 旧达成时间安全拒绝。原 T05 用超长新比赛验证编码边界的案例，改用合成保留时间和独立编码器测试；真实库还验证合法时长请求遇到异常持久化达成时间时三写入完整回滚。既有 0/365 天编码器边界断言保留。

原三表 CHECK 数量从 16 调整为 17，不删断言。GL-006 的隔离迁移回归在合成旧库完成 001 后接 003，再与当前初始化定义严格比较；并未重复操作已升级的开发库。其余不受影响的测试不运行。

## 实施与交付边界

### 实际验证结果

环境为 Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20 `/utf-8`、Connector/C++ Classic API 9.7.0、真实 MySQL 8.0.27。Debug 主程序及八个受影响目标增量构建一次成功，耗时 **19.05 秒**。

| CTest 目标 | 实际检查/用例数 | 通过 | 失败 | 跳过 |
|---|---:|---:|---:|---:|
| RankingEncoderTest | 9387 | 9387 | 0 | 0 |
| SeasonDurationMigrationIntegrationTest | 13 | 13 | 0 | 0 |
| MySqlPlayerRepositoryIntegrationTest | 123 | 123 | 0 | 0 |
| MySqlSeasonRepositoryIntegrationTest | 26 | 26 | 0 | 0 |
| SettlementServiceTest | 144 | 144 | 0 | 0 |
| SettlementServiceMySqlIntegrationTest | 50 | 50 | 0 | 0 |
| MatchSettlementsMigrationIntegrationTest | 51 | 51 | 0 | 0 |
| SettlementReliabilityMySqlTest | 10 | 10 | 0 | 0 |
| **合计** | **9804** | **9804** | **0** | **0** |

8/8 目标一次执行通过，JUnit 核对无失败/跳过，CTest wall time **182.17 秒**。三项结算测试合计 204 项（原 T05 为 190 项）；原编码器断言和旧迁移数据/结构比较均保留。新迁移测试捕获不兼容数据的 3819，并核对 ALTER 失败后旧结构与全部三表数据不变；重复迁移捕获 3822。预期错误不计失败。

测试继续使用 GL_TEST_DB_* 进程环境和新建安全 gl004_test_ 前缀的数据库，保留供审计，未选择任何现有开发/预研 schema。原始日志、JUnit、计时在被忽略的 `out/gl007-t05-duration-validation/`，不提交凭据、真实连接入口或机器路径。没有重跑成功目标或扩展到全量/Release。

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard RankingEncoderTest SeasonDurationMigrationIntegrationTest MySqlPlayerRepositoryIntegrationTest MySqlSeasonRepositoryIntegrationTest SettlementServiceTest SettlementServiceMySqlIntegrationTest MatchSettlementsMigrationIntegrationTest SettlementReliabilityMySqlTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^(RankingEncoderTest|SeasonDurationMigrationIntegrationTest|MySqlPlayerRepositoryIntegrationTest|MySqlSeasonRepositoryIntegrationTest|SettlementServiceTest|SettlementServiceMySqlIntegrationTest|MatchSettlementsMigrationIntegrationTest|SettlementReliabilityMySqlTest)$' --verbose --no-tests=error
```

新增/修改范围为 TimeRules、Season/SettlementRequest 契约、赛季读取、Service 时长及安全计算、RankingEncoder 常量引用、schema/003、CMake、受影响测试、SRS/技术报告/数据库文档及 T05 补充记录。main.cpp 原有本地练习不修改、不提交。

仅 Debug 增量构建和新增/直接受影响测试，不执行 Release、全量回归、Redis 或 T06 功能。没有测试生产网络故障/崩溃恢复、备份恢复、完整可信时间认证或生产吞吐；没有实现后台投影、Kafka、连接池、赛季管理或缓存重建。开发库 003 迁移与实际数据兼容性仍待开发者完成。
