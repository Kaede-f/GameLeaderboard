# 从重复序号拒绝到业务幂等：本项目的结算实践

实现入口为 [SettlementService](../../src/service/SettlementService.cpp)、[MatchSettlement](../../src/model/MatchSettlement.h)、[历史 Repository](../../src/repository/MySqlMatchSettlementRepository.cpp) 与 [表结构](../../sql/schema.sql)。最终双配置结果见 [交付报告](../15-gl006-delivery-report.md)。

## 先把两个标识的职责分开

| 标识/约束 | 本项目的含义 | 不能代替的能力 |
|---|---|---|
| matchId | 全局正 int64_t/BIGINT，不按赛季重置，不要求连续 | 不是玩家的第几场比赛 |
| (match_id,uid) 主键 | 一场比赛对一个玩家的历史身份；也是业务幂等键 | 同一个键仍须比较业务载荷，不能无条件成功 |
| matchSequence | 单玩家、单赛季从 1 开始的连续有效比赛序号，正 INT | 重复/旧序号本身不能证明请求已成功 |
| UNIQUE(uid,season_id,match_sequence) | 数据库不允许同一玩家赛季序号对应多条成功历史 | 不保证从 1 开始或中间没有缺口 |

同一比赛会有多个玩家，所以不能对 match_id 单列做唯一键。seasonId 是需要校验的业务字段，没有放进历史主键；否则同一 matchId/uid 携带另一赛季就会变成“另一条历史”，失去冲突识别。

GL-005 只会拒绝重复序号，没有历史可判断上一次是否成功、是否为相同载荷；这不能称为完整幂等。GL-006 保留序号校验，并用不可变成功历史来分辨重放与冲突。

## 为什么保存九个字段，却只比较五个请求字段

历史保存 matchId、uid、seasonId、matchSequence、isWin、startTime、endTime、scoreBefore、scoreAfter。查询已经绑定完整主键；剩余五个请求字段用实际代码中的函数比较：

```cpp
bool matchesRequest(const MatchSettlement& row,
                    const SettlementRequest& request) noexcept
{
    return row.seasonId == request.seasonId &&
           row.matchSequence == request.matchSequence &&
           row.isWin == request.isWin &&
           row.startTime == request.startTime &&
           row.endTime == request.endTime;
}
```

scoreBefore/scoreAfter 由服务端计算，不由上游请求提供。保存它们是为了记录这次原始结算，不应拿最新玩家积分重算旧比赛。

当前 SettlementResponse 只有 matchId、uid、status。已提交历史足以重构这个最小 Success ACK，无须再加 pending/success 状态列或完整响应 JSON。若将来响应增加积分等字段，必须从原历史重构原结果，不能拿当前玩家状态伪装成旧响应。

## Service 的实际决策顺序

1. 校验基础参数，拒绝非 Idle 的事务对象。
2. Service 创建 RAII 守卫并请求 RC；三个 Repository 与事务使用同一连接。
3. 对请求玩家/赛季做 FOR UPDATE，随后当前读历史。
4. 历史存在：五字段一致返回 Success；不一致返回 RequestConflict。都不更新玩家或历史。
5. 历史不存在：校验赛季存在、未归档、比赛开始时间在赛季内，玩家存在，序号等于已成功场次 + 1。
6. 计算积分/场次/胜场/最高积分/达成时间，更新玩家，插入完整历史，提交事务。

历史重放必须在归档拒绝和新序号校验之前。已经成功的请求，即使后来比赛增加了玩家场次，或赛季已归档，也不能被当作新请求再次计算。T05 单元测试与真实归档重放测试验证了这一点。

重放在返回时由守卫结束只读事务，通常状态是 RolledBack，但业务响应仍可为 Success：它证明的是“之前已经成功的历史”，不是声称本次又做了一次 COMMIT。T06 三个相同并发请求实际得到三个 Success，却恰好只有一个新提交、两个历史重放。

## 原子性为什么必须覆盖玩家和历史

如果玩家 UPDATE 自动提交后，历史 INSERT 才失败，下次请求找不到历史，却发现场次已经增长：既无法正确重放，也可能因序号不同被拒绝。这正是把“两个 Repository 都成功返回”误当成原子操作的问题。

本项目在真实 MySQL 中先完成玩家 UPDATE，再故意令历史 match_sequence=0，触发 CHECK 错误 3819。结果为 DatabaseError、已确认回滚，玩家仍是零场次/NULL 达成时间，历史为 0 行。使用原请求和新事务重试后，只产生一次成功业务效果。

这个实验验证的是受控约束失败；不能推广为任何 SQL/网络异常都意味着没写入。事务基础设施对确认结果与未知结果的区分见 [RAII 实践](01-raii-transaction-guard.md)。

## 并发冲突：唯一键负责兜底，Service 负责分类

同玩家、同赛季请求会竞争同一玩家行锁。后来的调用取得锁后读历史，直接重放或判断冲突。T06 两个同键但胜负不同的请求实际是一方 Success、一方 RequestConflict；最终只有赢家载荷对应的一份玩家变化和一条历史。

更隐蔽的是相同历史主键、不同 seasonId：两个请求锁住不同玩家赛季行，可能都读到“没有历史”，然后竞争同一个历史主键。实际复现了 1062；唯一键防止了双写，却没有自动替 Service 决定 RequestConflict。原代码输方返回 DatabaseError。

最终只增加了一个异常后的只读分辨路径，实际条件为：

```cpp
if (insertingHistory &&
    transaction.state() == TransactionState::RolledBack) {
    const auto committed = history.getSettlement(matchId, uid);
    // 存在则按同一五字段比较重放/冲突；不存在或查询失败仍为 DatabaseError。
}
```

这是对实际实现的缩写，history/matchId/uid 代表现有成员和请求字段。关键是**先确认本次事务已回滚**；真实连接包装仍会拒绝恢复失败的连接。此时普通查询不处于旧事务的 RR 快照中，读取的是已提交不可变历史。不在事务外调用 FOR UPDATE，不新建事务重写，不把所有 INSERT 异常都变成 Success。

T07 对受控跨赛季竞争补上 1062 / 23000 显式断言，除响应外还检查赢家赛季的积分、胜场、场次、最高积分和达成时间，输方赛季保持初始状态，历史九字段对应赢家且只有一行。

## 提交结果未知时，“安全重试”需要哪些前提

| 观察结果 | 本项目的行为 | 调用者不应做什么 |
|---|---|---|
| Committed，随后连接恢复失败 | 返回 Success，旧连接不可复用 | 不应误认为没提交而另发新比赛 |
| CommitUnknown | 返回 DatabaseError，废弃旧连接 | 不应断言服务器一定回滚，或在旧对象上再次 commit |
| 已确认回滚，没有成功历史 | 返回相应错误；允许按上游策略用原请求、新事务重试 | 不应改 matchId、序号或胜负来“绕过错误” |
| 找到相同不可变历史 | 返回原最小 Success ACK，不重复业务效果 | 不应重新加分或返回最新玩家积分作为旧结果 |

可重试的逻辑依赖同一个 (matchId,uid) 和完全相同的五字段、新 Idle 事务、健康连接及正确的同连接接线。上游仍须持久化原请求，并在该玩家上一场确认成功后再发送下一场；本项目不增加乱序缓冲，也没有自动退避/重试循环。

T05 Fake 模型显式模拟“写入已经保留但提交确认未知”，首次 DatabaseError，新事务重试找到历史后 Success，更新和插入次数不再增加。真实数据库测试的另一场景是在历史 INSERT 后、COMMIT 前关闭连接，验证 CommitUnknown 分类与该受控场景回滚。**后者不是服务器已提交但 ACK 丢失，前者也不是网络实验。**

未确认请求遇到赛季归档、长时间网络故障时，还需要上游/归档协调和运营恢复策略。现有代码不能保证任意故障之后都自动恢复到最终 Success。

## 用数据介绍结果，而不是只讲模式名

| 本项目实测 | 关键数据断言 |
|---|---|
| 同请求 3 并发 | 3 Success，1 新提交；积分/胜场/场次各一次，历史 1 行 |
| 同键不同载荷 2 并发 | 1 Success、1 RequestConflict，只有赢家状态与历史 |
| 跨赛季同键同步插入 | 真实 1062；输方回滚后重查分类，赢家历史 1 行 |
| 不同玩家 3 并发 | 各自状态完整、无跨玩家污染；不是吞吐基准 |
| 历史 CHECK 3819 | 两表无部分提交，原请求新事务重试只产生一次效果 |

可以说：“我把幂等键、载荷冲突、顺序校验和事务原子性分开设计，再用真实约束与同步并发实验验证数据结果。发现过 RR 间隙锁死锁，以及跨赛季主键竞争分类问题，并分别做了作用域明确的修复。”

不能把这描述为消息系统的端到端 exactly-once，也不能宣称无死锁、真实网络故障恢复、崩溃恢复或完整赛季归档协调已经通过。当前日志有请求标识、事务状态、阶段、异常类别及冲突标志，不输出原始 what()，也没有新增日志框架、Redis、Kafka 或连接池。
