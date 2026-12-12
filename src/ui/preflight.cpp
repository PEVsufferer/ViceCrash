// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Checks a game folder without running the game.
#include "core.hpp"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <set>

namespace fs = std::filesystem;

namespace vc {
namespace {

// Names of the DLLs a PE file imports. The file is untrusted: every offset is bounds-checked.
std::vector<std::string> Imports(const std::string& file) {
    std::vector<std::string> names;
    const auto read = [&](std::size_t offset, auto& out) {
        if (offset > file.size() || file.size() - offset < sizeof(out)) return false;
        std::memcpy(&out, file.data() + offset, sizeof(out));
        return true;
    };
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!read(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 || !read(dos.e_lfanew, nt) ||
        nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64)
        return names;
    const std::size_t sections =
        dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const auto toOffset = [&](DWORD rva) -> std::size_t {
        for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
            IMAGE_SECTION_HEADER s{};
            if (!read(sections + i * sizeof(s), s)) break;
            if (rva >= s.VirtualAddress && rva - s.VirtualAddress < s.SizeOfRawData)
                return static_cast<std::size_t>(s.PointerToRawData) + (rva - s.VirtualAddress);
        }
        return file.size();
    };
    const DWORD table = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!table) return names;
    for (std::size_t at = toOffset(table); names.size() < 512; at += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        IMAGE_IMPORT_DESCRIPTOR import{};
        if (!read(at, import) || !import.Name) break;
        const std::size_t name = toOffset(import.Name);
        if (name >= file.size()) break;
        names.emplace_back(file.c_str() + name, strnlen(file.c_str() + name, std::min<std::size_t>(260, file.size() - name)));
    }
    return names;
}

bool IsRuntime(const std::string& dll) {
    for (const char* prefix : {"vcruntime", "msvcp", "concrt", "vcomp", "ucrtbased"})
        if (dll.starts_with(prefix)) return true;
    return false;
}

}  // namespace

std::vector<Finding> PreflightScan(const fs::path& gameDir, const fs::path& systemDir) {
    std::vector<Finding> found;
    std::error_code ec;
    if (!fs::is_directory(gameDir, ec))
        return {{Severity::Critical, "Folder not found", ToUtf8(gameDir), "Pick the folder with the game executable."}};

    // The folder itself plus the two places ASI loaders look for plugins.
    std::vector<fs::path> files;
    for (const fs::path& dir : {gameDir, gameDir / "scripts", gameDir / "plugins"})
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec)) files.push_back(it->path());

    std::set<std::string> asiNames, missing, debug;
    std::vector<std::string> graphics, loaders;
    bool reshade = false, self = false, viewer = false;
    for (const fs::path& file : files) {
        const std::string name = Lower(ToUtf8(file.filename()));
        const bool asi = name.ends_with(".asi"), dll = name.ends_with(".dll");
        const bool inRoot = file.parent_path() == gameDir;
        if (name == "vicecrash.asi") self = true;
        if (name == "vicecrashui.exe") viewer = true;
        if (!asi && !dll) continue;
        if (asi && !asiNames.insert(name).second)
            found.push_back({Severity::Critical, "Plugin installed twice: " + name,
                             "Loading two copies installs every hook twice.", "Delete one copy."});
        if (inRoot && (name == "dxgi.dll" || name == "d3d12.dll" || name == "d3d11.dll")) graphics.push_back(name);
        if (inRoot && (name == "dinput8.dll" || name == "version.dll" || name == "winmm.dll" || name == "xinput1_4.dll"))
            loaders.push_back(name);
        if (name.find("reshade") != std::string::npos) reshade = true;

        std::error_code sizeError;
        if (fs::file_size(file, sizeError) > (64u << 20) || sizeError) continue;
        for (const std::string& import : Imports(ReadTextFile(file, 64u << 20))) {
            const std::string needed = Lower(import);
            if (!IsRuntime(needed)) continue;
            if (needed.ends_with("d.dll") && needed != "vcomp140.dll")
                debug.insert(ToUtf8(file.filename()) + " needs " + needed);
            else if (!fs::exists(systemDir / needed, ec) && !fs::exists(gameDir / needed, ec))
                missing.insert(ToUtf8(file.filename()) + " needs " + needed);
        }
    }

    if (graphics.size() + (reshade ? 1 : 0) >= 2) {
        std::string who;
        for (const auto& g : graphics) who += (who.empty() ? "" : ", ") + g;
        found.push_back({Severity::Warning, "Duplicate DXGI / Direct3D hooks",
                         "Proxy DLLs in the game folder: " + who + (reshade ? " (plus ReShade)" : "") + ".",
                         "Keep one graphics proxy, or chain them the way their documentation describes."});
    }
    if (loaders.size() >= 2) {
        std::string who;
        for (const auto& l : loaders) who += (who.empty() ? "" : ", ") + l;
        found.push_back({Severity::Info, "More than one possible ASI loader", who,
                         "Make sure only one of them loads your .asi plugins."});
    }
    const auto listed = [](const std::set<std::string>& set) {
        std::string out;
        for (const auto& s : set) out += (out.empty() ? "" : "; ") + s;
        return out + ".";
    };
    if (!missing.empty())
        found.push_back({Severity::Critical, "Missing Visual C++ runtime", listed(missing),
                         "Install the latest Microsoft Visual C++ Redistributable (x64)."});
    if (!debug.empty())
        found.push_back({Severity::Critical, "Debug build of a mod", listed(debug),
                         "Ask the author for a release build; debug runtimes are not redistributable."});

    if (const fs::path ini = gameDir / "vise.ini"; fs::is_regular_file(ini, ec)) {
        const std::string text = ReadTextFile(ini, (256u << 10) + 1);
        auto problems = CheckViseIni(text);
        if (text.size() > (256u << 10)) problems.push_back("file is larger than 256 KB");
        std::string detail;
        for (const auto& p : problems) detail += p + "; ";
        if (!problems.empty())
            found.push_back({Severity::Warning, "vise.ini has bad keys",
                             detail + "VISE ignores the whole file when one line is wrong.",
                             "Fix or delete the lines listed."});
    }

    if (!self)
        found.push_back({Severity::Info, "ViceCrash.asi is not installed here", "Crashes will not be recorded.",
                         "Copy ViceCrash.asi and ViceCrashUI.exe next to your other .asi files."});
    else if (!viewer)
        found.push_back({Severity::Info, "ViceCrashUI.exe is missing", "Reports are written but will not open.",
                         "Copy ViceCrashUI.exe next to ViceCrash.asi."});

    std::stable_sort(found.begin(), found.end(),
                     [](const Finding& a, const Finding& b) { return a.severity > b.severity; });
    if (found.empty())
        found.push_back({Severity::Info, "No problems found",
                         "No duplicate hooks, missing runtimes or bad vise.ini keys.", "Nothing to do."});
    return found;
}

}  // namespace vc
