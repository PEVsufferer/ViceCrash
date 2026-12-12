// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Shared by the catcher, the viewer and the tests. Nothing here allocates, so the crash path can use it.
#include <windows.h>
#include <bcrypt.h>

#include <cstddef>
#include <cstdio>
#include <cstring>

namespace vc {

// X:\Users\<name>\ becomes X:\Users\<user>\ (either slash, JSON-doubled or not). Truncates to fit.
inline void RedactUserPaths(const char* in, char* out, std::size_t size) noexcept {
    std::size_t n = 0;
    const auto put = [&](char c) {
        if (n + 1 < size) out[n++] = c;
    };
    const auto separator = [](char c) { return c == '\\' || c == '/'; };
    for (std::size_t i = 0; in[i];) {
        if (i && separator(in[i - 1]) && !_strnicmp(in + i, "users", 5) && separator(in[i + 5])) {
            std::size_t name = i + 5;
            while (separator(in[name])) ++name;
            std::size_t end = name;
            while (in[end] && !strchr("\\/\"|;\r\n", in[end])) ++end;
            if (end != name) {
                while (i < name) put(in[i++]);
                for (const char* p = "<user>"; *p; ++p) put(*p);
                i = end;
                continue;
            }
        }
        put(in[i++]);
    }
    if (size) out[n] = 0;
}

// One stack line: Module.ext+0xOFFSET|symbol|source
inline void FormatFrame(char* out, std::size_t size, const char* module, unsigned long long offset,
                        const char* symbol, const char* source) noexcept {
    _snprintf_s(out, size, _TRUNCATE, "%s+0x%llX|%s|%s", module, offset, symbol, source);
}

// SHA-256 of a file as 64 hex characters; false (and "") if it cannot be read.
// shortcut: files over 256 MB are not hashed; stream them if a plugin ever gets that big.
inline bool Sha256File(const wchar_t* path, char (&hex)[65]) noexcept {
    hex[0] = 0;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool done = false;
    LARGE_INTEGER bytes{};
    if (GetFileSizeEx(file, &bytes) && bytes.QuadPart > 0 && bytes.QuadPart <= (256LL << 20)) {
        if (HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            if (void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) {
                unsigned char digest[32];
                __try {
                    done = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(view),
                                      static_cast<ULONG>(bytes.QuadPart), digest, sizeof(digest)) >= 0;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
                if (done)
                    for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
                UnmapViewOfFile(view);
            }
            CloseHandle(mapping);
        }
    }
    CloseHandle(file);
    return done;
}

// True if the text has a line "key = <nonzero>". Sections are ignored; ; and # start comments.
inline bool IniFlag(const char* text, const char* key) noexcept {
    const std::size_t length = strlen(key);
    for (const char* line = text; line && *line;) {
        while (*line == ' ' || *line == '\t' || *line == '\r') ++line;
        if (!_strnicmp(line, key, length)) {
            const char* p = line + length;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '=') {
                for (++p; *p == ' ' || *p == '\t';) ++p;
                return *p >= '1' && *p <= '9';
            }
        }
        line = strchr(line, '\n');
        if (line) ++line;
    }
    return false;
}

}  // namespace vc
