// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// End to end: a child process loads ViceCrash.asi and dies; the parent reads what it wrote.
// Usage: crash_test <rules|av|stack|heap|handled|tdr|plugin|infoqueue> <ViceCrash.asi> <test_mod.asi> [child]
#include "check.hpp"
#include "core.hpp"
#include "report_util.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstring>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

volatile int g_sink = 0;

int Recurse(int depth) {
    volatile char page[4096] = {};
    page[depth % 4096] = static_cast<char>(depth);
    if (g_sink == -1) return 0;  // never true; keeps the compiler from rejecting the recursion
    return Recurse(depth + 1) + page[0];
}

int Child(const std::wstring& scenario, const wchar_t* asi, const wchar_t* mod) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    HMODULE catcher = LoadLibraryW(asi);
    if (!catcher) return 10;
    auto initialize = reinterpret_cast<void (*)()>(GetProcAddress(catcher, "InitializeASI"));
    if (!initialize) return 11;
    initialize();

    if (scenario == L"plugin") {
        HMODULE broken = LoadLibraryW(mod);
        if (!broken) return 12;
        reinterpret_cast<void (*)()>(GetProcAddress(broken, "ModCrashInternal"))();
    } else if (scenario == L"infoqueue") {
        ID3D12Device5* device = nullptr;
        IDXGIFactory4* factory = nullptr;
        IDXGIAdapter* warp = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return 13;
        // A buffer of width 0 is invalid: the debug layer records an error.
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 0, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ID3D12Resource* buffer = nullptr;
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                        IID_PPV_ARGS(&buffer));
        device->RemoveDevice();
        return device->GetDeviceRemovedReason() == S_OK ? 15 : 0;
    } else if (scenario == L"av") {
        HMODULE broken = LoadLibraryW(mod);
        if (!broken) return 12;
        reinterpret_cast<void (*)()>(GetProcAddress(broken, "ModWriteNull"))();
    } else if (scenario == L"stack") {
        g_sink = Recurse(0);
    } else if (scenario == L"heap") {
        void* p = HeapAlloc(GetProcessHeap(), 0, 64);
        HeapFree(GetProcessHeap(), 0, p);
        HeapFree(GetProcessHeap(), 0, p);
    } else if (scenario == L"handled") {
        // A fault the program handles itself must not produce a report.
        __try {
            static volatile int* target = nullptr;
            g_sink = *target;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    } else if (scenario == L"tdr") {
        // The static import of D3D12CreateDevice exercises the import-table hook.
        IDXGIFactory4* factory = nullptr;
        IDXGIAdapter* warp = nullptr;
        ID3D12Device5* device = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return 13;
        Sleep(1500);  // let the monitor thread sample VRAM
        if (device->GetDeviceRemovedReason() != S_OK) return 14;
        device->RemoveDevice();
        if (device->GetDeviceRemovedReason() == S_OK) return 15;
        return 0;
    }
    return 20;  // the scenario should have crashed
}

// Runs one child and returns the reports it left.
std::vector<fs::path> Run(const std::wstring& scenario, const wchar_t* asi, const wchar_t* mod,
                          DWORD& exitCode) {
    const fs::path logs = fs::temp_directory_path() / (L"vicecrash_test_" + scenario);
    std::error_code ec;
    fs::remove_all(logs, ec);
    SetEnvironmentVariableW(L"VICECRASH_LOG_DIR", logs.c_str());
    SetEnvironmentVariableW(L"VICECRASH_NO_UI", L"1");
    SetEnvironmentVariableW(L"VICTORY_TEST_FLAG", L"on");

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(self) + L"\" " + scenario + L" \"" + asi + L"\" \"" + mod + L"\" child";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    exitCode = 0xFFFFFFFF;
    if (CreateProcessW(self, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process)) {
        if (WaitForSingleObject(process.hProcess, 90000) == WAIT_TIMEOUT) TerminateProcess(process.hProcess, 99);
        GetExitCodeProcess(process.hProcess, &exitCode);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    std::vector<fs::path> reports;
    for (fs::directory_iterator it(logs, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == L".log") reports.push_back(it->path());
    return reports;
}

// Puts copies of the given files into a fresh folder under %TEMP%.
fs::path Stage(const wchar_t* name, std::initializer_list<fs::path> files) {
    const fs::path folder = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder, ec);
    for (const fs::path& file : files)
        fs::copy_file(file, folder / file.filename(), fs::copy_options::overwrite_existing, ec);
    return folder;
}

void WriteText(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

void Units() {
    // Path redaction, as used by the catcher (fixed buffer) and the viewer.
    char out[64];
    vc::RedactUserPaths("C:\\Users\\Jane Doe\\x.asi|d:/users/bo/y", out, sizeof(out));
    CHECK(std::string(out) == "C:\\Users\\<user>\\x.asi|d:/users/<user>/y");
    vc::RedactUserPaths("C:\\Users\\bo", out, 12);
    CHECK(std::string(out) == "C:\\Users\\<u");  // truncated, never overrun
    vc::RedactUserPaths("superusers/x", out, sizeof(out));
    CHECK(std::string(out) == "superusers/x");

    // VRAM over-budget classification.
    const auto gpu = [](const char* usage) {
        return vc::ParseReport(std::string("[Gpu]\r\nlocalUsage=") + usage + "\r\nlocalBudget=1000\r\n");
    };
    CHECK(!vc::VramOverBudget(gpu("960")));
    CHECK(!vc::VramOverBudget(gpu("1000")));
    CHECK(vc::VramOverBudget(gpu("1001")));
    CHECK(!vc::VramOverBudget(vc::ParseReport("")));
    CHECK(vc::Diagnose(gpu("960")).front().title == "Video memory is oversubscribed");
    CHECK(vc::Diagnose(gpu("1200")).front().title == "[VRAM OVER-BUDGET] Video memory is oversubscribed");

    // The copied Markdown carries the new fields and no account name.
    const std::string md = vc::MarkdownReport(
        vc::ParseReport("[Gpu]\r\nlocalUsage=1200\r\nlocalBudget=1000\r\n[InfoQueue]\r\nmessage=error #1: bad\r\n"
                        "[Inventory]\r\nmodule=a.asi|0x1|0x2|1.0|0123456789abcdef|C:\\Users\\bo\\a.asi\r\n"
                        "[Stack]\r\nframe=a.asi+0x10|Tick|C:\\Users\\bo\\a.cpp:3\r\n"));
    for (const char* wanted : {"[VRAM OVER-BUDGET]", "a.asi 1.0 sha256:0123456789abcdef", "a.asi+0x10  Tick",
                               "error #1: bad"})
        CHECK(md.find(wanted) != std::string::npos);
    CHECK(md.find("\\bo\\") == std::string::npos);

    // SHA-256 against the published "abc" vector.
    const fs::path folder = Stage(L"vicecrash_test_units", {});
    WriteText(folder / "abc.bin", "abc");
    char hex[65];
    CHECK(vc::Sha256File((folder / "abc.bin").c_str(), hex));
    CHECK(std::string(hex) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(!vc::Sha256File((folder / "missing.bin").c_str(), hex) && !hex[0]);

    CHECK(vc::IniFlag("; CaptureInfoQueue=1\r\n[x]\r\n  captureinfoqueue = 1\r\n", "CaptureInfoQueue"));
    CHECK(!vc::IniFlag("CaptureInfoQueue=0\r\n", "CaptureInfoQueue"));
    CHECK(!vc::IniFlag("", "CaptureInfoQueue"));

    // Module+offset stack lines, both as written now and as 1.0 wrote them.
    char line[128];
    vc::FormatFrame(line, sizeof(line), "trainer.asi", 0x12C7, "Tick+0x7", "a.cpp:3");
    CHECK(std::string(line) == "trainer.asi+0x12C7|Tick+0x7|a.cpp:3");
    const auto frames = vc::StackFrames(vc::ParseReport(std::string("[Stack]\r\nframe=") + line +
                                                        "\r\nframe=old.dll|0x10|f|\r\n"));
    CHECK(frames.size() == 2 && frames[0].module == "trainer.asi" && frames[0].rva == "0x12C7" &&
          frames[0].symbol == "Tick+0x7" && frames[0].source == "a.cpp:3");
    CHECK(frames.size() == 2 && frames[1].Location() == "old.dll+0x10" && frames[1].symbol == "f");

    // A .json without its .log, and history order. A .dmp of junk must be rejected, not crash.
    WriteText(folder / "ViceCrash_a.json", "{\"banner\":\"b\",\"Report\":{\"kind\":\"unhandled\"},"
                                           "\"Env\":{\"env\":[\"A=C:\\\\x\",\"B={}\"]}}\r\n");
    const auto json = vc::LoadReport(folder / "ViceCrash_a.json");
    CHECK(json.Get("Report", "kind") == "unhandled");
    CHECK((json.All("Env", "env") == std::vector<std::string>{"A=C:\\x", "B={}"}));
    WriteText(folder / "junk.dmp", "MDMP\x01\x02");
    CHECK(vc::LoadReport(folder / "junk.dmp").sections.empty());
    WriteText(folder / "ViceCrash_old.log", "x");
    WriteText(folder / "ViceCrash_new.log", "x");
    WriteText(folder / "other.log", "x");
    std::error_code ec;
    fs::last_write_time(folder / "ViceCrash_old.log", fs::file_time_type::clock::now() - std::chrono::hours(1), ec);
    const auto recent = vc::RecentReports(folder);
    CHECK(recent.size() == 2 && recent.front().filename() == "ViceCrash_new.log");
}

void Rules() {
    const auto parsed = vc::ParseReport(
        "banner\r\n[Report]\r\nprocess=C:\\Games\\game.exe\r\n[Exception]\r\ncode=0xC0000005\r\n"
        "name=ACCESS_VIOLATION\r\nmodule=ntdll.dll\r\naccess=read\r\ntarget=0x10\r\n"
        "[Gpu]\r\nlocalUsage=98\r\nlocalBudget=100\r\n"
        "[RawStack]\r\nframe=ntdll.dll|0x10||\r\nframe=trainer.asi|0x20||\r\n"
        "[Modules]\r\nmodule=ntdll.dll|0x1|0x1|1.0|||x|C:\\Windows\\System32\\ntdll.dll\r\n"
        "module=trainer.asi|0x2|0x1|2.0|||x|C:\\Users\\Jane Doe\\Game\\trainer.asi\r\n"
        "[ViseIni]\r\nline=tick_hz = 9000\r\nline=tikc = 1\r\n");
    CHECK(vc::Modules(parsed).size() == 2);
    const auto findings = vc::Diagnose(parsed);
    // A fault in a system DLL is blamed on the first mod up the stack.
    CHECK(findings.front().title == "Mod crash: trainer.asi");
    bool vram = false, ini = false;
    for (const auto& f : findings) {
        vram |= f.title == "Video memory is oversubscribed";
        ini |= f.title == "vise.ini is invalid";
    }
    CHECK(vram);
    CHECK(ini);
    CHECK(vc::Diagnose(vc::ParseReport("")).front().title == "No known cause matched");

    const auto fault = vc::Diagnose(vc::ParseReport(
        "[Exception]\r\ncode=none\r\nname=device-removed\r\n[Dred]\r\nreason=0x887A0006\r\n"
        "op=  RUNNING #4 DispatchRays\r\npageFaultVA=0xDEAD000\r\nallocation=recently-freed|type 5|ShadowMap\r\n"));
    CHECK(fault.front().title == "GPU page fault at 0xDEAD000");
    CHECK(fault.front().detail.find("#4 DispatchRays") != std::string::npos);
    CHECK(fault.front().detail.find("ShadowMap") != std::string::npos);

    const auto unlocated = vc::Diagnose(vc::ParseReport("[Dred]\r\nreason=0x887A0006\r\npageFaultVA=0x0\r\ndeviceState=7\r\n"));
    CHECK(unlocated.front().title == "GPU page fault (address not reported)");
    const auto hung = vc::Diagnose(vc::ParseReport("[Dred]\r\nreason=0x887A0006\r\npageFaultVA=0x0\r\ndeviceState=3\r\n"));
    CHECK(hung.front().fix.find("rendering mods") != std::string::npos);

    CHECK(vc::CheckViseIni("[vise]\r\ntick_hz=60 # ok\r\n[luau]\r\nanything = 1\r\n").empty());
    CHECK(vc::CheckViseIni("[nope]\r\nplugins_dir=..\\x\r\nlog_level=loud\r\n").size() == 3);

    CHECK(vc::ScrubUserPaths("C:\\Users\\Jane Doe\\Game") == "C:\\Users\\<user>\\Game");
    CHECK(vc::ScrubUserPaths("d:/users/bob/x c:\\\\Users\\\\bob\\\\y") == "d:/users/<user>/x c:\\\\Users\\\\<user>\\\\y");
    CHECK(vc::ScrubUserPaths("all users are fine") == "all users are fine");
    const std::string markdown = vc::MarkdownReport(parsed);
    CHECK(markdown.find("Jane") == std::string::npos);
    CHECK(markdown.find("trainer.asi") != std::string::npos);
    CHECK(markdown.ends_with("by PEVsufferer · GPL-3.0 · github.com/PEVsufferer/ViceCrash\n"));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return 2;
    const std::wstring scenario = argv[1];
    if (argc > 4) return Child(scenario, argv[2], argv[3]);
    if (scenario == L"rules") {
        Rules();
        Units();
        return g_failures;
    }

    std::wstring asi = argv[2], mod = argv[3];
    if (scenario == L"plugin") {
        // The plugin and its .pdb in a folder of their own, as a user would install them.
        const fs::path folder = Stage(L"vicecrash_test_plugins", {mod, fs::path(mod).replace_extension(L".pdb")});
        mod = (folder / fs::path(mod).filename()).wstring();
    } else if (scenario == L"infoqueue") {
        const fs::path folder = Stage(L"vicecrash_test_ini", {asi});
        asi = (folder / fs::path(asi).filename()).wstring();
        WriteText(folder / "ViceCrash.ini", "CaptureInfoQueue=1\r\n");
    }
    DWORD exitCode = 0;
    const auto reports = Run(scenario, asi.c_str(), mod.c_str(), exitCode);
    std::printf("child exit 0x%08lX, %zu report(s)\n", exitCode, reports.size());
    if (scenario == L"handled") {
        CHECK(exitCode == 0);
        CHECK(reports.empty());
        return g_failures;
    }
    CHECK(reports.size() == 1);
    if (reports.empty()) return 1;

    const std::string text = vc::ReadTextFile(reports.front());
    std::printf("%s\n", text.substr(0, 3000).c_str());
    const vc::Report report = vc::ParseReport(text);
    const auto findings = vc::Diagnose(report);
    std::printf("diagnosis: %s\n", findings.front().title.c_str());

    const std::string banner =
        "ViceCrash v" VICECRASH_VERSION " by PEVsufferer — https://github.com/PEVsufferer/ViceCrash — Licensed under GNU GPL-3.0";
    CHECK(text.starts_with(banner + "\r\n"));
    CHECK(!report.Get("Report", "salt").empty());
    CHECK(!report.Get("System", "os").empty());
    CHECK(!vc::StackFrames(report).empty());
    CHECK(!vc::Modules(report).empty());
    CHECK(report.All("Env", "env") == std::vector<std::string>{"VICTORY_TEST_FLAG=on"});

    const fs::path json = fs::path(reports.front()).replace_extension(L".json");
    const std::string sidecar = vc::ReadTextFile(json);
    CHECK(sidecar.starts_with("{\"banner\":\"" + banner + "\""));
    CHECK(sidecar.ends_with("}}\r\n"));

    const fs::path dump = fs::path(reports.front()).replace_extension(L".dmp");
    CHECK(vc::ReadTextFile(dump, 4) == "MDMP");

    // No account name may survive in either text file.
    wchar_t account[256] = L"";
    GetEnvironmentVariableW(L"USERNAME", account, 256);
    const std::string user = "users\\" + vc::Lower(vc::ToUtf8(account)) + "\\";
    CHECK(vc::Lower(text).find(user) == std::string::npos);
    CHECK(!report.Get("Gpu", "name").empty());
    CHECK(!report.Get("System", "workingSetMiB").empty());
    CHECK(!report.Get("System", "commitMiB").empty());
    bool fingerprinted = false;
    for (const auto& f : vc::Inventory(report))
        fingerprinted |= f.name == "ViceCrash.asi" && f.sha256.size() == 16 && f.version.starts_with(VICECRASH_VERSION);
    CHECK(fingerprinted);
    const auto frames = vc::StackFrames(report);
    CHECK(!frames.empty() && text.find("frame=" + frames.front().Location() + "|") != std::string::npos);

    // The dump alone still opens, with the same faulting module.
    const fs::path alone = Stage(L"vicecrash_test_dump", {dump});
    const vc::Report fromDump = vc::LoadReport(alone / dump.filename());
    CHECK(fromDump.Get("Report", "kind") == "minidump only");
    CHECK(!vc::Modules(fromDump).empty());

    if (scenario == L"plugin") {
        CHECK(report.Get("Exception", "module") == "test_mod.asi");
        CHECK(fromDump.Get("Exception", "module") == "test_mod.asi");
        bool resolved = false;
        for (const auto& f : vc::StackFrames(report))
            resolved |= f.module == "test_mod.asi" && f.symbol.find("HiddenWrite") != std::string::npos &&
                        f.source.find("test_mod.cpp") != std::string::npos;
        CHECK(resolved);  // a function only the .pdb knows about
    } else if (scenario == L"infoqueue") {
        CHECK(exitCode == 0);
        const std::string status = report.Get("InfoQueue", "status");
        std::printf("info queue: %s\n", status.c_str());
        if (status == "recording") CHECK(!report.All("InfoQueue", "message").empty());
        else CHECK(status.starts_with("unavailable"));
    } else if (scenario == L"av") {
        CHECK(exitCode == 0xC0000005);
        CHECK(report.Get("Exception", "name") == "ACCESS_VIOLATION");
        CHECK(report.Get("Exception", "access") == "write");
        CHECK(report.Get("Exception", "module") == "test_mod.asi");
        CHECK(findings.front().title == "Mod crash: test_mod.asi");
        CHECK(!report.All("Stack", "frame").empty());
        bool credits = false;
        for (const auto& m : vc::Modules(report))
            credits |= m.name == "ViceCrash.asi" && m.pevinfo.find("Author: PEVsufferer") != std::string::npos &&
                       m.pevinfo.find("(GPL-3.0-or-later);Version: " VICECRASH_VERSION) != std::string::npos &&
                       m.company == "PEVsufferer / ViceSuite" && !m.version.empty();
        CHECK(credits);
    } else if (scenario == L"stack") {
        CHECK(report.Get("Exception", "name") == "STACK_OVERFLOW");
        CHECK(findings.front().title.starts_with("Endless recursion"));
    } else if (scenario == L"heap") {
        CHECK(report.Get("Exception", "name") == "HEAP_CORRUPTION");
        CHECK(findings.front().title == "Heap corruption");
    } else if (scenario == L"tdr") {
        CHECK(exitCode == 0);
        CHECK(report.Get("Report", "kind") == "device-removed");
        CHECK(report.Get("Exception", "module") == "crash_test.exe");  // the caller, not ViceCrash
        CHECK(report.Get("Dred", "hooked") == "1");
        CHECK(report.Get("Dred", "enabled") == "1");
        CHECK(report.Get("Dred", "reason").starts_with("0x887A"));
        CHECK(!report.Get("Gpu", "localBudget").empty());
        CHECK(!report.Get("Gpu", "localBudgetMiB").empty());
        CHECK(report.All("InfoQueue", "message").empty() && report.Get("InfoQueue", "status").empty());  // off
        CHECK(report.All("Hooks", "hook").empty());  // our own hook is not a conflict
    }
    return g_failures;
}
