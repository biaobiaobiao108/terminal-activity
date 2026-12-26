<div align="center">

# Terminal Activity
### A live, chip-inspired activity monitor for macOS, Windows and Linux terminals. Explore CPU cores, memory, network, CPU cycles and processes.

[![CI](https://github.com/biaobiaobiao108/terminal-activity/actions/workflows/ci.yml/badge.svg)](https://github.com/biaobiaobiao108/terminal-activity/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/biaobiaobiao108/terminal-activity?color=4ade80)](https://github.com/biaobiaobiao108/terminal-activity/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![macOS | Windows | Linux](https://img.shields.io/badge/platform-macOS%20%7C%20Windows%20%7C%20Linux-lightgrey)


<img width="3344" height="2160" alt="image" src="https://github.com/user-attachments/assets/9df7a44c-5059-465a-ac94-e9a9f46a0178" />

</div>

## Install

Download the executable for your platform from [Releases](https://github.com/biaobiaobiao108/terminal-activity/releases). Verify its SHA-256 against `SHA256SUMS`. On Windows, rename it to `kpop.exe`. On macOS and Linux, rename it to `kpop` and run `chmod +x kpop`. Place the executable in a directory on your PATH.

| Executable | Platform |
| --- | --- |
| `kpop-macos-arm64` | macOS 13+ on Apple Silicon |
| `kpop-windows-amd64.exe` | Windows x64 |
| `kpop-linux-amd64` | Linux x86-64 |
| `kpop-linux-arm64` | Linux AArch64 |

Linux binaries are built on Ubuntu 24.04. Install the PangoCairo runtime and a monospace font (`sudo apt install libpangocairo-1.0-0 fonts-dejavu-core` on Ubuntu).

### Build dependencies

All source builds require CMake 3.20+, C++20 and zlib.

- macOS requires Xcode Command Line Tools.
- Linux amd64 and arm64 use PangoCairo. On Ubuntu run `sudo apt install build-essential cmake pkg-config zlib1g-dev libpango1.0-dev fonts-dejavu-core`.
- Windows x64 requires Visual Studio 2022 with Desktop development with C++ and vcpkg. Set `VCPKG_ROOT`, run `vcpkg install zlib:x64-windows-static-md`, then run `.\install.ps1` from the checkout. The executable installs to `$HOME\local\bin`.

### macOS and Linux

The installer downloads the source, builds for your system, and installs `kpop` in `~/.local/bin`:

```sh
curl -fsSL https://raw.githubusercontent.com/biaobiaobiao108/terminal-activity/main/install.sh | sh
```

If the command isn't found after installation, add `~/.local/bin` to your shell's `PATH`. To install elsewhere, download the script and set `TERMINAL_ACTIVITY_INSTALL_DIR` before running it.

## Run

```sh
kpop
kpop --dump
kpop --no-network
kpop --shot activity.png --size 120x40
kpop --profile profile.jsonl
kpop --help
```

`--shot` samples for about five seconds before drawing, so its charts have history.

Unavailable readings appear as — or are hidden. No administrator rights are required to run the monitor.

| Platform | Process memory | Other counters |
| --- | --- | --- |
| macOS | Footprint | AppleSMC temperatures where supported, nettop process traffic |
| Linux | RSS | hwmon CPU/GPU temperatures on supported drivers, process disk I/O when readable, user-mode cycles and instructions for process leaders when perf permits |
| Windows | Working set | Process cycles and total physical disk throughput, GPU temperature via the vendor user-mode library (AMD ADL, NVIDIA NVML, Intel IGCL) where exposed. No IPC, load average, CPU temperature or per-process disk readings |

Linux and Windows report available physical memory and interface traffic. Process network throughput is unavailable. Connection ownership depends on permissions. On Windows use a terminal that passes Kitty graphics through the console, such as Rex.

The live interface requires a terminal with the Kitty graphics protocol, such as Rex, Ghostty, Kitty or WezTerm. It reads local system information and does not need root. `--dump` and `--shot` don't require a graphics-capable terminal.

Click a card or press **1–4** to inspect it. Use **←/→** to change CPU core, **Enter** on a process for details, **/** to filter, **e** for activity events, and **s** to change sort. Space pauses and **q** quits.

The process list starts focused. Use **j/k** to move through lists, **gg** (within one second) or **G** to jump to the first or last item, and **Ctrl+u/d** to move half a page. **l** opens a process or associated event target. **h** goes back. In CPU details **h/l** change cores and **Esc** goes back. The filter accepts these letters as text.

In the focused process list or process details, press **Shift+K** (uppercase **K**) and check the PID and name in the footer. Press **Enter** within three seconds to terminate that process. **Esc** cancels. Other input, a target change or timeout also cancels. A terminal that sends uppercase text cannot distinguish Caps Lock from Shift. Windows forcibly terminates the process, which can discard unsaved changes. macOS and Linux send SIGTERM, which a process can handle or ignore. Linux requires pidfd support. The monitor uses your current permissions.

In the live view, CPU, memory, interface and process rates update every sample. Temperatures and per-process network refresh every 4 intervals (2–60 seconds); connections and sockets refresh every 8 intervals (4–120 seconds). A slow reading never blocks the fast rates.

`--profile <file>` writes one JSON line every 5 seconds and on exit, with CPU time, memory, sampling times and platform work counts. To investigate spikes, compare slow sample maxima and platform timings with full repaint counts, peak paint and presentation times, compression input bytes, tile cache size, transfer bytes and image retries. It is off by default and writes only to that file.

Colors follow terminal-reported theme colors and refresh while running. Some terminals, including Rex 1.0.2, don't report their exact background and foreground; in those cases the monitor approximates them using ANSI palette colors 0 and 7. The event history and process charts last only for the current run.

## Build from source

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/kpop
```

**AXTUI**, kpop's C++ TUI renderer, is maintained in `src/axtui` and built with the application; no separate package is required.
