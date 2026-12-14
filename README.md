# GameLeaderboard

C++20 游戏排位与排行榜后端实践项目，采用模块化单体。MySQL 保存权威状态，Transactional Outbox 驱动 Redis 排名派生投影；通过真实存储实验验证有限故障模型下的重试与恢复边界。

## 当前进度

- 已实现：积分/段位、胜率和赛季继承纯函数，45 位排行编码及 UID 规则。
- 已实现：玩家、赛季、结算历史 Repository；参数化 SQL、RAII 事务、加锁当前读、幂等重放与冲突识别。
- 已实测：隔离 MySQL 库中的原子提交/回滚、有限并发重试/冲突、RR 间隙锁复现与结算专用 RC 修复。
- GL-006、GL-007 已正式交付并合并；GL-007 PR #14 的合并基线为 `1bdfe99`，002/003/004 开发库迁移由开发者完成，阶段报告保留当时记录。
- GL-008 T01 第一阶段已完成 HTTP/JSON 接入及独立 `/health` 闭环，等待评审；尚未完成后续业务接口契约或进入 T02。
- 已实现：同事务玩家/历史/Outbox 三写、Lua 严格增版、At-least-once 消费、Worker 独占连接、通知与轮询、分级指数退避、Pending/Completed/Failed 及安全诊断。
- 尚未实现：业务 HTTP API、Top1000/个人排名/分页查询、LeaderboardCache、C++ 内存快照、多级缓存完整读取链路、系统性能压测、生产自动重建及完整赛季归档协调；未引入 Kafka、连接池或分布式事务。

结算请求 → MySQL 三写原子提交 → 通知/轮询 → 单 Worker → Redis Lua 比较版本并更新 ZSET/Hash → MySQL 完成确认。Redis 先成功而确认失败时，重投可由 Lua 忽略再确认；双 Key 丢失需要协调重建，不能仅靠 Pending 恢复全部 Completed 数据。

GL-007 最终 Windows x64 Debug/Release 均为 **22/22 CTest、10220/10220 检查/用例组通过，失败/跳过 0**；完整构建分别 40.66s/47.67s，CTest 分别 412.89s/399.09s。逐目标计数和已知限制见 [交付报告](docs/24-gl007-delivery-report.md)。GL-006 历史验收为每配置 **14/14 CTest、10025/10025 检查/用例组通过**，见 [历史报告](docs/15-gl006-delivery-report.md)；阶段口径不与最终回归相加。T07 的 44 条原始状态快照已归档保护。有限实验不代表生产级无死锁、吞吐/时效达标、真实网络 ACK 丢失或进程崩溃恢复通过。

## 构建与测试

环境准备、vcpkg manifest 与本机缓存配置见 [开发环境文档](docs/03-development-environment.md)。项目最低 CMake 3.24，当前实测 VS 2026 x64、C++20、MySQL Connector/C++ Classic API 9.7.0 和 hiredis 1.3.0；不是 X DevAPI。Linux presets 是可移植配置入口，本阶段没有验证 Linux/x86。

在配置完成的 VS x64 Native Tools 终端中：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4
ctest --test-dir out/build/x64-debug --verbose --no-tests=error
```

Release 对应 x64-release。MySQL 测试从 GL_TEST_DB_HOST、GL_TEST_DB_USER、GL_TEST_DB_PASSWORD、GL_TEST_DB_SCHEMA 读取配置；schema 变量必须是安全 gl004_test_ 前缀，由测试创建全新隔离库。Redis 使用 GL_TEST_REDIS_HOST/PORT，可选 GL_TEST_REDIS_USER/PASSWORD，以及唯一测试 Key。不要提交凭据或使用开发/预研库；缺配置可能跳过，不能只凭 CTest 退出 0 声称全量通过。仅运行无外部存储目标可加 `-LE integration`，该结果不能代替全量验收。

跨存储证据默认保存于各构建目录的 validation/cross-storage-evidence.jsonl，可用 CMake FILEPATH `GL_CROSS_STORAGE_EVIDENCE_FILE` 为每次运行指定独立位置；复跑前先归档历史证据。生产组装是 [Worker 工厂及四 Repository 同连接示例](docs/24-gl007-delivery-report.md)，main.cpp 仍为开发者练习入口，没有被替换成常驻服务。

## 最小 HTTP 服务

新增独立 `GameLeaderboardHttp` target，使用 cpp-httplib 0.51.0 与 nlohmann-json 3.12.0#2，仅提供 GET `/health`，默认监听 `127.0.0.1:8080`，返回 HTTP 200 和 `{"status":"ok"}`。不连接 MySQL/Redis，health 表示进程存活而非存储就绪；控制台按 Enter 正常停止，启动时保持 stdin 打开。

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboardHttp HttpHealthTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^HttpHealthTest$' --verbose --no-tests=error
./out/build/x64-debug/GameLeaderboardHttp.exe
```

GL-008 本轮仅 Debug 增量验证：新增 CTest **1/1 目标、7/7 组通过**，另用独立 .NET HTTP 客户端完成默认端口实际进程验证 **1/1**；失败/跳过均 0。未运行 Release 或 GL-008 全量验收，未实现业务 HTTP 接口；配置、耗时及关闭边界见 [T01 第一阶段报告](docs/25-gl008-t01-http-json-integration.md)。

## 文档索引

| 主题 | 入口 |
|---|---|
| 需求与架构 | [SRS](docs/01-requirements.md) · [技术预研](docs/02-technical-research.md) · [ADR-001](docs/adr/ADR-001-rank-leaderboard-boundaries.md) |
| GL-006 交付与证据 | [最终报告](docs/15-gl006-delivery-report.md) · [T01](docs/09-gl006-t01-schema-upgrade.md) · [T02](docs/10-gl006-t02-settlement-repository.md) · [T03](docs/11-gl006-t03-transaction-management.md) · [T04](docs/12-gl006-t04-locking-reads.md) · [T05](docs/13-gl006-t05-settlement-service.md) · [T06](docs/14-gl006-t06-reliability-validation.md) |
| GL-007 交付与回归 | [最终交付准备](docs/24-gl007-delivery-report.md) · [T01](docs/16-gl007-t01-redis-integration.md) · [T02](docs/17-gl007-t02-redis-connection.md) · [T03](docs/18-gl007-t03-redis-leaderboard-repository.md) · [T04](docs/19-gl007-t04-outbox-repository.md) · [T05](docs/20-gl007-t05-settlement-outbox.md) · [时长补充](docs/21-gl007-t05-duration-boundaries.md) · [T06](docs/22-gl007-t06-outbox-worker.md) · [T07](docs/23-gl007-t07-reliability-validation.md) |
| GL-008 HTTP 接入 | [T01 第一阶段：依赖与 health](docs/25-gl008-t01-http-json-integration.md) |
| 核心源码复习 | [TransactionGuard / SettlementService / OutboxWorker 阅读索引](docs/engineering/README.md)；LeaderboardCache 尚未实现 |
| 工程实践 | [RAII 与事务守卫](docs/engineering/01-raii-transaction-guard.md) · [MySQL 并发控制](docs/engineering/02-mysql-concurrency-control.md) · [幂等结算](docs/engineering/03-idempotent-settlement.md) · [Redis 投影一致性](docs/engineering/04-redis-projection-consistency.md) |
