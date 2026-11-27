// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Compute pipelines: the driver's create call, a host replacement's module and the stats
// capture, all under the driver cache lock (shared unless Vulkan validation serializes it).
#include <atomic>
#include <cstdio>

#include "common/assert.h"
#include "games/game_profile.h"
#include "render/driver_pcache.h"
#include "render/pipeline.h"
#include "render/pipeline_common.h"
#include "render/shader_stats.h"
#include "render/shader_v2.h"
#include "shader/abi_v2/bindings.h"
#include "shader/info.h"
#include "vulkan/instance.h"

namespace Vulkan {

ComputePipeline::ComputePipeline(Instance const& instance, Scheduler& scheduler,
                                 DescriptorHeap& desc_heap, Shader::Profile const& profile,
                                 vk::PipelineCache cache, ComputePipelineKey key,
                                 Shader::Info const& program_info,
                                 vk::ShaderModule shader_module,
                                 SerializationSupport& serialization, bool from_cache,
                                 const Deferral* deferred_compile,
                                 std::vector<ShaderV2::DescriptorBinding> const* descriptors_v2)
    : Pipeline{instance, scheduler, desc_heap, profile, true}, compute_key{key} {
    stages[u32(Shader::SwStage::Compute)] = &program_info;
    // Before the layouts: a v2 module's bindings are its Plan slots, so the old backend's
    // per-resource bindings must not be declared (and its constants/LDS buffer must not be
    // bound) for this pipeline.
    if (descriptors_v2 != nullptr) {
        constexpr u32 stage = u32(Shader::SwStage::Compute);
        // Compute modules do not report their flat use: the record stays bound for them.
        v2_stages |= (1u << stage) | Shader::AbiV2::FlatStageBit(stage);
        v2_descriptors[stage] = *descriptors_v2;
    }
    const auto debug_name = GetDebugString();
    CreateLayouts(vk::ShaderStageFlagBits::eCompute, "Compute", debug_name);
    const u64 program_hash = program_info.pgm_hash;
    const u64 permutation = compute_key.value;
    const bool is_v2_compute = descriptors_v2 != nullptr && !replacement_module;
    const auto build = [this, shader_module, cache, from_cache, debug_name, program_hash,
                        permutation, is_v2_compute] {
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo* wave_info =
            Pipelines::ComputeWaveSize(this->instance, program_hash);
        bool auto_wave32 = false;
        if (is_v2_compute && ShaderV2::IsAutoWave32ComputeProgram(program_hash) &&
            this->instance.CanAutoComputeWave32(program_hash)) {
            wave_info = &Pipelines::Wave32;
            auto_wave32 = true;
        }
        const vk::ComputePipelineCreateInfo pipeline_ci{
            .flags = BbShaderStats::PipelineFlags(),
            .stage =
                {
                    .pNext = wave_info,
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = shader_module,
                    .pName = "main",
                },
            .layout = *pipeline_layout,
        };
        const vk::Device device = this->instance.GetDevice();
        DriverPcache::PipelineCreateLock cache_lock{this->instance.IsValidationEnabled()};
        pipeline = Pipelines::Check(device.createComputePipelineUnique(cache, pipeline_ci),
                                    from_cache, "compute");
        if (is_v2_compute) {
            ShaderV2::NotePipelineSubgroupSize(auto_wave32);
        }
        SetObjectName(device, *pipeline, "Compute Pipeline {}", debug_name);
        const BbShaderStats::Stage stage{program_hash, permutation, permutation,
                                         u32(Shader::HwStage::Compute),
                                         u32(Shader::SwStage::Compute)};
        BbShaderStats::Capture(device, *pipeline, std::span{&stage, 1});
    };
    if (from_cache) {
        build();
    } else {
        BuildOrDefer(deferred_compile, build);
    }
}

ComputePipeline::~ComputePipeline() {}

} // namespace Vulkan
