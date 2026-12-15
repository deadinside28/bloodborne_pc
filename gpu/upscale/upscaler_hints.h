// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: what the v2 translator's UpscaleHints (shader/v2/plan/upscale_hints.h) change in the
// temporal upscaler's draw decisions. A draw whose stages are not v2 modules, or whose vertex
// role is unknown, keeps the register-state heuristics exactly as they were.
#pragma once

#include "common/types.h"
#include "shader/v2/plan/upscale_hints.h"

namespace UpscalerHints {

/// BB_V2_UPSCALE_HINTS (default on, =0: the old heuristics only).
[[nodiscard]] bool Enabled();
/// BB_V2_SMART_MIP_BIAS (default on, =0: every G-buffer sampler gets the scene LOD bias).
[[nodiscard]] bool SmartMipBias();

enum class SceneDraw : u8 {
    None,
    Blended,   ///< a transparent / effect draw: the first one of a frame snapshots the opaque scene
    Composite, ///< a full-screen pass over the scene: the reactive mask is taken before it
};

struct DrawState {
    bool blend = false;       ///< colour target 0 blends (and is not bypassed)
    bool depth_write = false;
    bool small_draw = false;  ///< at most 6 indices, one instance
};

/// `vs` / `fs` are the pipeline's v2 hints, nullptr for a stage on the old path.
[[nodiscard]] SceneDraw ClassifySceneDraw(const GcnV2::Plan::UpscaleHints* vs,
                                          const GcnV2::Plan::UpscaleHints* fs,
                                          const DrawState& state);

/// BB_FRAME_STATS: counts one scene draw's roles; prints a line every few thousand draws.
void NoteDraw(const GcnV2::Plan::UpscaleHints* vs, const GcnV2::Plan::UpscaleHints* fs);
/// BB_FRAME_STATS: a v2 sampler of a G-buffer draw, with (biased) or without the scene bias.
void NoteSampler(bool biased);

} // namespace UpscalerHints
