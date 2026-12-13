# GameLeaderboard

C++20 游戏排位与排行榜后端实践项目。目前实现排位计算、MySQL 事务结算及 Outbox/Redis 投影基础设施；完整恢复协调和榜单查询等后续能力尚未接入。

## 当前进度

- 已实现：积分/段位、胜率和赛季继承纯函数，45 位排行编码及 UID 规则。
- 已实现：玩家、赛季、结算历史 Repository；参数化 SQL、RAII 事务、加锁当前读、幂等重放与冲突识别。
- 已实测：隔离 MySQL 库中的原子提交/回滚、有限并发重试/冲突、RR 间隙锁复现与结算专用 RC 修复。
- GL-006 已合并；GL-007 T01～T06 已验收。T07 真实跨存储实验已完成，**等待独立评审，未标记验收**，T08 未开始。
- 提供 Worker 独占连接的工厂组装、服务/任务分级退避和 Failed 保留；主程序本地练习入口没有被自动改成服务启动器。未来计划包括恢复协调、榜单查询和完整赛季归档；未引入 Kafka、连接池或分布式事务。

GL-006 验收时 Windows x64 Debug/Release 均为 **14/14 CTest、10025/10025 组用例通过，失败/跳过 0**，详见 [历史交付报告](docs/15-gl006-delivery-report.md)。Worker 设计见 [T06 报告](docs/22-gl007-t06-outbox-worker.md)；开发库 004 已由开发者迁移，T07 新增 Debug **1/1 CTest、14/14 组通过**及 Key 丢失恢复边界见 [T07 报告](docs/23-gl007-t07-reliability-validation.md)。未执行 T08 双配置全量回归。有限测试不代表生产级无死锁、吞吐达标、真实网络故障或崩溃恢复通过。

## 构建与测试

环境准备、vcpkg manifest 与本机缓存配置见 [开发环境文档](docs/03-development-environment.md)。项目最低 CMake 3.24，当前实测 VS 2026 x64、C++20、MySQL Connector/C++ Classic API 9.7.0；不是 X DevAPI。

在配置完成的 VS x64 Native Tools 终端中：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4
ctest --test-dir out/build/x64-debug --verbose --no-tests=error
```

Release 对应 x64-release。数据库集成测试从 GL_TEST_DB_HOST、GL_TEST_DB_USER、GL_TEST_DB_PASSWORD、GL_TEST_DB_SCHEMA 读取配置；schema 变量必须是安全 gl004_test_ 前缀，由测试创建全新隔离库。不要提交凭据，不要将开发/预研库作为测试目标。缺配置可能跳过，不能只凭 CTest 退出 0 声称全量通过；仅运行无数据库目标可加 `-LE integration`。

## 文档索引

| 主题 | 入口 |
|---|---|
| 需求与架构 | [SRS](docs/01-requirements.md) · [技术预研](docs/02-technical-research.md) · [ADR-001](docs/adr/ADR-001-rank-leaderboard-boundaries.md) |
| GL-006 交付与证据 | [最终报告](docs/15-gl006-delivery-report.md) · [T01](docs/09-gl006-t01-schema-upgrade.md) · [T02](docs/10-gl006-t02-settlement-repository.md) · [T03](docs/11-gl006-t03-transaction-management.md) · [T04](docs/12-gl006-t04-locking-reads.md) · [T05](docs/13-gl006-t05-settlement-service.md) · [T06](docs/14-gl006-t06-reliability-validation.md) |
| 工程实践 | [RAII 与事务守卫](docs/engineering/01-raii-transaction-guard.md) · [MySQL 并发控制](docs/engineering/02-mysql-concurrency-control.md) · [幂等结算](docs/engineering/03-idempotent-settlement.md) |
