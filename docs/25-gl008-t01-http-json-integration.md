# GL-008-T01 第一阶段：HTTP 与 JSON 依赖集成

日期：2026-12-14；[Issue #15](https://github.com/Kaede-f/GameLeaderboard/issues/15)；分支 `feature/GL-008-http-api`；基线 `1bdfe995787d9172e2341392700dfc4e24f29305`（GL-007 PR #14 合并提交）。

本轮仅交付 T01 的依赖、独立入口和最小 health 闭环，等待评审。没有完成全部业务接口契约设计，也没有进入 T02；不创建 PR。GL-007 已正式交付，历史阶段报告和测试数据不改写。

## 依赖版本与构建配置

沿用 vcpkg manifest 的 baseline `1460b31b08c42cc2e9ac2c79f45ec8707e2675e2`。已核对该提交的 versions/baseline.json、本机 registry、锁定 port 和安装后的导出配置：

| manifest 包名 | baseline / 实际安装版本 | CMake 包和目标 | 头文件 |
|---|---|---|---|
| cpp-httplib | **0.51.0** | `find_package(httplib CONFIG REQUIRED)`；`httplib::httplib` | `<httplib.h>` |
| nlohmann-json | **3.12.0#2**（上游 3.12.0，port revision 2） | `find_package(nlohmann_json CONFIG REQUIRED)`；`nlohmann_json::nlohmann_json` | `<nlohmann/json.hpp>` |

参考锁定的 [cpp-httplib port](https://github.com/microsoft/vcpkg/tree/1460b31b08c42cc2e9ac2c79f45ec8707e2675e2/ports/cpp-httplib)、[nlohmann-json port](https://github.com/microsoft/vcpkg/tree/1460b31b08c42cc2e9ac2c79f45ec8707e2675e2/ports/nlohmann-json) 和 [cpp-httplib v0.51.0](https://github.com/yhirose/cpp-httplib/tree/v0.51.0)。本轮没有升级 baseline 或使用浮动最新版。

两者均为 header-only 接入；本 baseline 的 httplib 导出为 INTERFACE IMPORTED，最低 C++11，可在本项目 C++20 下使用。nlohmann-json port 含 char8_t/std::optional 修补。实际验证为 Windows x64、VS 2026 / MSVC 14.51.36231、CMake 4.3.1-msvc1、Ninja、x64-windows-static-md、Debug。三个新增翻译单元均核对了 C++20、`/utf-8`、`-MDd`、无 NDEBUG。

cpp-httplib 的默认 feature 包含 Brotli。本轮 manifest 显式 `default-features: false`，未启用 Brotli、zlib、zstd 或 OpenSSL feature，只接入本地明文 HTTP。原有 MySQL 依赖的 OpenSSL 保留，不等于 HTTP 启用了 TLS。Windows 的 ws2_32/crypt32 及 Threads 由 httplib 导出目标传递，不手写本机库路径。

没有修改 presets、triplet、本机/全局工具链或代理配置，也没有清理缓存。97 个原有已安装包的文件清单哈希全部不变，原有依赖在配置日志中显示已安装；仅增加两项依赖。本机 Visual Studio 与命令行共用 vcpkg 锁，首次配置短暂等待后成功，没有删除锁或重装依赖。

Release/Linux/x86 的实际编译及认证/TLS 不在本轮验证范围。header-only 导出本身不要求另一套 Debug 静态库，但不能据此把未执行配置写成通过。

## 文件与 target

| 文件 | 职责 |
|---|---|
| `vcpkg.json` | 新增 cpp-httplib（关闭默认 feature）和 nlohmann-json |
| `CMakeLists.txt` | 两项依赖查找；独立 Health 库、HTTP 服务及测试 target |
| `src/http/HealthHandler.h/.cpp` | 可复用的最小 GET /health 注册函数与 JSON 序列化 |
| `src/http/main.cpp` | 独立控制台服务入口，绑定、监听、停止与线程回收 |
| `tests/HttpHealthTest.cpp` | 实际 loopback TCP 请求、JSON/状态、正常关闭测试 |
| `README.md` | GL-007 正式交付状态、GL-008 第一阶段、运行方式及报告索引 |
| 本文 | 实际版本、构建/测试数据、契约与限制 |

`GameLeaderboardHealth` 仅链接 httplib/json，供 `GameLeaderboardHttp` 和 `HttpHealthTest` 复用。HTTP target 不链接 MySQL/Redis 业务目标，不创建数据库或 Redis 连接。原 `GameLeaderboard` 及 `src/main.cpp` 练习代码未修改、未运行、未暂存。

## 最小接口与生命周期

```http
GET /health
HTTP/1.1 200 OK
Content-Type: application/json

{"status":"ok"}
```

通过 nlohmann::json 构造和 dump 响应，而非仅拼接一段 JSON 文本。此接口只表示进程存活，**不检查数据库/Redis readiness**；没有个人排名、结算、数据库查询或通用错误响应协议。

独立服务当前固定本地监听 `127.0.0.1:8080`，未提供公网绑定、TLS、鉴权或业务运行参数。`bind_to_port` 失败返回非零，不抢占其他进程端口。监听线程调用 listen_after_bind，控制线程 wait_until_ready 后读取标准输入；Enter 或 EOF 触发 stop，再 join 并检查监听结果。启动/监听异常被捕获，启动失败用 decommission 唤醒 readiness 等待，不让未捕获异常逃出线程。

这是本阶段的控制台关闭契约：启动时保留 stdin，按 Enter 正常结束。本轮实测 Enter 路径；没有承诺 Ctrl+C/SIGTERM、Windows 服务、容器停机或生产请求排空策略已经实现。后续 Worker/业务依赖的启动关闭组装另行评审，本轮不提前接入。

## 实际验证与耗时

只执行新增及直接相关 Debug 构建/测试，不运行 Release、旧业务测试或全量回归。

| 操作 | 实际结果 | 实际耗时 |
|---|---|---:|
| 首次依赖配置 | 成功，含共用 vcpkg 锁等待；依赖安装确认 | 25.01s |
| 注册 target 后 Debug 配置与增量构建 | GameLeaderboardHttp、HttpHealthTest 成功，含共享 Health 库 | 13.46s |
| 新增 CTest HttpHealthTest | **1/1 目标，7/7 组通过，失败 0、跳过 0** | CTest wall time **1.20s**；外部计时 1.34s |
| 独立服务进程＋外部 .NET HttpClient | **1/1 场景通过，失败 0、跳过 0** | **1.24s** |

配置与构建命令计时合计 38.47s，无失败构建；测试各执行一次。7 组 CTest 覆盖：真实 loopback 随机端口启动、GET 200、精确响应字节及 media type、JSON 对象解析、未注册路径 404、stop/join 正常返回、停止后新 HTTP 请求失败。检查不依赖 assert，尽管本轮只运行 Debug。

外部客户端使用 **System.Net.Http.HttpClient**，不使用 httplib 自己的 Client：启动实际 GameLeaderboardHttp.exe，轮询真实请求直到 ready，验证默认 127.0.0.1:8080 的 status=200、body 精确为 `{"status":"ok"}`、media type=application/json；给 stdin 发送 Enter，确认退出码 **0**、正常停止日志、无 stderr，随后请求失败。未强制结束进程。CTest 使用随机端口避免固定端口冲突，独立进程实验验证了默认 8080。

原始 configure/build/CTest 日志、JUnit、计时、包清单哈希、编译配置及独立进程 stdout/stderr/HTTP 结果保存在被 Git 忽略的 `out/gl008-t01-validation/`。本轮没有读取数据库凭据或操作任何数据库、Redis Key。`src/main.cpp` 开始/结束哈希核对不变。

## 复现

已准备 VS x64 Native Tools、现有 vcpkg 环境后：

```powershell
cmake --preset x64-debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build out/build/x64-debug --target GameLeaderboardHttp HttpHealthTest --parallel 4
ctest --test-dir out/build/x64-debug -R '^HttpHealthTest$' -V --output-on-failure --no-tests=error
./out/build/x64-debug/GameLeaderboardHttp.exe
```

保持服务终端打开；另一个终端用实际 HTTP 客户端访问：

```powershell
curl.exe --noproxy "*" -i http://127.0.0.1:8080/health
```

服务终端按 Enter 关闭。上面的 curl 命令为人工复现方式，本轮独立客户端实际使用 .NET HttpClient，未把未运行的 curl 命令描述为实测。缺少端口权限、端口占用或响应错误应报告失败，不将 HTTP 测试跳过当作通过。

## 评审边界

最小依赖/health 闭环不决定后续个人排名、权威状态、百分比、业务错误码及连接生命周期的全部接口契约，也不开始 T02。没有修改 GL-007 写协议或恢复边界，没有新增 Worker、查询业务、连接池或 Kafka。后续设计和最终双配置验收按 Issue #15 的分阶段流程继续。
