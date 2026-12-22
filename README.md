<p align="center"><img src="assets/banner.png" alt="ViceCrash — part of ViceSuite" width="100%"></p>

> Part of **[ViceSuite](https://github.com/PEVsufferer/ViceSuite)**: [ViceASI](https://github.com/PEVsufferer/ViceASI) · **ViceCrash** · [ViceMon](https://github.com/PEVsufferer/ViceMon) · [ViceCam](https://github.com/PEVsufferer/ViceCam) · [VImenu](https://github.com/PEVsufferer/VImenu) · [ViceDrive](https://github.com/PEVsufferer/ViceDrive). Settings and logs live in `%LOCALAPPDATA%\ViceSuite\ViceCrash\`.

# ViceCrash

*Open-source Windows x64 DirectX 12 `.asi` crash catcher, D3D12 DRED GPU-fault analyzer, and diagnostic viewer.*

[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%20x64-0078D6)
![DirectX 12 / DRED 1.2](https://img.shields.io/badge/DirectX%2012-DRED%201.2-107C10)
[![Release: v1.2.1](https://img.shields.io/badge/Release-v1.2.1-orange)](https://github.com/PEVsufferer/ViceCrash/releases/tag/v1.2.1)

## What It Does at a Glance

- 🛡️ **Zero-config crash catcher.** `ViceCrash.asi` installs vectored and unhandled exception handlers and
  writes a `.log` + `.json` report and a `.dmp` minidump when the game dies.
- 🖥️ **GPU hang and page-fault breadcrumbs.** Turns on D3D12 DRED and records what the GPU was doing when the
  device was removed.
- 🧠 **Plain-English diagnosis.** The viewer names a probable cause and the first fix to try.
- 📊 **VRAM and system snapshot.** Video memory usage against budget (flagged `[VRAM OVER-BUDGET]`), GPU and
  driver version, Windows build and process memory.
- 🧩 **Plugin and hook DLL inventory.** Every `.asi`, DXGI / Direct3D runtime, overlay and proxy DLL with base,
  size, version and a truncated SHA-256, so two builds of a mod can be told apart. GPU driver DLLs are not
  hashed; the full module list still gives their versions.
- 🎯 **Module+offset call stacks.** `plugin.asi+0x12C7`, with function and line when the plugin ships its `.pdb`
  beside it.
- 🗂️ **Easy triage.** Drag a `.log`, `.json` or `.dmp` onto the viewer, and click through recent crashes in the
  **History** sidebar.
- 🔍 **Pre-flight mod scan.** Finds conflicts and problem files in your game folder before you launch.
- 📋 **1-click bug report.** **Copy Markdown Report** builds a GitHub-issue summary with Windows account names
  scrubbed from paths.

## 30-Second Quick Start

You need an x64 ASI loader in your game folder.

1. Download `ViceCrash.asi` and `ViceCrashUI.exe` from the
   [latest release](https://github.com/PEVsufferer/ViceCrash/releases/latest).
2. Drop **both** into the folder your `.asi` plugins load from. `ViceCrash.ini` is optional.
3. Play. If the game crashes, the viewer pops open by itself.

Reports are kept in `%LOCALAPPDATA%\ViceSuite\ViceCrash\ViceCrashLogs\` (never the game folder; `%TEMP%` if that is not writable). To check a
setup without crashing, run `ViceCrashUI.exe`, open **Pre-Flight Scan** and pick the game folder.

> [!IMPORTANT]
> Share reports with **Copy Markdown Report**. In the `.log` and `.json`, the account name in `\Users\<name>\`
> paths is replaced with `<user>`, but they still contain other full paths, some mod-tool environment variables
> and config file lines. The `.dmp` is **not** redacted and holds pieces of the game's memory; only send it to
> someone you trust.

## What You Get

A mod writing through a null pointer (from the test suite):

> **[CRITICAL] Mod crash: test_mod.asi**
> The game crashed with ACCESS_VIOLATION (write of 0x0), a null pointer. The fault is inside test_mod.asi.
> **Recommended fix:** Update test_mod.asi to a version made for your game build, or remove it.

<details>
<summary>The raw report behind it</summary>

```
ViceCrash v1.2.0 by PEVsufferer — https://github.com/PEVsufferer/ViceCrash — Licensed under GNU GPL-3.0

[Report]
version=1.2.0
kind=unhandled
...
[Exception]
code=0xC0000005
name=ACCESS_VIOLATION
address=0x7FF8C1281CA7
module=test_mod.asi
rva=0x1CA7
access=write
target=0x0
...
[Stack]
frame=test_mod.asi+0x1CA7|ModWriteNull+0x7|
frame=crash_test.exe+0x663A||
frame=KERNEL32.DLL+0x2DDA7|BaseThreadInitThunk+0x17|
```

A report also holds registers, loaded modules, the fingerprint inventory, GPU / driver / VRAM / CPU / RAM /
process memory / Windows build, DXGI hooks and DRED data.

</details>

## Limitations

- **Not yet tested against a shipping title.** Unit tests use their own host process and the WARP software GPU.
- Hardware check (RTX 3060 Ti, driver 617.42): a forced device removal gave correct breadcrumbs, but the driver
  reported it as a hang, with no page-fault address, resource names or marker names. With v1.1.0 the same run
  recorded the GPU name, driver release, VRAM budget and fingerprints correctly.
- `__fastfail` (`0xC0000409`, including `abort()` and buffer-security checks) cannot be caught in-process.
- A GPU report needs ViceCrash to load before the game creates its D3D12 device, and the game or a mod to call
  `GetDeviceRemovedReason`.
- A `.dmp` opened without its `.log` shows the exception and module list only, no call stack.
- After a device removal the VRAM figures are the last sample taken before it (at most a second or so old).
- `CaptureInfoQueue` needs the Windows "Graphics Tools" optional feature, watches only the game's first D3D12
  device, and has been tested only without that feature installed (it then reports itself unavailable).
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
- `std::terminate` handlers are per C runtime. Game and mod release builds rarely ship symbols; a `.pdb` beside a
  `.asi` is picked up automatically. No symbol server is contacted.
- Both binaries carry a version resource and a read-only `.pevinfo` section naming project, author and license.

| Path | Contents |
| --- | --- |
| `src/asi/` | the catcher |
| `src/ui/` | viewer; `diagnosis_rules.cpp` holds the cause/fix rules |
| `src/common/` | attribution, version resource |
| `tests/` | crash scenarios, parser and rule checks, pre-flight scan |

</details>

<details>
<summary><b>Settings, environment variables and output paths</b></summary>

`ViceCrash.ini`, in `%LOCALAPPDATA%\ViceSuite\ViceCrash\` (a copy beside `ViceCrash.asi` is still read if that one is missing):

| Setting | Effect |
| --- | --- |
| `CaptureInfoQueue=1` | Turn on the D3D12 debug layer and put the last 64 validation warnings / errors in the report. Slows the game; needs "Graphics Tools". Default `0`, which adds nothing at run time. |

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

## Security & Verification

- **Offline, single-player only:** `ViceCrash.asi` and `ViceCrashUI.exe` link no networking libraries, contact no symbol servers, and send no telemetry. Reports stay local under `%LOCALAPPDATA%\ViceSuite\ViceCrash\ViceCrashLogs\`. Do not use ViceCrash online or alongside anti-cheat software.
- **License:** Licensed under **GPL-3.0-or-later** (see [LICENSE](LICENSE)); third-party attributions (Dear ImGui, MIT) are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **Verify downloads:** Every release includes `SHA256SUMS.txt` and GitHub build-provenance attestations:

```powershell
Get-FileHash .\ViceCrash-v<version>-win64.zip -Algorithm SHA256
gh attestation verify .\ViceCrash-v<version>-win64.zip --owner PEVsufferer
```

## More DirectX 12 & .asi Tools by PEVsufferer

| Tool | What it does |
| --- | --- |
| [ViceASI](https://github.com/PEVsufferer/ViceASI) | Small, auditable x64 `.asi` loader with a Setup & Plugin Manager. |
| [ViceCam](https://github.com/PEVsufferer/ViceCam) | DirectX 12 freecam, teleport and benchmark-tour overlay for controller and keyboard/mouse. |
| **[ViceCrash](https://github.com/PEVsufferer/ViceCrash)** (this repo) | Crash catcher, D3D12 DRED GPU-fault analyzer and diagnostic viewer. |
| [ViceMon](https://github.com/PEVsufferer/ViceMon) | In-process DirectX 12 performance overlay and FrameView-compatible CSV benchmarker. |
| [VImenu](https://github.com/PEVsufferer/VImenu) | Single-player, offline mod menu and trainer overlay for DirectX 12. |
| [ViceDrive](https://github.com/PEVsufferer/ViceDrive) | Digital vehicle dash and custom car radio overlay for DirectX 12. |
| [ViceSuite](https://github.com/PEVsufferer/ViceSuite) | Hub for all six: unified keymap, `%LOCALAPPDATA%\ViceSuite\` layout and the all-in-one bundle. |

## License & Credits

Copyright (C) 2026 **PEVsufferer**. Licensed under the [GNU General Public License v3.0](LICENSE)
(GPL-3.0-or-later).

The viewer uses [Dear ImGui](https://github.com/ocornut/imgui) (MIT, Omar Cornut); see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Free & open source forever — if you'd like to help cover dev costs or buy me a coffee, [Ko-fi](https://ko-fi.com/devsott) is open (totally optional!).
