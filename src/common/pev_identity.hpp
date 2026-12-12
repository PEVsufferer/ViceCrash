// Copyright (C) 2026 PEVsufferer — SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Who made this binary and where its source is, kept in a read-only PE section of its own
// (.pevinfo) so any PE viewer can read it. VICECRASH_VERSION comes from CMake.
#include <cstdint>

#define PEV_BANNER \
    "ViceCrash v" VICECRASH_VERSION " by PEVsufferer — https://github.com/PEVsufferer/ViceCrash — " \
    "Licensed under GNU GPL-3.0"
#define PEV_CREDIT "ViceCrash v" VICECRASH_VERSION " · by PEVsufferer · GPL-3.0 · github.com/PEVsufferer/ViceCrash"

namespace pev {

inline constexpr char kBanner[] = PEV_BANNER;

#pragma section(".pevinfo", read)
__declspec(allocate(".pevinfo")) inline const char kIdentity[] =  // NUL-separated strings
    "Project: ViceCrash\0"
    "Author: PEVsufferer\0"
    "Repository: https://github.com/PEVsufferer/ViceCrash\0"
    "License: GNU General Public License v3.0 (GPL-3.0-or-later)\0"
    "Version: " VICECRASH_VERSION;

// Called at startup: a volatile read the optimizer must keep, so /O2 and /OPT:REF keep kIdentity.
inline char AnchorIdentity() noexcept {
    return *static_cast<const volatile char*>(kIdentity);
}

// FNV-1a of the author banner, stamped into every report header.
constexpr std::uint64_t RuntimeStateSalt() noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char* p = kBanner; *p; ++p)
        hash = (hash ^ static_cast<unsigned char>(*p)) * 1099511628211ull;
    return hash;
}

}  // namespace pev
