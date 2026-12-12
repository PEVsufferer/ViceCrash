// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <windows.h>

#include <cstdarg>
#include <cstddef>
#include <cstdint>

namespace vc {

// Writes the .log and its .json sidecar together, from fixed buffers with raw Win32 calls only.
class Emitter {
public:
    bool Open(const wchar_t* logPath, const wchar_t* jsonPath) noexcept;
    void Banner(const char* text) noexcept;
    void Section(const char* name) noexcept;
    void Field(const char* key, const char* fmt, ...) noexcept;
    void List(const char* key) noexcept;
    void Item(const char* fmt, ...) noexcept;
    void EndList() noexcept;
    void Flush() noexcept;
    void Close() noexcept;

private:
    struct Out {
        HANDLE file = INVALID_HANDLE_VALUE;
        DWORD used = 0;
        char buf[16384];
        void Put(const char* s, std::size_t n) noexcept;
        void Puts(const char* s) noexcept;
        void Flush() noexcept;
    };
    void JsonString(const char* s) noexcept;
    void Format(const char* fmt, va_list args) noexcept;  // into text_: one line, account names redacted
    Out log_, json_;
    char raw_[4096], text_[4096];
    const char* listKey_ = "";
    bool inSection_ = false, firstField_ = true, firstItem_ = true;
};

struct Request {
    const char* kind;  // "unhandled", "stack-overflow", "device-removed", ...
    EXCEPTION_RECORD record;
    CONTEXT context;
    DWORD threadId;
};

struct GpuSnapshot {
    char name[256];
    char driver[64];
    unsigned vendorId;
    std::uint64_t dedicatedBytes;
    std::uint64_t localUsage, localBudget, nonLocalUsage, nonLocalBudget;
    bool valid;
};

// Filled once when the device is first reported removed; repeated in any later crash report.
struct DredData {
    bool captured;
    HRESULT reason;
    char breadcrumbs[96][192];
    int breadcrumbCount;
    std::uint64_t pageFaultVA;
    unsigned pageFaultFlags;
    int deviceState;  // D3D12_DRED_DEVICE_STATE: 3 hung, 6 fault, 7 page fault
    char allocations[48][192];
    int allocationCount;
};

extern HMODULE g_self;
extern GpuSnapshot g_gpu;
extern DredData g_dred;
extern LUID g_deviceLuid;
extern volatile long g_haveDevice, g_dredEnabled, g_hookInstalled;
extern void* g_hookStub;
extern void* g_realCreateDevice;
extern HANDLE g_monitorWake;

void InitReportEnvironment() noexcept;  // paths, OS/CPU, symbol handler
void SampleRuntime() noexcept;          // VRAM and environment variables; monitor thread only
void WriteReport(const Request& request) noexcept;  // writer thread only

void InstallD3D12Hook() noexcept;  // no-op until d3d12.dll is loaded
void DrainInfoQueue() noexcept;  // no-op unless ViceCrash.ini asked for validation messages
void WriteInfoQueue(Emitter& out) noexcept;
void InstallCrashHandlers() noexcept;
void ReassertExceptionFilter() noexcept;
void SubmitReport(const char* kind, const EXCEPTION_RECORD* record, const CONTEXT* context) noexcept;

}  // namespace vc
