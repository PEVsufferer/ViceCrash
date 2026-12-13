// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Forces DRED on before the game creates its D3D12 device, and reads it back when the device is lost.
// D3D12CreateDevice is redirected through d3d12.dll's export table (GetProcAddress and modules loaded
// later) and every loaded module's import table (already bound calls). No instruction patching.
#include "asi.hpp"
#include "report_util.hpp"

#include <d3d12.h>
#include <psapi.h>

#include <cstdio>
#include <cstring>

namespace vc {

DredData g_dred{};
LUID g_deviceLuid{};
volatile long g_haveDevice = 0, g_dredEnabled = 0, g_hookInstalled = 0;
void* g_hookStub = nullptr;
void* g_realCreateDevice = nullptr;

namespace {

constexpr int kRemovedReasonSlot = 37;  // ID3D12Device::GetDeviceRemovedReason

using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using ReasonFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*);

struct VtableHook {
    void** vtable;
    ReasonFn real;
};
VtableHook g_vtables[8];
int g_vtableCount = 0;
SRWLOCK g_lock = SRWLOCK_INIT;
volatile long g_removalSeen = 0;

// ---------------------------------------------------------------- optional validation messages

ID3D12InfoQueue* volatile g_infoQueue = nullptr;
SRWLOCK g_infoLock = SRWLOCK_INIT;
char g_messages[64][384];  // ring buffer; g_messageCount keeps counting past 64
unsigned g_messageCount = 0;
const char* g_infoStatus = "waiting for the game to create its device";

bool CaptureRequested() noexcept {
    static const bool requested = [] {
        // %LOCALAPPDATA%\ViceSuite\ViceCrash\ViceCrash.ini first, then a read-only copy beside the .asi.
        wchar_t path[MAX_PATH + 48] = L"";
        HANDLE file = INVALID_HANDLE_VALUE;
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
        if (n && n < MAX_PATH) {
            wcscat_s(path, L"\\ViceSuite\\ViceCrash\\ViceCrash.ini");
            file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (file == INVALID_HANDLE_VALUE) {
            GetModuleFileNameW(g_self, path, MAX_PATH);
            wchar_t* slash = wcsrchr(path, L'\\');
            if (!slash) return false;
            wcscpy_s(slash + 1, _countof(path) - (slash + 1 - path), L"ViceCrash.ini");
            file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (file == INVALID_HANDLE_VALUE) return false;
        char text[4096] = "";
        DWORD read = 0;
        ReadFile(file, text, sizeof(text) - 1, &read, nullptr);
        CloseHandle(file);
        return IniFlag(strncmp(text, "\xEF\xBB\xBF", 3) ? text : text + 3, "CaptureInfoQueue");
    }();
    return requested;
}

// Only before the first device: enabling the debug layer afterwards makes D3D12 remove the device.
void EnableDebugLayer(PFN_D3D12_GET_DEBUG_INTERFACE get) noexcept {
    ID3D12Debug* debug = nullptr;
    if (FAILED(get(IID_PPV_ARGS(&debug)))) {
        g_infoStatus = "unavailable: install the Windows Graphics Tools optional feature";
        return;
    }
    debug->EnableDebugLayer();
    debug->Release();
}

// shortcut: only the first device is watched, and the reference keeps it alive; track devices if a
// title that recreates its device needs this.
void WatchMessages(ID3D12Device* device) noexcept {
    ID3D12InfoQueue* queue = nullptr;
    if (g_infoQueue || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) return;
    D3D12_MESSAGE_SEVERITY quiet[] = {D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE};
    D3D12_INFO_QUEUE_FILTER filter{};
    filter.DenyList.NumSeverities = _countof(quiet);
    filter.DenyList.pSeverityList = quiet;
    queue->AddStorageFilterEntries(&filter);
    queue->SetMessageCountLimit(4096);
    g_infoQueue = queue;
    g_infoStatus = "recording";
}

const char* OpName(D3D12_AUTO_BREADCRUMB_OP op) noexcept {
    static const char* const names[] = {
        "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
        "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles",
        "ResolveSubresource", "ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView",
        "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission",
        "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUINT", "AtomicCopyBufferUINT64",
        "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession",
        "DecodeFrame2", "ProcessFrames1", "BuildRaytracingAccelerationStructure",
        "EmitRaytracingAccelerationStructurePostbuildInfo", "CopyRaytracingAccelerationStructure",
        "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion",
        "ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand",
        "ExecuteExtensionCommand", "DispatchMesh", "EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier",
        "BeginCommandList", "DispatchGraph", "SetProgram"};
    const auto i = static_cast<unsigned>(op);
    return i < _countof(names) ? names[i] : "UnknownOp";
}

void ObjectName(const char* a, const wchar_t* w, char* out, int size) noexcept {
    out[0] = 0;
    if (a) strncpy_s(out, size, a, _TRUNCATE);
    else if (w) WideCharToMultiByte(CP_UTF8, 0, w, -1, out, size, nullptr, nullptr);
    out[size - 1] = 0;
    if (!out[0]) strncpy_s(out, size, "(unnamed)", _TRUNCATE);
}

template <class... Args>
void AddLine(char (*lines)[192], int& count, int max, const char* fmt, Args... args) noexcept {
    if (count < max) _snprintf_s(lines[count++], 192, _TRUNCATE, fmt, args...);
}

void ReadBreadcrumbs(const D3D12_AUTO_BREADCRUMB_NODE1* node) noexcept {
    for (int visited = 0; node && visited < 512; node = node->pNext, ++visited) {
        if (!node->pLastBreadcrumbValue || !node->pCommandHistory) continue;
        const UINT done = *node->pLastBreadcrumbValue, total = node->BreadcrumbCount;
        if (!done || done >= total) continue;  // never started, or finished: not the culprit
        char list[64], queue[64];
        ObjectName(node->pCommandListDebugNameA, node->pCommandListDebugNameW, list, sizeof(list));
        ObjectName(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW, queue, sizeof(queue));
        AddLine(g_dred.breadcrumbs, g_dred.breadcrumbCount, 96, "list %s on queue %s: %u of %u ops completed",
                list, queue, done, total);
        const UINT first = done > 3 ? done - 3 : 0;
        for (UINT i = first; i < total && i < done + 4; ++i) {
            // The history is a ring buffer of 65536 entries.
            char event[96] = "";  // the BeginEvent / SetMarker text recorded with this op, if any
            for (UINT c = 0; node->pBreadcrumbContexts && c < node->BreadcrumbContextsCount; ++c) {
                const D3D12_DRED_BREADCRUMB_CONTEXT& context = node->pBreadcrumbContexts[c];
                if (context.BreadcrumbIndex == i && context.pContextString)
                    ObjectName(nullptr, context.pContextString, event, sizeof(event));
            }
            AddLine(g_dred.breadcrumbs, g_dred.breadcrumbCount, 96, "  %s #%u %s%s%s",
                    i < done ? "done   " : i == done ? "RUNNING" : "pending", i,
                    OpName(node->pCommandHistory[i % 65536]), event[0] ? " " : "", event);
        }
    }
}

void ReadAllocations(const D3D12_DRED_ALLOCATION_NODE1* node, const char* state) noexcept {
    for (int i = 0; node && i < 24; node = node->pNext, ++i) {
        char name[96];
        ObjectName(node->ObjectNameA, node->ObjectNameW, name, sizeof(name));
        AddLine(g_dred.allocations, g_dred.allocationCount, 48, "%s|type %d|%s", state,
                static_cast<int>(node->AllocationType), name);
    }
}

void ReadDred(ID3D12Device* device) noexcept {
    __try {
        ID3D12DeviceRemovedExtendedData1* data = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&data)))) return;
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
        if (SUCCEEDED(data->GetAutoBreadcrumbsOutput1(&crumbs)))
            ReadBreadcrumbs(crumbs.pHeadAutoBreadcrumbNode);
        // DRED 1.2 adds the device state and page-fault flags; older runtimes only have 1.1.
        ID3D12DeviceRemovedExtendedData2* data2 = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&data2)))) {
            g_dred.deviceState = static_cast<int>(data2->GetDeviceState());
            D3D12_DRED_PAGE_FAULT_OUTPUT2 fault{};
            if (SUCCEEDED(data2->GetPageFaultAllocationOutput2(&fault))) {
                g_dred.pageFaultVA = fault.PageFaultVA;
                g_dred.pageFaultFlags = static_cast<unsigned>(fault.PageFaultFlags);
                ReadAllocations(fault.pHeadExistingAllocationNode, "existing");
                ReadAllocations(fault.pHeadRecentFreedAllocationNode, "recently-freed");
            }
            data2->Release();
        } else {
            D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
            if (SUCCEEDED(data->GetPageFaultAllocationOutput1(&fault))) {
                g_dred.pageFaultVA = fault.PageFaultVA;
                ReadAllocations(fault.pHeadExistingAllocationNode, "existing");
                ReadAllocations(fault.pHeadRecentFreedAllocationNode, "recently-freed");
            }
        }
        data->Release();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void OnDeviceRemoved(ID3D12Device* device, HRESULT reason) noexcept {
    if (InterlockedExchange(&g_removalSeen, 1)) return;
    g_dred.reason = reason;
    ReadDred(device);
    g_dred.captured = true;
    CONTEXT context{};
    RtlCaptureContext(&context);
    // Unwind past our own frames so the report names whoever noticed the removal, not ViceCrash.
    void* module = nullptr;
    while (RtlPcToFileHeader(reinterpret_cast<void*>(context.Rip), &module) == g_self) {
        DWORD64 imageBase = 0, establisher = 0;
        PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
        if (!function) break;
        void* handlerData = nullptr;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context, &handlerData,
                         &establisher, nullptr);
    }
    SubmitReport("device-removed", nullptr, &context);
}

HRESULT STDMETHODCALLTYPE RemovedReasonDetour(ID3D12Device* self) {
    void** vtable = *reinterpret_cast<void***>(self);
    ReasonFn real = g_vtables[0].real;
    for (int i = 0; i < g_vtableCount; ++i)
        if (g_vtables[i].vtable == vtable) real = g_vtables[i].real;
    const HRESULT reason = real(self);
    if (FAILED(reason)) OnDeviceRemoved(self, reason);
    return reason;
}

bool WritePointer(void** slot, void* value) noexcept {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(*slot), old, &old);
    return true;
}

void HookDevice(ID3D12Device* device) noexcept {
    void** vtable = *reinterpret_cast<void***>(device);
    AcquireSRWLockExclusive(&g_lock);
    bool known = vtable[kRemovedReasonSlot] == reinterpret_cast<void*>(&RemovedReasonDetour);
    if (!known && g_vtableCount < 8) {
        g_vtables[g_vtableCount] = {vtable, reinterpret_cast<ReasonFn>(vtable[kRemovedReasonSlot])};
        ++g_vtableCount;
        WritePointer(&vtable[kRemovedReasonSlot], reinterpret_cast<void*>(&RemovedReasonDetour));
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void EnableDred() noexcept {
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    auto get = d3d12 ? reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(
                           GetProcAddress(d3d12, "D3D12GetDebugInterface"))
                     : nullptr;
    if (!get) return;
    if (CaptureRequested() && !g_haveDevice) EnableDebugLayer(get);
    ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
    if (FAILED(get(IID_PPV_ARGS(&settings)))) return;
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    ID3D12DeviceRemovedExtendedDataSettings1* settings1 = nullptr;  // event names need DRED 1.2
    if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&settings1)))) {
        settings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings1->Release();
    }
    settings->Release();
    InterlockedExchange(&g_dredEnabled, 1);
}

HRESULT WINAPI CreateDeviceDetour(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** out) {
    EnableDred();
    const HRESULT result = reinterpret_cast<CreateDeviceFn>(g_realCreateDevice)(adapter, level, iid, out);
    if (SUCCEEDED(result) && out && *out) {
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&device)))) {
            HookDevice(device);
            if (CaptureRequested()) WatchMessages(device);
            g_deviceLuid = device->GetAdapterLuid();
            InterlockedExchange(&g_haveDevice, 1);
            if (g_monitorWake) SetEvent(g_monitorWake);
            device->Release();
        }
    }
    return result;
}

// An export is a 32-bit offset from the module base, so the jump to us must live just above it.
void* AllocateStubAbove(std::uintptr_t base, std::size_t imageSize) noexcept {
    for (std::uintptr_t at = (base + imageSize + 0xFFFF) & ~std::uintptr_t{0xFFFF};
         at < base + 0x7FFF0000; at += 0x10000) {
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_RESERVE | MEM_COMMIT,
                                   PAGE_READWRITE))
            return p;
    }
    return nullptr;
}

bool PatchExport(HMODULE module) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return false;
    auto exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    auto ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    auto functions = reinterpret_cast<DWORD*>(base + exports->AddressOfFunctions);
    for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
        if (strcmp(reinterpret_cast<const char*>(base + names[i]), "D3D12CreateDevice")) continue;
        DWORD* slot = &functions[ordinals[i]];
        auto stub = static_cast<unsigned char*>(AllocateStubAbove(base, nt->OptionalHeader.SizeOfImage));
        if (!stub) return false;
        const unsigned char jump[] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0]
        const auto target = reinterpret_cast<std::uintptr_t>(&CreateDeviceDetour);
        memcpy(stub, jump, sizeof(jump));
        memcpy(stub + sizeof(jump), &target, sizeof(target));
        DWORD old = 0;
        VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), stub, 14);
        if (!VirtualProtect(slot, sizeof(DWORD), PAGE_READWRITE, &old)) return false;
        g_hookStub = stub;
        *slot = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(stub) - base);
        VirtualProtect(slot, sizeof(DWORD), old, &old);
        return true;
    }
    return false;
}

void PatchImports(HMODULE module) noexcept {
    __try {
        const auto base = reinterpret_cast<std::uintptr_t>(module);
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return;
        for (auto import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
             import->Name; ++import) {
            if (_stricmp(reinterpret_cast<const char*>(base + import->Name), "d3d12.dll")) continue;
            for (auto slot = reinterpret_cast<void**>(base + import->FirstThunk); *slot; ++slot)
                if (*slot == g_realCreateDevice)
                    WritePointer(slot, reinterpret_cast<void*>(&CreateDeviceDetour));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

}  // namespace

void DrainInfoQueue() noexcept {
    ID3D12InfoQueue* queue = g_infoQueue;
    // Never wait: if another thread is draining (or died doing it), report what is already stored.
    if (!queue || !TryAcquireSRWLockExclusive(&g_infoLock)) return;
    __try {
        const UINT64 count = queue->GetNumStoredMessages();
        alignas(D3D12_MESSAGE) static char buffer[4096];
        for (UINT64 i = count > 64 ? count - 64 : 0; i < count; ++i) {
            SIZE_T length = sizeof(buffer);
            auto message = reinterpret_cast<D3D12_MESSAGE*>(buffer);
            if (FAILED(queue->GetMessage(i, message, &length))) continue;  // too long for the buffer
            const char* severity = message->Severity == D3D12_MESSAGE_SEVERITY_WARNING ? "warning"
                                   : message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ? "error"
                                                                                       : "corruption";
            _snprintf_s(g_messages[g_messageCount++ % 64], sizeof(g_messages[0]), _TRUNCATE, "%s #%d: %s",
                        severity, static_cast<int>(message->ID), message->pDescription);
        }
        queue->ClearStoredMessages();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    ReleaseSRWLockExclusive(&g_infoLock);
}

void WriteInfoQueue(Emitter& out) noexcept {
    if (!CaptureRequested()) return;
    out.Section("InfoQueue");
    out.Field("status", "%s", g_infoStatus);
    out.List("message");
    for (unsigned i = g_messageCount > 64 ? g_messageCount - 64 : 0; i < g_messageCount; ++i)
        out.Item("%s", g_messages[i % 64]);
    out.EndList();
}

// shortcut: D3D12GetInterface/ID3D12DeviceFactory device creation is not intercepted; hook it if a
// title ships that path.
void InstallD3D12Hook() noexcept {
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) return;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_hookInstalled) {
        g_realCreateDevice = reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice"));
        if (g_realCreateDevice && PatchExport(d3d12)) {
            static HMODULE modules[1024];
            DWORD needed = 0;
            if (K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed))
                for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < 1024; ++i)
                    if (modules[i] != g_self && modules[i] != d3d12) PatchImports(modules[i]);
            InterlockedExchange(&g_hookInstalled, 1);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

}  // namespace vc
