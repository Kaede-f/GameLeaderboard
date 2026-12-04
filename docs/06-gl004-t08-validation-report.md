# GL-004-T08 提交前缺陷修复与验收

执行日期：2026-12-04。分支：feature/GL-004-mysql-repository。解决上一轮审查的 1 项 P1、3 项 P2；未 commit、push 或创建 PR。

## 修复方案

| 原问题 | 修复 |
| --- | --- |
| P1：公共工程强制依赖被忽略的个人 PowerShell 工具目录 | 删除公共 cmake/VerifyWindowsBuildTools.cmake 及其强制 include；公共 presets 不再指定工具 PATH、二进制缓存或固定 PowerShell 版本。本机原保护逻辑迁入被忽略的 CMakeLocalBuildTools.cmake，由本机 CMakeLocalEnvironment.cmake 加载 |
| P2：公开文档包含个人路径、代理及实际连接信息 | 新开发环境流程使用 VSINSTALLDIR/VCPKG_ROOT 等标准变量；代理和路径只在本机配置；数据库入口、账户及确切测试库名以占位符展示，真实值仅留在被忽略的验证记录 |
| P2：CMake 最低版本与功能不一致 | CMakeLists 和 presets 的 cmakeMinimumRequired 统一为 3.24，覆盖所用 top-level includes、--fresh、JUnit 功能 |
| P2：行尾空白 | 清理已跟踪文本文件的全部行尾空白；原 Markdown 双空格换行改为显式 br，保留展示语义 |

公共代码仅保留可选加载 CMakeLocalEnvironment.cmake 的入口，没有该本地文件也能配置。已有工作区仍使用同一份 vcpkg、安装目录、下载目录、工具版本及二进制缓存。没有移动、删除或重装依赖，没有改变全局系统配置。

新开发者准备步骤及独立 vcpkg 的本机预设示例已写入 [开发环境文档](03-development-environment.md)。首次安装可能由 vcpkg 下载/编译依赖，不要求复制个人目录。缓存工具 ABI 不同可能产生合理重编，不保证不同机器或版本的缓存通用。

## 修改文件范围

- .gitignore：忽略新的本机工具脚本。
- CMakeLists.txt、CMakePresets.json：最低版本统一，移除公共机器缓存绑定。
- 删除 cmake/VerifyWindowsBuildTools.cmake 的公共版本；其本机副本不暂存。
- docs/03-development-environment.md：重写通用环境准备、缓存兼容策略和验证边界。
- docs/05-gl004-validation-report.md：保留实测版本、数量与结论，脱敏实际连接及测试库名。
- docs/06-gl004-t08-validation-report.md：本轮记录。
- docs/01-requirements.md、docs/02-technical-research.md：仅将原行尾双空格换行替换为 br。
- src/repository/MySqlPlayerRepository.cpp/.h、src/service/RankCalculator.cpp、src/service/RankingEncoder.cpp：仅清理行尾空白。

另外更新被 Git 忽略的 CMakeLocalEnvironment.cmake，并创建 CMakeLocalBuildTools.cmake 以保护当前机器 ABI；不进入公开仓库。模型、SQL 表结构、Repository 接口及业务逻辑未变，受保护核心源码、模型与 SQL 按行尾空白及换行归一化后与修改前完全一致。

## 独立源码目录验证

因当前 GL-004 修改尚未 commit，不能把 HEAD 克隆结果当作待提交版本。使用 git checkout-index 将暂存快照导出到独立的 out/gl004-t08-validation/fresh-source；该目录不包含原工作区的本机配置、固定 PowerShell 目录或被移除的工具检查模块，使用自身的构建目录。

| 验证 | 实际结果 |
| --- | --- |
| 不包含 CMakeLocalEnvironment.cmake、本机工具目录及公共固定版本检查 | 通过 |
| 公共 x64-debug preset 配置 | 通过 |
| 所有可执行目标编译链接 | 通过 |
| 4 个无数据库 CTest 目标 | 4/4，通过，无跳过 |

为避免重复下载、编译或改动已有安装，该独立配置通过命令行只读指定已安装的依赖目录，并设置 VCPKG_MANIFEST_INSTALL=OFF。启动环境未带入本机代理/缓存变量或原工具 PATH。它证明源码与公共配置不依赖个人文件；**不是零缓存联网首次安装验收，也不是已提交分支的 git clone 验收**。首次联网安装、另一台机器及 Linux 构建均未运行，不标为通过。

新目录测试不连接数据库；本工作区的真实数据库回归如下。

## Debug / Release 回归

实测工具与前轮一致：VS Community 2026 18.10.2、MSVC 14.51.36231、CMake 4.3.1-msvc1、Ninja、Windows x64、Connector/C++ Classic API 9.7.0、x64-windows-static-md。实际编译命令确认 C++20、/utf-8、Debug /MDd、Release /MD。

| 项目 | Debug | Release |
| --- | --- | --- |
| 配置与构建 | 通过 | 通过 |
| RankCalculatorTest | 147/147 | 147/147 |
| RankingEncoderTest | 9,387/9,387 | 9,387/9,387 |
| 测试库名称保护 | 17/17 | 17/17 |
| Connector Smoke | 1/1 | 1/1 |
| 真实 MySQL 集成验证 | 122/122 | 122/122 |
| CTest 目标 | 5/5 | 5/5 |
| 最终失败 / 跳过 | 0 / 0 | 0 / 0 |

每个配置实际运行全部五个目标。数据库目标分别约 49.50 秒、49.67 秒；真实服务仍为 MySQL Community Server 8.0.27。凭据只从环境变量读取，每次新建独立测试库；未操作开发库、未增权。CLIENT_FOUND_ROWS 的默认/false/true 三种模式九个返回值及业务连接相同数据更新均再次通过。

本轮 vcpkg 已安装检查耗时分别约 1.31 毫秒、1.17 毫秒，没有依赖源码包重建，已有 96 个二进制缓存归档继续保留。

## 暂存区复查

已更新暂存区，git diff --cached --check 返回 0。复查 23 个暂存变更及全部 36 个索引文件，未发现真实凭据、个人绝对路径、具体代理/连接入口或不应提交的缓存产物，行尾空白为 0。最终结果及敏感信息扫描记录保存在本地 out/gl004-t08-validation。扫描覆盖暂存文本、已配置敏感值的精确匹配、常见密钥/Token 格式、个人绝对路径、实际连接入口，以及编译/IDE/依赖缓存路径。只记录位置与状态，不输出真实凭据。

## 验证限制与剩余风险

- VS 当前 main.cpp 存在未保存编辑。本轮只读确认状态，未触发可能自动保存用户文档的 IDE Build All，也未保存或关闭其内容。本轮构建结果对应磁盘/暂存代码，不能声称已再次在 IDE 点击构建或调试。原有 VS preset、工具链和本机缓存保护已保留；此前 IDE 验证属于历史证据。
- 完全无缓存的联网依赖安装、不同机器、Linux、x86 尚未实际验收。
- 并发、跨语句事务、服务器重启恢复、性能与运行时泄漏工具检测仍未运行，与前轮边界一致。
- 当前机器的旧缓存仍依赖其 ABI 兼容环境；未来主动升级编译器或辅助工具可能触发重编。本机忽略文件丢失时可重新准备缓存环境，但公共新检出不会再因该文件缺失而直接报错。

原始日志、JUnit、独立目录结果、业务完整性及最终安全扫描在 out/gl004-t08-validation；确切测试库名和本机路径不写入公开报告。测试库保留供用户自行审计，未自动清理。
