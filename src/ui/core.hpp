// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Report parsing, diagnosis, pre-flight scanning and export: no window, so tests can use it.
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vc {

struct Report {
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> sections;
    std::string Get(const std::string& section, const std::string& key) const;
    std::vector<std::string> All(const std::string& section, const std::string& key) const;
};

Report ParseReport(std::string_view text);
std::string ReadTextFile(const std::filesystem::path& path, std::size_t maxBytes = 8u << 20);
std::string ToUtf8(const std::filesystem::path& path);
std::string Lower(std::string_view text);
std::vector<std::string> Split(std::string_view text, char separator);

struct Frame {
    std::string module, rva, symbol, source;
};
std::vector<Frame> StackFrames(const Report& report);  // symbolized stack, else the raw one

struct Module {
    std::string name, base, size, version, company, description, pevinfo, path;
    bool IsAsi() const;
    bool IsSystem() const;  // lives under the Windows directory
};
std::vector<Module> Modules(const Report& report);

double VramPercent(const Report& report);  // local segment usage / OS budget, -1 if unknown

enum class Severity { Info, Warning, Critical };
struct Finding {
    Severity severity;
    std::string title, detail, fix;
};
const char* SeverityName(Severity severity);

// Most likely cause first. Never empty.
std::vector<Finding> Diagnose(const Report& report);
// Problems VISE's own parser would reject (it then ignores the whole file).
std::vector<std::string> CheckViseIni(std::string_view text);

// gameDir: the folder with the game executable. systemDir: where Windows keeps the VC++ runtimes.
std::vector<Finding> PreflightScan(const std::filesystem::path& gameDir,
                                   const std::filesystem::path& systemDir);

std::string ScrubUserPaths(std::string_view text);
std::string MarkdownReport(const Report& report);

}  // namespace vc
