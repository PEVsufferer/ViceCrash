# ViceCrash

*Open-source Windows x64 DirectX 12 `.asi` crash catcher, D3D12 DRED GPU-fault analyzer, and diagnostic viewer.*

[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%20x64-0078D6)
![DirectX 12 / DRED 1.2](https://img.shields.io/badge/DirectX%2012-DRED%201.2-107C10)
[![Release: v1.0.0](https://img.shields.io/badge/Release-v1.0.1-orange)](https://github.com/PEVsufferer/ViceCrash/releases/tag/v1.0.1)

## What It Does at a Glance

- 🛡️ **Zero-config crash catcher.** `ViceCrash.asi` installs vectored and unhandled exception handlers and
  writes a `.log` + `.json` report and a `.dmp` minidump when the game dies.
- 🖥️ **GPU hang and page-fault breadcrumbs.** Turns on D3D12 DRED and records what the GPU was doing when the
  device was removed.
- 🧠 **Plain-English diagnosis.** The viewer names a probable cause and the first fix to try.
- 🔍 **Pre-flight mod scan.** Finds conflicts and problem files in your game folder before you launch.
- 📋 **1-click bug report.** Copies Discord / GitHub Markdown with Windows account names scrubbed from paths.

## 30-Second Quick Start

You need an x64 ASI loader in your game folder.

1. Download `ViceCrash.asi` and `ViceCrashUI.exe` from the
   [latest release](https://github.com/PEVsufferer/ViceCrash/releases/latest).
2. Drop **both** into the folder your `.asi` plugins load from.
3. Play. If the game crashes, the viewer pops open by itself.

Reports are kept in `ViceCrashLogs\` beside the `.asi` (in `%TEMP%` if that folder is not writable). To check a
setup without crashing, run `ViceCrashUI.exe`, open **Pre-Flight Scan** and pick the game folder.

> [!IMPORTANT]
> Share reports with **Copy Safe Discord / GitHub Report**. The raw `.log` and `.json` files are **not**
> scrubbed: they contain full paths, some mod-tool environment variables and config file lines. The `.dmp` also
> holds pieces of the game's memory; only send it to someone you trust.

## What You Get

A mod writing through a null pointer (from the test suite):

> **[CRITICAL] Mod crash: test_mod.asi**
> The game crashed with ACCESS_VIOLATION (write of 0x0), a null pointer. The fault is inside test_mod.asi.
> **Recommended fix:** Update test_mod.asi to a version made for your game build, or remove it.

<details>
<summary>The raw report behind it</summary>

```
ViceCrash v1.0.1 by PEVsufferer — https://github.com/PEVsufferer/ViceCrash — Licensed under GNU GPL-3.0

[Report]
version=1.0.1
kind=unhandled
...
[Exception]
code=0xC0000005
name=ACCESS_VIOLATION
address=0x7FF8C12812C7
module=test_mod.asi
rva=0x12C7
access=write
target=0x0
...
[Stack]
frame=test_mod.asi|0x12C7|ModWriteNull+0x7|
frame=crash_test.exe|0x4304||
frame=KERNEL32.DLL|0x2DDA7|BaseThreadInitThunk+0x17|
```

A report also holds registers, loaded modules, GPU / VRAM / CPU / RAM / Windows build, DXGI hooks and DRED data.

</details>

## Limitations

- **Not yet tested against a shipping title.** Unit tests use their own host process and the WARP software GPU.
- Hardware check (RTX 3060 Ti, driver 617.42): a forced device removal gave correct breadcrumbs, but the driver
  reported it as a hang, with no page-fault address, resource names or marker names.
- `__fastfail` (`0xC0000409`, including `abort()` and buffer-security checks) cannot be caught in-process.
- A GPU report needs ViceCrash to load before the game creates its D3D12 device, and the game or a mod to call
  `GetDeviceRemovedReason`.
- The diagnosis is a set of rules, not proof. Treat it as the first thing to try.

## Technical Details

<details>
<summary><b>Architecture</b></summary>

The code inside the crashing game does as little as possible; everything that parses, guesses or draws runs in
a separate process.

```
game process                                  separate process
+-------------------------------+             +--------------------------------+
| ViceCrash.asi                 |  .log/.json | ViceCrashUI.exe                |
|  exception filter + VEH       | ----------> |  parser -> diagnosis rules     |
|  D3D12 hook -> DRED           |   --crash   |  Win32 + D3D11 + Dear ImGui    |
|  pre-made writer thread       |             |  pre-flight scanner, export    |
+-------------------------------+             +--------------------------------+
```

- The crash path uses static buffers and raw `CreateFileW` / `WriteFile`. Exception, registers and a raw stack
  are flushed first; DbgHelp (which allocates) runs after, so a damaged heap costs symbols, not the report.
- Stack overflow and heap corruption are reported from the vectored handler. Other faults are reported only when
  nothing handled them.
- The D3D12 hook patches `D3D12CreateDevice` in export and import tables. Devices created through
  `ID3D12DeviceFactory`, or through a pointer cached before ViceCrash loaded, are not intercepted.
- `std::terminate` handlers are per C runtime. Game and mod release builds rarely ship symbols.
- Both binaries carry a version resource and a read-only `.pevinfo` section naming project, author and license.

| Path | Contents |
| --- | --- |
| `src/asi/` | the catcher |
| `src/ui/` | viewer; `diagnosis_rules.cpp` holds the cause/fix rules |
| `src/common/` | attribution, version resource |
| `tests/` | crash scenarios, parser and rule checks, pre-flight scan |

</details>

<details>
<summary><b>Environment variables and output paths</b></summary>

| Variable | Effect |
| --- | --- |
| `VICECRASH_LOG_DIR` | Write reports somewhere else. |
| `VICECRASH_NO_UI` | Do not open the viewer. |
| `VICECRASH_FIRST_CHANCE=1` | Report access violations, illegal instructions and divide-by-zero the moment they are raised, even if later handled. Use when the game swallows its own crash. |

</details>

<details>
<summary><b>Build from source</b></summary>

Needs Visual Studio 2022 or newer with the C++ workload, CMake 3.20+, and git (CMake fetches Dear ImGui).

```
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

`build\bin\ViceCrashFaultTest.exe` removes the real GPU device on purpose. Save your work before running it.

Output is in `build\bin\`.

</details>

## More DirectX 12 & .asi Tools by PEVsufferer

| Tool | What it does |
| --- | --- |
| [ViceASI](https://github.com/PEVsufferer/ViceASI) | Small, auditable x64 `.asi` loader with a Setup & Plugin Manager. |
| [ViceCam](https://github.com/PEVsufferer/ViceCam) | DirectX 12 freecam, teleport and benchmark-tour overlay for controller and keyboard/mouse. |
| **[ViceCrash](https://github.com/PEVsufferer/ViceCrash)** (this repo) | Crash catcher, D3D12 DRED GPU-fault analyzer and diagnostic viewer. |
| [ViceMon](https://github.com/PEVsufferer/ViceMon) | In-process DirectX 12 performance overlay and FrameView-compatible CSV benchmarker. |
| [VImenu](https://github.com/PEVsufferer/VImenu) | Single-player, offline mod menu and trainer overlay for DirectX 12. |

## License & Credits

Copyright (C) 2026 **PEVsufferer**. Licensed under the [GNU General Public License v3.0](LICENSE)
(GPL-3.0-or-later).

The viewer uses [Dear ImGui](https://github.com/ocornut/imgui) (MIT, Omar Cornut); see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
