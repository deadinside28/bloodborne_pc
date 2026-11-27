// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_series.h"

#include <array>
#include <chrono>
#include <cstdio>

#include "shim/bb_env.h"

namespace Vulkan::V2Series {

bool CensusEnabled() {
    static const bool on = bb_env_on("BB_V2_SERIES_CENSUS") != 0;
    return on;
}

namespace {

enum Reason : u32 {
    None,
    Frame,
    Other,
    NonTable,
    Pass,
    Barrier,
    Pipeline,
    Dynamic,
    Descriptors,
    Vertices,
    Index,
    Push,
    Oversized,
    NumReasons,
};

constexpr std::array<const char*, NumReasons> ReasonNames{
    "none",    "frame",  "other",      "non-table", "pass",   "barrier", "pipeline",
    "dynamic", "set",    "vertices",   "index",     "push",   "oversized"};

/// 1, 2-3, 4-7, 8+.
constexpr u32 Bucket(u64 length) {
    return length <= 1 ? 0 : length <= 3 ? 1 : length <= 7 ? 2 : 3;
}

constexpr std::array<const char*, 4> BucketNames{"1", "2-3", "4-7", "8+"};

struct State {
    Draw open{};
    bool open_valid = false;
    u64 open_len = 0;
    u64 frame = ~0ull;
    u64 eligible = 0;
    std::array<u64, 4> runs{};
    std::array<u64, 4> run_draws{};
    std::array<u64, NumReasons> reasons{};
    std::chrono::steady_clock::time_point printed = std::chrono::steady_clock::now();

    void Close(Reason reason) {
        if (!open_valid) {
            return;
        }
        const u32 bucket = Bucket(open_len);
        ++runs[bucket];
        run_draws[bucket] += open_len;
        open_valid = false;
        ++reasons[reason];
    }

    void Print() {
        const u64 draws = run_draws[0] + run_draws[1] + run_draws[2] + run_draws[3];
        const double total = draws != 0 ? double(draws) : 1.0;
        const double ge2 = 100.0 * double(run_draws[1] + run_draws[2] + run_draws[3]) / total;
        const double ge8 = 100.0 * double(run_draws[3]) / total;
        std::printf("V2 series census: %llu table draws; in runs >=2 %.1f%%, >=8 %.1f%%; runs "
                    "1:%llu 2-3:%llu 4-7:%llu 8+:%llu (draws %llu/%llu/%llu/%llu)\n",
                    (unsigned long long)draws, ge2, ge8, (unsigned long long)runs[0],
                    (unsigned long long)runs[1], (unsigned long long)runs[2],
                    (unsigned long long)runs[3], (unsigned long long)run_draws[0],
                    (unsigned long long)run_draws[1], (unsigned long long)run_draws[2],
                    (unsigned long long)run_draws[3]);
        std::printf("V2 series census breaks:");
        for (u32 i = 1; i < NumReasons; ++i) {
            std::printf(" %s %llu", ReasonNames[i], (unsigned long long)reasons[i]);
        }
        std::printf("\n");
        runs = {};
        run_draws = {};
        reasons = {};
    }
};

State& Get() {
    static thread_local State state;
    return state;
}

Reason Diff(const Draw& a, const Draw& b) {
    if (a.pipeline != b.pipeline) return Pipeline;
    if (a.dynamic != b.dynamic) return Dynamic;
    if (a.descriptors != b.descriptors) return Descriptors;
    if (a.vertices != b.vertices) return Vertices;
    if (a.index != b.index) return Index;
    if (a.push != b.push) return Push;
    return None;
}

} // namespace

void Note(const Draw& draw, u64 frame) {
    State& s = Get();
    if (frame != s.frame) {
        s.Close(Frame);
        s.frame = frame;
    }
    if (!draw.table) {
        s.Close(NonTable);
        return;
    }
    ++s.eligible;
    if (draw.pass_begins) {
        s.Close(Pass);
    } else if (draw.barrier) {
        s.Close(Barrier);
    } else if (draw.oversized) {
        s.Close(Oversized);
    } else if (s.open_valid) {
        const Reason reason = Diff(s.open, draw);
        if (reason == None) {
            ++s.open_len;
            return;
        }
        s.Close(reason);
    }
    s.open = draw;
    s.open_valid = true;
    s.open_len = 1;
    const auto now = std::chrono::steady_clock::now();
    if (now - s.printed >= std::chrono::seconds(5)) {
        s.printed = now;
        s.Print();
    }
}

void NoteOther() {
    State& s = Get();
    s.Close(Other);
}

} // namespace Vulkan::V2Series
