# 从手动事务到 RAII：本项目的事务守卫演进

本文对应 GL-006 最终实现，关键代码位于 [ITransaction](../../src/repository/ITransaction.h)、[MySqlTransaction](../../src/repository/MySqlTransaction.cpp)、[TransactionGuard](../../src/repository/TransactionGuard.cpp) 和 [MySqlConnection](../../src/repository/MySqlConnection.cpp)。最终全量数据见 [GL-006 交付报告](../15-gl006-delivery-report.md)。

## 先理解开发者解决的具体问题

结算要依次更新玩家、插入历史。若第二条 SQL 失败，第一条不能单独留下；即使函数提前 return 或抛异常，也必须结束事务并释放锁。Repository 只负责 SQL，不能各自 commit，否则同一场比赛无法形成原子操作。

学习阶段可以先写成下面的形状；**这是解释演进的示例，不是当前生产代码**：

```cpp
transaction.begin();
updatePlayer();
insertHistory();
transaction.commit();
```

问题出在 updatePlayer/insertHistory 的异常和中间 return：控制流可能根本走不到 commit，也没有统一回滚。给每个 return 补 rollback 容易遗漏；给外层加 catch 仍需考虑 rollback 本身失败。

| 阶段 | 本项目的实际演进 |
|---|---|
| 手动调用的学习模型 | 理解 begin/commit/rollback 与同连接原子操作，尚不能自动清理 |
| 开发者的初始 RAII 实现 | 构造调用 begin；commit 后设置 committed_；析构在未提交时回滚并捕获异常；已禁止拷贝 |
| T03 完善 | 单次事务状态、连接占用与失效、显式禁止移动；区分提交未知和提交确认后恢复失败；析构日志不能再次抛异常 |
| T06 最终实现 | 可选的事务隔离请求；Service 选择 RC，结束后恢复原会话级别；默认事务行为仍保留 |

原始 RAII 思路由开发者亲自实现；后续不是用复杂框架替换它，而是补齐“失败发生在哪一步、还能否清理和复用”的边界。

## 守卫拥有清理责任，不拥有连接

当前守卫构造的核心仍是：

```cpp
TransactionGuard::TransactionGuard(ITransaction& transaction,
                                   TransactionIsolation isolation)
    : transaction_(transaction)
{
    transaction_.begin(isolation);
}
```

守卫保存引用，不创建连接。生命周期必须为：连接先存在并最后销毁，事务对象比守卫活得更久。构造 begin 失败时，守卫没有构造完成，其析构不会运行；MySqlTransaction 因而必须自行处理部分开启失败，不能依赖一个尚不存在的守卫。

Service 自己创建守卫，调用方不要再包一层守卫或提前 begin。实际接线方式如下，连接变量来自调用方配置：

```cpp
MySqlConnection connection(host, user, password, schema);
MySqlPlayerRepository players(connection);
MySqlSeasonRepository seasons(connection);
MySqlMatchSettlementRepository history(connection);
SettlementService service(players, seasons, history);
MySqlTransaction transaction(connection);
auto response = service.settle(request, transaction);
```

三个 Repository 与事务必须共用这一个连接；并发调用分别拥有独立连接。Service 先拒绝非 Idle 事务，避免把旧对象留下的 Committed 当成本次调用成功。

## 为什么只有 committed_ 还不够

最初的布尔标志可以区分“调用 commit 返回了”和“还没提交”，却表达不了下面两个不同事实：

1. COMMIT 抛错，调用方不能确认服务器是否已经提交。
2. COMMIT 已确认成功，但恢复自动提交或隔离级别时失败。

最终 commit 先记录确认结果，再恢复连接；守卫捕获异常时保留这一结果：

```cpp
try {
    transaction_.commit();
    committed_ = true;
} catch (...) {
    committed_ = transaction_.state() == TransactionState::Committed;
    throw;
}
```

| TransactionState | 本项目中的含义 | 清理/连接策略 |
|---|---|---|
| Idle | 尚未成功开启 | 可尝试 begin；前置占用冲突不结束别人的事务 |
| Active | 当前对象持有事务 | 可 commit/rollback，守卫退出时负责回滚 |
| Committed | COMMIT 已确认 | 不再回滚；恢复失败仍是已提交，但连接废弃 |
| RolledBack | ROLLBACK 已确认 | 不重复回滚；恢复失败时连接仍不能复用 |
| CommitUnknown | 提交结果不明确 | 不宣称成功或确定回滚，不在旧连接重试提交 |
| Failed | 开启、回滚失败或裸事务被放弃 | 废弃连接，不宣称清理已成功 |

同一 MySqlTransaction 是单次使用对象。下一次事务创建新对象，健康连接可以复用。这样不需要让旧守卫识别“同一事务对象后来又开启的另一次事务”。

## 析构为什么必须 noexcept

当前析构只在仍 Active、且没有确认提交时回滚。下面是对实际实现的等价缩写，省略了标准/非标准异常的两条固定日志：

```cpp
TransactionGuard::~TransactionGuard() noexcept
{
    if (!committed_ && transaction_.state() == TransactionState::Active) {
        try { transaction_.rollback(); }
        catch (...) { /* 固定 C stderr 诊断；不能让异常逃出 */ }
    }
}
```

业务异常可能正在展开栈；此时再让回滚异常逃出，会终止程序。noexcept 不是“保证回滚成功”，而是“不通过析构向外传播失败”。失败仍必须体现在事务状态、连接失效标记和日志中。

项目使用固定 C stderr 诊断，避免 std::cerr 启用异常标志后再次抛出。TransactionGuardTest 实际覆盖标准与非标准回滚异常、业务异常展开、坏 iostream 状态；不依赖 assert，因此 Release 同样执行检查。

守卫、MySqlTransaction 和连接包装均禁止拷贝/移动。守卫复制会让两个对象承担同一事务的清理；移动连接包装还可能使 Repository/事务保存的引用失效。这里选择显式禁止，而不是实现没有当前需求的所有权转移协议。

## 连接恢复不是 finally 中无条件执行

MySQL 将 autocommit 从 0 改成 1 可能隐式提交尚未结束的事务。因此 rollback 失败后不能“为了恢复环境”盲目 setAutoCommit(true)。本项目的顺序是：

1. 确认 COMMIT 或 ROLLBACK 成功，记录 Committed/RolledBack。
2. 恢复自动提交并核对服务器会话值。
3. 若结算临时选择了 RC，恢复并核对原隔离级别。
4. 释放连接占用；任何恢复失败都使连接失效，尽力关闭并拒绝后续包装访问。

T03 真实实验暴露了已安装 Connector/C++ 9.7.0 的部分 void API 没有检查底层返回值。最终 ROLLBACK 用能检查执行结果的 Statement 执行；自动提交切换还会查询 @@SESSION.autocommit。这里是对本项目已验证版本的适配，不宣称所有驱动都如此。

测试通过仅对测试会话设置 completion_type=2，在 COMMIT/ROLLBACK 确认后释放连接，真实触发后续恢复失败。结果确认与恢复失败可同时成立；这不是真实丢包或 ACK 丢失实验。

## 可以怎样介绍，不能怎样介绍

可以说：“我从构造开启、析构回滚的 RAII 思路出发，补充了事务状态和连接恢复边界；用 FakeTransaction 与真实 MySQL 验证异常、提前退出、两表原子操作及确认后恢复失败。”对应测试为 TransactionGuardTest 与 MySqlTransactionIntegrationTest，分别维护 18、25 组运行时用例。

不能说 noexcept 使数据库操作不会失败，不能说异常意味着一定没提交。连接占用标记也不是线程互斥锁；本项目不允许并发共享一个连接，不支持嵌套事务、连接池、保存点或任意原生 SQL 绕过事务管理。真实网络分区、断电恢复、长期泄漏与生产吞吐没有因此得到证明。
