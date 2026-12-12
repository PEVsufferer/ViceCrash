// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Hardware fault injection: makes a real GPU write to a released buffer (or, if the driver still has it
// mapped, to an address that was never allocated), then checks what ViceCrash.asi reported. THIS REMOVES THE D3D12 DEVICE FOR REAL; save your work before running it.
// On an RTX 3060 Ti with driver 617.42 the page-fault address, freed-resource and marker-name checks fail:
// DRED itself returns nothing for them (see the "raw DRED" lines it prints).
// Run it from build\bin, next to ViceCrash.asi and ViceCrashUI.exe. Exit code 0 = every check passed.
#include "../tests/check.hpp"
#include "core.hpp"

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dbghelp.h>
#include <dxgi1_6.h>

#include <cstdlib>
#include <string>

namespace fs = std::filesystem;

namespace {

constexpr UINT64 kBytes = 64ull << 20;
constexpr D3D12_GPU_VIRTUAL_ADDRESS kNeverMapped = 0x8000000000ull;

// Small enough to finish well inside the 2 s TDR limit: if nothing faults, nothing hangs.
constexpr char kShader[] = R"(
RWByteAddressBuffer target : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    [loop] for (uint i = 0; i < 4096; ++i) target.Store(((id.x * 4096 + i) * 4) & 0x3FFFFFF, i);
})";

#define MUST(call)                                                                  \
    do {                                                                            \
        const HRESULT hr_ = (call);                                                 \
        if (FAILED(hr_)) {                                                          \
            std::printf("setup failed 0x%08lX: %s\n", hr_, #call);                  \
            std::exit(3);                                                           \
        }                                                                           \
    } while (0)

void Marker(ID3D12GraphicsCommandList* list, const wchar_t* text, bool begin) {
    const UINT bytes = static_cast<UINT>((wcslen(text) + 1) * sizeof(wchar_t));
    if (begin) list->BeginEvent(0, text, bytes);  // 0 = UTF-16 text
    else list->SetMarker(0, text, bytes);
}

// Records and submits a write to `target`, or to a buffer it creates and releases when target is 0.
// Returns the address written.
D3D12_GPU_VIRTUAL_ADDRESS Fault(ID3D12Device* device, D3D12_GPU_VIRTUAL_ADDRESS target) {
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    MUST(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)));
    MUST(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    MUST(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)));
    queue->SetName(L"ViceCrashFaultQueue");
    list->SetName(L"ViceCrashFaultList");

    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* blob = nullptr;
    ID3DBlob* shader = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pipeline = nullptr;
    MUST(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
    MUST(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    MUST(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = root;
    pipelineDesc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    MUST(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));

    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kBytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buffer = nullptr;
    if (!target) {
        MUST(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&buffer)));
        buffer->SetName(L"ViceCrashFaultTarget");
    }
    const D3D12_GPU_VIRTUAL_ADDRESS address = buffer ? buffer->GetGPUVirtualAddress() : target;

    Marker(list, L"ViceCrash fault test frame", true);
    Marker(list, L"about to write a released buffer", false);
    list->SetComputeRootSignature(root);
    list->SetPipelineState(pipeline);
    list->SetComputeRootUnorderedAccessView(0, address);
    list->Dispatch(16, 1, 1);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // waits for the dispatch
    list->ResourceBarrier(1, &barrier);
    list->EndEvent();
    MUST(list->Close());

    if (buffer) {
        buffer->Release();  // the bug under test: the list still holds its address
        Sleep(500);         // give the driver time to unmap it
    }
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);

    ID3D12Fence* fence = nullptr;
    MUST(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    queue->Signal(fence, 1);
    fence->SetEventOnCompletion(1, done);
    WaitForSingleObject(done, 30000);  // a removed device signals every fence
    Sleep(1000);                       // a fault can be delivered just after the work retires
    return address;
}

// What the runtime itself says, to tell a ViceCrash bug from something the driver did not record.
void PrintRawDred(ID3D12Device* device) {
    ID3D12DeviceRemovedExtendedData2* data = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&data)))) return;
    D3D12_DRED_PAGE_FAULT_OUTPUT2 fault{};
    const HRESULT hr = data->GetPageFaultAllocationOutput2(&fault);
    std::printf("raw DRED: state=%d pageFault hr=0x%08lX VA=0x%llX existing=%d freed=%d\n",
                static_cast<int>(data->GetDeviceState()), hr, fault.PageFaultVA,
                fault.pHeadExistingAllocationNode != nullptr, fault.pHeadRecentFreedAllocationNode != nullptr);
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
    if (SUCCEEDED(data->GetAutoBreadcrumbsOutput1(&crumbs)))
        for (auto node = crumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
            std::printf("raw DRED: node ops=%u done=%u contexts=%u\n", node->BreadcrumbCount,
                        node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0, node->BreadcrumbContextsCount);
            for (UINT i = 0; i < node->BreadcrumbContextsCount; ++i)
                std::printf("raw DRED:   context #%u %ls\n", node->pBreadcrumbContexts[i].BreadcrumbIndex,
                            node->pBreadcrumbContexts[i].pContextString);
        }
    data->Release();
}

// The exception stream names the thread, and the module list holds the catcher.
void CheckDump(const fs::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    if (file == INVALID_HANDLE_VALUE) return;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    void* view = mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    CHECK(view != nullptr);
    if (view) {
        void* stream = nullptr;
        ULONG size = 0;
        CHECK(MiniDumpReadDumpStream(view, ExceptionStream, nullptr, &stream, &size));
        if (stream) CHECK(static_cast<MINIDUMP_EXCEPTION_STREAM*>(stream)->ThreadId == GetCurrentThreadId());
        stream = nullptr;
        CHECK(MiniDumpReadDumpStream(view, ModuleListStream, nullptr, &stream, &size));
        bool found = false;
        if (stream) {
            const auto* modules = static_cast<MINIDUMP_MODULE_LIST*>(stream);
            for (ULONG i = 0; i < modules->NumberOfModules; ++i) {
                const auto* name = reinterpret_cast<const MINIDUMP_STRING*>(static_cast<const char*>(view) +
                                                                            modules->Modules[i].ModuleNameRva);
                found |= std::wstring(name->Buffer, name->Length / sizeof(wchar_t)).ends_with(L"ViceCrash.asi");
            }
        }
        CHECK(found);
        UnmapViewOfFile(view);
    }
    if (mapping) CloseHandle(mapping);
    CloseHandle(file);
}

DWORD VerifyInViewer(const fs::path& viewer, const fs::path& log) {
    std::wstring command = L"\"" + viewer.wstring() + L"\" --verify-report \"" + log.wstring() + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    DWORD exitCode = 0xFFFFFFFF;
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        if (WaitForSingleObject(process.hProcess, 30000) == WAIT_TIMEOUT) TerminateProcess(process.hProcess, 99);
        GetExitCodeProcess(process.hProcess, &exitCode);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    return exitCode;
}

}  // namespace

int wmain() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path bin = fs::path(self).parent_path();
    const fs::path logs = bin / L"fault-reports";
    std::error_code ec;
    fs::remove_all(logs, ec);
    SetEnvironmentVariableW(L"VICECRASH_LOG_DIR", logs.c_str());
    SetEnvironmentVariableW(L"VICECRASH_NO_UI", L"1");

    // Load the catcher the way ViceASI does. It must do all the DRED setup itself.
    HMODULE catcher = LoadLibraryW((bin / L"ViceCrash.asi").c_str());
    if (!catcher) return 3;
    if (auto initialize = reinterpret_cast<void (*)()>(GetProcAddress(catcher, "InitializeASI"))) initialize();

    IDXGIFactory6* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    MUST(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    MUST(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
    DXGI_ADAPTER_DESC1 info{};
    adapter->GetDesc1(&info);
    std::printf("adapter: %ls\n", info.Description);
    if (info.VendorId != 0x10DE) {
        std::printf("the high-performance adapter is not an NVIDIA GPU; nothing was faulted\n");
        return 3;
    }
    ID3D12Device* device = nullptr;
    MUST(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    Sleep(1500);  // let the monitor thread sample VRAM

    D3D12_GPU_VIRTUAL_ADDRESS address = Fault(device, 0);
    // A game notices removal here; ViceCrash writes the report inside this call.
    HRESULT reason = device->GetDeviceRemovedReason();
    const bool releasedFaulted = FAILED(reason);
    if (!releasedFaulted) {
        std::printf("the released buffer (0x%llX) was still mapped; writing a never-allocated address\n", address);
        address = Fault(device, kNeverMapped);
        reason = device->GetDeviceRemovedReason();
    }
    for (int i = 0; reason == S_OK && i < 100; ++i) {
        Sleep(100);
        reason = device->GetDeviceRemovedReason();
    }
    std::printf("faulting %s VA: 0x%llX..0x%llX\nremoved reason: 0x%08lX\n",
                releasedFaulted ? "released-buffer" : "never-allocated", address, address + kBytes, reason);
    CHECK(FAILED(reason));
    PrintRawDred(device);

    fs::path log;
    for (fs::directory_iterator it(logs, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == L".log") log = it->path();
    CHECK(!log.empty());
    if (log.empty()) return 1;

    const vc::Report report = vc::ParseReport(vc::ReadTextFile(log));
    const auto findings = vc::Diagnose(report);
    std::printf("report: %s\ndiagnosis: %s\n%s\n", vc::ToUtf8(log).c_str(), findings.front().title.c_str(),
                findings.front().detail.c_str());
    for (const char* key : {"reason", "pageFaultVA", "pageFaultFlags", "deviceState", "op", "allocation"})
        for (const auto& value : report.All("Dred", key)) std::printf("  %s=%s\n", key, value.c_str());

    CHECK(report.Get("Report", "kind") == "device-removed");
    CHECK(report.Get("Dred", "enabled") == "1");
    const auto va = std::strtoull(report.Get("Dred", "pageFaultVA").c_str(), nullptr, 16);
    CHECK(va >= address && va < address + kBytes);
    CHECK(findings.front().title.starts_with("GPU page fault at"));
    bool running = false, marker = false, freed = false;
    for (const auto& op : report.All("Dred", "op")) {
        running |= op.find("RUNNING") != std::string::npos;
        marker |= op.find("about to write a released buffer") != std::string::npos;
    }
    for (const auto& a : report.All("Dred", "allocation"))
        freed |= a.starts_with("recently-freed") && a.ends_with("ViceCrashFaultTarget");
    CHECK(running);
    CHECK(marker);
    if (releasedFaulted) CHECK(freed);
    else std::printf("NOT COVERED: naming a recently freed resource (it stayed mapped)\n");

    CheckDump(fs::path(log).replace_extension(L".dmp"));
    const DWORD viewer = VerifyInViewer(bin / L"ViceCrashUI.exe", log);
    std::printf("ViceCrashUI --verify-report exit: %lu\n", viewer);
    CHECK(viewer == 0);
    std::printf(g_failures ? "%d check(s) FAILED\n" : "all checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
