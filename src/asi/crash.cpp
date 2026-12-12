// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Exception hooks. The faulting thread only copies its state and wakes a thread that was created
// ahead of time, so a report can be written even when that thread has no stack left.
#include "asi.hpp"

#include <cstdlib>
#include <cstring>
#include <exception>

namespace vc {
namespace {

constexpr DWORD kHeapCorruption = 0xC0000374;
constexpr DWORD kSetThreadName = 0x406D1388;

SRWLOCK g_submit = SRWLOCK_INIT;
HANDLE g_wake, g_done, g_writer;
DWORD g_writerId = 0;
Request g_request;
volatile long g_crashed = 0;
LPTOP_LEVEL_EXCEPTION_FILTER g_next = nullptr;
bool g_firstChance = false;

DWORD WINAPI WriterThread(void*) {
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        WriteReport(g_request);
        SetEvent(g_done);
    }
}

// Reports a fatal fault once per process.
void Fatal(const char* kind, const EXCEPTION_RECORD* record, const CONTEXT* context) noexcept {
    if (InterlockedExchange(&g_crashed, 1)) {
        // Another thread is writing: do not let this one take the process down under it.
        if (GetCurrentThreadId() != g_writerId) WaitForSingleObject(g_done, 30000);
        return;
    }
    SubmitReport(kind, record, context);
}

LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    // An unhandled 0xE06D7363 is a real uncaught C++ exception; only thread naming is noise here.
    if (code != kSetThreadName) Fatal("unhandled", info->ExceptionRecord, info->ContextRecord);
    return g_next ? g_next(info) : EXCEPTION_CONTINUE_SEARCH;
}

// First chance: the game may still handle what we see here, so only report codes that are never
// recoverable in practice (and which may never reach the unhandled filter).
LONG WINAPI VectoredHandler(EXCEPTION_POINTERS* info) {
    switch (info->ExceptionRecord->ExceptionCode) {
        case EXCEPTION_STACK_OVERFLOW:
            Fatal("stack-overflow", info->ExceptionRecord, info->ContextRecord);
            break;
        case kHeapCorruption:
            Fatal("heap-corruption", info->ExceptionRecord, info->ContextRecord);
            break;
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
            if (g_firstChance) Fatal("first-chance", info->ExceptionRecord, info->ContextRecord);
            break;
        default: break;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void FromHere(const char* kind) noexcept {
    CONTEXT context{};
    RtlCaptureContext(&context);
    Fatal(kind, nullptr, &context);
}

void OnTerminate() {
    FromHere("terminate");
    std::abort();
}

void __cdecl OnPureCall() {
    FromHere("purecall");
    std::abort();
}

}  // namespace

void SubmitReport(const char* kind, const EXCEPTION_RECORD* record, const CONTEXT* context) noexcept {
    if (!g_writer || GetCurrentThreadId() == g_writerId) return;
    AcquireSRWLockExclusive(&g_submit);
    g_request.kind = kind;
    g_request.record = record ? *record : EXCEPTION_RECORD{};
    memcpy(&g_request.context, context, sizeof(CONTEXT));
    g_request.threadId = GetCurrentThreadId();
    ResetEvent(g_done);
    SetEvent(g_wake);
    // Bounded: a corrupted heap or a held loader lock must not turn a crash into a hang.
    WaitForSingleObject(g_done, 30000);
    ReleaseSRWLockExclusive(&g_submit);
}

void ReassertExceptionFilter() noexcept {
    // Games often install their own filter after mods load: take the slot back and chain to theirs.
    LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(UnhandledFilter);
    if (previous != UnhandledFilter) g_next = previous;
}

void InstallCrashHandlers() noexcept {
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_writer = CreateThread(nullptr, 0, WriterThread, nullptr, 0, &g_writerId);
    g_firstChance = GetEnvironmentVariableW(L"VICECRASH_FIRST_CHANCE", nullptr, 0) != 0;
    ReassertExceptionFilter();
    AddVectoredExceptionHandler(1, VectoredHandler);

    // These apply to code sharing a C runtime with us, plus (purecall) mods that use vcruntime140.
    std::set_terminate(OnTerminate);
    _set_purecall_handler(OnPureCall);
    if (HMODULE runtime = GetModuleHandleW(L"vcruntime140.dll")) {
        using SetPureCall = _purecall_handler(__cdecl*)(_purecall_handler);
        if (auto set = reinterpret_cast<SetPureCall>(GetProcAddress(runtime, "_set_purecall_handler")))
            set(OnPureCall);
    }
}

}  // namespace vc
