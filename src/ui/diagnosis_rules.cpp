// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Plain-English causes. Each rule adds a finding with a score; the highest score leads the report.
#include "core.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>

namespace vc {
namespace {

bool Contains(const std::string& haystack, std::initializer_list<const char*> needles) {
    for (const char* needle : needles)
        if (haystack.find(needle) != std::string::npos) return true;
    return false;
}

bool IsOverlay(const std::string& module) {
    return Contains(Lower(module), {"rtsshooks", "reshade", "gameoverlayrenderer", "discordhook",
                                    "nvspcap", "specialk", "eosovh", "overlay"});
}

bool IsGpuDriver(const std::string& module) {
    const std::string m = Lower(module);
    for (const char* prefix : {"nvwgf2um", "nvlddm", "nvoglv", "amdxc", "amdxx", "atidxx", "amdvlk",
                               "igd12", "igd10", "igc64"})
        if (m.starts_with(prefix)) return true;
    return false;
}

std::string Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    return std::string(text.substr(first, text.find_last_not_of(" \t\r") - first + 1));
}

struct Scored {
    int score;
    Finding finding;
};

}  // namespace

// Mirrors parse_core_config in VISE (core/src/core_config.cpp): one bad line rejects the whole file.
std::vector<std::string> CheckViseIni(std::string_view text) {
    std::vector<std::string> problems;
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    bool luau = false;
    int number = 0;
    while (!text.empty()) {
        ++number;
        const std::size_t end = text.find('\n');
        std::string_view raw = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const std::string line = Trim(raw.substr(0, raw.find_first_of("#;")));
        if (line.empty()) continue;
        const std::string where = "line " + std::to_string(number) + ": ";
        if (line.front() == '[') {
            const std::string section =
                line.back() == ']' && line.size() > 2 ? Lower(Trim(line.substr(1, line.size() - 2))) : "";
            if (section != "vise" && section != "luau") problems.push_back(where + "unsupported section " + line);
            luau = section == "luau";
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos) {
            problems.push_back(where + "expected 'key = value'");
            continue;
        }
        const std::string key = Lower(Trim(line.substr(0, equals))), value = Trim(line.substr(equals + 1));
        if (key.empty() || value.empty()) {
            problems.push_back(where + "empty key or value");
            continue;
        }
        if (luau) continue;

        const auto range = [&](unsigned low, unsigned high) {
            unsigned n = 0;
            const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
            if (ec != std::errc{} || ptr != value.data() + value.size() || n < low || n > high)
                problems.push_back(where + key + " must be an integer from " + std::to_string(low) + " to " +
                                   std::to_string(high));
        };
        const std::string v = Lower(value);
        if (key == "tick_hz") {
            range(1, 240);
        } else if (key == "poll_interval_ms") {
            range(5, 1000);
        } else if (key == "log_level") {
            if (v != "trace" && v != "debug" && v != "info" && v != "warn" && v != "error")
                problems.push_back(where + "log_level must be trace, debug, info, warn or error");
        } else if (key == "enable_luau_watch" || key == "enable_plugin_watch" || key == "enable_overlay" ||
                   key == "stop_game_watchdog") {
            if (v != "true" && v != "false" && v != "1" && v != "0")
                problems.push_back(where + key + " must be true, false, 1 or 0");
        } else if (key == "profiles_dir" || key == "plugins_dir" || key == "scripts_dir") {
            if (value.find(':') != std::string::npos || value.front() == '/' || value.front() == '\\' ||
                value.find("..") != std::string::npos)
                problems.push_back(where + key + " must be a relative folder without '..'");
        } else if (key != "max_scripts" && key != "max_source_bytes" && key != "max_storage_bytes") {
            problems.push_back(where + "unknown key '" + key + "'");
        }
    }
    return problems;
}

std::vector<Finding> Diagnose(const Report& report) {
    std::vector<Scored> found;
    const auto add = [&](int score, Severity severity, std::string title, std::string detail,
                         std::string fix) {
        found.push_back({score, {severity, std::move(title), std::move(detail), std::move(fix)}});
    };

    const auto modules = Modules(report);
    const auto find = [&](const std::string& name) -> const Module* {
        for (const auto& m : modules)
            if (Lower(m.name) == Lower(name)) return &m;
        return nullptr;
    };
    const std::string process = Lower(report.Get("Report", "process"));
    const std::string exe = process.substr(process.find_last_of("\\/") + 1);

    // ---- the GPU was lost
    const std::string reason = report.Get("Dred", "reason");
    if (!reason.empty()) {
        std::string title = "The GPU device was removed";
        std::string fix =
            "Update the GPU driver, remove any GPU overclock or undervolt, then lower texture quality and retry.";
        if (reason == "0x887A0006") title = "The GPU hung (TDR: Windows reset the driver)";
        if (reason == "0x887A0007") title = "The GPU was reset after a bad command";
        if (reason == "0x887A0020") title = "The GPU driver hit an internal error";
        if (reason == "0x887A0001") {
            title = "The game or a mod made an invalid Direct3D call";
            fix = "Disable mods that touch rendering (graphics hooks, upscaler and frame generation mods), "
                  "then re-enable them one at a time.";
        }
        std::string detail = "Direct3D reported " + reason + ".";
        for (const auto& op : report.All("Dred", "op"))
            if (op.find("RUNNING") != std::string::npos) {
                detail += " The GPU stopped while running: " + Trim(op.substr(op.find('#'))) + ".";
                break;
            }
        const std::string va = report.Get("Dred", "pageFaultVA");
        // The driver can know it was a page fault (state 7) without reporting the address.
        const bool located = !va.empty() && va != "0x0";
        if (located || report.Get("Dred", "deviceState") == "7") {
            title = located ? "GPU page fault at " + va : "GPU page fault (address not reported)";
            bool freed = false;
            for (const auto& a : report.All("Dred", "allocation"))
                if (a.starts_with("recently-freed")) {
                    detail += " A recently freed resource covered that address (" + Split(a, '|').back() +
                              "): it was used after being released.";
                    freed = true;
                    break;
                }
            if (!freed && located) detail += " The GPU read or wrote memory no live resource owns.";
            fix = "Disable rendering, texture and upscaler mods first. If it still happens without mods, update "
                  "the GPU driver and report it to the game or translation-layer authors with this report.";
        }
        if (reason == "0x887A0006" && title.starts_with("The GPU hung"))
            fix += " Also disable rendering mods: some drivers report a bad memory access as a hang.";
        add(90, Severity::Critical, title, detail, fix);
    }

    // ---- memory pressure
    if (const double vram = VramPercent(report); vram >= 95.0) {
        add(reason.empty() ? 55 : 95, Severity::Critical,
            std::string(VramOverBudget(report) ? "[VRAM OVER-BUDGET] " : "") + "Video memory is oversubscribed",
            "The game was using " + std::to_string(static_cast<int>(vram + 0.5)) +
                "% of the VRAM Windows allows it. Past the budget, textures spill to system RAM, which causes "
                "stutter, hangs and device removal.",
            "Lower texture quality and render resolution, close browsers and recorders, and remove HD "
            "texture mods.");
    }
    const double commitFree = std::strtod(report.Get("System", "commitFree").c_str(), nullptr);
    if (commitFree > 0 && commitFree < 1024.0 * 1024 * 1024) {
        add(60, Severity::Critical, "The system ran out of memory",
            "Less than 1 GB of memory could still be committed when this happened.",
            "Let Windows manage the page file (or enlarge it) and close memory-heavy programs.");
    }

    // ---- the CPU exception
    const std::string name = report.Get("Exception", "name");
    if (report.Get("Exception", "code") != "none" && !name.empty()) {
        std::string module = report.Get("Exception", "module");
        const auto frames = StackFrames(report);
        // Faults inside Windows DLLs are usually caused by whoever called them.
        const Module* owner = find(module);
        if (module.empty() || (owner && owner->IsSystem() && !IsGpuDriver(module)))
            for (const Frame& f : frames) {
                const Module* m = find(f.module);
                if (m && !m->IsSystem() && Lower(m->name) != "vicecrash.asi") {
                    module = m->name;
                    break;
                }
            }

        std::string what = "The game crashed with " + name;
        const std::string access = report.Get("Exception", "access");
        const unsigned long long target =
            std::strtoull(report.Get("Exception", "target").c_str(), nullptr, 16);
        if (!access.empty()) {
            what += " (" + access + " of " + report.Get("Exception", "target") + ")";
            if (target < 0x10000) what += ", a null pointer";
        }
        what += ".";

        const Module* culprit = find(module);
        const std::string lower = Lower(module);
        if (name == "STACK_OVERFLOW")
            add(75, Severity::Critical, "Endless recursion (stack overflow)" + (module.empty() ? "" : " in " + module),
                what + " A function kept calling itself, often two hooks calling each other.",
                "Remove the most recently added mod or overlay, especially ones that hook the same functions.");
        if (name == "HEAP_CORRUPTION")
            add(75, Severity::Critical, "Heap corruption",
                what + " Memory was damaged earlier; the module on the stack may only be the one that noticed.",
                "Disable .asi mods one half at a time until it stops, and update the ones left.");
        if (name == "ILLEGAL_INSTRUCTION")
            add(75, Severity::Critical, "Illegal instruction in " + (module.empty() ? "unknown code" : module),
                what + " Either the CPU lacks an instruction set the code needs, or a patch damaged the code.",
                "Update or remove mods that patch the game; check the game and mods support your CPU.");
        if (name == "UNHANDLED_CPP_EXCEPTION")
            add(70, Severity::Critical, "Unhandled C++ error in " + (module.empty() ? "unknown code" : module),
                what + " Something threw an error nothing caught.",
                "Check that mod's or game's own log file next to it for the error message, and update it.");

        if (culprit && culprit->IsAsi() && lower != "vicecrash.asi")
            add(85, Severity::Critical, "Mod crash: " + culprit->name,
                what + " The fault is inside " + culprit->name +
                    (culprit->version.empty() ? "" : " version " + culprit->version) + ".",
                "Update " + culprit->name + " to a version made for your game build, or remove it.");
        else if (IsOverlay(module))
            add(80, Severity::Critical, "Overlay crash: " + module, what + " The fault is inside an overlay or graphics hook.",
                "Disable that overlay (ReShade, RivaTuner, chat or store overlays and similar) and retry.");
        else if (IsGpuDriver(module))
            add(80, Severity::Critical, "Crash inside the GPU driver (" + module + ")", what,
                "Clean-install the latest GPU driver and remove overclocks. Then disable rendering mods.");
        else if (!module.empty() && lower == exe)
            add(50, Severity::Critical, "Crash inside the game executable", what +
                    " A mod can cause this by patching or passing bad data to the game.",
                "Verify the game files, then run without mods. If it only happens with mods, add them back one at a time.");
        else
            add(30, Severity::Critical, name + (module.empty() ? "" : " in " + module), what,
                "Update the module named here. If it is not yours to update, share this report.");
    }

    // ---- environment
    std::vector<std::string> hookers, proxies;
    for (const auto& line : report.All("Hooks", "hook")) {
        const std::string target = Split(line, '|').back();
        if (Lower(target) != "vicecrash.asi" && std::find(hookers.begin(), hookers.end(), target) == hookers.end())
            hookers.push_back(target);
    }
    for (const auto& m : modules) {
        const std::string n = Lower(m.name);
        if (!m.IsSystem() && (n == "dxgi.dll" || n == "d3d12.dll" || n == "d3d11.dll")) proxies.push_back(m.name);
    }
    if (hookers.size() + proxies.size() >= 2) {
        std::string who;
        for (const auto& list : {hookers, proxies})
            for (const auto& h : list) who += (who.empty() ? "" : ", ") + h;
        add(40, Severity::Warning, "Several graphics hooks are stacked",
            "These all intercept DXGI or Direct3D: " + who + ". Stacked hooks are a common crash source.",
            "Keep one of them and disable the rest.");
    }

    std::string ini;
    for (const auto& line : report.All("ViseIni", "line")) ini += line + "\n";
    if (const auto problems = CheckViseIni(ini); !problems.empty()) {
        std::string detail = "VISE ignores the whole file when one line is wrong:";
        for (const auto& p : problems) detail += " " + p + ";";
        add(20, Severity::Warning, "vise.ini is invalid", detail, "Fix or delete the lines listed.");
    }

    if (report.Get("Dred", "deviceSeen") == "1" && report.Get("Dred", "enabled") == "0")
        add(5, Severity::Info, "GPU breadcrumbs were not available",
            "DRED could not be enabled, so a GPU fault would not say what the GPU was doing.",
            "Update Windows.");

    if (found.empty())
        add(0, Severity::Info, "No known cause matched", "The report has no pattern ViceCrash recognizes.",
            "Share the report with the mod or game authors.");

    std::stable_sort(found.begin(), found.end(), [](const Scored& a, const Scored& b) { return a.score > b.score; });
    std::vector<Finding> out;
    for (auto& s : found) out.push_back(std::move(s.finding));
    return out;
}

}  // namespace vc
