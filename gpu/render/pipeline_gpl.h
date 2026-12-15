// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: VK_EXT_graphics_pipeline_library (GPL) manager.
// Splits graphics pipelines into 4 independently cached library parts (VertexInput,
// PreRasterization, FragmentShader, FragmentOutput) and links them via FAST_LINK or
// optional LINK_TIME_OPTIMIZATION_BIT_EXT.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <vector>

#include <tsl/robin_map.h>

#include "common/types.h"
#include "gcn/regs_targets.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/ir/attribute.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;

/// Key for the Vertex Input Interface GPL library (Part 1).
struct GplVertexInputKey {
    vk::PrimitiveTopology topology = vk::PrimitiveTopology::eTriangleList;
    bool primitive_restart_enable = false;
    bool vertex_input_dynamic_state = true;

    bool operator==(const GplVertexInputKey&) const = default;
};

struct GplVertexInputKeyHash {
    std::size_t operator()(const GplVertexInputKey& key) const noexcept;
};

/// Key for the Pre-Rasterization Shaders GPL library (Part 2).
struct GplPreRasterKey {
    u64 vs_hash = 0;
    u64 gs_hash = 0;
    u64 tcs_hash = 0;
    u64 tes_hash = 0;
    vk::PipelineLayout layout{};
    vk::PolygonMode polygon_mode = vk::PolygonMode::eFill;
    vk::ProvokingVertexModeEXT provoking_vertex = vk::ProvokingVertexModeEXT::eFirstVertex;
    u32 patch_control_points = 0;
    bool negative_one_to_one = false;
    bool depth_clip_enable = true;
    bool depth_clamp_enable = false;

    bool operator==(const GplPreRasterKey&) const = default;
};

struct GplPreRasterKeyHash {
    std::size_t operator()(const GplPreRasterKey& key) const noexcept;
};

/// Non-key shader handles and optional subgroup sizes used on cache miss when building Part 2.
struct GplPreRasterDesc {
    vk::ShaderModule vs_module{};
    vk::ShaderModule gs_module{};
    vk::ShaderModule tcs_module{};
    vk::ShaderModule tes_module{};
    std::optional<u32> vs_subgroup_size = std::nullopt;
    std::optional<u32> gs_subgroup_size = std::nullopt;
    std::optional<u32> tcs_subgroup_size = std::nullopt;
    std::optional<u32> tes_subgroup_size = std::nullopt;
};

/// Key for the Fragment Shader GPL library (Part 3).
struct GplFragmentShaderKey {
    u64 fs_hash = 0;
    u64 color_spec_hash = 0;
    vk::PipelineLayout layout{};
    vk::SampleCountFlagBits rasterization_samples = vk::SampleCountFlagBits::e1;
    bool sample_shading_enable = false;
    bool has_spec_constants = false;

    bool operator==(const GplFragmentShaderKey&) const = default;
};

struct GplFragmentShaderKeyHash {
    std::size_t operator()(const GplFragmentShaderKey& key) const noexcept;
};

/// Non-key shader handle and optional AbiV2 specialization constants used on cache miss.
struct GplFragmentShaderDesc {
    vk::ShaderModule fs_module{};
    std::optional<u32> fs_subgroup_size = std::nullopt;
    std::array<u32, Shader::AbiV2::SpecConstantCount> spec_values{};
};

/// Key for the Fragment Output Interface GPL library (Part 4).
struct GplFragmentOutputKey {
    u32 num_color_attachments = 0;
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats{};
    vk::Format depth_format = vk::Format::eUndefined;
    vk::Format stencil_format = vk::Format::eUndefined;
    vk::SampleCountFlagBits rasterization_samples = vk::SampleCountFlagBits::e1;
    bool sample_shading_enable = false;
    u64 blend_hash = 0;

    bool operator==(const GplFragmentOutputKey&) const = default;
};

struct GplFragmentOutputKeyHash {
    std::size_t operator()(const GplFragmentOutputKey& key) const noexcept;
};

/// Non-key blend/sample details used on cache miss when building Part 4.
struct GplFragmentOutputDesc {
    std::array<vk::PipelineColorBlendAttachmentState, Gcn::NUM_COLOR_BUFFERS> blend_attachments{};
    bool logic_op_enable = false;
    vk::LogicOp logic_op = vk::LogicOp::eCopy;
    std::array<vk::SampleCountFlagBits, Gcn::NUM_COLOR_BUFFERS> color_samples{};
    vk::SampleCountFlagBits depth_samples = vk::SampleCountFlagBits::e1;
    bool mixed_depth_samples = false;
};

/// Snapshot of GplManager telemetry counters.
struct GplStats {
    u64 vertex_input_count = 0;
    u64 pre_raster_count = 0;
    u64 fragment_shader_count = 0;
    u64 fragment_output_count = 0;
    u64 hits = 0;
    u64 misses = 0;
    u64 pre_raster_hits = 0;
    u64 pre_raster_misses = 0;
    u64 fs_hits = 0;
    u64 fs_misses = 0;
    u64 fast_links = 0;
    u64 optimized_links = 0;
    u64 fast_link_total_ns = 0;

    [[nodiscard]] double AvgFastLinkUs() const noexcept {
        return fast_links > 0 ? (double(fast_link_total_ns) / double(fast_links)) / 1000.0 : 0.0;
    }
};

/// Thread-safe sharded manager for VK_EXT_graphics_pipeline_library parts and fast linking.
class GplManager {
public:
    explicit GplManager(const Instance& instance);
    ~GplManager();

    GplManager(const GplManager&) = delete;
    GplManager& operator=(const GplManager&) = delete;

    /// True when BB_SHADER_PRECOMPILE_GPL is enabled (default 1; =0 disables).
    [[nodiscard]] static bool IsEnabledByEnv() noexcept;

    /// True when the underlying Vulkan device has VK_EXT_graphics_pipeline_library enabled.
    [[nodiscard]] bool IsSupported() const noexcept;

    /// True when GPL libraries retain LTO info (BB_GPL_LTO=1).
    [[nodiscard]] bool RetainsLtoInfo() const noexcept {
        return retain_lto;
    }

    /// Computes a deterministic hash for 56 AbiV2 color specialization constants.
    [[nodiscard]] static u64 HashColorSpecConstants(
        const std::array<u32, Shader::AbiV2::SpecConstantCount>& values) noexcept;

    /// Computes a deterministic hash for FragmentOutput blend attachments and logic op.
    [[nodiscard]] static u64 HashBlendState(const GplFragmentOutputDesc& desc,
                                            u32 num_color_attachments) noexcept;

    /// Lazy-create or return cached VertexInput GPL library.
    [[nodiscard]] vk::Pipeline GetOrCreateVertexInput(const GplVertexInputKey& key,
                                                      vk::PipelineCache cache = {});

    /// Lazy-create or return cached PreRasterization GPL library.
    [[nodiscard]] vk::Pipeline GetOrCreatePreRaster(const GplPreRasterKey& key,
                                                    const GplPreRasterDesc& desc,
                                                    vk::PipelineCache cache = {});

    /// Lazy-create or return cached FragmentShader GPL library.
    [[nodiscard]] vk::Pipeline GetOrCreateFragmentShader(const GplFragmentShaderKey& key,
                                                         const GplFragmentShaderDesc& desc,
                                                         vk::PipelineCache cache = {});

    /// Lazy-create or return cached FragmentOutput GPL library.
    [[nodiscard]] vk::Pipeline GetOrCreateFragmentOutput(const GplFragmentOutputKey& key,
                                                         const GplFragmentOutputDesc& desc,
                                                         vk::PipelineCache cache = {});

    /// Fast-links the 4 GPL libraries into an executable graphics pipeline (no LTO).
    [[nodiscard]] vk::UniquePipeline LinkFast(vk::Pipeline vi, vk::Pipeline pre_raster,
                                              vk::Pipeline frag_shader, vk::Pipeline frag_out,
                                              vk::PipelineLayout layout,
                                              vk::PipelineCache cache = {});

    /// Links the 4 GPL libraries with VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT.
    [[nodiscard]] vk::UniquePipeline LinkOptimized(vk::Pipeline vi, vk::Pipeline pre_raster,
                                                   vk::Pipeline frag_shader, vk::Pipeline frag_out,
                                                   vk::PipelineLayout layout,
                                                   vk::PipelineCache cache = {});

    /// Enqueues a background LTO task on GplManager's worker thread (only used when BB_GPL_LTO=1).
    void EnqueueLtoTask(std::function<void()> task);

    /// Defers destruction of a replaced fast-linked VkPipeline until `retire_frame` is reached.
    void RetirePipeline(vk::UniquePipeline pipe, u64 retire_frame);

    /// Destroys retired pipelines whose `retire_frame <= current_frame`.
    void DrainRetired(u64 current_frame);

    /// Destroys all cached GPL library VkPipelines. Safe to call multiple times.
    void Shutdown();

    /// Returns a snapshot of library counts, cache hits/misses, and link timings.
    [[nodiscard]] GplStats GetStats() const noexcept;

private:
    static constexpr std::size_t NumShards = 16;

    template <typename Key, typename Hash>
    struct Shard {
        mutable std::shared_mutex mutex;
        tsl::robin_map<Key, vk::Pipeline, Hash> map;
    };

    template <typename Key, typename Hash, typename Builder>
    vk::Pipeline GetOrCreateImpl(std::array<Shard<Key, Hash>, NumShards>& shards, const Key& key,
                                 const Hash& hasher, std::atomic<u64>& count_stat,
                                 std::atomic<u64>* hit_stat, std::atomic<u64>* miss_stat,
                                 std::atomic<u64>* bb_hit_stat, std::atomic<u64>* bb_miss_stat,
                                 Builder&& builder);

    [[nodiscard]] vk::PipelineCreateFlags LibraryFlags() const noexcept;

    [[nodiscard]] vk::Pipeline BuildVertexInput(const GplVertexInputKey& key,
                                                vk::PipelineCache cache) const;
    [[nodiscard]] vk::Pipeline BuildPreRaster(const GplPreRasterKey& key,
                                              const GplPreRasterDesc& desc,
                                              vk::PipelineCache cache) const;
    [[nodiscard]] vk::Pipeline BuildFragmentShader(const GplFragmentShaderKey& key,
                                                   const GplFragmentShaderDesc& desc,
                                                   vk::PipelineCache cache) const;
    [[nodiscard]] vk::Pipeline BuildFragmentOutput(const GplFragmentOutputKey& key,
                                                   const GplFragmentOutputDesc& desc,
                                                   vk::PipelineCache cache) const;

    [[nodiscard]] vk::UniquePipeline LinkInternal(vk::Pipeline vi, vk::Pipeline pre_raster,
                                                  vk::Pipeline frag_shader, vk::Pipeline frag_out,
                                                  vk::PipelineLayout layout,
                                                  vk::PipelineCache cache, bool optimized);

    const Instance& instance;
    bool retain_lto = false;

    std::array<Shard<GplVertexInputKey, GplVertexInputKeyHash>, NumShards> vi_shards;
    std::array<Shard<GplPreRasterKey, GplPreRasterKeyHash>, NumShards> pre_raster_shards;
    std::array<Shard<GplFragmentShaderKey, GplFragmentShaderKeyHash>, NumShards> fs_shards;
    std::array<Shard<GplFragmentOutputKey, GplFragmentOutputKeyHash>, NumShards> fo_shards;

    std::atomic<u64> vi_count{0};
    std::atomic<u64> pre_raster_count{0};
    std::atomic<u64> fs_count{0};
    std::atomic<u64> fo_count{0};
    std::atomic<u64> hits{0};
    std::atomic<u64> misses{0};
    std::atomic<u64> pre_raster_hits{0};
    std::atomic<u64> pre_raster_misses{0};
    std::atomic<u64> fs_hits{0};
    std::atomic<u64> fs_misses{0};
    std::atomic<u64> fast_links{0};
    std::atomic<u64> optimized_links{0};
    std::atomic<u64> fast_link_total_ns{0};

    std::mutex lto_mutex;
    std::condition_variable lto_cv;
    std::deque<std::function<void()>> lto_queue;
    bool lto_stopping = false;
    std::thread lto_worker;

    std::mutex retired_mutex;
    std::vector<std::pair<u64, vk::UniquePipeline>> retired_pipelines;
};

} // namespace Vulkan
