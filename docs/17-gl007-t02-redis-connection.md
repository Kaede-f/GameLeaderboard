# GL-007-T02：轻量 RedisConnection

> T06 增量补充：RedisCommandError::code() 提供经过长度/字符白名单校验的首个错误码 token，不暴露原始正文；未知格式归为 ERR。what() 仍为固定诊断文本，服务级/任务级分类在 Worker 决定，详见 [T06 报告](22-gl007-t06-outbox-worker.md)。下文 T02 实测数据保留。

日期：2026-12-12；[Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)；分支 `feature/GL-007-redis-projection`，前置提交 `bc19c2a`。开始时工作区干净。

## 接口与所有权

新增 [RedisConnection.h](../src/cache/RedisConnection.h)、[RedisConnection.cpp](../src/cache/RedisConnection.cpp)，位于缓存层，命名和禁止拷贝/移动的风格参考现有 MySqlConnection。继续使用 hiredis 1.3.0 / `hiredis::hiredis`，未引入依赖或修改 MySQL 业务代码。

```cpp
explicit RedisConnection(const RedisConnectionOptions& options);
RedisConnection::Reply execute(const std::vector<std::string>& arguments);
bool isUsable() const noexcept;
```

`RedisConnectionOptions` 包含 host、port（默认 6379）、可选 username/password、connectTimeout 与 commandTimeout（均为 `std::chrono::milliseconds`，默认 3000 毫秒）。host 不可为空或包含 NUL，port 范围 1～65535，超时必须为正并能用平台 timeval 表示；非空 username 必须配非空 password。错误选项抛 `std::invalid_argument`，连接前完成校验。调用者从运行时配置提供参数；封装本身不读取环境或保存一份认证配置。

连接内部用 `unique_ptr<redisContext, ContextDeleter>` 管理。`Reply` 是带 `freeReplyObject` 删除器的 `unique_ptr<redisReply>`，可移动返回、独立于连接存活；数组回复的子项由根回复统一释放，不单独 free。两个删除器均为 noexcept，连接对象禁止拷贝和移动。

一个连接由一个线程独占，不提供同步机制，不允许多线程同时 execute。`isUsable()` 仅表示本地允许复用，不探测网络健康；未观察到通信失败并不证明远端仍在线。

## 命令与异常契约

`execute` 使用 `redisCommandArgv`，每个参数同时传指针和实际长度；空格、百分号和内嵌 NUL 均按字节传递，不拼接命令字符串。适用于后续 ZADD/HSET/EVAL 等普通同步请求；本轮没有实现 Lua 脚本或排行榜业务。空参数列表/超过 hiredis int 参数数量上限抛 `std::invalid_argument`。

| 情况 | 行为 | 连接后续状态 |
|---|---|---|
| 正常回复，包括 NIL | 返回非空 Reply；调用者按命令检查回复类型/内容 | 可继续使用 |
| Redis ERROR，例如 WRONGTYPE | 抛 `RedisCommandError`，错误回复已自动释放 | 不因该服务端错误废弃连接 |
| 无回复或 hiredis context 标记通信错误 | 释放回复及连接，抛 `RedisConnectionError` | 永久不可复用，后续命令直接拒绝 |
| 本地参数校验失败 | 抛 `std::invalid_argument` | 不发送命令，已有连接不被废弃 |

构造时使用 `redisConnectWithTimeout`，再通过 `redisSetTimeout` 配置命令超时。密码非空时通过同一 argv 接口发送 AUTH，支持密码认证及 ACL username/password，校验 STATUS OK；构造失败时成员 RAII 自动清理。异常只包含固定诊断文本，不输出地址、密码、命令参数或服务端原始错误正文。

通信失败时，写命令可能已经执行；封装**不自动重连、不自动重发**，也不承诺命令回滚。由上层结合业务幂等/版本契约决定如何恢复。execute 也不会阻止调用者发送模式切换命令；订阅、RESP3 push 等持续消息模式不属于此同步接口契约。

## 使用与构建示例

调用者先验证并从运行时配置填充 options；不要在源码中写入凭据：

```cpp
void checkRedis(const RedisConnectionOptions& runtimeOptions)
{
    RedisConnection connection(runtimeOptions);
    auto reply = connection.execute({"PING"});
    if (reply->type != REDIS_REPLY_STATUS || !reply->str ||
        std::string_view(reply->str, reply->len) != "PONG")
        throw std::runtime_error("Unexpected PING response");
} // reply 与连接自动释放；示例需包含 <string_view>
```

后续调用可直接传 `{"ZADD", key, scoreText, member}`、`{"HSET", key, field, value}`；数值转文本和业务回复校验属于调用方，不由连接层推测。没有暴露可绕过失效标记的原始 context。

在已准备好的 VS x64 Native Tools 环境，按 [T01 配置](16-gl007-t01-redis-integration.md) 提供 `GL_TEST_REDIS_HOST`、`GL_TEST_REDIS_PORT` 及可选 `GL_TEST_REDIS_USER` / `GL_TEST_REDIS_PASSWORD`：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard RedisConnectorSmoke RedisConnectionIntegrationTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^(RedisConnectorSmoke|RedisConnectionIntegrationTest)$' --verbose --no-tests=error
```

新增测试标签 `integration;redis;connection`，TIMEOUT 60 秒。缺 host/port 返回 77，由 CTest 标记跳过，不计通过；配置存在但非法或连接失败计失败。

## 实际验证与边界

Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、C++20 `/utf-8`、hiredis 1.3.0。通过既有 SSH 隧道访问开发者提供的 Docker Redis 6.2；本轮未另行执行 INFO 核对补丁版本，未配置认证。

新增 8 组全部通过：PING；ZSET 二进制 member/分数/有序读；Hash 二进制 field/value 与 NIL；WRONGTYPE 后复用并核对原 ZSET 未污染；回复在连接销毁后仍有效；空命令/非法端口/零超时拒绝；QUIT 后通信失败且后续拒绝复用；清理并确认本次 key 不存在。另有禁止拷贝/移动、noexcept 析构的编译期断言，不计运行时组数。

测试使用 `gl007_test_` 加时间与随机值生成独立前缀，通过 SET NX 保留带 120 秒 TTL 的 owner key，并确认数据 key 原先不存在；ZSET/Hash 创建后附加 120 秒 TTL。只 DEL 精确的本次 key，正常结束检查其全部不存在，异常时 RAII 尝试清理。不扫描/批量删除其他 key，不执行 FLUSHALL/FLUSHDB 或服务端配置命令。进程被强制终止恰好落在写入与 EXPIRE 之间时，TTL 不构成无残留保证；本轮正常清理已实测。

| 项目 | 结果 | 耗时 |
|---|---|---:|
| Debug 首轮构建 | 失败：Winsock 的 max 宏与 numeric_limits 冲突；已局部修复为括号调用 | 7.99 秒 |
| Debug 修复后配置及三个目标增量构建 | 成功，退出 0；保留首次失败日志 | 8.22 秒 |
| 原 RedisConnectorSmoke | 1/1 组通过 | 0.06 秒 |
| RedisConnectionIntegrationTest | 8/8 组通过 | 1.25 秒 |
| 本轮 CTest 合计 | 2/2 目标、9/9 组，失败 0、跳过 0 | wall time 1.32 秒 |

构建两轮合计 16.21 秒；测试只运行一次。本地日志、JUnit、计时位于被忽略的 `out/gl007-t02-validation/`。

修改清单：新增连接头/源文件、集成测试及本文；CMake 注册新增源码和测试。未修改 src/main.cpp、MySQL 代码、依赖版本或 presets。未运行 Release、全量回归、认证/TLS、真实网络中断、命令超时触发或写入结果不确定实验。QUIT 用于可控关闭本次独立连接，不等同于写入 ACK 丢失；无自动重发由实现保证，不据此宣称已验证全部故障语义。连接池、重连框架、Pipeline、Cluster/Sentinel 和 T03 之后的功能未实现。
