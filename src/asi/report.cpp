// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Everything that ends up in a report. The crash path (WriteReport) does no allocation of its own:
// it writes what is already cached or readable from mapped memory first, flushes, and only then
// asks DbgHelp for symbols (DbgHelp allocates internally, so it must go last).
#include "asi.hpp"
#include "pev_identity.hpp"
#include "report_util.hpp"

#include <dbghelp.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <psapi.h>

#include <cstdarg>
#include <cstdio>
#include <initializer_list>
#include <cstring>

namespace vc {

GpuSnapshot g_gpu{};

namespace {

wchar_t g_asiDir[MAX_PATH], g_exeDir[MAX_PATH], g_exePath[MAX_PATH], g_logDir[MAX_PATH];
char g_os[128], g_cpu[64];
HANDLE g_symProcess = nullptr;
volatile long g_uiLaunched = 0;
IDXGIAdapter3* volatile g_adapter = nullptr;  // never released once published: the writer may be using it

// Double-buffered so the crash path never reads a half-written environment block.
char g_env[2][8192];
volatile long g_envIndex = 0;

void Utf8(const wchar_t* in, char* out, int size) noexcept {
    if (!WideCharToMultiByte(CP_UTF8, 0, in, -1, out, size, nullptr, nullptr)) out[0] = 0;
    out[size - 1] = 0;
}

void DirOf(const wchar_t* path, wchar_t* out) noexcept {
    wcsncpy_s(out, MAX_PATH, path, _TRUNCATE);
    if (wchar_t* slash = wcsrchr(out, L'\\')) *slash = 0;
}

// ---------------------------------------------------------------- modules

struct Mod {
    HMODULE handle;
    std::uintptr_t base;
    DWORD size;
    char name[128];
};

HMODULE g_handles[1024];
Mod g_mods[1024];
int g_modCount = 0;
wchar_t g_path[1024];
char g_path8[2048];

// K32Enum*/GetModuleFileNameEx read the loader list without taking the loader lock.
void EnumerateModules() noexcept {
    DWORD needed = 0;
    g_modCount = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), g_handles, sizeof(g_handles), &needed)) return;
    const int count = static_cast<int>(needed / sizeof(HMODULE) < 1024 ? needed / sizeof(HMODULE) : 1024);
    for (int i = 0; i < count; ++i) {
        MODULEINFO info{};
        if (!K32GetModuleInformation(GetCurrentProcess(), g_handles[i], &info, sizeof(info))) continue;
        Mod& m = g_mods[g_modCount++];
        m.handle = g_handles[i];
        m.base = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
        m.size = info.SizeOfImage;
        wchar_t base[128] = L"?";
        K32GetModuleBaseNameW(GetCurrentProcess(), m.handle, base, 128);
        Utf8(base, m.name, sizeof(m.name));
    }
}

const Mod* FindModule(std::uintptr_t address) noexcept {
    for (int i = 0; i < g_modCount; ++i)
        if (address >= g_mods[i].base && address < g_mods[i].base + g_mods[i].size) return &g_mods[i];
    return nullptr;
}

const IMAGE_NT_HEADERS* NtHeaders(std::uintptr_t base) noexcept {
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt : nullptr;
}

const unsigned char* FindBytes(const unsigned char* data, std::size_t size, const void* what,
                               std::size_t length) noexcept {
    for (std::size_t i = 0; i + length <= size; i += 2)
        if (!memcmp(data + i, what, length)) return data + i;
    return nullptr;
}

// The value that follows a key inside a mapped VS_VERSION_INFO block.
void VersionString(const unsigned char* data, std::size_t size, const wchar_t* key, char* out,
                   int outSize) noexcept {
    out[0] = 0;
    const std::size_t keyBytes = (wcslen(key) + 1) * sizeof(wchar_t);
    const unsigned char* hit = FindBytes(data, size, key, keyBytes);
    if (!hit) return;
    const wchar_t* value = reinterpret_cast<const wchar_t*>(hit + keyBytes);
    const wchar_t* end = reinterpret_cast<const wchar_t*>(data + size);
    while (value < end && !*value) ++value;
    wchar_t copy[160];
    int n = 0;
    while (value < end && *value && n < 159) copy[n++] = *value++;
    copy[n] = 0;
    Utf8(copy, out, outSize);
}

struct ModuleMeta {
    char version[48], company[160], description[320], pevinfo[512];
};

// Reads VS_VERSION_INFO and .pevinfo straight out of the mapped image (no file or version APIs).
void ReadModuleMeta(std::uintptr_t base, ModuleMeta& meta) noexcept {
    meta = {};
    __try {
        const IMAGE_NT_HEADERS* nt = NtHeaders(base);
        if (!nt) return;

        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
            if (strncmp(reinterpret_cast<const char*>(section->Name), ".pevinfo", 8)) continue;
            const char* text = reinterpret_cast<const char*>(base + section->VirtualAddress);
            std::size_t n = 0;
            for (; n < sizeof(meta.pevinfo) - 2 && n < section->Misc.VirtualSize &&
                   (text[n] || (n + 1 < section->Misc.VirtualSize && text[n + 1]));
                 ++n)  // one NUL separates strings, two end them
                meta.pevinfo[n] = !text[n] || text[n] == '\n' || text[n] == '|' ? ';' : text[n];
            meta.pevinfo[n] = 0;
        }

        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE];
        if (!dir.VirtualAddress) return;
        const std::uintptr_t root = base + dir.VirtualAddress;
        // Three levels: type (RT_VERSION = 16), name, language.
        std::uintptr_t node = root;
        DWORD offset = 0;
        for (int level = 0; level < 3; ++level) {
            auto table = reinterpret_cast<const IMAGE_RESOURCE_DIRECTORY*>(node);
            auto entry = reinterpret_cast<const IMAGE_RESOURCE_DIRECTORY_ENTRY*>(table + 1);
            const int total = table->NumberOfNamedEntries + table->NumberOfIdEntries;
            int pick = -1;
            for (int i = 0; i < total; ++i) {
                if (level || entry[i].Name == 16) {
                    pick = i;
                    break;
                }
            }
            if (pick < 0) return;
            offset = entry[pick].OffsetToData;
            node = root + (offset & 0x7FFFFFFF);
        }
        auto data = reinterpret_cast<const IMAGE_RESOURCE_DATA_ENTRY*>(node);
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(base + data->OffsetToData);
        const DWORD signature = 0xFEEF04BD;
        if (const unsigned char* hit = FindBytes(bytes, data->Size, &signature, 4)) {
            auto info = reinterpret_cast<const VS_FIXEDFILEINFO*>(hit);
            _snprintf_s(meta.version, _TRUNCATE, "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS),
                        LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
                        LOWORD(info->dwFileVersionLS));
        }
        VersionString(bytes, data->Size, L"CompanyName", meta.company, sizeof(meta.company));
        VersionString(bytes, data->Size, L"FileDescription", meta.description, sizeof(meta.description));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------- graphics hook detection

// Follows the common x64 hook jumps (E9 rel32, FF25 [rip], mov rax,imm64; jmp rax).
std::uintptr_t FollowJump(std::uintptr_t address) noexcept {
    __try {
        auto p = reinterpret_cast<const unsigned char*>(address);
        if (p[0] == 0xE9) return address + 5 + *reinterpret_cast<const std::int32_t*>(p + 1);
        if (p[0] == 0xFF && p[1] == 0x25)
            return *reinterpret_cast<const std::uintptr_t*>(address + 6 +
                                                            *reinterpret_cast<const std::int32_t*>(p + 2));
        if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0)
            return *reinterpret_cast<const std::uintptr_t*>(p + 2);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

void CheckHook(Emitter& out, const wchar_t* dll, const char* function) noexcept {
    HMODULE module = GetModuleHandleW(dll);
    if (!module) return;
    auto exported = reinterpret_cast<std::uintptr_t>(GetProcAddress(module, function));
    if (!exported) return;
    const char* how = "export";
    // Our own export patch is not a conflict: look through it to what was there before.
    if (exported == reinterpret_cast<std::uintptr_t>(g_hookStub))
        exported = reinterpret_cast<std::uintptr_t>(g_realCreateDevice);
    const Mod* owner = FindModule(reinterpret_cast<std::uintptr_t>(module));
    if (!owner) return;
    std::uintptr_t target = exported;
    if (FindModule(target) == owner) {
        target = FollowJump(exported);
        how = "inline";
        if (!target || FindModule(target) == owner) return;
    }
    for (int hop = 0; hop < 3 && !FindModule(target); ++hop) {
        const std::uintptr_t next = FollowJump(target);
        if (!next) break;
        target = next;
    }
    const Mod* hooker = FindModule(target);
    char dllName[64];
    Utf8(dll, dllName, sizeof(dllName));
    out.Item("%s!%s|%s|%s", dllName, function, how, hooker ? hooker->name : "unknown memory");
}

// ---------------------------------------------------------------- report sections

const char* ExceptionName(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
        case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INTEGER_DIVIDE_BY_ZERO";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "FLOAT_DIVIDE_BY_ZERO";
        case EXCEPTION_PRIV_INSTRUCTION: return "PRIVILEGED_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
        case EXCEPTION_BREAKPOINT: return "BREAKPOINT";
        case 0xC0000374: return "HEAP_CORRUPTION";
        case 0xE06D7363: return "UNHANDLED_CPP_EXCEPTION";
        default: return "UNKNOWN";
    }
}

int RawUnwind(const CONTEXT& start, std::uintptr_t* frames, int max) noexcept {
    int n = 0;
    CONTEXT context = start;
    __try {
        while (n < max && context.Rip) {
            frames[n++] = context.Rip;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
            if (!function) {  // leaf function: the return address is at the top of the stack
                context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
                context.Rsp += 8;
            } else {
                void* handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context,
                                 &handlerData, &establisher, nullptr);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

// A plugin's .pdb is normally dropped beside it, which need not be the game or ViceCrash folder.
void AddPluginSymbolPaths() noexcept {
    static wchar_t search[32768];
    _snwprintf_s(search, _TRUNCATE, L"%s;%s", g_exeDir, g_asiDir);
    for (int i = 0; i < g_modCount; ++i) {
        const std::size_t length = strlen(g_mods[i].name);
        if (length < 4 || _stricmp(g_mods[i].name + length - 4, ".asi")) continue;
        g_path[0] = 0;
        K32GetModuleFileNameExW(GetCurrentProcess(), g_mods[i].handle, g_path, 1024);
        wchar_t* slash = wcsrchr(g_path, L'\\');
        if (!slash) continue;
        *slash = 0;
        if (wcslen(search) + wcslen(g_path) + 2 < _countof(search) && !wcsstr(search, g_path)) {
            wcscat_s(search, L";");
            wcscat_s(search, g_path);
        }
    }
    SymSetSearchPathW(g_symProcess, search);
}

void WriteSymbolStack(Emitter& out, const Request& request) noexcept {
    HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, request.threadId);
    if (!thread) return;
    out.Section("Stack");
    out.List("frame");
    __try {
        static CONTEXT context;
        context = request.context;
        STACKFRAME64 frame{};
        frame.AddrPC.Offset = context.Rip;
        frame.AddrFrame.Offset = context.Rbp;
        frame.AddrStack.Offset = context.Rsp;
        frame.AddrPC.Mode = frame.AddrFrame.Mode = frame.AddrStack.Mode = AddrModeFlat;
        AddPluginSymbolPaths();
        SymRefreshModuleList(g_symProcess);
        for (int i = 0; i < 64; ++i) {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, g_symProcess, thread, &frame, &context, nullptr,
                             SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
                !frame.AddrPC.Offset)
                break;
            const DWORD64 pc = frame.AddrPC.Offset;
            const Mod* module = FindModule(pc);

            alignas(SYMBOL_INFOW) static char storage[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)];
            auto symbol = reinterpret_cast<SYMBOL_INFOW*>(storage);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
            symbol->MaxNameLen = 256;
            char name[300] = "";
            DWORD64 offset = 0;
            if (SymFromAddrW(g_symProcess, pc, &offset, symbol)) {
                char raw[256];
                Utf8(symbol->Name, raw, sizeof(raw));
                _snprintf_s(name, _TRUNCATE, "%s+0x%llX", raw, offset);
            }
            char where[400] = "";
            IMAGEHLP_LINEW64 line{sizeof(line)};
            DWORD column = 0;
            if (SymGetLineFromAddrW64(g_symProcess, pc, &column, &line)) {
                char file[360];
                Utf8(line.FileName, file, sizeof(file));
                _snprintf_s(where, _TRUNCATE, "%s:%lu", file, line.LineNumber);
            }
            static char text[900];
            FormatFrame(text, sizeof(text), module ? module->name : "?", module ? pc - module->base : pc, name,
                        where);
            out.Item("%s", text);
            out.Flush();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    out.EndList();
    CloseHandle(thread);
}

void WriteViseIni(Emitter& out) noexcept {
    static char text[32768];
    wchar_t path[MAX_PATH + 16];
    const wchar_t* dirs[] = {g_exeDir, g_asiDir};
    for (const wchar_t* dir : dirs) {
        _snwprintf_s(path, _TRUNCATE, L"%s\\vise.ini", dir);
        HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        DWORD read = 0;
        ReadFile(file, text, sizeof(text) - 1, &read, nullptr);
        CloseHandle(file);
        text[read] = 0;
        char path8[MAX_PATH * 3];
        Utf8(path, path8, sizeof(path8));
        out.Section("ViseIni");
        out.Field("path", "%s", path8);
        out.List("line");
        for (char* line = text; line && *line;) {
            char* next = strchr(line, '\n');
            if (next) *next++ = 0;
            out.Item("%s", line);
            line = next;
        }
        out.EndList();
        return;
    }
}

void WriteModules(Emitter& out) noexcept {
    static ModuleMeta meta;
    out.Section("Modules");
    out.List("module");
    for (int i = 0; i < g_modCount; ++i) {
        const Mod& m = g_mods[i];
        g_path[0] = 0;
        K32GetModuleFileNameExW(GetCurrentProcess(), m.handle, g_path, 1024);
        Utf8(g_path, g_path8, sizeof(g_path8));
        ReadModuleMeta(m.base, meta);
        out.Item("%s|0x%llX|0x%lX|%s|%s|%s|%s|%s", m.name, static_cast<unsigned long long>(m.base), m.size,
                 meta.version, meta.company, meta.description, meta.pevinfo, g_path8);
    }
    out.EndList();
}

// Plugins, and whatever sits between the game and the GPU.
bool InInventory(const char* name, const wchar_t* path) noexcept {
    char low[128];
    strncpy_s(low, name, _TRUNCATE);
    _strlwr_s(low);
    const std::size_t length = strlen(low);
    if (length > 4 && !strcmp(low + length - 4, ".asi")) return true;
    for (const char* exact : {"dxgi.dll", "d3d11.dll", "d3d12.dll", "d3d12core.dll"})
        if (!strcmp(low, exact)) return true;
    for (const char* part : {"overlay", "reshade", "rtsshooks", "specialk", "discordhook", "nvspcap", "eosovh"})
        if (strstr(low, part)) return true;
    // Names Windows also owns: only interesting when a copy was loaded from somewhere else (a proxy).
    wchar_t windows[MAX_PATH] = L"";
    const UINT n = GetWindowsDirectoryW(windows, MAX_PATH);
    if (n && !_wcsnicmp(path, windows, n)) return false;
    for (const char* prefix : {"dinput8.", "version.", "winmm.", "dsound.", "nvngx", "sl.", "libxess", "ffx_",
                               "amd_fidelityfx"})
        if (!strncmp(low, prefix, strlen(prefix))) return true;
    return false;
}

void WriteInventory(Emitter& out) noexcept {
    static ModuleMeta meta;
    out.Section("Inventory");
    out.List("module");
    for (int i = 0; i < g_modCount; ++i) {
        const Mod& m = g_mods[i];
        g_path[0] = 0;
        K32GetModuleFileNameExW(GetCurrentProcess(), m.handle, g_path, 1024);
        if (!InInventory(m.name, g_path)) continue;
        char hash[65];
        Sha256File(g_path, hash);
        hash[16] = 0;  // enough to tell two builds apart
        Utf8(g_path, g_path8, sizeof(g_path8));
        ReadModuleMeta(m.base, meta);
        out.Item("%s|0x%llX|0x%lX|%s|%s|%s", m.name, static_cast<unsigned long long>(m.base), m.size, meta.version,
                 hash, g_path8);
        out.Flush();
    }
    out.EndList();
}

// Asked again while crashing, except after a device removal, when the driver may already have freed
// the game's memory and the last sample from before is the truthful one.
bool RefreshVideoMemory() noexcept {
    IDXGIAdapter3* adapter = g_adapter;
    if (!adapter || g_dred.captured) return false;
    __try {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, other{};
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) return false;
        g_gpu.localUsage = local.CurrentUsage;
        g_gpu.localBudget = local.Budget;
        if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &other))) {
            g_gpu.nonLocalUsage = other.CurrentUsage;
            g_gpu.nonLocalBudget = other.Budget;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WriteGpu(Emitter& out) noexcept {
    const bool fresh = g_gpu.valid && RefreshVideoMemory();
    out.Section("Gpu");
    out.Field("name", "%s", g_gpu.valid ? g_gpu.name : "unknown (not sampled yet)");
    if (!g_gpu.valid) return;
    const unsigned id = g_gpu.vendorId;
    out.Field("vendor", "%s", id == 0x10DE ? "NVIDIA" : id == 0x1002 ? "AMD" : id == 0x8086 ? "Intel" : "other");
    out.Field("driver", "%s", g_gpu.driver);
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (id == 0x10DE && sscanf_s(g_gpu.driver, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
        const unsigned release = (c % 10) * 10000 + d;  // 32.0.16.1742 is GeForce driver 617.42
        out.Field("driverRelease", "%u.%02u", release / 100, release % 100);
    }
    out.Field("dedicated", "%llu", g_gpu.dedicatedBytes);
    out.Field("localUsage", "%llu", g_gpu.localUsage);
    out.Field("localBudget", "%llu", g_gpu.localBudget);
    out.Field("localUsageMiB", "%llu", g_gpu.localUsage >> 20);
    out.Field("localBudgetMiB", "%llu", g_gpu.localBudget >> 20);
    out.Field("nonLocalUsage", "%llu", g_gpu.nonLocalUsage);
    out.Field("nonLocalBudget", "%llu", g_gpu.nonLocalBudget);
    out.Field("sampled", "%s", fresh ? "at crash" : "by the last periodic sample");
    if (g_gpu.localBudget && g_gpu.localUsage > g_gpu.localBudget) out.Field("flag", "[VRAM OVER-BUDGET]");
}

HANDLE CreateNew(const wchar_t* path) noexcept {
    return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                       nullptr);
}

bool OpenReport(Emitter& out, const SYSTEMTIME& t, wchar_t* logPath) noexcept {
    static wchar_t json[MAX_PATH * 2];
    static wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const wchar_t* dirs[] = {g_logDir, temp};
    for (const wchar_t* dir : dirs) {
        for (int attempt = 0; attempt < 10; ++attempt) {
            wchar_t suffix[8] = L"";
            if (attempt) _snwprintf_s(suffix, _TRUNCATE, L"_%d", attempt + 1);
            wchar_t stem[MAX_PATH * 2];
            _snwprintf_s(stem, _TRUNCATE, L"%s\\ViceCrash_%04u-%02u-%02u_%02u-%02u-%02u%s", dir, t.wYear,
                         t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, suffix);
            _snwprintf_s(logPath, MAX_PATH * 2, _TRUNCATE, L"%s.log", stem);
            _snwprintf_s(json, _TRUNCATE, L"%s.json", stem);
            if (out.Open(logPath, json)) return true;
            if (GetLastError() != ERROR_FILE_EXISTS) break;
        }
    }
    return false;
}

void LaunchViewer(const wchar_t* logPath) noexcept {
    if (GetEnvironmentVariableW(L"VICECRASH_NO_UI", nullptr, 0)) return;
    if (InterlockedExchange(&g_uiLaunched, 1)) return;
    static wchar_t exe[MAX_PATH * 2], command[MAX_PATH * 5];
    _snwprintf_s(exe, _TRUNCATE, L"%s\\ViceCrashUI.exe", g_asiDir);
    _snwprintf_s(command, _TRUNCATE, L"\"%s\" --crash \"%s\"", exe, logPath);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (CreateProcessW(exe, command, nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, g_asiDir, &startup,
                       &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
}

// Last step: DbgHelp allocates and suspends threads, and the text report is already safe on disk.
void WriteMinidump(const wchar_t* logPath, const Request& request) noexcept {
    static wchar_t path[MAX_PATH * 2];
    static EXCEPTION_RECORD record;
    static CONTEXT context;
    wcsncpy_s(path, logPath, _TRUNCATE);
    wchar_t* dot = wcsrchr(path, L'.');
    if (!dot) return;
    wcscpy_s(dot, 5, L".dmp");
    HANDLE file = CreateNew(path);
    if (file == INVALID_HANDLE_VALUE) return;
    record = request.record;
    context = request.context;
    EXCEPTION_POINTERS pointers{&record, &context};
    MINIDUMP_EXCEPTION_INFORMATION info{request.threadId, &pointers, FALSE};
    __try {
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                          static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules), &info,
                          nullptr, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    CloseHandle(file);
}

}  // namespace

// ---------------------------------------------------------------- Emitter

void Emitter::Out::Flush() noexcept {
    DWORD written = 0;
    if (file != INVALID_HANDLE_VALUE && used) WriteFile(file, buf, used, &written, nullptr);
    used = 0;
}

void Emitter::Out::Put(const char* s, std::size_t n) noexcept {
    while (n) {
        if (used == sizeof(buf)) Flush();
        const std::size_t room = sizeof(buf) - used;
        const std::size_t take = n < room ? n : room;
        memcpy(buf + used, s, take);
        used += static_cast<DWORD>(take);
        s += take;
        n -= take;
    }
}

void Emitter::Out::Puts(const char* s) noexcept { Put(s, strlen(s)); }

bool Emitter::Open(const wchar_t* logPath, const wchar_t* jsonPath) noexcept {
    log_.used = json_.used = 0;
    inSection_ = false;
    firstField_ = true;
    log_.file = CreateNew(logPath);
    if (log_.file == INVALID_HANDLE_VALUE) return false;
    json_.file = CreateNew(jsonPath);  // optional: the .log alone is enough
    json_.Puts("{");
    return true;
}

void Emitter::Banner(const char* text) noexcept {
    log_.Puts(text);
    log_.Puts("\r\n");
    json_.Puts("\"banner\":");
    JsonString(text);
    firstField_ = false;
}

void Emitter::JsonString(const char* s) noexcept {
    json_.Put("\"", 1);
    for (; *s; ++s) {
        const unsigned char c = static_cast<unsigned char>(*s);
        if (c == '"' || c == '\\') {
            const char escaped[] = {'\\', static_cast<char>(c)};
            json_.Put(escaped, 2);
        } else if (c < 0x20) {
            json_.Put(" ", 1);
        } else {
            json_.Put(s, 1);
        }
    }
    json_.Put("\"", 1);
}

void Emitter::Section(const char* name) noexcept {
    log_.Puts("\r\n[");
    log_.Puts(name);
    log_.Puts("]\r\n");
    if (inSection_) json_.Puts("}");
    json_.Puts(",");
    JsonString(name);
    json_.Puts(":{");
    inSection_ = true;
    firstField_ = true;
}

void Emitter::Format(const char* fmt, va_list args) noexcept {
    _vsnprintf_s(raw_, sizeof(raw_), _TRUNCATE, fmt, args);
    for (char* p = raw_; *p; ++p)
        if (*p == '\r' || *p == '\n') *p = ' ';
    RedactUserPaths(raw_, text_, sizeof(text_));
}

void Emitter::Field(const char* key, const char* fmt, ...) noexcept {
    va_list args;
    va_start(args, fmt);
    Format(fmt, args);
    va_end(args);
    log_.Puts(key);
    log_.Puts("=");
    log_.Puts(text_);
    log_.Puts("\r\n");
    if (!firstField_) json_.Puts(",");
    JsonString(key);
    json_.Puts(":");
    JsonString(text_);
    firstField_ = false;
}

void Emitter::List(const char* key) noexcept {
    listKey_ = key;
    firstItem_ = true;
    if (!firstField_) json_.Puts(",");
    JsonString(key);
    json_.Puts(":[");
    firstField_ = false;
}

void Emitter::Item(const char* fmt, ...) noexcept {
    va_list args;
    va_start(args, fmt);
    Format(fmt, args);
    va_end(args);
    log_.Puts(listKey_);
    log_.Puts("=");
    log_.Puts(text_);
    log_.Puts("\r\n");
    if (!firstItem_) json_.Puts(",");
    JsonString(text_);
    firstItem_ = false;
}

void Emitter::EndList() noexcept { json_.Puts("]"); }

void Emitter::Flush() noexcept {
    log_.Flush();
    json_.Flush();
}

void Emitter::Close() noexcept {
    if (inSection_) json_.Puts("}");
    json_.Puts("}\r\n");
    Flush();
    if (log_.file != INVALID_HANDLE_VALUE) CloseHandle(log_.file);
    if (json_.file != INVALID_HANDLE_VALUE) CloseHandle(json_.file);
    log_.file = json_.file = INVALID_HANDLE_VALUE;
}

// ---------------------------------------------------------------- setup and sampling

void InitReportEnvironment() noexcept {
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(g_self, path, MAX_PATH);
    DirOf(path, g_asiDir);
    GetModuleFileNameW(nullptr, g_exePath, MAX_PATH);
    DirOf(g_exePath, g_exeDir);

    const DWORD n = GetEnvironmentVariableW(L"VICECRASH_LOG_DIR", g_logDir, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        // %LOCALAPPDATA%\ViceSuite\ViceCrash\ViceCrashLogs: reports never land in the game folder.
        wchar_t base[MAX_PATH] = L"";
        const DWORD b = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        if (!b || b >= MAX_PATH) GetTempPathW(MAX_PATH, base);
        const size_t len = wcslen(base);
        if (len && base[len - 1] == L'\\') base[len - 1] = L'\0';
        _snwprintf_s(g_logDir, _TRUNCATE, L"%s\\ViceSuite", base);
        CreateDirectoryW(g_logDir, nullptr);
        wcscat_s(g_logDir, L"\\ViceCrash");
        CreateDirectoryW(g_logDir, nullptr);
        wcscat_s(g_logDir, L"\\ViceCrashLogs");
    }
    CreateDirectoryW(g_logDir, nullptr);

    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW os{sizeof(os)};
    if (auto get = reinterpret_cast<RtlGetVersionFn>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
        get(&os);
    DWORD ubr = 0, size = sizeof(ubr);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR",
                 RRF_RT_REG_DWORD, nullptr, &ubr, &size);
    _snprintf_s(g_os, _TRUNCATE, "Windows %lu.%lu build %lu.%lu", os.dwMajorVersion, os.dwMinorVersion,
                os.dwBuildNumber, ubr);

    int regs[4] = {};
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004u) {
        for (int i = 0; i < 3; ++i) {
            __cpuid(regs, 0x80000002 + i);
            memcpy(g_cpu + i * 16, regs, 16);
        }
        // The brand string is space-padded.
        for (std::size_t end = strlen(g_cpu); end && g_cpu[end - 1] == ' '; --end) g_cpu[end - 1] = '\0';
    }

    // A private handle so we never share a DbgHelp session with the game, and a local-only search
    // path so a crash never waits on a symbol server.
    DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &g_symProcess, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_UNDNAME |
                  SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    static wchar_t search[MAX_PATH * 2 + 2];
    _snwprintf_s(search, _TRUNCATE, L"%s;%s", g_exeDir, g_asiDir);
    SymInitializeW(g_symProcess, search, FALSE);
}

void SampleRuntime() noexcept {
    // LARP_* / VICTORY_* variables.
    if (wchar_t* block = GetEnvironmentStringsW()) {
        const long next = 1 - g_envIndex;
        char* out = g_env[next];
        std::size_t used = 0;
        for (const wchar_t* e = block; *e; e += wcslen(e) + 1) {
            if (_wcsnicmp(e, L"LARP_", 5) && _wcsnicmp(e, L"VICTORY_", 8)) continue;
            char line[1024];
            Utf8(e, line, sizeof(line));
            const std::size_t length = strlen(line) + 1;
            if (used + length + 1 > sizeof(g_env[next])) break;
            memcpy(out + used, line, length);
            used += length;
        }
        out[used] = 0;
        FreeEnvironmentStringsW(block);
        InterlockedExchange(&g_envIndex, next);
    }

    DrainInfoQueue();
    if (g_dred.captured) return;  // keep the VRAM numbers from before the removal

    // VRAM: wait for the game's device (or 10 s) so we ask the adapter it really uses.
    static const ULONGLONG started = GetTickCount64();
    static IDXGIAdapter3* adapter = nullptr;
    static bool matched = false;
    if (!g_haveDevice && GetTickCount64() - started < 10000) return;
    if (!adapter || (g_haveDevice && !matched)) {
        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
        IDXGIAdapter3* found = nullptr;
        if (g_haveDevice) {
            factory->EnumAdapterByLuid(g_deviceLuid, IID_PPV_ARGS(&found));
            matched = found != nullptr;
        }
        if (!found) {
            IDXGIAdapter1* first = nullptr;
            if (SUCCEEDED(factory->EnumAdapters1(0, &first))) {
                first->QueryInterface(IID_PPV_ARGS(&found));
                first->Release();
            }
        }
        factory->Release();
        if (!found) return;
        adapter = found;  // at most one earlier reference is left behind, on purpose (see g_adapter)

        DXGI_ADAPTER_DESC desc{};
        adapter->GetDesc(&desc);
        Utf8(desc.Description, g_gpu.name, sizeof(g_gpu.name));
        g_gpu.vendorId = desc.VendorId;
        g_gpu.dedicatedBytes = desc.DedicatedVideoMemory;
        LARGE_INTEGER v{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
            _snprintf_s(g_gpu.driver, _TRUNCATE, "%u.%u.%u.%u", HIWORD(v.HighPart), LOWORD(v.HighPart),
                        HIWORD(v.LowPart), LOWORD(v.LowPart));
        g_gpu.valid = true;
        g_adapter = adapter;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, other{};
    if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
        g_gpu.localUsage = local.CurrentUsage;
        g_gpu.localBudget = local.Budget;
    }
    if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &other))) {
        g_gpu.nonLocalUsage = other.CurrentUsage;
        g_gpu.nonLocalBudget = other.Budget;
    }
}

// ---------------------------------------------------------------- the report

void WriteReport(const Request& request) noexcept {
    static Emitter out;
    static wchar_t logPath[MAX_PATH * 2];
    SYSTEMTIME now{};
    GetLocalTime(&now);
    if (!OpenReport(out, now, logPath)) return;
    EnumerateModules();

    const EXCEPTION_RECORD& record = request.record;
    const CONTEXT& c = request.context;

    out.Banner(pev::kBanner);
    out.Section("Report");
    out.Field("version", "%s", VICECRASH_VERSION);
    out.Field("kind", "%s", request.kind);
    out.Field("time", "%04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour,
              now.wMinute, now.wSecond);
    out.Field("salt", "%016llX", pev::RuntimeStateSalt());
    Utf8(g_exePath, g_path8, sizeof(g_path8));
    out.Field("process", "%s", g_path8);

    out.Section("Exception");
    if (record.ExceptionCode) {
        out.Field("code", "0x%08lX", record.ExceptionCode);
        out.Field("name", "%s", ExceptionName(record.ExceptionCode));
    } else {
        out.Field("code", "none");
        out.Field("name", "%s", request.kind);
    }
    const auto address = reinterpret_cast<std::uintptr_t>(record.ExceptionAddress);
    out.Field("address", "0x%llX", static_cast<unsigned long long>(address ? address : c.Rip));
    const Mod* faulting = FindModule(address ? address : c.Rip);
    out.Field("module", "%s", faulting ? faulting->name : "");
    out.Field("rva", "0x%llX",
              static_cast<unsigned long long>(faulting ? (address ? address : c.Rip) - faulting->base : 0));
    if ((record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION || record.ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        record.NumberParameters >= 2) {
        const ULONG_PTR how = record.ExceptionInformation[0];
        out.Field("access", "%s", how == 1 ? "write" : how == 8 ? "execute" : "read");
        out.Field("target", "0x%llX", static_cast<unsigned long long>(record.ExceptionInformation[1]));
    }

    out.Section("Registers");
    const struct {
        const char* name;
        DWORD64 value;
    } registers[] = {{"rax", c.Rax}, {"rbx", c.Rbx}, {"rcx", c.Rcx}, {"rdx", c.Rdx}, {"rsi", c.Rsi},
                     {"rdi", c.Rdi}, {"rbp", c.Rbp}, {"rsp", c.Rsp}, {"r8", c.R8},   {"r9", c.R9},
                     {"r10", c.R10}, {"r11", c.R11}, {"r12", c.R12}, {"r13", c.R13}, {"r14", c.R14},
                     {"r15", c.R15}, {"rip", c.Rip}, {"eflags", c.EFlags}};
    for (const auto& r : registers) out.Field(r.name, "0x%016llX", r.value);

    static std::uintptr_t frames[64];
    const int frameCount = RawUnwind(c, frames, 64);
    out.Section("RawStack");
    out.List("frame");
    for (int i = 0; i < frameCount; ++i) {
        const Mod* m = FindModule(frames[i]);
        char text[200];
        FormatFrame(text, sizeof(text), m ? m->name : "?", m ? frames[i] - m->base : frames[i], "", "");
        out.Item("%s", text);
    }
    out.EndList();
    out.Flush();

    out.Section("System");
    out.Field("os", "%s", g_os);
    out.Field("cpu", "%s", g_cpu);
    MEMORYSTATUSEX memory{sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    out.Field("ramTotal", "%llu", memory.ullTotalPhys);
    out.Field("ramFree", "%llu", memory.ullAvailPhys);
    out.Field("commitFree", "%llu", memory.ullAvailPageFile);
    PROCESS_MEMORY_COUNTERS_EX used{};
    used.cb = sizeof(used);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&used),
                                sizeof(used))) {
        out.Field("workingSetMiB", "%llu", static_cast<unsigned long long>(used.WorkingSetSize >> 20));
        out.Field("commitMiB", "%llu", static_cast<unsigned long long>(used.PrivateUsage >> 20));
    }

    WriteGpu(out);

    out.Section("Dred");
    out.Field("hooked", "%ld", g_hookInstalled);
    out.Field("deviceSeen", "%ld", g_haveDevice);
    out.Field("enabled", "%ld", g_dredEnabled);
    if (g_dred.captured) {
        out.Field("reason", "0x%08lX", static_cast<unsigned long>(g_dred.reason));
        out.Field("pageFaultVA", "0x%llX", g_dred.pageFaultVA);
        out.Field("pageFaultFlags", "0x%X", g_dred.pageFaultFlags);
        out.Field("deviceState", "%d", g_dred.deviceState);
        out.List("op");
        for (int i = 0; i < g_dred.breadcrumbCount; ++i) out.Item("%s", g_dred.breadcrumbs[i]);
        out.EndList();
        out.List("allocation");
        for (int i = 0; i < g_dred.allocationCount; ++i) out.Item("%s", g_dred.allocations[i]);
        out.EndList();
    }

    out.Section("Env");
    out.List("env");
    for (const char* e = g_env[g_envIndex]; *e; e += strlen(e) + 1) out.Item("%s", e);
    out.EndList();
    out.Flush();

    WriteViseIni(out);

    out.Section("Hooks");
    out.List("hook");
    CheckHook(out, L"dxgi.dll", "CreateDXGIFactory");
    CheckHook(out, L"dxgi.dll", "CreateDXGIFactory1");
    CheckHook(out, L"dxgi.dll", "CreateDXGIFactory2");
    CheckHook(out, L"d3d12.dll", "D3D12CreateDevice");
    CheckHook(out, L"d3d12.dll", "D3D12SerializeRootSignature");
    CheckHook(out, L"d3d11.dll", "D3D11CreateDeviceAndSwapChain");
    out.EndList();

    WriteModules(out);
    out.Flush();

    if (g_symProcess) WriteSymbolStack(out, request);
    out.Flush();
    WriteMinidump(logPath, request);
    // Last: hashing files and reading the debug layer are the likeliest to fail in a damaged process.
    DrainInfoQueue();
    WriteInfoQueue(out);
    WriteInventory(out);
    out.Close();
    LaunchViewer(logPath);
}

}  // namespace vc
