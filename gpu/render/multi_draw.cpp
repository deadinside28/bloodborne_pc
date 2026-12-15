// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/multi_draw.h"

#include <algorithm>
#include <cstring>

#include "bbport_toggles.h"
#include "render/bindless.h"
#include "render/scheduler.h"
#include "render/v2_table.h"
#include "shader/abi_v2/mod_params.h"
#include "shim/bb_env.h"
#include "vulkan/instance.h"

namespace Vulkan {

namespace {

void ExecuteMultiDrawHeader(vk::CommandBuffer cmdbuf, const MultiDrawHeader& hdr) {
    if (hdr.count == 1) {
        if (hdr.is_indexed) {
            const auto& d = hdr.first_indexed;
            cmdbuf.drawIndexed(d.indexCount, hdr.instance_count, d.firstIndex, d.vertexOffset,
                               hdr.first_instance);
        } else {
            const auto& d = hdr.first_direct;
            cmdbuf.draw(d.vertexCount, hdr.instance_count, d.firstVertex, hdr.first_instance);
        }
        return;
    }
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    if (hdr.is_indexed) {
        dispatch.vkCmdDrawMultiIndexedEXT(VkCommandBuffer(cmdbuf), hdr.count, hdr.indexed_ptr,
                                          hdr.instance_count, hdr.first_instance,
                                          u32(sizeof(VkMultiDrawIndexedInfoEXT)), nullptr);
    } else {
        dispatch.vkCmdDrawMultiEXT(VkCommandBuffer(cmdbuf), hdr.count, hdr.direct_ptr,
                                   hdr.instance_count, hdr.first_instance,
                                   u32(sizeof(VkMultiDrawInfoEXT)));
    }
}

bool ExtractSet0Slot(const vk::WriteDescriptorSet& w, MultiDrawState::Set0Slot& slot) {
    if (w.descriptorCount != 1 || w.pTexelBufferView != nullptr || w.pNext != nullptr) {
        return false;
    }
    slot.dst_binding = w.dstBinding;
    slot.dst_array_element = w.dstArrayElement;
    slot.type = w.descriptorType;
    if (w.pBufferInfo != nullptr &&
        (w.descriptorType == vk::DescriptorType::eStorageBuffer ||
         w.descriptorType == vk::DescriptorType::eUniformBuffer)) {
        slot.is_buffer = true;
        slot.buffer = VkBuffer(w.pBufferInfo->buffer);
        slot.offset = w.pBufferInfo->offset;
        slot.range = w.pBufferInfo->range;
        slot.sampler = VK_NULL_HANDLE;
        slot.view = VK_NULL_HANDLE;
        slot.image_layout = vk::ImageLayout::eUndefined;
        return true;
    }
    if (w.pImageInfo != nullptr &&
        (w.descriptorType == vk::DescriptorType::eSampledImage ||
         w.descriptorType == vk::DescriptorType::eSampler ||
         w.descriptorType == vk::DescriptorType::eStorageImage ||
         w.descriptorType == vk::DescriptorType::eCombinedImageSampler)) {
        slot.is_buffer = false;
        slot.buffer = VK_NULL_HANDLE;
        slot.offset = 0;
        slot.range = 0;
        slot.sampler = VkSampler(w.pImageInfo->sampler);
        slot.view = VkImageView(w.pImageInfo->imageView);
        slot.image_layout = w.pImageInfo->imageLayout;
        return true;
    }
    return false;
}

bool SameSet0Slot(const MultiDrawState::Set0Slot& a, const MultiDrawState::Set0Slot& b) noexcept {
    if (a.dst_binding != b.dst_binding || a.dst_array_element != b.dst_array_element ||
        a.type != b.type || a.is_buffer != b.is_buffer) {
        return false;
    }
    if (a.is_buffer) {
        return a.buffer == b.buffer && a.offset == b.offset && a.range == b.range;
    }
    return a.sampler == b.sampler && a.view == b.view && a.image_layout == b.image_layout;
}

/// The same binding of the same set layout: the key a pushed slot is looked up by.
bool SameSet0Key(const MultiDrawState::Set0Slot& a, const MultiDrawState::Set0Slot& b) noexcept {
    return a.dst_binding == b.dst_binding && a.dst_array_element == b.dst_array_element &&
           a.type == b.type && a.is_buffer == b.is_buffer;
}

/// BB_V2_PUSH_DEDUP: records only what the command buffer does not already hold for this exact
/// pipeline layout. Push-descriptor updates are cumulative: a skipped write names a binding whose
/// identical content was pushed earlier in this command buffer, and a layout/pass/segment change
/// starts the state empty. This also covers the table row, the mod block and the bindless block,
/// which the generic path leaves on the full-push branch.
void V2RecordPushes(Scheduler& scheduler, const Pipeline& pipeline, bool uses_push_descriptors,
                    Pipeline::DescriptorWrites& writes, const Shader::PushData& push,
                    u32 table_row, const Shader::AbiV2::ModPushData* mod_push_ptr,
                    const Shader::AbiV2::BindlessPushData* bindless_push_ptr) {
    MultiDrawState& state = scheduler.GetMultiDrawState();
    const u64 cb_epoch = scheduler.CommandBufferEpoch();
    const u64 pass_epoch = scheduler.PassEpoch();
    const vk::PipelineLayout layout = pipeline.GetLayout();
    const VkPipelineLayout vk_layout = VkPipelineLayout(layout);
    if (state.v2_push_cb_epoch != cb_epoch || state.v2_push_pass_epoch != pass_epoch ||
        state.v2_push_layout != vk_layout) {
        state.v2_push_cb_epoch = cb_epoch;
        state.v2_push_pass_epoch = pass_epoch;
        state.v2_push_layout = vk_layout;
        state.v2_push_mask = 0;
        state.v2_bound_set1 = VK_NULL_HANDLE;
        state.v2_bound_set2 = VK_NULL_HANDLE;
        ForgetV2Set0(state);
    }

    const bool compute = pipeline.IsCompute();
    const vk::PipelineBindPoint bind_point =
        compute ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const vk::ShaderStageFlags stage_flags =
        compute ? vk::ShaderStageFlags(vk::ShaderStageFlagBits::eCompute) : AllGraphicsStageBits;

    struct Block {
        u32 offset;
        const void* data;
        u32 bytes;
    };
    // One scheduler command for the draw's push constants and set binds, like the generic
    // fallback records: a separate command per block doubled the recorded bytes and the
    // per-draw overhead on the recording thread.
    struct Span {
        u32 offset = 0;
        u32 count = 0;
        std::array<u32, 32> data{};
    };
    struct Batch {
        u32 span_count = 0;
        std::array<Span, 3> spans{};
        vk::DescriptorSet bindless_set{};
        vk::DescriptorSet table_set{};
        bool bind_set1 = false;
        bool bind_set2 = false;
    };
    Batch batch;
    std::array<Block, 3> blocks{};
    u32 block_count = 0;
    if (pipeline.UsesTable()) {
        // The push constant is the row index; the row itself starts with the same PushData.
        // BB_V2_TABLE_DRAW_ID: the push names the first row of a series and the draw path
        // records it (MultiDrawEnsureTableRow), once per series, so a whole run of draws
        // shares one value and one batch.
        if (!pipeline.UsesTableDrawId()) {
            blocks[block_count++] = {0, &table_row, u32(sizeof(table_row))};
        }
    } else {
        blocks[block_count++] = {0, &push, u32(sizeof(push))};
    }
    if (mod_push_ptr != nullptr) {
        blocks[block_count++] = {Shader::AbiV2::ModPushOffset, mod_push_ptr,
                                 u32(sizeof(*mod_push_ptr))};
    }
    if (bindless_push_ptr != nullptr) {
        blocks[block_count++] = {Shader::AbiV2::BindlessPushOffset, bindless_push_ptr,
                                 u32(sizeof(*bindless_push_ptr))};
    }
    u32 skipped_blocks = 0;
    for (u32 b = 0; b < block_count; ++b) {
        const Block& block = blocks[b];
        const u32 base_word = block.offset / sizeof(u32);
        const u32 word_count = block.bytes / sizeof(u32);
        ASSERT(base_word + word_count <= MultiDrawState::V2PushWords);
        const u64 block_mask = ((u64{1} << word_count) - 1) << base_word;
        // Most draws of a pass push the same block: the whole-block compare keeps those at the
        // cost of the memcmp rather than a word scan and a copy.
        if ((state.v2_push_mask & block_mask) == block_mask &&
            std::memcmp(&state.v2_push_words[base_word], block.data, block.bytes) == 0) {
            ++skipped_blocks;
            continue;
        }
        // The blocks are small (128 bytes at most, 32 dwords); the copy also keeps the reads
        // legal whatever the source object's type is.
        std::array<u32, 32> words;
        std::memcpy(words.data(), block.data, block.bytes);
        u32 first = word_count, last = 0;
        for (u32 w = 0; w < word_count; ++w) {
            const u32 index = base_word + w;
            if (((state.v2_push_mask >> index) & 1u) == 0 ||
                state.v2_push_words[index] != words[w]) {
                first = std::min(first, w);
                last = w;
            }
        }
        if (first < word_count) {
            // Push the dirty span, clean words between two dirty ones included: one command
            // instead of one per word, and the driver sees a contiguous range.
            Span& span = batch.spans[batch.span_count++];
            span.offset = block.offset + first * u32(sizeof(u32));
            span.count = last - first + 1;
            std::copy_n(words.begin() + first, span.count, span.data.begin());
        }
        for (u32 w = 0; w < word_count; ++w) {
            state.v2_push_words[base_word + w] = words[w];
        }
        state.v2_push_mask |= block_mask;
    }
    if (block_count != 0 && skipped_blocks == block_count) {
        BbStats::dedup_push.fetch_add(1, std::memory_order_relaxed);
    }

    batch.bindless_set = pipeline.HasBindless() ? Bindless::Set() : vk::DescriptorSet{};
    batch.table_set = pipeline.UsesTable() ? V2Table::Set() : vk::DescriptorSet{};
    batch.bind_set1 =
        batch.bindless_set && state.v2_bound_set1 != VkDescriptorSet(batch.bindless_set);
    batch.bind_set2 = batch.table_set && state.v2_bound_set2 != VkDescriptorSet(batch.table_set);
    if (batch.span_count != 0 || batch.bind_set1 || batch.bind_set2) {
        scheduler.Record([batch, layout, stage_flags, bind_point](vk::CommandBuffer cmdbuf) {
            for (u32 i = 0; i < batch.span_count; ++i) {
                const Span& span = batch.spans[i];
                cmdbuf.pushConstants(layout, stage_flags, span.offset,
                                     span.count * u32(sizeof(u32)), span.data.data());
            }
            if (batch.bind_set1) {
                cmdbuf.bindDescriptorSets(bind_point, layout, Shader::AbiV2::BindlessSet,
                                          batch.bindless_set, {});
            }
            if (batch.bind_set2) {
                cmdbuf.bindDescriptorSets(bind_point, layout, Shader::AbiV2::TableSet,
                                          batch.table_set, {});
            }
        });
        if (batch.bind_set1) {
            state.v2_bound_set1 = VkDescriptorSet(batch.bindless_set);
        }
        if (batch.bind_set2) {
            state.v2_bound_set2 = VkDescriptorSet(batch.table_set);
        }
    }

    if (!uses_push_descriptors || writes.empty()) {
        return;
    }
    if (writes.size() > MultiDrawState::MaxDedupWrites) {
        ForgetV2Set0(state);
        return;
    }
    const size_t write_count = writes.size();
    std::array<MultiDrawState::Set0Slot, MultiDrawState::MaxDedupWrites> current{};
    for (size_t i = 0; i < write_count; ++i) {
        if (!ExtractSet0Slot(writes[i], current[i])) {
            // A kind the tracker cannot describe: the binding it changed has no reliable state.
            ForgetV2Set0(state);
            return;
        }
    }
    // A run of draws with the same ordered write list (the common case for a material pass)
    // needs none of the per-key lookups below.
    if (state.v2_set0_last_count == write_count) {
        bool same = true;
        for (size_t i = 0; i < write_count; ++i) {
            if (!SameSet0Slot(state.v2_set0_last[i], current[i])) {
                same = false;
                break;
            }
        }
        if (same) {
            BbStats::dedup_set0.fetch_add(1, std::memory_order_relaxed);
            writes.clear();
            return;
        }
    }
    size_t kept = 0;
    for (size_t i = 0; i < writes.size(); ++i) {
        MultiDrawState::V2Slot* found = nullptr;
        for (u32 j = 0; j < state.v2_set0_count; ++j) {
            MultiDrawState::V2Slot& slot = state.v2_set0_slots[j];
            if (slot.valid && SameSet0Key(slot.slot, current[i])) {
                found = &slot;
                break;
            }
        }
        if (found != nullptr && SameSet0Slot(found->slot, current[i])) {
            continue; // the command buffer already holds this exact descriptor
        }
        writes[kept++] = writes[i];
        if (found != nullptr) {
            found->slot = current[i];
        } else if (state.v2_set0_count < MultiDrawState::MaxDedupWrites) {
            MultiDrawState::V2Slot& slot = state.v2_set0_slots[state.v2_set0_count++];
            slot.slot = current[i];
            slot.valid = true;
        }
        // The slot table is full: this write is still recorded, only not memoized.
    }
    for (size_t i = 0; i < write_count; ++i) {
        state.v2_set0_last[i] = current[i];
    }
    state.v2_set0_last_count = u32(write_count);
    if (kept == 0) {
        BbStats::dedup_set0.fetch_add(1, std::memory_order_relaxed);
    }
    writes.resize(kept);
}

} // namespace

void ForgetV2Set0(MultiDrawState& state) noexcept {
    state.v2_set0_count = 0;
    state.v2_set0_last_count = 0;
    for (MultiDrawState::V2Slot& slot : state.v2_set0_slots) {
        slot.valid = false;
    }
}

bool CmdDedupEnabled() noexcept {
    static const bool enabled = !bb_env_off("BB_CMD_DEDUP");
    return enabled;
}

bool IndexRebaseEnabled() noexcept {
    static const bool enabled = !bb_env_off("BB_INDEX_REBASE");
    return enabled;
}

bool VertexRebaseEnabled() noexcept {
    static const bool enabled = !bb_env_off("BB_VERTEX_REBASE");
    return enabled;
}

u32 MultiDrawVertexRebase(std::span<vk::Buffer>& buffers, std::span<vk::DeviceSize>& offsets,
                          std::span<vk::DeviceSize>& sizes,
                          std::span<const vk::DeviceSize> strides,
                          std::span<const vk::VertexInputBindingDescription2EXT> bindings,
                          u32 first_vertex) {
    if (!VertexRebaseEnabled() || buffers.empty() || bindings.size() < buffers.size() ||
        offsets.size() != buffers.size() || sizes.size() != buffers.size() ||
        strides.size() != buffers.size()) {
        return 0;
    }
    // One base buffer and one integer step: the draw's streams are the same allocation at
    // consecutive element starts (submeshes of a mesh), so the whole series binds the buffer
    // once at zero and carries the step in each draw's vertexOffset.
    const vk::Buffer base = buffers[0];
    if (base == VK_NULL_HANDLE) {
        return 0;
    }
    u64 step = ~u64{0};
    for (size_t i = 0; i < buffers.size(); ++i) {
        if (buffers[i] != base) {
            return 0;
        }
        // A per-instance stream moves its instance index, which the multi-draw info has no
        // field for.
        if (bindings[i].inputRate != vk::VertexInputRate::eVertex) {
            return 0;
        }
        const u64 stride = strides[i];
        if (stride == 0 || (offsets[i] % stride) != 0) {
            return 0;
        }
        const u64 current = offsets[i] / stride;
        if (step == ~u64{0}) {
            step = current;
        } else if (step != current) {
            return 0;
        }
    }
    // The draw's first vertex and the step share the multi-draw's s32 vertexOffset field.
    if (step > u64{std::numeric_limits<s32>::max()} ||
        u64(first_vertex) + step > u64{std::numeric_limits<s32>::max()}) {
        return 0;
    }
    for (size_t i = 0; i < buffers.size(); ++i) {
        // The bound range must keep reaching everything the stream did: the same end, the size
        // grown by the offset left behind.
        sizes[i] += offsets[i];
        offsets[i] = 0;
    }
    return u32(step);
}

bool MultiDrawRecordResources(Scheduler& scheduler, const Pipeline& pipeline,
                              bool uses_push_descriptors,
                              Pipeline::DescriptorWrites& writes,
                              const Shader::PushData& push, u32 table_row,
                              const Shader::AbiV2::ModPushData* mod_push_ptr,
                              const Shader::AbiV2::BindlessPushData* bindless_push_ptr,
                              bool& skip_set0_writes) {
    skip_set0_writes = false;
    MultiDrawState& state = scheduler.GetMultiDrawState();
    // BB_DRAW_SPLIT=verify compares the record phase's copy of the context with the prepared
    // one; filtering the writes in the caller's vector would read as a record-phase change.
    static const bool draw_split_verify = [] {
        const char* mode = bb_env("BB_DRAW_SPLIT");
        return mode != nullptr && std::strcmp(mode, "verify") == 0;
    }();
    if (pipeline.V2Stages() != 0 && !pipeline.IsCompute() &&
        (BbToggle::V2PushDedup() || pipeline.UsesTableDrawId()) && !draw_split_verify) {
        // The v2 ABI's pushes are known exactly (set 0 under an exact pipeline layout, the
        // push-constant blocks at their ABI offsets). This path also handles table rows and
        // mod blocks, which BB_CMD_DEDUP leaves on the full-push branch. A table series needs
        // it even without BB_V2_PUSH_DEDUP: the set-2 bind and the row must not be recorded
        // between the draws of a run, or nothing can merge.
        // A draw that took the generic path below may have overwritten the same push-constant
        // bytes (graphics range 0..127) or disturbed set 0: its memo must not claim them next
        // time.
        state.push_pass_epoch = 0;
        state.set0_pass_epoch = 0;
        V2RecordPushes(scheduler, pipeline, uses_push_descriptors, writes, push, table_row,
                       mod_push_ptr, bindless_push_ptr);
        return true;
    }
    // The generic path (or a draw that falls back to Pipeline::BindResources' own pushes) may
    // overwrite a push-constant block and bind/push set 0 with another layout. Drop what the v2
    // memo believes about this command buffer; the next v2 draw pushes it again.
    if (state.v2_push_layout != VK_NULL_HANDLE || state.v2_push_mask != 0 ||
        state.v2_set0_count != 0) {
        state.v2_push_layout = VK_NULL_HANDLE;
        state.v2_push_mask = 0;
        state.v2_bound_set1 = VK_NULL_HANDLE;
        state.v2_bound_set2 = VK_NULL_HANDLE;
        ForgetV2Set0(state);
    }
    if (!CmdDedupEnabled()) {
        return false;
    }
    if (pipeline.IsCompute() || pipeline.UsesTable() || mod_push_ptr != nullptr) {
        state.push_pass_epoch = 0;
        state.set0_pass_epoch = 0;
        return false;
    }

    const u64 pass_ep = scheduler.PassEpoch();
    const vk::PipelineLayout layout = pipeline.GetLayout();
    const VkPipelineLayout vk_layout = VkPipelineLayout(layout);
    const vk::DescriptorSet bindless_set =
        pipeline.HasBindless() ? Bindless::Set() : vk::DescriptorSet{};
    const VkDescriptorSet vk_bindless_set = VkDescriptorSet(bindless_set);
    const bool has_bindless_push = (bindless_push_ptr != nullptr);

    struct CombinedPush {
        Shader::PushData base;
        Shader::AbiV2::BindlessPushData bindless;
    };
    static_assert(sizeof(CombinedPush) ==
                  Shader::AbiV2::BindlessPushOffset + sizeof(Shader::AbiV2::BindlessPushData));

    if (state.push_pass_epoch == pass_ep && state.push_layout == vk_layout &&
        state.push_has_bindless == has_bindless_push &&
        state.last_bindless_set == vk_bindless_set) {
        const bool same_base = (std::memcmp(&state.last_push, &push, sizeof(push)) == 0);
        const bool same_bindless =
            !has_bindless_push ||
            (std::memcmp(&state.last_bindless_push, bindless_push_ptr,
                         sizeof(*bindless_push_ptr)) == 0);
        if (same_base && same_bindless) {
            BbStats::dedup_push.fetch_add(1, std::memory_order_relaxed);
        } else if (!same_base && same_bindless) {
            state.last_push = push;
            scheduler.Record([layout, push](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, AllGraphicsStageBits, 0u, sizeof(push), &push);
            });
        } else if (same_base && !same_bindless) {
            const Shader::AbiV2::BindlessPushData bindless = *bindless_push_ptr;
            state.last_bindless_push = bindless;
            scheduler.Record([layout, bindless](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, AllGraphicsStageBits,
                                     Shader::AbiV2::BindlessPushOffset, sizeof(bindless),
                                     &bindless);
            });
        } else {
            state.last_push = push;
            state.last_bindless_push = *bindless_push_ptr;
            const CombinedPush combined{push, *bindless_push_ptr};
            scheduler.Record([layout, combined](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, AllGraphicsStageBits, 0u, sizeof(combined),
                                     &combined);
            });
        }
    } else {
        state.push_pass_epoch = pass_ep;
        state.push_layout = vk_layout;
        state.push_has_bindless = has_bindless_push;
        state.last_bindless_set = vk_bindless_set;
        state.last_push = push;
        if (has_bindless_push) {
            state.last_bindless_push = *bindless_push_ptr;
            const CombinedPush combined{push, *bindless_push_ptr};
            scheduler.Record([layout, combined, bindless_set](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, AllGraphicsStageBits, 0u, sizeof(combined),
                                     &combined);
                if (bindless_set) {
                    cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout,
                                              Shader::AbiV2::BindlessSet, bindless_set, {});
                }
            });
        } else {
            scheduler.Record([layout, push, bindless_set](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, AllGraphicsStageBits, 0u, sizeof(push), &push);
                if (bindless_set) {
                    cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout,
                                              Shader::AbiV2::BindlessSet, bindless_set, {});
                }
            });
        }
    }

    if (!uses_push_descriptors) {
        state.set0_pass_epoch = 0;
        return true;
    }
    if (writes.empty()) {
        if (state.set0_layout != vk_layout) {
            state.set0_pass_epoch = 0;
        }
        skip_set0_writes = true;
        return true;
    }
    static const bool dedup_set0 = bb_env_on("BB_DEDUP_SET0");
    if (!dedup_set0 || writes.size() > MultiDrawState::MaxDedupWrites) {
        state.set0_pass_epoch = 0;
        return true;
    }
    std::array<MultiDrawState::Set0Slot, MultiDrawState::MaxDedupWrites> cur_slots;
    for (size_t i = 0; i < writes.size(); ++i) {
        if (!ExtractSet0Slot(writes[i], cur_slots[i])) {
            state.set0_pass_epoch = 0;
            return true;
        }
    }
    if (state.set0_pass_epoch == pass_ep && state.set0_layout == vk_layout &&
        state.set0_count == writes.size()) {
        bool all_same = true;
        for (size_t i = 0; i < writes.size(); ++i) {
            if (!SameSet0Slot(state.set0_slots[i], cur_slots[i])) {
                all_same = false;
                break;
            }
        }
        if (all_same) {
            BbStats::dedup_set0.fetch_add(1, std::memory_order_relaxed);
            skip_set0_writes = true;
            return true;
        }
    }
    state.set0_pass_epoch = pass_ep;
    state.set0_layout = vk_layout;
    state.set0_count = u32(writes.size());
    for (size_t i = 0; i < writes.size(); ++i) {
        state.set0_slots[i] = cur_slots[i];
    }
    return true;
}

bool MultiDrawEmitVertexBuffers(
    Scheduler& scheduler, bool dynamic_input,
    std::span<const vk::VertexInputBindingDescription2EXT> bindings,
    std::span<const vk::VertexInputAttributeDescription2EXT> attributes,
    std::span<const vk::Buffer> buffers, std::span<const vk::DeviceSize> offsets,
    std::span<const vk::DeviceSize> sizes, std::span<const vk::DeviceSize> strides) {
    if (!CmdDedupEnabled()) {
        return false;
    }
    auto& state = scheduler.GetMultiDrawState();
    const u64 cb_ep = scheduler.CommandBufferEpoch();
    const u32 num_buffers = u32(buffers.size());

    bool need_vi = dynamic_input;
    if (dynamic_input) {
        if (state.vi_cb_epoch == cb_ep && state.vi_num_bindings == bindings.size() &&
            state.vi_num_attrs == attributes.size() &&
            (bindings.empty() ||
             std::memcmp(state.vi_bindings.data(), bindings.data(), bindings.size_bytes()) == 0) &&
            (attributes.empty() ||
             std::memcmp(state.vi_attrs.data(), attributes.data(), attributes.size_bytes()) == 0)) {
            need_vi = false;
            BbStats::dedup_vi.fetch_add(1, std::memory_order_relaxed);
        } else {
            state.vi_cb_epoch = cb_ep;
            state.vi_num_bindings = u32(bindings.size());
            state.vi_num_attrs = u32(attributes.size());
            if (!bindings.empty()) {
                std::memcpy(state.vi_bindings.data(), bindings.data(), bindings.size_bytes());
            }
            if (!attributes.empty()) {
                std::memcpy(state.vi_attrs.data(), attributes.data(), attributes.size_bytes());
            }
        }
    }

    bool need_vb = (num_buffers != 0);
    if (need_vb) {
        const bool same_vb =
            state.vb_cb_epoch == cb_ep && state.vb_dynamic == dynamic_input &&
            state.vb_count == num_buffers &&
            std::memcmp(state.vb_buffers.data(), buffers.data(), buffers.size_bytes()) == 0 &&
            std::memcmp(state.vb_offsets.data(), offsets.data(), offsets.size_bytes()) == 0 &&
            (dynamic_input ||
             (std::memcmp(state.vb_sizes.data(), sizes.data(), sizes.size_bytes()) == 0 &&
              std::memcmp(state.vb_strides.data(), strides.data(), strides.size_bytes()) == 0));
        if (same_vb) {
            need_vb = false;
            BbStats::dedup_vb.fetch_add(1, std::memory_order_relaxed);
        } else {
            state.vb_cb_epoch = cb_ep;
            state.vb_dynamic = dynamic_input;
            state.vb_count = num_buffers;
            std::memcpy(state.vb_buffers.data(), buffers.data(), buffers.size_bytes());
            std::memcpy(state.vb_offsets.data(), offsets.data(), offsets.size_bytes());
            if (!dynamic_input) {
                std::memcpy(state.vb_sizes.data(), sizes.data(), sizes.size_bytes());
                std::memcpy(state.vb_strides.data(), strides.data(), strides.size_bytes());
            }
        }
    }

    if (!need_vi && !need_vb) {
        return true;
    }

    size_t reserve_bytes = 128;
    if (need_vi) {
        reserve_bytes += bindings.size_bytes() + attributes.size_bytes();
    }
    if (need_vb) {
        reserve_bytes += num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize));
    }
    scheduler.ReserveRecordData(reserve_bytes);

    if (need_vi) {
        scheduler.Record([rec_bindings = scheduler.RecordData(bindings),
                          rec_attrs = scheduler.RecordData(attributes)](vk::CommandBuffer cmdbuf) {
            cmdbuf.setVertexInputEXT(rec_bindings, rec_attrs);
        });
    }
    if (!need_vb) {
        return true;
    }
    const auto rec_buffers = scheduler.RecordData(buffers);
    const auto rec_offsets = scheduler.RecordData(offsets);
    if (dynamic_input) {
        scheduler.Record([num_buffers, rec_buffers, rec_offsets](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, num_buffers, rec_buffers.data(), rec_offsets.data());
        });
        return true;
    }
    const auto rec_sizes = scheduler.RecordData(sizes);
    const auto rec_strides = scheduler.RecordData(strides);
    scheduler.Record(
        [num_buffers, rec_buffers, rec_offsets, rec_sizes, rec_strides](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers2(0, num_buffers, rec_buffers.data(), rec_offsets.data(),
                                      rec_sizes.data(), rec_strides.data());
        });
    return true;
}

bool MultiDrawSkipIndexBuffer(Scheduler& scheduler, vk::Buffer handle, u64 offset,
                              vk::IndexType type) {
    if (!CmdDedupEnabled()) {
        return false;
    }
    auto& state = scheduler.GetMultiDrawState();
    const u64 cb_ep = scheduler.CommandBufferEpoch();
    const VkBuffer vk_handle = VkBuffer(handle);
    if (state.ib_cb_epoch == cb_ep && state.ib_handle == vk_handle && state.ib_offset == offset &&
        state.ib_type == type) {
        BbStats::dedup_ib.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    state.ib_cb_epoch = cb_ep;
    state.ib_handle = vk_handle;
    state.ib_offset = offset;
    state.ib_type = type;
    return false;
}

void MultiDrawEnsureTableRow(Scheduler& scheduler, const Pipeline& pipeline, u32 table_row) {
    if (!pipeline.UsesTableDrawId() || table_row == ~u32{0}) {
        return;
    }
    // No memo: push constants are one command-buffer block, and every other draw's offset-0
    // push (another layout, another stage) overwrites these bytes. The merged path names the
    // row once per series, so the push costs one word per batch.
    const VkPipelineLayout layout = VkPipelineLayout(pipeline.GetLayout());
    scheduler.Record([layout, table_row](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, AllGraphicsStageBits, 0u, u32(sizeof(u32)), &table_row);
    });
}

void MultiDrawEmitDraw(Scheduler& scheduler, const Instance& instance, const Pipeline* pipe,
                       bool is_indexed, u32 num_indices, u32 num_instances, u32 first_index,
                       u32 first_vertex, u32 first_instance, u32 table_row) {
    auto& state = scheduler.GetMultiDrawState();
    const u64 pass_ep = scheduler.PassEpoch();
    const bool dedup = CmdDedupEnabled();
    const bool same_pipe = dedup && state.pipe_pass_epoch == pass_ep && state.last_pipe == pipe;
    if (same_pipe) {
        BbStats::dedup_pipe.fetch_add(1, std::memory_order_relaxed);
    } else {
        state.pipe_pass_epoch = pass_ep;
        state.last_pipe = pipe;
    }

    (void)instance;
    const bool series = pipe != nullptr && pipe->UsesTableDrawId() && table_row != ~0u;

    if (series) {
        MultiDrawEnsureTableRow(scheduler, *pipe, table_row);
        state.series_base_row = table_row;
    }

    state.batch = nullptr;
    if (same_pipe) {
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            if (is_indexed) {
                cmdbuf.drawIndexed(num_indices, num_instances, first_index, s32(first_vertex),
                                   first_instance);
            } else {
                cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
            }
        });
    } else {
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe->Handle());
            if (is_indexed) {
                cmdbuf.drawIndexed(num_indices, num_instances, first_index, s32(first_vertex),
                                   first_instance);
            } else {
                cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
            }
        });
    }
}

} // namespace Vulkan
