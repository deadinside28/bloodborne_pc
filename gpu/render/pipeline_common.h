// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Helpers shared by the pipeline builders: the wave64 stage requirement and the cached-pipeline
// rejection check.
#pragma once

#include <fmt/format.h>

#include "common/assert.h"
#include "common/serdes.h"
#include "render/pipeline.h"
#include "vulkan/instance.h"

namespace Vulkan::Pipelines {

/// Wave64 where the host can (GCN's lane masks are 64 bits).
inline const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo Wave64{
    .requiredSubgroupSize = 64,
};

/// BB_EMULATE_NV_LIMITS: NVIDIA's 32-lane subgroup, required where the driver lists the stage.
inline const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo Wave32{
    .requiredSubgroupSize = 32,
};

/// The required subgroup size of a stage: 64 (the GCN wave) normally, 32 under the NVIDIA
/// emulation; null where the driver does not accept a required size for this stage (RADV lists
/// fragment, compute, task and mesh only: its vertex-class stages keep the device default).
inline const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo* WaveSize(
    const Instance& bine_instance, vk::ShaderStageFlagBits bine_stage) {
    switch (bine_instance.ForcedWaveSize(bine_stage)) {
    case 32:
        return &Wave32;
    case 64:
        return &Wave64;
    default:
        break;
    }
    if (bine_instance.EmulatesNvLimits()) {
        return bine_instance.IsSubgroupSize32Supported(bine_stage) ? &Wave32 : nullptr;
    }
    return bine_instance.IsSubgroupSize64Supported(bine_stage) ? &Wave64 : nullptr;
}

/// The required subgroup size of one compute program. BB_V2_WAVE64_COMPUTE can force 64 for a
/// listed program; otherwise it is the compute stage's usual choice. The module that pairs with
/// this pipeline asks Instance::ComputeSubgroupSize with the same hash, so the two agree.
inline const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo* ComputeWaveSize(
    const Instance& bine_instance, u64 bine_program_hash) {
    if (bine_instance.ForcesComputeWave64(bine_program_hash)) {
        return &Wave64;
    }
    return WaveSize(bine_instance, vk::ShaderStageFlagBits::eCompute);
}

/// A cached pipeline the driver rejects is a damaged cache entry: the cache is rebuilt
/// (PipelineCache::WarmUp) instead of stopping the game at every start.
template <typename Result>
vk::UniquePipeline Check(Result result, bool preloading, const char* kind) {
    if (preloading && result.result != vk::Result::eSuccess) {
        throw Serialization::CorruptData{fmt::format(
            "cached {} pipeline rejected by the driver: {}", kind,
            vk::to_string(result.result))};
    }
    ASSERT_MSG(result.result == vk::Result::eSuccess, "Failed to create {} pipeline: {}", kind,
               vk::to_string(result.result));
    return std::move(result.value);
}

} // namespace Vulkan::Pipelines
