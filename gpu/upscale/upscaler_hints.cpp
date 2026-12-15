// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "upscale/upscaler_hints.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "shim/bb_env.h"

namespace UpscalerHints {

using GcnV2::Plan::PsMaterialClass;
using GcnV2::Plan::UpscaleHints;
using GcnV2::Plan::VsRole;

bool Enabled() {
    static const bool on = !bb_env_off("BB_V2_UPSCALE_HINTS");
    return on;
}

bool SmartMipBias() {
    static const bool on = !bb_env_off("BB_V2_SMART_MIP_BIAS");
    return on;
}

SceneDraw ClassifySceneDraw(const UpscaleHints* vs, const UpscaleHints* fs,
                            const DrawState& state) {
    const bool old_blended = state.blend && !state.depth_write && !state.small_draw;
    const SceneDraw old_result = old_blended ? SceneDraw::Blended
                                 : state.small_draw ? SceneDraw::Composite
                                                    : SceneDraw::None;
    if (!Enabled() || vs == nullptr || vs->vs_role == VsRole::Unknown) {
        return old_result;
    }
    switch (vs->vs_role) {
    case VsRole::Skybox:
        return SceneDraw::None; // far-plane geometry is neither an effect nor a composite
    case VsRole::FullscreenPass:
        return SceneDraw::Composite;
    case VsRole::Scene3D: {
        // A blended draw is an effect whatever its size (a six-index billboard is not a
        // composite); a refractive or translucent material is one even without blending.
        const bool translucent =
            fs != nullptr && fs->ps_class == PsMaterialClass::TranslucentOrRefractive;
        if (!state.depth_write && (state.blend || translucent)) {
            return SceneDraw::Blended;
        }
        // An opaque small draw stays as it was: a full-screen quad whose vertex program reads
        // its position (and w) from a buffer is also classified Scene3D.
        return state.small_draw && !state.blend ? SceneDraw::Composite : SceneDraw::None;
    }
    default: // Ui2D: a quad or a sprite batch, told apart by its size as before
        return old_result;
    }
}

namespace {
struct Counters {
    std::atomic<u64> draws{0};
    std::array<std::atomic<u64>, 5> vs_role{};
    std::array<std::atomic<u64>, 3> ps_class{};
    std::atomic<u64> screen_sampling{0};
    std::atomic<u64> samplers_biased{0};
    std::atomic<u64> samplers_kept_off{0};
};

Counters& State() {
    static Counters counters;
    return counters;
}

bool StatsOn() {
    static const bool on = [] {
        const char* val = bb_env("BB_V2_UPSCALE_HINTS");
        return val != nullptr && std::strcmp(val, "stats") == 0;
    }();
    return on;
}
} // namespace

void NoteDraw(const UpscaleHints* vs, const UpscaleHints* fs) {
    if (!StatsOn()) {
        return;
    }
    auto& s = State();
    if (vs != nullptr) {
        s.vs_role[u32(vs->vs_role)].fetch_add(1, std::memory_order_relaxed);
    }
    if (fs != nullptr) {
        s.ps_class[u32(fs->ps_class)].fetch_add(1, std::memory_order_relaxed);
        s.screen_sampling.fetch_add(fs->screen_sampling, std::memory_order_relaxed);
    }
    if (s.draws.fetch_add(1, std::memory_order_relaxed) % 20000 != 19999) {
        return;
    }
    const auto get = [](const std::atomic<u64>& v) {
        return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
    };
    std::printf("UpscaleHints: %llu draws; vs Unknown=%llu Scene3D=%llu Skybox=%llu "
                "Fullscreen=%llu Ui2D=%llu; ps Opaque=%llu AlphaTest=%llu Translucent=%llu "
                "screen-sampling=%llu; G-buffer samplers biased=%llu kept at 0=%llu\n",
                get(s.draws), get(s.vs_role[0]), get(s.vs_role[1]), get(s.vs_role[2]),
                get(s.vs_role[3]), get(s.vs_role[4]), get(s.ps_class[0]), get(s.ps_class[1]),
                get(s.ps_class[2]), get(s.screen_sampling), get(s.samplers_biased),
                get(s.samplers_kept_off));
}

void NoteSampler(bool biased) {
    if (!StatsOn()) {
        return;
    }
    (biased ? State().samplers_biased : State().samplers_kept_off)
        .fetch_add(1, std::memory_order_relaxed);
}

} // namespace UpscalerHints
