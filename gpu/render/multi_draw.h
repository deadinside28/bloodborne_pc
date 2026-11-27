// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: epoch-scoped graphics command deduplication and VK_EXT_multi_draw coalescing.
#pragma once

#include <array>
#include <span>

#include "render/pipeline.h"
#include "shader/backend/bindings.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

/// In-chunk multi-draw header: inline 1-draw storage on draw 1, upgraded to a contiguous array in
/// the same RecordChunk only when a consecutive draw actually merges into it.
struct MultiDrawHeader {
    static constexpr u32 MaxBatchDraws = 64;
    u32 count = 0;
    u32 capacity = 0;
    u32 instance_count = 0;
    u32 first_instance = 0;
    bool is_indexed = false;
    union {
        VkMultiDrawIndexedInfoEXT* indexed_ptr;
        VkMultiDrawInfoEXT* direct_ptr;
    };
    union {
        VkMultiDrawIndexedInfoEXT first_indexed;
        VkMultiDrawInfoEXT first_direct;
    };
};

struct MultiDrawState;

/// Drops the cached set-0 writes (state.v2_set0_count, last count and slot validity). A new
/// pass, command-buffer segment or pipeline layout invalidates the dedup key even when it is
/// the same descriptor set: the command buffer no longer holds those writes.
void ForgetV2Set0(MultiDrawState& state) noexcept;

struct MultiDrawState {
    static constexpr u32 MaxDedupWrites = 64;
    /// The widest v2 push-constant range (PushData, then the mod or bindless block at offset
    /// 128) in dwords. The mask is 64 bits, one bit per dword.
    static constexpr u32 V2PushWords = 64;

    // Pass-scoped graphics pipeline deduplication.
    u64 pipe_pass_epoch = 0;
    const Pipeline* last_pipe = nullptr;

    // Pass-scoped push-constant and set-1 bindless deduplication.
    u64 push_pass_epoch = 0;
    VkPipelineLayout push_layout = VK_NULL_HANDLE;
    VkDescriptorSet last_bindless_set = VK_NULL_HANDLE;
    bool push_has_bindless = false;
    Shader::PushData last_push{};
    Shader::AbiV2::BindlessPushData last_bindless_push{};

    // Pass-scoped set-0 push-descriptor deduplication.
    struct Set0Slot {
        u32 dst_binding = 0;
        u32 dst_array_element = 0;
        vk::DescriptorType type{};
        bool is_buffer = false;
        VkBuffer buffer = VK_NULL_HANDLE;
        vk::DeviceSize offset = 0;
        vk::DeviceSize range = 0;
        VkSampler sampler = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        vk::ImageLayout image_layout = vk::ImageLayout::eUndefined;
    };
    u64 set0_pass_epoch = 0;
    VkPipelineLayout set0_layout = VK_NULL_HANDLE;
    u32 set0_count = 0;
    std::array<Set0Slot, MaxDedupWrites> set0_slots{};

    // BB_V2_PUSH_DEDUP: what the command buffer already holds for the current v2 pipeline
    // layout. The pass and command-buffer epochs make a new pass/segment start from scratch;
    // the exact layout handle keeps a skip from crossing a pipeline layout the descriptors (and
    // push constants) were not recorded for.
    struct V2Slot {
        Set0Slot slot;
        bool valid = false;
    };
    u64 v2_push_cb_epoch = 0;
    u64 v2_push_pass_epoch = 0;
    VkPipelineLayout v2_push_layout = VK_NULL_HANDLE;
    std::array<u32, V2PushWords> v2_push_words{};
    u64 v2_push_mask = 0;
    u32 v2_set0_count = 0;
    std::array<V2Slot, MaxDedupWrites> v2_set0_slots{};
    /// The last draw's write list in order: a run of draws with identical set-0 writes is skipped
    /// with one comparison per write, before the per-key memo lookup.
    u32 v2_set0_last_count = 0;
    std::array<Set0Slot, MaxDedupWrites> v2_set0_last{};
    VkDescriptorSet v2_bound_set1 = VK_NULL_HANDLE;
    VkDescriptorSet v2_bound_set2 = VK_NULL_HANDLE;

    // Command-buffer-scoped vertex input and vertex/index buffer deduplication.
    u64 vi_cb_epoch = 0;
    u32 vi_num_bindings = 0;
    u32 vi_num_attrs = 0;
    std::array<vk::VertexInputBindingDescription2EXT, MaxVertexBufferCount> vi_bindings{};
    std::array<vk::VertexInputAttributeDescription2EXT, MaxVertexBufferCount> vi_attrs{};

    u64 vb_cb_epoch = 0;
    u32 vb_count = 0;
    bool vb_dynamic = false;
    std::array<vk::Buffer, MaxVertexBufferCount> vb_buffers{};
    std::array<vk::DeviceSize, MaxVertexBufferCount> vb_offsets{};
    std::array<vk::DeviceSize, MaxVertexBufferCount> vb_sizes{};
    std::array<vk::DeviceSize, MaxVertexBufferCount> vb_strides{};

    u64 ib_cb_epoch = 0;
    VkBuffer ib_handle = VK_NULL_HANDLE;
    u64 ib_offset = 0;
    vk::IndexType ib_type = vk::IndexType::eUint16;

    // Active in-chunk multi-draw batch.
    MultiDrawHeader* batch = nullptr;
    u64 batch_chunk_epoch = 0;
    const void* batch_last_cmd = nullptr;

    /// BB_V2_TABLE_DRAW_ID: the first row of the open series (a table pipeline with draw-id).
    /// The row itself is pushed when the series starts; the push is not memoized because any
    /// other draw's offset-0 push overwrites the same command-buffer state.
    u32 series_base_row = 0;
};

[[nodiscard]] bool CmdDedupEnabled() noexcept;
[[nodiscard]] bool IndexRebaseEnabled() noexcept;

/// Handles graphics push-constants, set-1 bindless bind, and set-0 push-descriptor deduplication.
/// Returns true when push-constants + set 1 were handled; `skip_set0_writes` tells the caller
/// whether set-0 `writes` matched the currently bound set-0 descriptors and can be skipped.
bool MultiDrawRecordResources(Scheduler& scheduler, const Pipeline& pipeline,
                              bool uses_push_descriptors,
                              Pipeline::DescriptorWrites& writes,
                              const Shader::PushData& push, u32 table_row,
                              const Shader::AbiV2::ModPushData* mod_push_ptr,
                              const Shader::AbiV2::BindlessPushData* bindless_push_ptr,
                              bool& skip_set0_writes);

/// Emits `setVertexInputEXT` and `bindVertexBuffers` / `bindVertexBuffers2`, skipping redundant
/// commands within the same command buffer epoch. Returns true when handled.
bool MultiDrawEmitVertexBuffers(
    Scheduler& scheduler, bool dynamic_input,
    std::span<const vk::VertexInputBindingDescription2EXT> bindings,
    std::span<const vk::VertexInputAttributeDescription2EXT> attributes,
    std::span<const vk::Buffer> buffers, std::span<const vk::DeviceSize> offsets,
    std::span<const vk::DeviceSize> sizes, std::span<const vk::DeviceSize> strides);

/// Returns true if `(handle, offset, type)` is already bound in this command buffer epoch.
bool MultiDrawSkipIndexBuffer(Scheduler& scheduler, vk::Buffer handle, u64 offset,
                              vk::IndexType type);

/// BB_V2_TABLE_DRAW_ID: makes the command buffer's push block name `table_row` (the first row of
/// a series). A draw path that records its own draw (breadcrumbs, verification, indirect) calls
/// this first; MultiDrawEmitDraw does it for the merged/direct path.
void MultiDrawEnsureTableRow(Scheduler& scheduler, const Pipeline& pipeline, u32 table_row);

/// BB_VERTEX_REBASE: rewrites a draw's vertex bindings to the buffer's start and returns the
/// vertex offset the draws of the series share. Only when every binding names the same buffer,
/// has a stride and an offset that is the same multiple of it, none is per-instance, and the
/// resulting `first_vertex + offset` stays inside int32 (the multi-draw field). Modifies
/// `offsets`/`sizes` in place; returns 0 (and leaves them alone) when the rebase does not apply.
u32 MultiDrawVertexRebase(std::span<vk::Buffer>& buffers, std::span<vk::DeviceSize>& offsets,
                          std::span<vk::DeviceSize>& sizes,
                          std::span<const vk::DeviceSize> strides,
                          std::span<const vk::VertexInputBindingDescription2EXT> bindings,
                          u32 first_vertex);

/// BB_VERTEX_REBASE on (default 1; =0 off).
[[nodiscard]] bool VertexRebaseEnabled() noexcept;

/// Records or coalesces a direct graphics draw, skipping redundant `bindPipeline` within the pass
/// and merging back-to-back draws into `vkCmdDrawMultiIndexedEXT` / `vkCmdDrawMultiEXT`.
void MultiDrawEmitDraw(Scheduler& scheduler, const Instance& instance, const Pipeline* pipe,
                       bool is_indexed, u32 num_indices, u32 num_instances, u32 first_index,
                       u32 first_vertex, u32 first_instance, u32 table_row = ~0u);

} // namespace Vulkan
