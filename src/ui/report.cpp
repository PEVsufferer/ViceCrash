// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
#include "core.hpp"
#include "pev_identity.hpp"
#include "report_util.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace vc {

std::string Report::Get(const std::string& section, const std::string& key) const {
    const auto it = sections.find(section);
    if (it != sections.end())
        for (const auto& [k, v] : it->second)
            if (k == key) return v;
    return {};
}

std::vector<std::string> Report::All(const std::string& section, const std::string& key) const {
    std::vector<std::string> out;
    const auto it = sections.find(section);
    if (it != sections.end())
        for (const auto& [k, v] : it->second)
            if (k == key) out.push_back(v);
    return out;
}

Report ParseReport(std::string_view text) {
    Report report;
    std::string section;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        const std::size_t equals = line.find('=');
        if (section.empty() || equals == std::string_view::npos) continue;
        report.sections[section].emplace_back(line.substr(0, equals), line.substr(equals + 1));
    }
    return report;
}

std::string ReadTextFile(const std::filesystem::path& path, std::size_t maxBytes) {
    std::ifstream in(path, std::ios::binary);
    std::string out;
    char buffer[8192];
    while (in && out.size() < maxBytes) {
        in.read(buffer, sizeof(buffer));
        out.append(buffer, static_cast<std::size_t>(in.gcount()));
    }
    if (out.size() > maxBytes) out.resize(maxBytes);
    return out;
}

std::string ToUtf8(const std::filesystem::path& path) {
    const std::u8string u = path.u8string();
    return {u.begin(), u.end()};
}

std::string Lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::vector<std::string> Split(std::string_view text, char separator) {
    std::vector<std::string> out;
    for (;;) {
        const std::size_t at = text.find(separator);
        out.emplace_back(text.substr(0, at));
        if (at == std::string_view::npos) return out;
        text.remove_prefix(at + 1);
    }
}

std::vector<Frame> StackFrames(const Report& report) {
    auto lines = report.All("Stack", "frame");
    if (lines.empty()) lines = report.All("RawStack", "frame");
    std::vector<Frame> frames;
    for (const auto& line : lines) {
        auto parts = Split(line, '|');
        // 1.1 writes Module+0xOFFSET; earlier reports kept the two in separate fields.
        if (const auto plus = parts[0].rfind("+0x"); plus != std::string::npos) {
            const std::string offset = parts[0].substr(plus + 1);
            parts[0].resize(plus);
            parts.insert(parts.begin() + 1, offset);
        }
        parts.resize(4);
        frames.push_back({parts[0], parts[1], parts[2], parts[3]});
    }
    return frames;
}

bool Module::IsAsi() const { return Lower(name).ends_with(".asi"); }
bool Module::IsSystem() const { return Lower(path).find(":\\windows\\") != std::string::npos; }

std::vector<Module> Modules(const Report& report) {
    std::vector<Module> modules;
    for (const auto& line : report.All("Modules", "module")) {
        auto p = Split(line, '|');
        p.resize(8);
        modules.push_back({p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]});
    }
    return modules;
}

std::vector<Fingerprint> Inventory(const Report& report) {
    std::vector<Fingerprint> out;
    for (const auto& line : report.All("Inventory", "module")) {
        auto p = Split(line, '|');
        p.resize(6);
        out.push_back({p[0], p[1], p[2], p[3], p[4], p[5]});
    }
    return out;
}

bool VramOverBudget(const Report& report) { return VramPercent(report) > 100.0; }

double VramPercent(const Report& report) {
    const double usage = std::strtod(report.Get("Gpu", "localUsage").c_str(), nullptr);
    const double budget = std::strtod(report.Get("Gpu", "localBudget").c_str(), nullptr);
    return budget > 0 ? usage * 100.0 / budget : -1.0;
}

const char* SeverityName(Severity severity) {
    switch (severity) {
        case Severity::Critical: return "CRITICAL";
        case Severity::Warning: return "WARNING";
        default: return "INFO";
    }
}

std::string ScrubUserPaths(std::string_view text) {
    const std::string in(text);
    std::string out(in.size() * 3 + 16, '\0');  // "<user>" can be longer than the name it replaces
    RedactUserPaths(in.c_str(), out.data(), out.size());
    out.resize(std::strlen(out.c_str()));
    return out;
}

std::string MarkdownReport(const Report& report) {
    std::string md = "## ViceCrash report\n";
    const auto findings = Diagnose(report);
    md += "**Probable cause:** " + findings.front().title + "\n\n" + findings.front().detail +
          "\n\n**Recommended fix:** " + findings.front().fix + "\n";
    if (findings.size() > 1) {
        md += "\n**Also noticed**\n";
        for (std::size_t i = 1; i < findings.size(); ++i)
            md += std::string("- ") + SeverityName(findings[i].severity) + ": " + findings[i].title + "\n";
    }

    md += "\n```\n";
    md += "Report   : " + report.Get("Report", "kind") + " at " + report.Get("Report", "time") +
          " (ViceCrash " + report.Get("Report", "version") + ")\n";
    md += "Exception: " + report.Get("Exception", "code") + " " + report.Get("Exception", "name") + " in " +
          report.Get("Exception", "module") + "+" + report.Get("Exception", "rva") + "\n";
    if (const auto access = report.Get("Exception", "access"); !access.empty())
        md += "Access   : " + access + " of " + report.Get("Exception", "target") + "\n";
    md += "OS       : " + report.Get("System", "os") + "\n";
    md += "CPU      : " + report.Get("System", "cpu") + "\n";
    const std::string release = report.Get("Gpu", "driverRelease");
    md += "GPU      : " + report.Get("Gpu", "name") + " (driver " + report.Get("Gpu", "driver") +
          (release.empty() ? "" : " = " + release) + ")\n";
    if (const double vram = VramPercent(report); vram >= 0) {
        md += "VRAM     : " + std::to_string(static_cast<int>(vram + 0.5)) + "% of budget";
        if (const auto used = report.Get("Gpu", "localUsageMiB"); !used.empty())
            md += " (" + used + " of " + report.Get("Gpu", "localBudgetMiB") + " MiB)";
        md += VramOverBudget(report) ? "  [VRAM OVER-BUDGET]\n" : "\n";
    }
    if (const auto set = report.Get("System", "workingSetMiB"); !set.empty())
        md += "Process  : " + set + " MiB working set, " + report.Get("System", "commitMiB") + " MiB committed\n";

    md += "\nStack:\n";
    int shown = 0;
    for (const Frame& f : StackFrames(report)) {
        md += "  " + f.Location() + (f.symbol.empty() ? "" : "  " + f.symbol) + "\n";
        if (++shown == 20) break;
    }

    if (const auto reason = report.Get("Dred", "reason"); !reason.empty()) {
        md += "\nDRED: removed reason " + reason + ", page fault VA " + report.Get("Dred", "pageFaultVA") + "\n";
        for (const auto& op : report.All("Dred", "op")) md += "  " + op + "\n";
        for (const auto& a : report.All("Dred", "allocation")) md += "  " + a + "\n";
    }

    if (const auto messages = report.All("InfoQueue", "message"); !messages.empty()) {
        md += "\nD3D12 validation messages:\n";
        for (const auto& message : messages) md += "  " + message + "\n";
    }

    md += "\nMods:\n";
    const auto inventory = Inventory(report);
    for (const Fingerprint& f : inventory)
        md += "  " + f.name + " " + f.version + (f.sha256.empty() ? "" : " sha256:" + f.sha256) + "\n";
    if (inventory.empty())  // reports from before 1.1
        for (const Module& m : Modules(report))
            if (m.IsAsi()) md += "  " + m.name + " " + m.version + "\n";
    for (const auto& hook : report.All("Hooks", "hook")) md += "Hook: " + hook + "\n";
    for (const auto& env : report.All("Env", "env")) md += "Env : " + env + "\n";
    if (const auto ini = report.All("ViseIni", "line"); !ini.empty()) {
        md += "\nvise.ini:\n";
        for (const auto& line : ini) md += "  " + line + "\n";
    }

    // A stray fence inside any value would end the code block early.
    for (std::size_t at = md.find("\n```\n") + 5; (at = md.find("```", at)) != std::string::npos;)
        md.replace(at, 3, "'''");
    md += "```\n" PEV_CREDIT "\n";
    return ScrubUserPaths(md);
}

}  // namespace vc
