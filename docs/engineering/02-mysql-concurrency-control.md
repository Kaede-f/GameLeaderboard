# 从快照读到行锁：本项目的 MySQL 并发控制实践

核心入口为 [玩家 Repository](../../src/repository/MySqlPlayerRepository.cpp)、[历史 Repository](../../src/repository/MySqlMatchSettlementRepository.cpp) 与 [SettlementService](../../src/service/SettlementService.cpp)。本文解释 T04、T06 实际发生过的问题；最终运行结果见 [交付报告](../15-gl006-delivery-report.md)。

## 两种查询不是同一个接口换名字

玩家普通查询保留一致性读：

```sql
SELECT uid, season_id, score, wins, total_games,
       score_reached_at, highest_score
FROM player_season_stats
WHERE uid = ? AND season_id = ?;
```

开发者亲自实现的加锁查询在同一个联合主键条件后增加：

```sql
FOR UPDATE;
```

历史同样保留 getSettlement，并提供按 (match_id,uid) 完整主键查询的 getSettlementForUpdate。两条路径各自复用字段映射，不把所有查询都改成加锁读。

| 项目中的读取方式 | 实际用途 | 对应边界 |
|---|---|---|
| 普通 SELECT | 查询值、验证持久化；RR 下读取已有一致性快照 | 不获取对应记录的排他锁；不能把旧快照当作最新历史 |
| 玩家 FOR UPDATE | 锁住本次 uid/seasonId 的已有玩家行，再读状态、校验序号和计算 | 同玩家同赛季事务串行化，事务结束释放锁 |
| 历史 FOR UPDATE | 在玩家锁之后进行当前读 | 读取最新可见的已提交历史及本事务写入；缺失键也有锁语义 |

必须处于同连接的有效事务中。autocommit=true 下语句结束即释放的锁，不能保护后续 UPDATE/INSERT；Repository 不负责 begin/commit。

## MVCC 在项目里怎样表现

T04 用读事务 A 和写事务 B 做了以下实际验证，A 显式使用 RR：

| 顺序 | 事务 A | 事务 B |
|---|---|---|
| 1 | 普通历史 SELECT 返回不存在，建立旧快照 | |
| 2 | | 锁玩家，更新玩家，插入历史，提交 |
| 3 | 再普通 SELECT，仍返回不存在 | |
| 4 | 锁玩家，再历史 FOR UPDATE，读到新历史 | |
| 5 | 普通 SELECT 仍返回旧快照的不存在 | |

这说明“同一事务”不意味着所有读都看到同一版本：RR 一致性读使用其读视图，加锁当前读使用另一套可见性和锁规则。当前读没有把原来的快照替换掉。不能随意把锁内历史查询换成可能过时的普通 RR SELECT。

最终结算事务采用 RC；普通一致性读在 RC 下每条语句取得新快照。T04 的独立 RR 验证仍保留，用来解释两种接口及旧快照风险，不代表最终 Service 仍在 RR 下结算。

## 为什么锁玩家，而不是只依靠 UPDATE 原子执行

下面是解释丢失更新的**概念反例，项目没有另行运行无锁坏实现的压测**：

1. A、B 同时读到 score=93、total_games=10。
2. 双方在 C++ 内各计算为 94、11。
3. 双方执行 SET score=94,total_games=11；后一更新覆盖前一计算，两个业务请求却只累计了一场。

单条 UPDATE 的原子性不能自动保护之前的“读—校验—计算”。本项目把这个整体放进同一事务，在读玩家时就拿锁。B 要等 A 结束后才能读取并计算；若是同一请求，B 读到历史后直接重放，不再次加分。若是新序号，仍按上游逐玩家逐赛季有序发送契约校验。

T04 实测 A 持有玩家排他锁时，B 同行加锁查询收到服务器 1205；另用观察连接确认 B 的实际 FOR UPDATE 尚在执行，再由 A 提交/回滚，验证同一个待执行查询恢复并读到相应值。普通 SELECT 不被对应排他锁阻塞，不同已有玩家可以独立加锁。轮询的短间隔只是减少忙等，不是证明阻塞的依据。

## 真正遇到的问题：不同玩家也会死锁

T06 没有停留在“玩家行不同，因此不会互相影响”的推断。历史最初为空，两个事务查询不同的缺失历史主键，这些键可落在同一索引间隙：

```text
A：锁玩家 A → 查询缺失历史 A → 等待双方查询完成 → UPDATE/INSERT
B：锁玩家 B → 查询缺失历史 B → 等待双方查询完成 → UPDATE/INSERT
```

测试包装器在真实历史查询返回后同步双方，保证两个缺失键查询都已完成、两边还没插入。关键片段为实际测试代码的节选：

```cpp
auto row = inner_.getSettlementForUpdate(id, uid);
if (missingGate_) {
    require(!row, "Gap experiment requires two missing keys");
    missingGate_->arrive();
}
```

同步有 8 秒上限，数据库锁等待有 5 秒上限，结果等待和整个 CTest 也有截止时间。不存在“sleep 后没返回，所以肯定加锁”的单一判据。

| 实验 | 实际错误与数据结果 |
|---|---|
| 原 RR | 一个插入 1213 / 40001，另一个成功；受害者玩家和历史均回滚，赢家两表各一次业务效果 |
| 手动会话 RC 候选 | 同一同步时序，两个插入均成功，两个玩家数据独立且完整 |
| 修复后 RR 负对照 | 再次复现 1213 / 40001，保留旧问题的证据 |
| 修复后生产 RC | 双方实际在 RC 运行、各提交一次，结束后恢复原 RR |

RR 的间隙锁可以相互兼容，却会抑制向间隙插入；随后插入意向可能与对方持有的间隙锁形成等待环。1213 是死锁受害者，不是普通锁等待超时 1205。细节依据 [InnoDB 锁规则](https://dev.mysql.com/doc/refman/8.0/en/innodb-locking.html)。

回归套件里故意保留 RR 负对照；出现预期的 1213 是该控制用例成功的证据，不能把它误读为修复后的 RC 业务测试失败。

## 为什么只让结算事务选择 RC

Service 内部现在明确请求：

```cpp
TransactionGuard guard(transaction, TransactionIsolation::ReadCommitted);
```

通用 begin()/TransactionGuard(transaction) 仍默认保留原会话级别。MySqlTransaction 保存实际原级别，切换并核对 RC，确认结束后恢复自动提交，再恢复并核对原级别；恢复不可靠就废弃连接。测试同时核对服务器会话值、驱动缓存和自动提交标志，覆盖原来是 RR、RC、SERIALIZABLE 的连接。

没有 SET GLOBAL，没有改其他会话或默认数据库配置。RC 保留玩家记录锁和历史当前读，却减少搜索/扫描时的间隙锁。外键和重复键检查仍可能涉及间隙锁，不能说 RC 无死锁。参考 [隔离级别规则](https://dev.mysql.com/doc/refman/8.0/en/innodb-transaction-isolation-levels.html)。

更小的锁范围还不能代替唯一约束：同一 matchId/uid 若携带不同 seasonId，会锁住不同玩家赛季行。本项目实际复现历史主键 1062；最终依靠唯一约束防止双写，输方确认回滚后只读重查历史并分类为 RequestConflict。具体流程见 [业务幂等实践](03-idempotent-settlement.md)。

## 可以复述的经验与边界

可以说：“我先验证已有玩家的记录锁，再用完整 Service 的同步实验复现历史缺失键间隙锁死锁，记录 1213/40001，然后比较同一时序下 RC 的结果，并恢复原会话配置。测试还检查两表数据，而不是只看 HTTP/RPC 状态。”本项目没有实际 HTTP/RPC 接入，这里的业务响应是 C++ SettlementResponse。

不能把 2～3 个并发工作线程的受控验证说成高并发性能达标，也不能说所有不同玩家都永不等待。不存在完整死锁自动重试、生产压力指标、归档写入协调、任意范围查询/缺失玩家初始化的并发证明。每个线程独占一个连接；同一连接的占用标记不提供跨线程同步，不能绕过包装执行任意事务边界 SQL。
