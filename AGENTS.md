# 仓库指南

Terminal Activity 是支持 macOS、Windows x64 和 Linux amd64/arm64 的 C++20 终端监控工具，命令名为 `kpop`。AXTUI 渲染器与项目源码在同一仓库维护。安装、依赖和用户行为以 `README.md` 为准。

## 架构边界

- `src/sample.cpp`、`src/sample_windows.cpp`、`src/sample_linux.cpp` 和 `src/temperature.cpp` 负责平台数据与传感器。`src/sample.cpp` 仅用于 macOS；采样不得要求 root。
- `src/model.*` 只将连续快照转换为速率、历史和事件，不依赖 UI；速率行为应能用合成快照确定性测试。
- `src/live.*` 管理后台采样线程、暂停和发布；修改时保持停止、代次和失败传播语义。
- `src/main.cpp`、`dashboard.*`、`detail.*`、`wall.*`、`chip.*` 和 `format.*` 负责命令行与界面。
- `src/axtui/` 编译为独立的 `axtui` target，不得反向依赖应用头文件或 `activity_core`。修改其公共 API 时同步调用方和测试。
- 新项目实现加入 `CMakeLists.txt` 的 `activity_sources`；新 AXTUI `.cpp` 由 `src/axtui/*.cpp` glob 自动纳入。

## 验证与发布

本机是 Debian。完成修改后，用当前源码做 Release 构建并运行完整 CTest：

```sh
sudo apt-get install -y build-essential cmake pkg-config zlib1g-dev libpango1.0-dev fonts-dejavu-core  # 首次需要
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

通过后先装到临时文件再原子改名到 `~/.local/bin/kpop`，核对安装文件与构建产物的 SHA-256 一致，再运行安装后的 `--dump --no-network`。构建或测试失败时保留原安装版本。

```sh
install -m 755 build/kpop ~/.local/bin/.kpop.tmp.$$
mv -f ~/.local/bin/.kpop.tmp.$$ ~/.local/bin/kpop
sha256sum build/kpop ~/.local/bin/kpop
~/.local/bin/kpop --dump --no-network
```

新增测试放在 `tests/terminal_activity_test.cpp`，使用聚焦单一行为的 `static void` 函数并从 `main()` 调用。`real_readings()` 和 `live_sampler()` 依赖目标平台主机。界面可见变更需附 `--shot` 图片，并注明 macOS 或硬件相关限制。

实时界面需要支持 Kitty 图形协议的终端；无图形终端使用 `--dump` 或 `--shot`。Windows 使用 `install.ps1`，Linux 与 macOS 使用 `install.sh`。本机验证只覆盖 Linux 路径；macOS 与 Windows 行为以 CI 为准。

macOS 温度读取使用只读 AppleSMC 接口，该接口可能随 macOS 版本变化。

## 提交

每次完成修改并通过验证后提交一次。提交信息使用中文，主题简洁，不加前缀和结尾句号；每次提交只包含本次任务的改动。Pull Request 说明行为变更、验证结果和平台限制。
