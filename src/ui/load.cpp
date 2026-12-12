// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
// Opening whatever the user hands over (.log, .json or .dmp) and listing earlier reports.
#include "core.hpp"

#include <windows.h>
#include <dbghelp.h>  // minidump structures only; the dump is parsed by hand, with bounds checks

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace fs = std::filesystem;

namespace vc {
namespace {

// Turns the catcher's .json back into .log form. It writes only objects, string lists and strings.
std::string JsonToLog(std::string_view json) {
    std::string out, key;
    int depth = 0;
    bool value = false, list = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '"') {
            std::string text;
            for (++i; i < json.size() && json[i] != '"'; ++i) {
                if (json[i] == '\\' && i + 1 < json.size()) ++i;
                text += json[i];
            }
            if (value || list) out += key + "=" + text + "\n";
            else key = text;
        } else if (c == '{') {
            if (++depth == 2) out += "[" + key + "]\n";
            value = false;
        } else if (c == '}') {
            --depth;
        } else if (c == ':') {
            value = true;
        } else if (c == ',') {
            value = false;
        } else if (c == '[') {
            list = true;
        } else if (c == ']') {
            list = false;
        }
    }
    return out;
}

template <class T>
bool Take(const std::string& data, std::size_t at, T& out) {
    if (at > data.size() || data.size() - at < sizeof(T)) return false;
    std::memcpy(&out, data.data() + at, sizeof(T));
    return true;
}

std::string Hex(unsigned long long value) {
    char text[24];
    snprintf(text, sizeof(text), "0x%llX", value);
    return text;
}

// The exception and module list of a minidump, for when its .log is gone. No stack: that needs unwinding.
std::string DumpToLog(const std::string& dump) {
    MINIDUMP_HEADER header{};
    if (!Take(dump, 0, header) || header.Signature != MINIDUMP_SIGNATURE) return {};
    MINIDUMP_EXCEPTION_STREAM exception{};
    std::string modules;
    struct Range {
        std::string name;
        unsigned long long base, size;
    };
    std::vector<Range> ranges;
    for (ULONG32 i = 0; i < header.NumberOfStreams && i < 64; ++i) {
        MINIDUMP_DIRECTORY entry{};
        if (!Take(dump, header.StreamDirectoryRva + i * sizeof(entry), entry)) return {};
        if (entry.StreamType == ExceptionStream) Take(dump, entry.Location.Rva, exception);
        if (entry.StreamType != ModuleListStream) continue;
        ULONG32 count = 0;
        if (!Take(dump, entry.Location.Rva, count)) continue;
        for (ULONG32 m = 0; m < count && m < 4096; ++m) {
            MINIDUMP_MODULE module{};
            ULONG32 bytes = 0;
            if (!Take(dump, entry.Location.Rva + sizeof(count) + m * sizeof(module), module) ||
                !Take(dump, module.ModuleNameRva, bytes))
                break;
            std::u16string wide;
            for (ULONG32 c = 0; c < bytes / 2 && c < 1024; ++c) {
                char16_t unit = 0;
                if (!Take(dump, module.ModuleNameRva + sizeof(bytes) + c * 2, unit)) break;
                wide += unit;
            }
            const fs::path path(wide);
            const std::string name = ToUtf8(path.filename());
            const DWORD v1 = module.VersionInfo.dwFileVersionMS, v2 = module.VersionInfo.dwFileVersionLS;
            std::string version;  // left empty when the file has no version resource
            if (v1 || v2)
                version = std::to_string(HIWORD(v1)) + "." + std::to_string(LOWORD(v1)) + "." +
                          std::to_string(HIWORD(v2)) + "." + std::to_string(LOWORD(v2));
            modules += "module=" + name + "|" + Hex(module.BaseOfImage) + "|" + Hex(module.SizeOfImage) + "|" +
                       version + "||||" + ToUtf8(path) + "\n";
            ranges.push_back({name, module.BaseOfImage, module.SizeOfImage});
        }
    }

    const MINIDUMP_EXCEPTION& record = exception.ExceptionRecord;
    const DWORD code = record.ExceptionCode;
    std::string out = "[Report]\nkind=minidump only\n[Exception]\ncode=";
    out += code ? Hex(code) : "none";
    out += std::string("\nname=") + (code == 0xC0000005   ? "ACCESS_VIOLATION"
                                     : code == 0xC00000FD ? "STACK_OVERFLOW"
                                     : code == 0xC0000374 ? "HEAP_CORRUPTION"
                                     : code == 0xC000001D ? "ILLEGAL_INSTRUCTION"
                                     : code == 0xE06D7363 ? "UNHANDLED_CPP_EXCEPTION"
                                                          : "UNKNOWN");
    for (const Range& r : ranges)
        if (record.ExceptionAddress >= r.base && record.ExceptionAddress - r.base < r.size) {
            out += "\nmodule=" + r.name + "\nrva=" + Hex(record.ExceptionAddress - r.base);
            break;
        }
    if (code == 0xC0000005 && record.NumberParameters >= 2)
        out += std::string("\naccess=") + (record.ExceptionInformation[0] == 1 ? "write" : "read") +
               "\ntarget=" + Hex(record.ExceptionInformation[1]);
    return out + "\n[Modules]\n" + modules;
}

}  // namespace

Report LoadReport(const fs::path& path) {
    const std::string extension = Lower(ToUtf8(path.extension()));
    if (extension != ".json" && extension != ".dmp") return ParseReport(ReadTextFile(path));
    // The .log beside it has everything, symbols included.
    fs::path log = path;
    log.replace_extension(".log");
    std::error_code ec;
    if (fs::is_regular_file(log, ec)) return ParseReport(ReadTextFile(log));
    if (extension == ".json") return ParseReport(JsonToLog(ReadTextFile(path)));
    return ParseReport(DumpToLog(ReadTextFile(path, 64u << 20)));
}

std::vector<fs::path> RecentReports(const fs::path& folder, std::size_t limit) {
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = ToUtf8(it->path().filename());
        if (!name.starts_with("ViceCrash_") || it->path().extension() != ".log") continue;
        std::error_code failed;
        const auto written = it->last_write_time(failed);
        if (!failed) found.emplace_back(written, it->path());
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a > b; });
    std::vector<fs::path> out;
    for (std::size_t i = 0; i < found.size() && i < limit; ++i) out.push_back(found[i].second);
    return out;
}

}  // namespace vc
