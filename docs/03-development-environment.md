# GL-004 开发环境与数据库初始化

GL-004-T08 更新（2026-12-04）：公共构建配置与机器缓存兼容策略分离。新开发者不需要复制个人目录或项目私有 PowerShell 运行时。Repository 契约见 [模块说明](04-mysql-repository.md)，真实 MySQL 结果见 [验收报告](05-gl004-validation-report.md)，本轮修复见 [T08 报告](06-gl004-t08-validation-report.md)。

## 工具与依赖

- **CMake 3.24+**、Ninja、Git、C++20 编译器。CMakeLists 与 presets 最低版本一致；3.24 支持所用 CMAKE_PROJECT_TOP_LEVEL_INCLUDES、--fresh 和 CTest JUnit 输出。
- Windows：在 Visual Studio 安装“使用 C++ 的桌面开发”、MSVC x64/x86、Windows SDK、CMake/Ninja 和 vcpkg 组件。当前实测 VS Community 2026 18.10.2、MSVC 14.51.36231、CMake 4.3.1-msvc1、vcpkg 2026-07-27；不要求相同个人安装路径。
- manifest 锁定 baseline `1460b31b08c42cc2e9ac2c79f45ec8707e2675e2`，使用 `mysql-connector-cpp[jdbc]`，即 **Classic API**。
- 当前安装：Connector/C++ 9.7.0、libmysql 8.0.46、OpenSSL 3.6.3、Protobuf 6.33.4#2、Abseil 20260107.1#3、Boost 1.91.0、zlib 1.3.2#1、zstd 1.5.7、lz4 1.10.0、RapidJSON 2025-02-26。Windows triplet 为 x64-windows-static-md，Debug /MDd、Release /MD；C++20、/utf-8 保持不变。

公共头文件 `<mysql/jdbc.h>`，优先链接 `mysql::concpp-jdbc-static`，兼容其他安装提供的 `mysql::concpp-jdbc`。只使用 Classic API；vcpkg port 自身可能同时构建 X DevAPI 及传递依赖，不手工拼接库绝对路径。

```cmake
find_package(mysql-concpp CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE mysql::concpp-jdbc-static)
```

本机静态库在 triplet 内的 lib/mysqlcppconn-static.lib、debug/lib/mysqlcppconn-static.lib。参考：[vcpkg manifest](https://learn.microsoft.com/en-us/vcpkg/consume/manifest-mode)、[Connector/C++ 使用说明](https://dev.mysql.com/doc/dev/connector-cpp/latest/usage.html)。

## 新开发者：Windows 首次配置

1. 安装上述工具，在 VS 中打开项目根文件夹；或在 **x64 Native Tools / Developer PowerShell** 中进入项目目录。公共 Windows preset 从 VS 提供的 VSINSTALLDIR 定位自带 vcpkg 和 Segment Heap 脚本，不使用个人绝对路径。
2. 确认 Git 能访问依赖源。如需要代理，按自己的网络在当前进程或本机配置中设置；不要提交真实代理地址、服务器入口、账户或密码。
3. 确认 cmake --version 至少为 3.24。如果 CMake/Ninja 不在命令行 PATH，可在 Developer PowerShell 当前进程设置：

```powershell
$cmakeBin = Join-Path $env:VSINSTALLDIR 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin'
$ninjaBin = Join-Path $env:VSINSTALLDIR 'Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja'
$env:PATH = "$cmakeBin;$ninjaBin;$env:PATH"
cmake --version
```

4. 执行首次配置、构建与不依赖数据库的回归：

```powershell
cmake --preset x64-debug
cmake --build out/build/x64-debug --parallel 4
ctest --test-dir out/build/x64-debug -LE integration --verbose --output-on-failure
cmake --preset x64-release
cmake --build out/build/x64-release --parallel 4
ctest --test-dir out/build/x64-release -LE integration --verbose --output-on-failure
```

首次安装由 vcpkg 按 manifest 解析依赖并自行准备辅助工具，可能下载、编译大量包。**不要求预先安装特定 PowerShell 版本或存在 out/tools。** 网络/权限不足时先解决准备条件，不要删除共享缓存反复重试。

Debug/Release 共用 out/vcpkg_installed，下载、源码构建和包目录在 out/vcpkg。公共配置不覆盖 VCPKG_BINARY_SOURCES、PATH 或缓存工具版本，可使用默认缓存或团队配置。未使用全局 vcpkg integrate install，不修改全局工具链。

在 VS 选择 x64 Debug / x64 Release，启动项 GameLeaderboard.exe，使用普通 Build All。Build Insights 是性能采集，普通构建不要求 vcperf 提权。若依赖中的第三方工程干扰启动项，可在本机 .vs/VSWorkspaceSettings.json 排除 out；该本地文件不提交，也不改变 CMake include 路径。

### 使用独立 vcpkg

如需覆盖 VS 自带 vcpkg，在当前开发进程设置 VCPKG_ROOT 为自己已 bootstrap 的 vcpkg 根目录，创建被忽略的 CMakeUserPresets.json：

```json
{
  "version": 3,
  "configurePresets": [
    {
      "name": "local-x64-debug",
      "inherits": "x64-debug",
      "toolchainFile": "$env{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
    },
    {
      "name": "local-x64-release",
      "inherits": "x64-release",
      "toolchainFile": "$env{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
    }
  ]
}
```

使用 cmake --preset local-x64-debug，构建目录相应为 out/build/local-x64-debug。不要在已有目录直接更换工具链；需要时仅对对应配置使用 --fresh，保留安装、下载和二进制缓存。独立 vcpkg 的安装/启动见 [官方入门](https://learn.microsoft.com/en-us/vcpkg/get_started/get-started?pivots=shell-powershell)，本机预设覆盖见 [Microsoft CMake Presets 文档](https://learn.microsoft.com/en-us/cpp/build/cmake-presets-vs?view=msvc-170)。

## 已有工作区：保持缓存兼容

2026-12-01 实测：编译器、triplet、baseline 未变，但成功构建使用 PowerShell 7.6.9，IDE 的 vcpkg 选择已下载的 7.6.3。版本参与包 ABI，导致旧缓存未命中；OpenSSL 当时仍正常构建，之后已进入 Boost。统一本机工具后，从缓存恢复全部 **96 个包**，没有源码回退构建。

这是已有缓存的兼容条件，不能成为新检出的强制前提。T08 已删除公共 cmake/VerifyWindowsBuildTools.cmake；本机原有版本检查、工具 PATH、并发及缓存选择保存在被忽略的 CMakeLocalBuildTools.cmake，由同样被忽略的 CMakeLocalEnvironment.cmake 加载。新检出没有这两个文件也能配置。

公共 CMake 仅在 project() 前可选加载 CMakeLocalEnvironment.cmake。开发者可在该文件定义进程环境或加载本机脚本，也可用 CMakeUserPresets.json；真实路径及代理值不得进入公共文件。当前机器继续使用已验证工具和原安装/下载/二进制缓存，未移动或删除已有依赖。

共享缓存前，核对 MSVC、工具链、triplet、baseline 和辅助工具 ABI。vcpkg 可能优先使用已下载工具，单改 PATH 不一定改变选择。升级应作为明确环境变更，保留旧缓存并记录原因；不保证不同工具版本的二进制缓存能互用。

此前环境修复曾在 IDE 验证 Debug/Release 配置、代码模型、include 路径、Build All、CTest、Debug 调试器停在 main 后正常退出及无工作可做的增量构建，原始记录在本地 out/gl004-ide-repair。T08 新源码目录的验证另行记录，不能把旧 IDE 验证当作本轮再次操作 IDE 的证据。

## Linux 准备

安装 C++20 编译器、CMake 3.24+、Ninja、Git 和 vcpkg 所需系统构建工具；设置当前进程 VCPKG_ROOT 为自己的 vcpkg 根目录：

```bash
cmake --preset linux-x64-debug
cmake --build out/build/linux-x64-debug --parallel 4
ctest --test-dir out/build/linux-x64-debug -LE integration --verbose --output-on-failure
```

Release 使用 linux-x64-release；triplet 为 x64-linux，不加载 Windows 检查或 MSVC 选项。Linux 尚未实际构建，不标记跨平台验证通过。当前 PowerShell 测试辅助脚本只接受 Windows 预设名；Linux 配好 GL_TEST_DB_* 后直接在对应目录运行 ctest -L integration。

## 数据库与 SQL 使用边界

Connector Smoke 只初始化驱动、报告版本，不 connect；主程序入口不访问数据库。Repository 集成测试才读取 GL_TEST_DB_*，创建全新隔离库并复用 schema/seed。缺少环境时跳过，不算验收通过，详见模块说明。

sql/schema.sql 要求 **MySQL 8.0.16+**，以强制执行 CHECK，当前四表均 InnoDB（含 GL-007 Outbox）。赛季持续时间为 (0,364天]，已有库新增 003 时长约束的兼容预检和手动步骤见 [T05 补充报告](21-gl007-t05-duration-boundaries.md)；已完成的 001/002 不重跑。脚本不含 CREATE DATABASE / USE / DROP / TRUNCATE，由调用者明确选择 schema。下例 YOUR_SELECTED_SCHEMA 必须替换为自行选定目标；重定向语法适用于 cmd/Bash，不直接用于 PowerShell：

```text
mysql --database=YOUR_SELECTED_SCHEMA --password < sql/schema.sql
mysql --database=YOUR_SELECTED_SCHEMA --password < sql/seed.sql
```

IF NOT EXISTS 保留已有表，不证明旧结构正确，也不作为 migration；DDL 不是整份脚本原子事务。seed 用事务和普通 INSERT，重复键报错，不覆盖原记录；批处理不使用 --force。连接中止时未提交事务回滚，交互 SOURCE 继续执行后续语句不等于遇错即停。

原三表中仅 score_reached_at 可空，CHECK 显式要求有场次时 IS NOT NULL AND >0；BOOLEAN 单独限制 0/1；外键不级联。新增 Outbox 的 completed_at 也可空，由 Pending/Completed 一致性 CHECK 约束，见 T04 文档。初始化阶段曾有 72 项 SQLite 离线适配检查，不能替代 MySQL 验证；之后真实 Repository 验收每个配置 122 项，数据见对应报告。
