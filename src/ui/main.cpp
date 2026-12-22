// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// ViceCrashUI: dark-mode viewer for ViceCrash reports and the pre-flight scanner.
#include "core.hpp"
#include "pev_identity.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <cstdlib>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace fs = std::filesystem;

namespace {

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_target = nullptr;
UINT g_resizeWidth = 0, g_resizeHeight = 0;
float g_scale = 1.0f;

struct Loaded {
    bool valid = false;
    std::string path, error;
    vc::Report report;
    std::vector<vc::Finding> findings;
} g_loaded;

std::vector<vc::Finding> g_scan;
std::string g_scanDir, g_status;
fs::path g_crashDir;  // what the sidebar lists
std::vector<fs::path> g_recent;
bool g_sidebar = false;

void Load(const fs::path& path) {
    g_loaded = {};
    g_loaded.path = vc::ToUtf8(path);
    g_loaded.report = vc::LoadReport(path);
    if (!g_loaded.report.sections.count("Report")) {
        g_loaded.error = "That file is not a ViceCrash report: " + g_loaded.path;
        return;
    }
    g_loaded.findings = vc::Diagnose(g_loaded.report);
    g_loaded.valid = true;
}

void Open(const fs::path& path) {
    g_status.clear();
    Load(path);
    if (g_loaded.valid) {
        g_crashDir = path.parent_path();
        g_recent = vc::RecentReports(g_crashDir);
    }
}

// Where the catcher writes when no report has been opened yet.
fs::path DefaultCrashDir() {
    wchar_t buffer[MAX_PATH] = L"";
    const DWORD n = GetEnvironmentVariableW(L"VICECRASH_LOG_DIR", buffer, MAX_PATH);
    if (n && n < MAX_PATH) return buffer;
    std::error_code ec;
    const DWORD b = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH);
    const fs::path base = (b && b < MAX_PATH) ? fs::path(buffer) : fs::temp_directory_path(ec);
    return base / L"ViceSuite" / L"ViceCrash" / L"ViceCrashLogs";  // same default as the catcher
}

fs::path PickPath(HWND owner, bool folder) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog)))) return {};
    if (folder) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS);
    } else {
        const COMDLG_FILTERSPEC filter{L"ViceCrash report (*.log;*.json;*.dmp)", L"*.log;*.json;*.dmp"};
        dialog->SetFileTypes(1, &filter);
    }
    fs::path picked;
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            picked = path;
            CoTaskMemFree(path);
        }
        item->Release();
    }
    dialog->Release();
    return picked;
}

// ---------------------------------------------------------------- drawing

ImVec4 SeverityColor(vc::Severity severity) {
    switch (severity) {
        case vc::Severity::Critical: return {1.0f, 0.44f, 0.56f, 1.0f};   // coral #FF708F
        case vc::Severity::Warning: return {1.0f, 0.69f, 0.18f, 1.0f};    // gold #FFB02E
        default: return {0.16f, 0.76f, 1.0f, 1.0f};                       // sky #29C2FF
    }
}

constexpr ImVec4 kMagenta{1.0f, 0.165f, 0.52f, 1.0f};  // #FF2A85
constexpr ImVec4 kSky{0.16f, 0.76f, 1.0f, 1.0f};       // #29C2FF
constexpr ImVec4 kGreen{0.25f, 0.85f, 0.45f, 1.0f};

// "[ ARMED ]"-style pill: tinted fill, coloured text, 1px border.
void Badge(const char* label, ImVec4 color, bool on) {
    if (!on) color = ImGui::GetStyle().Colors[ImGuiCol_TextDisabled];
    const ImVec2 pad = ImGui::GetStyle().FramePadding;
    const ImVec2 size = ImGui::CalcTextSize(label);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 q{p.x + size.x + pad.x * 2, p.y + size.y + pad.y};
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, q, ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, 0.16f)), 3 * g_scale);
    dl->AddRect(p, q, ImGui::GetColorU32(color), 3 * g_scale);
    dl->AddText({p.x + pad.x, p.y + pad.y / 2}, ImGui::GetColorU32(color), label);
    ImGui::Dummy({q.x - p.x, q.y - p.y});
}

void Text(const std::string& text) { ImGui::TextUnformatted(text.c_str()); }

void Wrapped(const std::string& text) {
    ImGui::PushTextWrapPos(0.0f);
    Text(text);
    ImGui::PopTextWrapPos();
}

void Card(const vc::Finding& finding, int id, const char* heading) {
    ImGui::PushID(id);
    ImGui::PushStyleColor(ImGuiCol_Border, SeverityColor(finding.severity));
    ImGui::BeginChild("card", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::TextColored(SeverityColor(finding.severity), "[%s]", vc::SeverityName(finding.severity));
    if (heading) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", heading);
    }
    Wrapped(finding.title);
    ImGui::Spacing();
    Wrapped(finding.detail);
    ImGui::Spacing();
    ImGui::TextDisabled("Recommended fix");
    Wrapped(finding.fix);
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopID();
    ImGui::Spacing();
}

bool BeginRows(const char* id, std::initializer_list<const char*> columns) {
    if (!ImGui::BeginTable(id, static_cast<int>(columns.size()),
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable |
                               ImGuiTableFlags_ScrollX,
                           ImVec2(0, 0)))
        return false;
    for (const char* c : columns) ImGui::TableSetupColumn(c, ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();
    return true;
}

void Row(std::initializer_list<std::string> cells) {
    ImGui::TableNextRow();
    for (const auto& cell : cells) {
        ImGui::TableNextColumn();
        Text(cell);
    }
}

void VramBar(const vc::Report& report) {
    const double percent = vc::VramPercent(report);
    if (percent < 0) {
        ImGui::TextDisabled("VRAM usage was not sampled.");
        return;
    }
    const auto gb = [&](const char* key) {
        return std::strtod(report.Get("Gpu", key).c_str(), nullptr) / (1024.0 * 1024 * 1024);
    };
    char label[96];
    snprintf(label, sizeof(label), "%.1f / %.1f GB budget (%.0f%%)", gb("localUsage"), gb("localBudget"), percent);
    if (vc::VramOverBudget(report))
        ImGui::TextColored(SeverityColor(vc::Severity::Critical), "[VRAM OVER-BUDGET]");
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                          SeverityColor(percent >= 95   ? vc::Severity::Critical
                                        : percent >= 85 ? vc::Severity::Warning
                                                        : vc::Severity::Info));
    ImGui::ProgressBar(static_cast<float>(std::min(percent / 100.0, 1.0)), ImVec2(-FLT_MIN, 0), label);
    ImGui::PopStyleColor();
}

void SummaryTab() {
    const auto& r = g_loaded.report;
    if (ImGui::Button("Copy Markdown Report")) {
        ImGui::SetClipboardText(vc::MarkdownReport(r).c_str());
        g_status = "Copied. Windows account names in paths were replaced with <user>.";
    }
    if (!g_status.empty()) ImGui::TextDisabled("%s", g_status.c_str());
    ImGui::Spacing();
    Card(g_loaded.findings.front(), 0, "Probable cause");
    ImGui::TextDisabled("Video memory");
    VramBar(r);
    ImGui::Spacing();
    std::string facts;  // a dump on its own has no time or OS
    for (const std::string& fact : {r.Get("Report", "time"), r.Get("Report", "kind"), r.Get("System", "os")})
        if (!fact.empty()) facts += (facts.empty() ? "" : "  |  ") + fact;
    ImGui::TextDisabled("%s", facts.c_str());
    if (g_loaded.findings.size() > 1) {
        ImGui::SeparatorText("Also noticed");
        for (std::size_t i = 1; i < g_loaded.findings.size(); ++i)
            Card(g_loaded.findings[i], static_cast<int>(i), nullptr);
    }
}

void StackTab() {
    static bool hideSystem = true;
    ImGui::Checkbox("Hide Windows system DLLs", &hideSystem);
    const auto modules = vc::Modules(g_loaded.report);
    const auto& r = g_loaded.report;
    Text(r.Get("Exception", "code") + " " + r.Get("Exception", "name") + " in " + r.Get("Exception", "module") +
         "+" + r.Get("Exception", "rva"));
    if (BeginRows("stack", {"#", "Module+Offset", "Symbol", "Source"})) {
        int index = 0;
        for (const auto& f : vc::StackFrames(r)) {
            const int number = index++;
            const bool system = std::any_of(modules.begin(), modules.end(), [&](const vc::Module& m) {
                return m.name == f.module && m.IsSystem();
            });
            if (hideSystem && system) continue;
            Row({std::to_string(number), f.Location(), f.symbol, f.source});
        }
        ImGui::EndTable();
    }
    if (ImGui::CollapsingHeader("Registers") && BeginRows("registers", {"Register", "Value"})) {
        const auto it = r.sections.find("Registers");
        if (it != r.sections.end())
            for (const auto& [name, value] : it->second) Row({name, value});
        ImGui::EndTable();
    }
}

void GpuTab() {
    const auto& r = g_loaded.report;
    Text("GPU: " + r.Get("Gpu", "name"));
    const std::string release = r.Get("Gpu", "driverRelease");
    if (const auto driver = r.Get("Gpu", "driver"); !driver.empty())  // older reports have none
        Text("Driver: " + driver + (release.empty() ? "" : "  (" + release + ")"));
    if (const auto set = r.Get("System", "workingSetMiB"); !set.empty())
        Text("Game memory: " + set + " MiB working set, " + r.Get("System", "commitMiB") + " MiB committed");
    ImGui::SeparatorText("Video memory");
    VramBar(r);
    if (const auto shared = r.Get("Gpu", "nonLocalUsage"); !shared.empty())
        Text("Shared (system RAM) usage, bytes: " + shared + " of " + r.Get("Gpu", "nonLocalBudget"));
    ImGui::SeparatorText("DRED (what the GPU was doing)");
    const bool hooked = r.Get("Dred", "hooked") == "1", dred = r.Get("Dred", "enabled") == "1";
    ImGui::AlignTextToFramePadding();
    Text("D3D12 hook:");
    ImGui::SameLine();
    Badge(hooked ? "[ ARMED ]" : "[ NOT ARMED ]", kGreen, hooked);
    ImGui::SameLine();
    Text("   DRED:");
    ImGui::SameLine();
    Badge(dred ? "[ ACTIVE ]" : "[ INACTIVE ]", kSky, dred);
    if (const std::string status = r.Get("InfoQueue", "status"); !status.empty()) {
        ImGui::SeparatorText("D3D12 validation messages");
        Text("Capture: " + status);
        for (const auto& message : r.All("InfoQueue", "message")) Wrapped(message);
        ImGui::SeparatorText("DRED");
    }
    const std::string reason = r.Get("Dred", "reason");
    if (reason.empty()) {
        ImGui::TextDisabled("The GPU device was not reported removed.");
        return;
    }
    Text("Removed reason: " + reason + "   Page fault VA: " + r.Get("Dred", "pageFaultVA"));
    const auto ops = r.All("Dred", "op");
    if (ops.empty()) ImGui::TextDisabled("No unfinished command list was recorded.");
    for (const auto& op : ops) Text(op);
    if (const auto allocations = r.All("Dred", "allocation");
        !allocations.empty() && BeginRows("allocations", {"State", "Type", "Name"})) {
        for (const auto& a : allocations) {
            auto p = vc::Split(a, '|');
            p.resize(3);
            Row({p[0], p[1], p[2]});
        }
        ImGui::EndTable();
    }
}

void ModsTab() {
    const auto& r = g_loaded.report;
    const auto hooks = r.All("Hooks", "hook");
    ImGui::SeparatorText("Graphics hooks");
    if (hooks.empty()) ImGui::TextDisabled("No third-party DXGI / Direct3D hooks detected.");
    for (const auto& h : hooks) ImGui::TextColored(SeverityColor(vc::Severity::Warning), "%s", h.c_str());
    ImGui::SeparatorText("Environment (LARP_* / VICTORY_*)");
    const auto env = r.All("Env", "env");
    if (env.empty()) ImGui::TextDisabled("None set.");
    for (const auto& e : env) Text(e);
    if (const auto ini = r.All("ViseIni", "line"); !ini.empty()) {
        ImGui::SeparatorText("vise.ini");
        for (const auto& line : ini) Text(line);
    }
    if (const auto inventory = vc::Inventory(r); !inventory.empty()) {
        ImGui::SeparatorText("Plugin and graphics DLL fingerprints");
        // Sized to its rows: the plugin table below takes whatever height is left.
        const float height = ImGui::GetTextLineHeightWithSpacing() *
                             static_cast<float>(std::min<std::size_t>(inventory.size() + 2, 12));
        if (ImGui::BeginTable("inventory", 6,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY,
                              ImVec2(0, height))) {
            for (const char* c : {"Module", "Base", "Size", "Version", "SHA-256", "Path"})
                ImGui::TableSetupColumn(c, ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableHeadersRow();
            for (const auto& f : inventory) Row({f.name, f.base, f.size, f.version, f.sha256, f.path});
            ImGui::EndTable();
        }
    }
    ImGui::SeparatorText("Loaded .asi plugins");
    const auto modules = vc::Modules(r);
    if (BeginRows("asi", {"Plugin", "Version", "Author / company", "Embedded credits (.pevinfo)", "Path"})) {
        for (const auto& m : modules)
            if (m.IsAsi()) Row({m.name, m.version, m.company, m.pevinfo, m.path});
        ImGui::EndTable();
    }
    if (ImGui::CollapsingHeader("All loaded modules") &&
        BeginRows("modules", {"Module", "Version", "Company", "Path"})) {
        for (const auto& m : modules) Row({m.name, m.version, m.company, m.path});
        ImGui::EndTable();
    }
}

void ScanTab(HWND window) {
    Wrapped("Pick the folder with your game executable to check it before playing.");
    if (ImGui::Button("Choose game folder...")) {
        const fs::path picked = PickPath(window, true);
        if (!picked.empty()) {
            wchar_t system[MAX_PATH] = L"";
            GetSystemDirectoryW(system, MAX_PATH);
            g_scanDir = vc::ToUtf8(picked);
            g_scan = vc::PreflightScan(picked, system);
        }
    }
    if (!g_scanDir.empty()) ImGui::TextDisabled("%s", g_scanDir.c_str());
    ImGui::Spacing();
    for (std::size_t i = 0; i < g_scan.size(); ++i) Card(g_scan[i], static_cast<int>(i), nullptr);
}

void Draw(HWND window) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::Begin("##main", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    {  // ViceSuite header accent: magenta title over a 2px magenta-to-sky rule
        ImGui::TextColored(kMagenta, "VICECRASH");
        ImGui::SameLine();
        ImGui::TextDisabled("ViceSuite diagnostics");
        const ImVec2 a = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::GetWindowDrawList()->AddRectFilledMultiColor(
            a, {a.x + w, a.y + 2 * g_scale}, ImGui::GetColorU32(kMagenta), ImGui::GetColorU32(kSky),
            ImGui::GetColorU32(kSky), ImGui::GetColorU32(kMagenta));
        ImGui::Dummy({w, 4 * g_scale});
    }
    if (ImGui::Button(g_sidebar ? "<< History" : "History >>")) {
        g_sidebar = !g_sidebar;
        g_recent = vc::RecentReports(g_crashDir);
    }
    ImGui::SameLine();
    if (ImGui::Button("Open report...")) {
        const fs::path picked = PickPath(window, false);
        if (!picked.empty()) Open(picked);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", g_loaded.valid ? g_loaded.path.c_str() : "No report open");
    if (!g_loaded.error.empty()) ImGui::TextColored(SeverityColor(vc::Severity::Warning), "%s", g_loaded.error.c_str());

    const float footer = ImGui::GetTextLineHeightWithSpacing();
    if (g_sidebar) {
        ImGui::BeginChild("history", ImVec2(250 * g_scale, -footer), ImGuiChildFlags_Borders);
        ImGui::TextDisabled("Recent crashes");
        if (g_recent.empty()) Wrapped("No reports in this folder yet.");
        fs::path clicked;
        for (const auto& path : g_recent) {
            std::string label = vc::ToUtf8(path.stem());
            label.erase(0, sizeof("ViceCrash_") - 1);
            if (ImGui::Selectable(label.c_str(), g_loaded.path == vc::ToUtf8(path))) clicked = path;
        }
        if (!clicked.empty()) Open(clicked);  // outside the loop: it replaces the list
        ImGui::EndChild();
        ImGui::SameLine();
    }
    ImGui::BeginGroup();
    if (ImGui::BeginTabBar("tabs")) {
        const struct {
            const char* name;
            void (*draw)();
        } tabs[] = {{"Summary & Fixes", SummaryTab}, {"Call Stack", StackTab}, {"GPU & DRED", GpuTab},
                    {"Mods & Env", ModsTab}};
        for (const auto& tab : tabs) {
            if (ImGui::BeginTabItem(tab.name)) {
                ImGui::BeginChild("body", ImVec2(0, -footer));
                if (g_loaded.valid) tab.draw();
                else ImGui::TextDisabled("Open a report, or use Pre-Flight Scan.");
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        if (ImGui::BeginTabItem("Pre-Flight Scan")) {
            ImGui::BeginChild("body", ImVec2(0, -footer));
            ScanTab(window);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::EndGroup();
    ImGui::TextDisabled("%s", PEV_CREDIT);
    ImGui::End();
}

// ---------------------------------------------------------------- window

void CreateTarget() {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) {
        g_device->CreateRenderTargetView(back, nullptr, &g_target);
        back->Release();
    }
}

bool CreateDevice(HWND window) {
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    // WARP fallback: the viewer must open even when the GPU driver is what just broke.
    for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                                    &desc, &g_swapChain, &g_device, nullptr, &g_context))) {
            CreateTarget();
            return true;
        }
    }
    return false;
}

LRESULT WINAPI WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam)) return 1;
    if (message == WM_DROPFILES) {
        const HDROP drop = reinterpret_cast<HDROP>(wparam);
        wchar_t path[MAX_PATH] = L"";
        if (DragQueryFileW(drop, 0, path, MAX_PATH)) Open(path);
        DragFinish(drop);
        return 0;
    }
    if (message == WM_SIZE && wparam != SIZE_MINIMIZED) {
        g_resizeWidth = LOWORD(lparam);
        g_resizeHeight = HIWORD(lparam);
        return 0;
    }
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

void Style() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowPadding = {16, 14};
    style.FramePadding = {10, 6};
    style.ItemSpacing = {10, 8};
    style.FrameRounding = style.TabRounding = style.ChildRounding = style.GrabRounding = 3;
    style.ChildBorderSize = style.FrameBorderSize = 1;
    // ViceSuite palette: navy #0A0D18 panels, magenta #FF2A85 accents, sky #29C2FF progress/borders.
    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg] = {0.039f, 0.051f, 0.094f, 1};
    c[ImGuiCol_ChildBg] = {0.055f, 0.07f, 0.125f, 0.88f};
    c[ImGuiCol_PopupBg] = {0.039f, 0.051f, 0.094f, 0.96f};
    c[ImGuiCol_Border] = {0.16f, 0.76f, 1.0f, 0.22f};
    c[ImGuiCol_FrameBg] = {0.08f, 0.10f, 0.17f, 1};
    c[ImGuiCol_FrameBgHovered] = {0.12f, 0.15f, 0.24f, 1};
    c[ImGuiCol_Button] = {1.0f, 0.165f, 0.52f, 0.28f};
    c[ImGuiCol_ButtonHovered] = {1.0f, 0.165f, 0.52f, 0.55f};
    c[ImGuiCol_ButtonActive] = {1.0f, 0.165f, 0.52f, 0.8f};
    c[ImGuiCol_Header] = {1.0f, 0.165f, 0.52f, 0.30f};
    c[ImGuiCol_HeaderHovered] = {1.0f, 0.165f, 0.52f, 0.50f};
    c[ImGuiCol_HeaderActive] = {1.0f, 0.165f, 0.52f, 0.75f};
    c[ImGuiCol_Tab] = {0.08f, 0.10f, 0.17f, 1};
    c[ImGuiCol_TabHovered] = {1.0f, 0.165f, 0.52f, 1.0f};  // brighter than selected, never dimmer
    c[ImGuiCol_TabSelected] = {1.0f, 0.165f, 0.52f, 0.85f};
    c[ImGuiCol_TabSelectedOverline] = {1.0f, 0.44f, 0.56f, 1};
    c[ImGuiCol_SeparatorHovered] = c[ImGuiCol_SeparatorActive] = {0.16f, 0.76f, 1.0f, 1};
    c[ImGuiCol_PlotHistogram] = {0.16f, 0.76f, 1.0f, 1};
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrab] = {0.16f, 0.76f, 1.0f, 1};
    c[ImGuiCol_NavCursor] = {1.0f, 0.165f, 0.52f, 1};
    style.ScaleAllSizes(g_scale);
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    // The viewer may sit in a game folder full of proxy DLLs: take system DLLs from System32 only.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    (void)pev::AnchorIdentity();
    OutputDebugStringA(PEV_BANNER "\n");
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

    int argc = 0;
    if (wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        // For tools and tests: load, diagnose and export a report without a window. 0 = it parsed.
        if (argc > 2 && !wcscmp(argv[1], L"--verify-report")) {
            Load(argv[2]);
            const int rc = g_loaded.valid && !vc::MarkdownReport(g_loaded.report).empty() ? 0 : 2;
            LocalFree(argv);
            CoUninitialize();
            return rc;
        }
        for (int i = 1; i < argc; ++i) {
            if (!wcscmp(argv[i], L"--crash") && i + 1 < argc) Open(argv[++i]);
            else if (argv[i][0] != L'-') Open(argv[i]);  // a report dropped on the exe
        }
        LocalFree(argv);
    }

    ImGui_ImplWin32_EnableDpiAwareness();
    g_scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY));
    WNDCLASSEXW windowClass{sizeof(windowClass), CS_CLASSDC, WindowProc, 0, 0, instance,
                            LoadIconW(instance, MAKEINTRESOURCEW(1)), LoadCursorW(nullptr, IDC_ARROW), nullptr,
                            nullptr, L"ViceCrashUI", nullptr};
    RegisterClassExW(&windowClass);
    HWND window = CreateWindowW(windowClass.lpszClassName, L"ViceCrash", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, static_cast<int>(1000 * g_scale),
                                static_cast<int>(720 * g_scale), nullptr, nullptr, instance, nullptr);
    if (HICON icon = LoadIconW(instance, MAKEINTRESOURCEW(1))) {  // assets/app.ico, see version.rc.in
        SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
    }
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    if (!CreateDevice(window)) {
        MessageBoxW(window, L"ViceCrash could not start Direct3D 11. The report is a plain text file you can open.",
                    L"ViceCrash", MB_ICONERROR);
        return 1;
    }
    DragAcceptFiles(window, TRUE);
    if (g_crashDir.empty()) g_crashDir = DefaultCrashDir();
    ShowWindow(window, show);
    SetForegroundWindow(window);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    Style();
    char windows[MAX_PATH] = "";
    GetWindowsDirectoryA(windows, MAX_PATH);
    const std::string font = std::string(windows) + "\\Fonts\\segoeui.ttf";
    if (GetFileAttributesA(font.c_str()) != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF(font.c_str(), 17.0f * g_scale);
    ImGui_ImplWin32_Init(window);
    ImGui_ImplDX11_Init(g_device, g_context);

    for (bool running = true; running;) {
        MSG message;
        // Idle until there is input; a viewer has no reason to redraw at full rate.
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (message.message == WM_QUIT) running = false;
        }
        if (!running) break;
        if (g_resizeWidth) {
            if (g_target) g_target->Release();
            g_target = nullptr;
            g_swapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = 0;
            CreateTarget();
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        Draw(window);
        ImGui::Render();
        const float clear[4] = {0.07f, 0.075f, 0.09f, 1};
        g_context->OMSetRenderTargets(1, &g_target, nullptr);
        g_context->ClearRenderTargetView(g_target, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swapChain->Present(1, 0);
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CoUninitialize();
    return 0;
}
