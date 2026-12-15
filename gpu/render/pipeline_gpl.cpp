// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: VK_EXT_graphics_pipeline_library (GPL) manager implementation.
#include "render/pipeline_gpl.h"

#include <chrono>
#include <cstring>
#include <mutex>

#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "render/driver_pcache.h"
#include "shim/bb_env.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"

namespace Vulkan {

namespace {

template <typename T>
std::size_t HashPod(const T& value) noexcept {
    return static_cast<std::size_t>(XXH3_64bits(&value, sizeof(T)));
}

void MixHash(std::size_t& seed, u64 value) noexcept {
    seed ^= static_cast<std::size_t>(value) + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

template <typename Array>
void DestroyShardMap(vk::Device device, Array& shards) {
    for (auto& shard : shards) {
        std::unique_lock lock(shard.mutex);
        for (const auto& [key, pipeline] : shard.map) {
            if (pipeline) {
                device.destroyPipeline(pipeline);
            }
        }
        shard.map.clear();
    }
}

} // namespace

std::size_t GplVertexInputKeyHash::operator()(const GplVertexInputKey& key) const noexcept {
    std::size_t h = 0;
    MixHash(h, static_cast<u64>(key.topology));
    MixHash(h, key.primitive_restart_enable ? 1ULL : 0ULL);
    MixHash(h, key.vertex_input_dynamic_state ? 1ULL : 0ULL);
    return h;
}

std::size_t GplPreRasterKeyHash::operator()(const GplPreRasterKey& key) const noexcept {
    std::size_t h = 0;
    MixHash(h, key.vs_hash);
    MixHash(h, key.gs_hash);
    MixHash(h, key.tcs_hash);
    MixHash(h, key.tes_hash);
    MixHash(h, reinterpret_cast<u64>(static_cast<VkPipelineLayout>(key.layout)));
    MixHash(h, static_cast<u64>(key.polygon_mode));
    MixHash(h, static_cast<u64>(key.provoking_vertex));
    MixHash(h, key.patch_control_points);
    MixHash(h, (key.negative_one_to_one ? 1ULL : 0ULL) |
                   (key.depth_clip_enable ? 2ULL : 0ULL) |
                   (key.depth_clamp_enable ? 4ULL : 0ULL));
    return h;
}

std::size_t GplFragmentShaderKeyHash::operator()(const GplFragmentShaderKey& key) const noexcept {
    std::size_t h = 0;
    MixHash(h, key.fs_hash);
    MixHash(h, key.color_spec_hash);
    MixHash(h, reinterpret_cast<u64>(static_cast<VkPipelineLayout>(key.layout)));
    MixHash(h, static_cast<u64>(key.rasterization_samples));
    MixHash(h, (key.sample_shading_enable ? 1ULL : 0ULL) |
                   (key.has_spec_constants ? 2ULL : 0ULL));
    return h;
}

std::size_t GplFragmentOutputKeyHash::operator()(const GplFragmentOutputKey& key) const noexcept {
    std::size_t h = 0;
    MixHash(h, key.num_color_attachments);
    for (u32 i = 0; i < Shader::IR::NumRenderTargets; ++i) {
        MixHash(h, static_cast<u64>(key.color_formats[i]));
    }
    MixHash(h, static_cast<u64>(key.depth_format));
    MixHash(h, static_cast<u64>(key.stencil_format));
    MixHash(h, static_cast<u64>(key.rasterization_samples));
    MixHash(h, key.sample_shading_enable ? 1ULL : 0ULL);
    MixHash(h, key.blend_hash);
    return h;
}

GplManager::GplManager(const Instance& instance_arg)
    : instance{instance_arg}, retain_lto{bb_env_on("BB_GPL_LTO") != 0} {}

GplManager::~GplManager() {
    Shutdown();
}

bool GplManager::IsEnabledByEnv() noexcept {
    return !bb_env_off("BB_SHADER_PRECOMPILE_GPL");
}

bool GplManager::IsSupported() const noexcept {
    return instance.IsGraphicsPipelineLibrarySupported();
}

u64 GplManager::HashColorSpecConstants(
    const std::array<u32, Shader::AbiV2::SpecConstantCount>& values) noexcept {
    return XXH3_64bits(values.data(), values.size() * sizeof(u32));
}

u64 GplManager::HashBlendState(const GplFragmentOutputDesc& desc,
                               u32 num_color_attachments) noexcept {
    u64 h = 0;
    const u32 count = std::min<u32>(num_color_attachments, Gcn::NUM_COLOR_BUFFERS);
    for (u32 i = 0; i < count; ++i) {
        const auto& b = desc.blend_attachments[i];
        const u64 packed = (static_cast<u64>(b.blendEnable) << 0) |
                           (static_cast<u64>(b.srcColorBlendFactor) << 1) |
                           (static_cast<u64>(b.dstColorBlendFactor) << 7) |
                           (static_cast<u64>(b.colorBlendOp) << 13) |
                           (static_cast<u64>(b.srcAlphaBlendFactor) << 19) |
                           (static_cast<u64>(b.dstAlphaBlendFactor) << 25) |
                           (static_cast<u64>(b.alphaBlendOp) << 31) |
                           (static_cast<u64>(static_cast<VkColorComponentFlags>(b.colorWriteMask))
                            << 37);
        h = XXH3_64bits_withSeed(&packed, sizeof(packed), h);
    }
    const u64 logic = (desc.logic_op_enable ? 1ULL : 0ULL) |
                      (static_cast<u64>(desc.logic_op) << 1);
    return XXH3_64bits_withSeed(&logic, sizeof(logic), h);
}

vk::PipelineCreateFlags GplManager::LibraryFlags() const noexcept {
    vk::PipelineCreateFlags flags = vk::PipelineCreateFlagBits::eLibraryKHR;
    if (retain_lto) {
        flags |= vk::PipelineCreateFlagBits::eRetainLinkTimeOptimizationInfoEXT;
    }
    return flags;
}

template <typename Key, typename Hash, typename Builder>
vk::Pipeline GplManager::GetOrCreateImpl(std::array<Shard<Key, Hash>, NumShards>& shards,
                                         const Key& key, const Hash& hasher,
                                         std::atomic<u64>& count_stat, std::atomic<u64>* hit_stat,
                                         std::atomic<u64>* miss_stat,
                                         std::atomic<u64>* bb_hit_stat,
                                         std::atomic<u64>* bb_miss_stat, Builder&& builder) {
    const std::size_t shard_idx = hasher(key) % NumShards;
    auto& shard = shards[shard_idx];
    {
        std::shared_lock lock(shard.mutex);
        if (const auto it = shard.map.find(key); it != shard.map.end()) {
            hits.fetch_add(1, std::memory_order_relaxed);
            BbStats::gpl_lib_hits.fetch_add(1, std::memory_order_relaxed);
            if (hit_stat != nullptr) {
                hit_stat->fetch_add(1, std::memory_order_relaxed);
            }
            if (bb_hit_stat != nullptr) {
                bb_hit_stat->fetch_add(1, std::memory_order_relaxed);
            }
            return it->second;
        }
    }

    misses.fetch_add(1, std::memory_order_relaxed);
    BbStats::gpl_lib_misses.fetch_add(1, std::memory_order_relaxed);
    if (miss_stat != nullptr) {
        miss_stat->fetch_add(1, std::memory_order_relaxed);
    }
    if (bb_miss_stat != nullptr) {
        bb_miss_stat->fetch_add(1, std::memory_order_relaxed);
    }
    vk::Pipeline created = builder();
    ASSERT_MSG(created, "GplManager: failed to build GPL library");

    std::unique_lock lock(shard.mutex);
    const auto [it, inserted] = shard.map.emplace(key, created);
    if (!inserted) {
        instance.GetDevice().destroyPipeline(created);
        return it->second;
    }
    count_stat.fetch_add(1, std::memory_order_relaxed);
    return created;
}

vk::Pipeline GplManager::GetOrCreateVertexInput(const GplVertexInputKey& key,
                                                vk::PipelineCache cache) {
    return GetOrCreateImpl(vi_shards, key, GplVertexInputKeyHash{}, vi_count, nullptr, nullptr,
                           nullptr, nullptr, [&] { return BuildVertexInput(key, cache); });
}

vk::Pipeline GplManager::GetOrCreatePreRaster(const GplPreRasterKey& key,
                                              const GplPreRasterDesc& desc,
                                              vk::PipelineCache cache) {
    return GetOrCreateImpl(pre_raster_shards, key, GplPreRasterKeyHash{}, pre_raster_count,
                           &pre_raster_hits, &pre_raster_misses, &BbStats::gpl_pre_raster_hits,
                           &BbStats::gpl_pre_raster_misses,
                           [&] { return BuildPreRaster(key, desc, cache); });
}

vk::Pipeline GplManager::GetOrCreateFragmentShader(const GplFragmentShaderKey& key,
                                                   const GplFragmentShaderDesc& desc,
                                                   vk::PipelineCache cache) {
    return GetOrCreateImpl(fs_shards, key, GplFragmentShaderKeyHash{}, fs_count, &fs_hits,
                           &fs_misses, &BbStats::gpl_fs_hits, &BbStats::gpl_fs_misses,
                           [&] { return BuildFragmentShader(key, desc, cache); });
}

vk::Pipeline GplManager::GetOrCreateFragmentOutput(const GplFragmentOutputKey& key,
                                                   const GplFragmentOutputDesc& desc,
                                                   vk::PipelineCache cache) {
    return GetOrCreateImpl(fo_shards, key, GplFragmentOutputKeyHash{}, fo_count, nullptr, nullptr,
                           nullptr, nullptr, [&] { return BuildFragmentOutput(key, desc, cache); });
}

vk::Pipeline GplManager::BuildVertexInput(const GplVertexInputKey& key,
                                          vk::PipelineCache cache) const {
    const vk::Device device = instance.GetDevice();
    const vk::GraphicsPipelineLibraryCreateInfoEXT gpl_info{
        .flags = vk::GraphicsPipelineLibraryFlagBitsEXT::eVertexInputInterface,
    };

    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = key.topology,
        .primitiveRestartEnable = key.primitive_restart_enable,
    };

    constexpr vk::PipelineVertexInputStateCreateInfo empty_vertex_input{};
    boost::container::static_vector<vk::DynamicState, 4> dynamic_states;
    dynamic_states.push_back(vk::DynamicState::ePrimitiveRestartEnable);
    if (key.vertex_input_dynamic_state && instance.IsVertexInputDynamicState()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputEXT);
    }
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    const vk::GraphicsPipelineCreateInfo ci{
        .pNext = &gpl_info,
        .flags = LibraryFlags(),
        .pVertexInputState =
            (key.vertex_input_dynamic_state && instance.IsVertexInputDynamicState())
                ? nullptr
                : &empty_vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pDynamicState = &dynamic_info,
    };

    DriverPcache::PipelineCreateLock cache_lock{instance.IsValidationEnabled()};
    const auto [res, pipe] = device.createGraphicsPipeline(cache, ci);
    ASSERT_MSG(res == vk::Result::eSuccess, "Failed to create VertexInput GPL library: {}",
               vk::to_string(res));
    return pipe;
}

vk::Pipeline GplManager::BuildPreRaster(const GplPreRasterKey& key, const GplPreRasterDesc& desc,
                                        vk::PipelineCache cache) const {
    const vk::Device device = instance.GetDevice();
    const vk::GraphicsPipelineLibraryCreateInfoEXT gpl_info{
        .flags = vk::GraphicsPipelineLibraryFlagBitsEXT::ePreRasterizationShaders,
    };

    boost::container::static_vector<vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo, 4>
        subgroup_infos;
    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, 4> stages;
    const auto add_stage = [&](vk::ShaderStageFlagBits stage, vk::ShaderModule module,
                               const std::optional<u32>& subgroup_size) {
        if (!module) {
            return;
        }
        const void* pnext = nullptr;
        if (subgroup_size.has_value()) {
            subgroup_infos.push_back({.requiredSubgroupSize = *subgroup_size});
            pnext = &subgroup_infos.back();
        }
        stages.push_back({
            .pNext = pnext,
            .stage = stage,
            .module = module,
            .pName = "main",
        });
    };
    add_stage(vk::ShaderStageFlagBits::eVertex, desc.vs_module, desc.vs_subgroup_size);
    add_stage(vk::ShaderStageFlagBits::eTessellationControl, desc.tcs_module,
              desc.tcs_subgroup_size);
    add_stage(vk::ShaderStageFlagBits::eTessellationEvaluation, desc.tes_module,
              desc.tes_subgroup_size);
    add_stage(vk::ShaderStageFlagBits::eGeometry, desc.gs_module, desc.gs_subgroup_size);

    const vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control{
        .negativeOneToOne = key.negative_one_to_one,
    };
    const vk::PipelineViewportStateCreateInfo viewport_info{
        .pNext = instance.IsDepthClipControlSupported() ? &clip_control : nullptr,
    };

    vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT provoking_info{
        .provokingVertexMode = key.provoking_vertex,
    };
    vk::PipelineRasterizationDepthClipStateCreateInfoEXT depth_clip_info{
        .depthClipEnable = key.depth_clip_enable,
    };
    void* raster_pnext = nullptr;
    if (instance.IsProvokingVertexSupported()) {
        provoking_info.pNext = raster_pnext;
        raster_pnext = &provoking_info;
    }
    if (instance.IsDepthClipEnableSupported()) {
        depth_clip_info.pNext = raster_pnext;
        raster_pnext = &depth_clip_info;
    }

    const vk::PipelineRasterizationStateCreateInfo raster_info{
        .pNext = raster_pnext,
        .depthClampEnable = key.depth_clamp_enable,
        .polygonMode = key.polygon_mode,
        .lineWidth = 1.0f,
    };

    const bool has_tess = desc.tcs_module || desc.tes_module;
    const vk::PipelineTessellationStateCreateInfo tess_info{
        .patchControlPoints = key.patch_control_points > 0 ? key.patch_control_points : 3u,
    };

    boost::container::static_vector<vk::DynamicState, 16> dynamic_states = {
        vk::DynamicState::eViewportWithCount,
        vk::DynamicState::eScissorWithCount,
        vk::DynamicState::eCullMode,
        vk::DynamicState::eFrontFace,
        vk::DynamicState::eDepthBiasEnable,
        vk::DynamicState::eDepthBias,
        vk::DynamicState::eRasterizerDiscardEnable,
        vk::DynamicState::eLineWidth,
    };
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    const vk::GraphicsPipelineCreateInfo ci{
        .pNext = &gpl_info,
        .flags = LibraryFlags(),
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pTessellationState = has_tess ? &tess_info : nullptr,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster_info,
        .pDynamicState = &dynamic_info,
        .layout = key.layout,
    };

    DriverPcache::PipelineCreateLock cache_lock{instance.IsValidationEnabled()};
    const auto [res, pipe] = device.createGraphicsPipeline(cache, ci);
    ASSERT_MSG(res == vk::Result::eSuccess, "Failed to create PreRaster GPL library: {}",
               vk::to_string(res));
    return pipe;
}

vk::Pipeline GplManager::BuildFragmentShader(const GplFragmentShaderKey& key,
                                             const GplFragmentShaderDesc& desc,
                                             vk::PipelineCache cache) const {
    const vk::Device device = instance.GetDevice();
    const vk::GraphicsPipelineLibraryCreateInfoEXT gpl_info{
        .flags = vk::GraphicsPipelineLibraryFlagBitsEXT::eFragmentShader,
    };

    std::array<vk::SpecializationMapEntry, Shader::AbiV2::SpecConstantCount> spec_entries{};
    vk::SpecializationInfo spec_info{};
    if (key.has_spec_constants) {
        for (u32 id = 0; id < Shader::AbiV2::SpecConstantCount; ++id) {
            spec_entries[id] =
                vk::SpecializationMapEntry{id, id * u32(sizeof(u32)), u32(sizeof(u32))};
        }
        spec_info = vk::SpecializationInfo{
            Shader::AbiV2::SpecConstantCount,
            spec_entries.data(),
            Shader::AbiV2::SpecConstantCount * sizeof(u32),
            desc.spec_values.data(),
        };
    }

    vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_info{};
    const void* stage_pnext = nullptr;
    if (desc.fs_subgroup_size.has_value()) {
        subgroup_info.requiredSubgroupSize = *desc.fs_subgroup_size;
        stage_pnext = &subgroup_info;
    }

    const vk::PipelineShaderStageCreateInfo stage_info{
        .pNext = stage_pnext,
        .stage = vk::ShaderStageFlagBits::eFragment,
        .module = desc.fs_module,
        .pName = "main",
        .pSpecializationInfo = key.has_spec_constants ? &spec_info : nullptr,
    };

    const vk::PipelineMultisampleStateCreateInfo multisample_info{
        .rasterizationSamples = key.rasterization_samples,
        .sampleShadingEnable = key.sample_shading_enable,
    };
    constexpr vk::PipelineDepthStencilStateCreateInfo depth_stencil_info{};

    boost::container::static_vector<vk::DynamicState, 12> dynamic_states = {
        vk::DynamicState::eDepthTestEnable,
        vk::DynamicState::eDepthWriteEnable,
        vk::DynamicState::eDepthCompareOp,
        vk::DynamicState::eStencilTestEnable,
        vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilCompareMask,
        vk::DynamicState::eStencilOp,
    };
    if (instance.IsDepthBoundsSupported()) {
        dynamic_states.push_back(vk::DynamicState::eDepthBounds);
        dynamic_states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
    }
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    const vk::GraphicsPipelineCreateInfo ci{
        .pNext = &gpl_info,
        .flags = LibraryFlags(),
        .stageCount = 1,
        .pStages = &stage_info,
        .pMultisampleState = &multisample_info,
        .pDepthStencilState = &depth_stencil_info,
        .pDynamicState = &dynamic_info,
        .layout = key.layout,
    };

    DriverPcache::PipelineCreateLock cache_lock{instance.IsValidationEnabled()};
    const auto [res, pipe] = device.createGraphicsPipeline(cache, ci);
    ASSERT_MSG(res == vk::Result::eSuccess, "Failed to create FragmentShader GPL library: {}",
               vk::to_string(res));
    return pipe;
}

vk::Pipeline GplManager::BuildFragmentOutput(const GplFragmentOutputKey& key,
                                             const GplFragmentOutputDesc& desc,
                                             vk::PipelineCache cache) const {
    const vk::Device device = instance.GetDevice();
    vk::AttachmentSampleCountInfoAMD sample_counts{
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentSamples = desc.color_samples.data(),
        .depthStencilAttachmentSamples = desc.depth_samples,
    };
    const vk::PipelineRenderingCreateInfo rendering_info{
        .pNext = desc.mixed_depth_samples ? &sample_counts : nullptr,
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentFormats = key.color_formats.data(),
        .depthAttachmentFormat = key.depth_format,
        .stencilAttachmentFormat = key.stencil_format,
    };
    const vk::GraphicsPipelineLibraryCreateInfoEXT gpl_info{
        .pNext = &rendering_info,
        .flags = vk::GraphicsPipelineLibraryFlagBitsEXT::eFragmentOutputInterface,
    };

    const vk::PipelineMultisampleStateCreateInfo multisample_info{
        .rasterizationSamples = key.rasterization_samples,
        .sampleShadingEnable = key.sample_shading_enable,
    };
    const vk::PipelineColorBlendStateCreateInfo blend_info{
        .logicOpEnable = desc.logic_op_enable,
        .logicOp = desc.logic_op,
        .attachmentCount = key.num_color_attachments,
        .pAttachments = desc.blend_attachments.data(),
        .blendConstants = std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };

    boost::container::static_vector<vk::DynamicState, 4> dynamic_states = {
        vk::DynamicState::eBlendConstants,
    };
    if (instance.IsDynamicColorWriteMaskSupported()) {
        dynamic_states.push_back(vk::DynamicState::eColorWriteMaskEXT);
    }
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    const vk::GraphicsPipelineCreateInfo ci{
        .pNext = &gpl_info,
        .flags = LibraryFlags(),
        .pMultisampleState = &multisample_info,
        .pColorBlendState = &blend_info,
        .pDynamicState = &dynamic_info,
    };

    DriverPcache::PipelineCreateLock cache_lock{instance.IsValidationEnabled()};
    const auto [res, pipe] = device.createGraphicsPipeline(cache, ci);
    ASSERT_MSG(res == vk::Result::eSuccess, "Failed to create FragmentOutput GPL library: {}",
               vk::to_string(res));
    return pipe;
}

vk::UniquePipeline GplManager::LinkFast(vk::Pipeline vi, vk::Pipeline pre_raster,
                                        vk::Pipeline frag_shader, vk::Pipeline frag_out,
                                        vk::PipelineLayout layout, vk::PipelineCache cache) {
    return LinkInternal(vi, pre_raster, frag_shader, frag_out, layout, cache, false);
}

vk::UniquePipeline GplManager::LinkOptimized(vk::Pipeline vi, vk::Pipeline pre_raster,
                                             vk::Pipeline frag_shader, vk::Pipeline frag_out,
                                             vk::PipelineLayout layout, vk::PipelineCache cache) {
    return LinkInternal(vi, pre_raster, frag_shader, frag_out, layout, cache, true);
}

vk::UniquePipeline GplManager::LinkInternal(vk::Pipeline vi, vk::Pipeline pre_raster,
                                            vk::Pipeline frag_shader, vk::Pipeline frag_out,
                                            vk::PipelineLayout layout, vk::PipelineCache cache,
                                            bool optimized) {
    const std::array<vk::Pipeline, 4> libs{vi, pre_raster, frag_shader, frag_out};
    const vk::PipelineLibraryCreateInfoKHR lib_info{
        .libraryCount = static_cast<u32>(libs.size()),
        .pLibraries = libs.data(),
    };
    const vk::GraphicsPipelineCreateInfo link_ci{
        .pNext = &lib_info,
        .flags = optimized ? vk::PipelineCreateFlagBits::eLinkTimeOptimizationEXT
                           : vk::PipelineCreateFlags{},
        .layout = layout,
    };

    const auto start = std::chrono::steady_clock::now();
    DriverPcache::PipelineCreateLock cache_lock{instance.IsValidationEnabled()};
    auto [res, pipe] = instance.GetDevice().createGraphicsPipelineUnique(cache, link_ci);
    const auto elapsed_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start)
            .count());

    ASSERT_MSG(res == vk::Result::eSuccess, "Failed to link GPL pipeline ({}): {}",
               optimized ? "LTO" : "FAST_LINK", vk::to_string(res));

    if (optimized) {
        optimized_links.fetch_add(1, std::memory_order_relaxed);
        BbStats::gpl_optimized_links.fetch_add(1, std::memory_order_relaxed);
    } else {
        fast_links.fetch_add(1, std::memory_order_relaxed);
        fast_link_total_ns.fetch_add(elapsed_ns, std::memory_order_relaxed);
        BbStats::gpl_fast_links.fetch_add(1, std::memory_order_relaxed);
        BbStats::gpl_fast_link_total_ns.fetch_add(elapsed_ns, std::memory_order_relaxed);
    }
    return std::move(pipe);
}

void GplManager::EnqueueLtoTask(std::function<void()> task) {
    std::scoped_lock lock{lto_mutex};
    if (lto_stopping) {
        return;
    }
    if (!lto_worker.joinable()) {
        lto_worker = std::thread([this] {
            for (;;) {
                std::function<void()> next;
                {
                    std::unique_lock lk{lto_mutex};
                    lto_cv.wait(lk, [&] { return lto_stopping || !lto_queue.empty(); });
                    if (lto_stopping && lto_queue.empty()) {
                        return;
                    }
                    next = std::move(lto_queue.front());
                    lto_queue.pop_front();
                }
                if (next) {
                    next();
                }
            }
        });
    }
    lto_queue.push_back(std::move(task));
    lto_cv.notify_one();
}

void GplManager::RetirePipeline(vk::UniquePipeline pipe, u64 retire_frame) {
    if (!pipe) {
        return;
    }
    std::scoped_lock lock{retired_mutex};
    retired_pipelines.emplace_back(retire_frame, std::move(pipe));
}

void GplManager::DrainRetired(u64 current_frame) {
    std::vector<vk::UniquePipeline> to_destroy;
    {
        std::scoped_lock lock{retired_mutex};
        if (retired_pipelines.empty()) {
            return;
        }
        size_t keep = 0;
        for (size_t i = 0; i < retired_pipelines.size(); ++i) {
            if (retired_pipelines[i].first <= current_frame) {
                to_destroy.push_back(std::move(retired_pipelines[i].second));
            } else {
                if (keep != i) {
                    retired_pipelines[keep] = std::move(retired_pipelines[i]);
                }
                ++keep;
            }
        }
        retired_pipelines.resize(keep);
    }
    to_destroy.clear();
}

void GplManager::Shutdown() {
    {
        std::scoped_lock lock{lto_mutex};
        lto_stopping = true;
    }
    lto_cv.notify_all();
    if (lto_worker.joinable()) {
        lto_worker.join();
    }
    {
        std::scoped_lock lock{retired_mutex};
        retired_pipelines.clear();
    }
    const vk::Device device = instance.GetDevice();
    if (!device) {
        return;
    }
    DestroyShardMap(device, vi_shards);
    DestroyShardMap(device, pre_raster_shards);
    DestroyShardMap(device, fs_shards);
    DestroyShardMap(device, fo_shards);
}

GplStats GplManager::GetStats() const noexcept {
    return {
        .vertex_input_count = vi_count.load(std::memory_order_relaxed),
        .pre_raster_count = pre_raster_count.load(std::memory_order_relaxed),
        .fragment_shader_count = fs_count.load(std::memory_order_relaxed),
        .fragment_output_count = fo_count.load(std::memory_order_relaxed),
        .hits = hits.load(std::memory_order_relaxed),
        .misses = misses.load(std::memory_order_relaxed),
        .pre_raster_hits = pre_raster_hits.load(std::memory_order_relaxed),
        .pre_raster_misses = pre_raster_misses.load(std::memory_order_relaxed),
        .fs_hits = fs_hits.load(std::memory_order_relaxed),
        .fs_misses = fs_misses.load(std::memory_order_relaxed),
        .fast_links = fast_links.load(std::memory_order_relaxed),
        .optimized_links = optimized_links.load(std::memory_order_relaxed),
        .fast_link_total_ns = fast_link_total_ns.load(std::memory_order_relaxed),
    };
}

} // namespace Vulkan
