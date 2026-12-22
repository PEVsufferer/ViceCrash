// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
#include "asi.hpp"
#include "pev_identity.hpp"

namespace vc {

HMODULE g_self = nullptr;
HANDLE g_monitorWake = nullptr;

namespace {

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

DWORD WINAPI MonitorThread(void*) {
    for (;;) {
        SampleRuntime();
        ReassertExceptionFilter();
        if (g_monitorWake) {
            WaitForSingleObject(g_monitorWake, 1000);
        } else {
            Sleep(1000);
        }
    }
}

// Work that must not happen under the loader lock.
BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (!GetModuleHandleW(L"d3d12.dll")) LoadLibraryW(L"d3d12.dll");
    InstallD3D12Hook();
    InitReportEnvironment();
    SampleRuntime();
    if (HANDLE thread = CreateThread(nullptr, 0, MonitorThread, nullptr, 0, nullptr)) {
        CloseHandle(thread);
    }
    OutputDebugStringA(PEV_BANNER "\n");
    return TRUE;
}

DWORD WINAPI InitThread(void*) {
    InitOnceExecuteOnce(&g_once, Initialize, nullptr, nullptr);
    return 0;
}

}  // namespace
}  // namespace vc

// Called by ASI loaders after LoadLibrary, outside the loader lock and usually before the game has
// created its device.
extern "C" __declspec(dllexport) void InitializeASI() {
    InitOnceExecuteOnce(&vc::g_once, vc::Initialize, nullptr, nullptr);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    vc::g_self = module;
    (void)pev::AnchorIdentity();
    // Hooks and exception handlers point into us, so we can never be unloaded.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       reinterpret_cast<LPCWSTR>(module), &pinned);
    vc::g_monitorWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    vc::InstallCrashHandlers();
    vc::InstallD3D12Hook();  // only patches if the game already linked d3d12.dll
    if (HANDLE thread = CreateThread(nullptr, 0, vc::InitThread, nullptr, 0, nullptr)) {
        CloseHandle(thread);
    }
    return TRUE;
}
