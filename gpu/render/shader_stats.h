// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: the driver's per-stage statistics of created pipelines (BB_SHADER_STATS) and
// bb-probe --shader-stats, which opens a cache copy, creates its pipelines as the game does
// (PipelineCache::WarmUp) and writes the statistics. Static proxies, not a GPU-time measurement.
#pragma once

#include <span>

#include "common/types.h"
#include "vulkan/vk_common.h"

namespace BbShaderStats {

/// BB_SHADER_STATS=<file.csv>.
[[nodiscard]] bool Enabled();
/// The device was created with VK_KHR_pipeline_executable_properties and its feature.
[[nodiscard]] bool Available();
void SetAvailable(bool available);
/// VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR where statistics can be read, else 0.
[[nodiscard]] vk::PipelineCreateFlags PipelineFlags();

/// One translated stage of a pipeline: its program and permutation hashes, and the stages.
struct Stage {
    u64 program = 0;
    u64 permutation = 0;
    u64 pipeline = 0;
    u32 hw_stage = 0;
    u32 sw_stage = 0;
};

/// Appends the driver's statistics of `pipeline`'s matching stages to BB_SHADER_STATS (one line
/// per stage). Called after a successful creation on any thread; no-op unless enabled/available.
void Capture(vk::Device device, vk::Pipeline pipeline, std::span<const Stage> stages);

/// Rows written so far (for the probe's summary).
[[nodiscard]] u64 RowsWritten();

/// bb-probe --shader-stats CACHE_DIR OUT_CSV: copies CACHE_DIR to a temporary folder (the original
/// is never written), optionally rebuilds it with BB_SHADER_OPT=1, then preloads every pipeline and
/// writes their statistics to OUT_CSV. 0 when at least one pipeline's statistics were written.
int Run(const char* cache_dir, const char* out_csv);

} // namespace BbShaderStats
