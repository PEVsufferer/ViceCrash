// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Usage: preflight_scan <test_mod.asi>   (a real PE that imports the VC++ runtime)
#include "check.hpp"
#include "core.hpp"

#include <windows.h>

#include <fstream>

namespace fs = std::filesystem;

namespace {

bool Has(const std::vector<vc::Finding>& findings, const char* title) {
    for (const auto& f : findings)
        if (f.title.starts_with(title)) return true;
    return false;
}

void Put(const fs::path& path, const char* text) { std::ofstream(path, std::ios::binary) << text; }

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    wchar_t system[MAX_PATH];
    GetSystemDirectoryW(system, MAX_PATH);

    const fs::path root = fs::temp_directory_path() / L"vicecrash_preflight";
    fs::remove_all(root);
    const fs::path game = root / L"game", empty = root / L"empty";
    fs::create_directories(game / L"scripts");
    fs::create_directories(empty);

    CHECK(Has(vc::PreflightScan(root / L"nowhere", system), "Folder not found"));
    CHECK(Has(vc::PreflightScan(game, system), "ViceCrash.asi is not installed"));

    Put(game / L"dxgi.dll", "not a PE file");
    Put(game / L"d3d12.dll", "MZ truncated");
    Put(game / L"vise.ini", "[vise]\ntick_hz = 0\nturbo = 1\n");
    fs::copy_file(argv[1], game / L"test_mod.asi");
    fs::copy_file(argv[1], game / L"scripts" / L"test_mod.asi");

    const auto bad = vc::PreflightScan(game, system);
    for (const auto& f : bad) std::printf("%s: %s | %s\n", vc::SeverityName(f.severity), f.title.c_str(), f.detail.c_str());
    CHECK(Has(bad, "Duplicate DXGI"));
    CHECK(Has(bad, "Plugin installed twice"));
    CHECK(Has(bad, "vise.ini has bad keys"));
    CHECK(!Has(bad, "Missing Visual C++ runtime"));
    CHECK(bad.front().severity == vc::Severity::Critical);
    // With a system folder that has no runtimes, the same plugin is reported as unloadable.
    CHECK(Has(vc::PreflightScan(game, empty), "Missing Visual C++ runtime"));

    const fs::path clean = root / L"clean";
    fs::create_directories(clean);
    Put(clean / L"ViceCrash.asi", "x");
    Put(clean / L"ViceCrashUI.exe", "x");
    Put(clean / L"vise.ini", "[vise]\ntick_hz = 60\n");
    CHECK(Has(vc::PreflightScan(clean, system), "No problems found"));

    fs::remove_all(root);
    return g_failures;
}
