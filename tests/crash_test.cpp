// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// End to end: a child process loads ViceCrash.asi and dies; the parent reads what it wrote.
// Usage: crash_test <rules|av|stack|heap|handled|tdr> <ViceCrash.asi> <test_mod.asi> [child]
#include "check.hpp"
#include "core.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstring>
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

    if (scenario == L"av") {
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
        return g_failures;
    }

    DWORD exitCode = 0;
    const auto reports = Run(scenario, argv[2], argv[3], exitCode);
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

    if (scenario == L"av") {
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
                       m.company == "PEVsufferer" && !m.version.empty();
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
        CHECK(report.All("Hooks", "hook").empty());  // our own hook is not a conflict
    }
    return g_failures;
}
