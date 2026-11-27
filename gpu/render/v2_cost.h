// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport BB_V2_COST=1 (diagnostics): the draw recording thread's own time in the parts of one
// draw that the v2 path changed, without BB_SECTIONS. A section costs an rdtsc pair and an
// atomic add on a line every thread touches; the v2 binder has one per descriptor, so with
// BB_SECTIONS on the instrumented v2 path spends more time in the probe than in the binder.
// These four points add their cycles to thread-local counters and print once per 5 s.
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <unordered_set>
#include <x86intrin.h>

#include "shim/bb_env.h"

namespace Vulkan::V2Cost {

extern "C" uint64_t runtime_tsc_frequency(void);

enum Id : std::uint32_t {
    Prepare,   ///< Rasterizer::BindResources (both paths)
    Binder,    ///< its v2 stage loop (BindV2Descriptors and the replay)
    Resources, ///< BindV2Descriptors' plan descriptor loop
    Flat,      ///< PrepareV2Flat (the flattened user-data record)
    Buffers,   ///< BindV2Buffer (sub-range of Resources)
    Tables,    ///< the Constants plan resource's snapshot (sub-range of Resources)
    Images,    ///< images and samplers of the loop (Resources minus Buffers and Tables)
    Record,    ///< Pipeline::BindResources: push constants, descriptor set writes
    Count,
};
inline constexpr const char* Names[Count] = {"prepare", "v2 binder", "resources", "flat",
                                             "buffers",    "tables",    "images",    "record"};

inline thread_local std::array<std::uint64_t, Count> cycles{};

/// BB_V2_MATERIAL_MEMO decisions of this draw thread: a hit copies the cached bundle, a miss
/// binds the full path but may populate an entry, unhashed means no usable key (a table outside
/// stage A's snapshot with chunk tracking off), stale means an entry matched the key but one of
/// its images had moved. With BB_V2_MATERIAL_TRACE the distinct material identities among the
/// misses are counted: a count far below the misses means the key still varies per draw.
inline thread_local std::uint64_t material_hits = 0;
inline thread_local std::uint64_t material_misses = 0;
inline thread_local std::uint64_t material_unhashed = 0;
inline thread_local std::uint64_t material_stale = 0;
inline thread_local std::uint64_t material_epochs = 0; ///< distinct release epochs seen
inline thread_local std::uint64_t material_last_epoch = 0;
inline thread_local std::unordered_set<std::uint64_t> material_miss_keys;

inline bool Enabled() {
    static const bool on = bb_env_on("BB_V2_COST");
    return on;
}

inline bool MaterialTraceOn() {
    static const bool on = bb_env_on("BB_V2_MATERIAL_TRACE");
    return on;
}

inline void MaterialHit() {
    if (Enabled()) {
        ++material_hits;
    }
}
inline void MaterialMiss(std::uint64_t key = 0) {
    if (Enabled()) {
        ++material_misses;
        if (key != 0 && MaterialTraceOn()) {
            material_miss_keys.insert(key);
        }
    }
}
inline void MaterialUnhashed() {
    if (Enabled()) {
        ++material_unhashed;
    }
}
inline void MaterialStale() {
    if (Enabled()) {
        ++material_stale;
    }
}
/// Counts how often the bindless release epoch the material key holds moved between draws: a
/// bundle has to be rebuilt whenever it does, so a high count explains a low hit rate better
/// than a varying material identity.
inline void MaterialEpoch(std::uint64_t epoch) {
    if (Enabled() && MaterialTraceOn() && epoch != material_last_epoch) {
        material_last_epoch = epoch;
        ++material_epochs;
    }
}

struct Scope {
    explicit Scope(Id id_) : id{id_}, start{Enabled() ? __rdtsc() : 0} {}
    ~Scope() {
        if (start) {
            cycles[id] += __rdtsc() - start;
        }
    }
    Id id;
    std::uint64_t start;
};

/// Called once per draw from RecordDrawBindings (the thread that runs the scopes above).
inline void Draw() {
    if (!Enabled()) {
        return;
    }
    static thread_local std::uint64_t draws = 0;
    static thread_local std::uint64_t last = 0;
    static thread_local std::uint64_t window_draws = 0;
    static thread_local std::uint64_t window_start = 0;
    if (window_start == 0) {
        window_start = last = __rdtsc();
    }
    ++draws;
    ++window_draws;
    const std::uint64_t now = __rdtsc();
    const double hz = double(runtime_tsc_frequency() ? runtime_tsc_frequency() : 1);
    if (double(now - window_start) < 5.0 * hz) {
        return;
    }
    std::printf("V2 cost (5 s, %llu draws):", (unsigned long long)window_draws);
    for (std::uint32_t i = 0; i < Count; ++i) {
        const double per_draw = double(cycles[i]) / double(window_draws) * 1e6 / hz;
        std::printf(" %s %.2f us", Names[i], per_draw);
        cycles[i] = 0;
    }
    const std::uint64_t material_total =
        material_hits + material_misses + material_unhashed;
    std::printf(" material hit %llu (%llu%%) miss %llu unhashed %llu stale %llu",
                (unsigned long long)material_hits,
                (unsigned long long)(material_total != 0 ? material_hits * 100 / material_total
                                                         : 0),
                (unsigned long long)material_misses,
                (unsigned long long)material_unhashed,
                (unsigned long long)material_stale);
    if (MaterialTraceOn()) {
        std::printf(" distinct %zu epochs %llu", material_miss_keys.size(),
                    (unsigned long long)material_epochs);
        material_miss_keys.clear();
        material_epochs = 0;
    }
    std::printf("\n");
    material_hits = material_misses = material_unhashed = material_stale = 0;
    window_draws = 0;
    window_start = now;
    last = now;
}

} // namespace Vulkan::V2Cost

#define BB_V2_COST_JOIN2(a, b) a##b
#define BB_V2_COST_JOIN(a, b) BB_V2_COST_JOIN2(a, b)
#define BB_V2_COST_SCOPE(id) \
    Vulkan::V2Cost::Scope BB_V2_COST_JOIN(bb_v2_cost_scope_, __LINE__) { Vulkan::V2Cost::id }
