# GL-007-T01：hiredis 依赖与 Redis 连接验证

日期：2026-12-12。关联 [Issue #13](https://github.com/Kaede-f/GameLeaderboard/issues/13)，分支 `feature/GL-007-redis-projection`，基线 `c2cef08`。开始时分支、基线符合要求，工作区干净。

## 依赖选型与构建配置

使用 hiredis 同步 C API；本轮只需连接与 PING，无须再引入 C++ Redis 客户端封装。通过现有 vcpkg manifest 增加 `hiredis`，保留 baseline `1460b31b08c42cc2e9ac2c79f45ec8707e2675e2`、MySQL Classic API、C++20、MSVC `/utf-8` 和现有 presets。本轮没有更换工具链、清理缓存或修改全局配置。

实际解析/安装版本为 **hiredis 1.3.0**，triplet 为 `x64-windows-static-md`。核对了该 baseline 的 port、Windows 补丁以及安装后的 CMake 导出文件：

- 包名：`hiredis`；未启用可选 `ssl` feature。本次使用已建立的 SSH 隧道，不建立 Redis TLS 连接。
- 公共头文件：`<hiredis/hiredis.h>`。
- 查找：`find_package(hiredis CONFIG REQUIRED)`。
- 链接：`hiredis::hiredis`，用于 `GameLeaderboard` 和独立 `RedisConnectorSmoke`。
- Windows 导出目标为静态库，传递链接 `ws2_32`、`crypt32`；Debug 对应 `debug/lib/hiredisd.lib`，Release 对应 `lib/hiredis.lib`。由 CMake imported target 选择配置，不拼接个人绝对路径。
- Debug `/MDd`、Release `/MD` 延续现有 triplet。已核对两种配置的导出库存在；**仅 Debug 实际编译链接，Release 未构建/测试**。

本次命令行配置日志显示 hiredis 及原有依赖已安装，未触发 MySQL/OpenSSL 等依赖重编译。下述构建计时包含本次配置及两个目标的增量编译链接，不是首次依赖下载/安装耗时。

参考：[hiredis 官方项目/API 说明](https://github.com/redis/hiredis)、[锁定 baseline 的 vcpkg port](https://github.com/microsoft/vcpkg/tree/1460b31b08c42cc2e9ac2c79f45ec8707e2675e2/ports/hiredis)。Windows 兼容依赖该 port 的补丁和实际验证，不能据此声称所有平台/版本均已验证。

## 运行时配置与安全边界

测试只读取进程环境变量，不读取 CMake 缓存中的密码，不硬编码服务器或凭据：

| 环境变量 | 约定 |
|---|---|
| `GL_TEST_REDIS_HOST` | 必填，主机名或 IP，不带 URI scheme |
| `GL_TEST_REDIS_PORT` | 必填，十进制整数，范围 1～65535 |
| `GL_TEST_REDIS_USER` | 可选，Redis ACL 用户；非空时须提供非空密码 |
| `GL_TEST_REDIS_PASSWORD` | 可选；非空时发送 AUTH。未提供用户时使用密码认证，提供用户时使用 ACL 认证 |

缺少 host 或 port 返回 77，输出 `[SKIP]`；CTest 使用 `SKIP_RETURN_CODE 77`。显式空 host、非法 port、连接失败、认证失败或响应不符返回非零失败，不伪装为跳过。CTest 标签为 `integration;redis;smoke`，超时 20 秒。

程序采用 `redisConnectWithTimeout`，连接超时 3 秒；通过 `redisSetTimeout` 将命令读写超时设为 3 秒。可选 AUTH 使用 `%b` 传递参数，校验 STATUS `OK`；随后 PING，校验回复类型为 STATUS、长度为 4、内容精确为 `PONG`。不输出原始服务端错误、地址、用户名或密码。

`std::unique_ptr` 分别持有 `redisContext` 和 `redisReply`，使用 `redisFree`、`freeReplyObject` 释放，包括失败时的提前返回路径。这些仅是测试内资源管理，不是 T02 的连接封装。

本轮真实测试未配置认证，实际仅发送 PING。不写入任何 key，不选择/清理数据库，不执行 FLUSHALL、FLUSHDB 或服务端配置命令，也不连接 MySQL。

## 构建与测试复现

先按 [开发环境文档](03-development-environment.md) 准备 VS x64 Native Tools、CMake 和 vcpkg。将下面占位符替换为自己的测试隧道入口；如需要认证，通过本机环境安全提供上述可选变量，不提交到仓库。变量只需设置在当前测试进程；已经打开的终端/IDE 需要重新加载新设置的环境。

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --target GameLeaderboard RedisConnectorSmoke --parallel 4
$env:GL_TEST_REDIS_HOST = '<redis-host-or-tunnel-host>'
$env:GL_TEST_REDIS_PORT = '<redis-port>'
ctest --test-dir out/build/x64-debug -R '^RedisConnectorSmoke$' --verbose --no-tests=error
```

检查输出中的 `REDIS_SMOKE_SUMMARY total=1 passed=1 failed=0`，且测试不是 Skipped。只看 CTest 退出 0 不能排除缺配置跳过。

## 本轮实际结果

环境：Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、hiredis 1.3.0。服务端为开发者提供的 Docker Redis 6.2，通过既有 SSH 隧道访问；本轮未执行 INFO 另行核对服务端补丁版本。

| 检查 | 实际结果 | 耗时 |
|---|---|---:|
| x64-debug 配置及 `GameLeaderboard`、`RedisConnectorSmoke` 构建 | 成功，退出 0 | 10.13 秒 |
| 真实 Redis `RedisConnectorSmoke` CTest | 1 目标 / 1 组通过，失败 0、跳过 0；PING → STATUS PONG | 测试进程 0.08 秒；CTest wall time 0.09 秒 |

本地日志、JUnit、计时保存在被忽略的 `out/gl007-t01-validation/`；原始机器路径/环境日志不提交。未运行既有测试、全量回归或 Release 测试；这不代表这些项目失败，也不将它们记为通过。

## 文件与后续接入

- `vcpkg.json`：声明 hiredis，保持原有版本基线。
- `CMakeLists.txt`：查找/链接依赖，注册独立 Smoke Test 与集成测试标签、跳过/超时规则。
- `tests/RedisConnectorSmoke.cpp`：运行时配置、可选认证、PING/PONG 校验与 RAII 释放。
- 本文：依赖和真实验证记录。

T02 可复用 `hiredis::hiredis`、同一公共头文件和资源释放 API 实现连接封装；本轮未创建该封装。认证/TLS、断线重连、Linux/Release、网络故障恢复均未实测；排行榜 Repository、Lua、Outbox、后台线程及可靠异步投影属于后续任务，不能由本次 PING 通过推导其正确性。
