# 仓库指南

Terminal Activity 是支持 macOS、Windows amd64 和 Linux amd64/arm64 的 C++20 终端监控工具，AXTUI 渲染器与项目源码在同一仓库维护。

## 项目结构与模块组织

- `src/sample*.cpp` 按平台读取系统数据；`src/model.*` 将快照转换为速率；`src/live.*` 运行后台采样器；`src/temperature.*` 读取硬件传感器。
- `src/main.cpp` 负责命令行参数解析。界面代码位于 `dashboard.*`、`detail.*`、`wall.*`、`chip.*`、`palette.hpp` 和 `format.*`。
- `tests/terminal_activity_test.cpp` 包含测试可执行文件。
- `src/axtui/` 是仓库内维护的 TUI 渲染器，保留独立的 `axtui` CMake target；修改公共 API 时同步调用方和测试。
- `CMakeLists.txt`、`install.sh` 和 `README.md` 定义构建、安装及用户可见行为。

新增项目实现文件时，将其加入 `CMakeLists.txt` 中显式的 `activity_sources` 列表；新增 AXTUI 实现文件由 `src/axtui/*.cpp` glob 纳入 `axtui` target。

## 构建、测试与开发命令

依赖 CMake 3.20+、C++20 和 zlib。平台依赖见 README.md。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/kpop --dump
./build/kpop --shot activity.png --size 120x40
./build/kpop
```

无终端界面测试使用 `--dump` 或 `--shot`。实时界面需要支持 Kitty 图形协议的终端，例如 Ghostty、Kitty、Rex 或 WezTerm。无需网络采样时添加 `--no-network`。

## 代码风格与命名约定

项目代码使用 C++20、两个空格缩进和 `terminal_activity` 命名空间。类型使用 `PascalCase`，函数和变量使用 `snake_case`，常量使用 `k` 前缀。头文件扩展名为 `.hpp`，使用 `#pragma once`，仅用于实现的辅助函数放在匿名命名空间中。沿用现有 include 顺序和简洁注释风格。CMake 启用 `-Wall -Wextra -Wpedantic`；仓库未配置格式化器或 Linter。

## 测试规范

每次完成修改后，在 Windows 上用当前工作区源码编译最新的 Release 版供用户测试。完整 CTest 通过后，将本次构建的 `kpop.exe` 安装到 `C:\Users\biaob\local\bin\kpop.exe`，核对安装文件与构建产物的 SHA-256，并运行安装后的 `--dump --no-network` 验证。构建或测试失败时保留原版本。

测试使用本地 `CHECK` 宏和 `axtui::Tester`。新增聚焦单一行为的 `static void` 测试函数，名称应描述被验证的行为，例如 `temperature_readings()`，并在 `main()` 中调用。速率测试优先使用合成快照以保证确定性；`real_readings()` 和 `live_sampler()` 需要目标平台主机。仓库未设置覆盖率阈值。提交变更前运行完整 CTest 测试套件。

## 提交与 Pull Request 规范

每次完成修改并通过验证后，执行一次 Git 提交。提交信息使用中文，主题简洁，不加前缀和结尾句号，例如 `显示 CPU 和 GPU 温度`。每次提交只包含本次任务的改动。

Pull Request 应说明行为变更，列出验证命令和结果；界面可见变更需附截图或 `--shot` 图片。注明 macOS 或硬件相关限制；仓库未配置 Pull Request 模板。

## 平台说明

Windows 使用 install.ps1，Linux 与 macOS 使用 install.sh。macOS 温度读取使用只读 AppleSMC 接口，该接口可能随 macOS 版本变化。采样不得要求 root 权限。
