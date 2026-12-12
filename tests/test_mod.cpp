// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// A stand-in for a broken mod: crash_test expects ViceCrash to blame this file.
// Built with the DLL runtime so preflight_scan has a real VC++ import to check.
#include <windows.h>

#include <vector>

extern "C" __declspec(dllexport) void ModWriteNull() {
    static volatile int* target = nullptr;
    *target = 1;
}

extern "C" __declspec(dllexport) int ModUsesRuntime(int n) {
    std::vector<int> v(static_cast<size_t>(n), 1);
    return static_cast<int>(v.size());
}

// Not exported: only the .pdb can name it, so it proves local symbols were loaded.
__declspec(noinline) static void HiddenWrite(volatile int* target) {
    *target = 2;
}

extern "C" __declspec(dllexport) void ModCrashInternal() {
    static volatile int* volatile nowhere = nullptr;
    HiddenWrite(nowhere);
}
