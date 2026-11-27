// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_ready.h"
#include <algorithm>
#include <cstring>
#include "render/bindless.h"
#include "render/multi_draw.h"
#include "render/pipeline.h"
#include "render/scheduler.h"
#include "shader/abi_v2/bindless.h"
#include "shader/abi_v2/ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"

namespace Vulkan::V2Ready {
void RecordCompactPushes(Scheduler& scheduler, const Shader::AbiV2::ReadyCompactPassPush& pass,
                         u32 draw_id) {
    auto& state = scheduler.GetMultiDrawState();
    const auto layout = PipelineLayout();
    if (state.v2_push_cb_epoch != scheduler.CommandBufferEpoch() ||
        state.v2_push_pass_epoch != scheduler.PassEpoch() ||
        state.v2_push_layout != VkPipelineLayout(layout)) {
        state.v2_push_cb_epoch = scheduler.CommandBufferEpoch();
        state.v2_push_pass_epoch = scheduler.PassEpoch();
        state.v2_push_layout = VkPipelineLayout(layout);
        state.v2_push_mask = 0;
        state.v2_bound_set2 = VK_NULL_HANDLE;
        state.v2_bound_set1 = VK_NULL_HANDLE;
        ForgetV2Set0(state);
    }
    state.push_pass_epoch = state.set0_pass_epoch = 0;
    constexpr u32 kPassWords = sizeof(Shader::AbiV2::ReadyCompactPassPush) / sizeof(u32);
    static_assert(kPassWords == 12);
    static_assert(std::size(state.v2_push_words) >= 13, "the compact block needs words 0..12");
    std::array<u32, kPassWords> words{};
    std::memcpy(words.data(), &pass, sizeof(pass));
    const u64 pass_mask = (u64{1} << kPassWords) - 1;
    const bool pass_changed =
        (state.v2_push_mask & pass_mask) != pass_mask ||
        std::memcmp(state.v2_push_words.data(), words.data(), sizeof(pass)) != 0;
    const bool draw_changed =
        (state.v2_push_mask & (u64{1} << kPassWords)) == 0 ||
        state.v2_push_words[kPassWords] != draw_id;
    if (pass_changed) {
        std::copy_n(words.data(), kPassWords, state.v2_push_words.data());
        state.v2_push_mask |= pass_mask;
    }
    if (draw_changed) {
        state.v2_push_words[kPassWords] = draw_id;
        state.v2_push_mask |= u64{1} << kPassWords;
    }
    const auto set1 = Bindless::Available() ? Bindless::Set() : vk::DescriptorSet{};
    const auto set2 = Set();
    const bool bind_set1 = static_cast<bool>(set1) && state.v2_bound_set1 != VkDescriptorSet(set1);
    const bool bind_set2 = static_cast<bool>(set2) && state.v2_bound_set2 != VkDescriptorSet(set2);
    if (bind_set1) {
        state.v2_bound_set1 = VkDescriptorSet(set1);
    }
    if (bind_set2) {
        state.v2_bound_set2 = VkDescriptorSet(set2);
    }
    if (!pass_changed && !draw_changed && !bind_set1 && !bind_set2) {
        return;
    }
    const u32 pass_draw_id = draw_id;
    scheduler.Record([pass_changed, draw_changed, bind_set1, bind_set2, layout, set1, set2,
                      words, pass_draw_id](vk::CommandBuffer cmd) {
        if (bind_set1) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout,
                                   Shader::AbiV2::BindlessSet, set1, {});
        }
        if (bind_set2) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, Shader::AbiV2::ReadySet,
                                   set2, {});
        }
        if (pass_changed) {
            cmd.pushConstants(layout, AllGraphicsStageBits, 0,
                              sizeof(Shader::AbiV2::ReadyCompactPassPush), words.data());
        }
        if (draw_changed) {
            cmd.pushConstants(layout, AllGraphicsStageBits,
                              Shader::AbiV2::ReadyCompactDrawIdOffset, sizeof(u32),
                              &pass_draw_id);
        }
    });
}

void RecordPushes(Scheduler& scheduler, const Shader::AbiV2::ReadyPushData& push) {
    auto& state = scheduler.GetMultiDrawState();
    const auto layout = PipelineLayout();
    if (state.v2_push_cb_epoch != scheduler.CommandBufferEpoch() ||
        state.v2_push_pass_epoch != scheduler.PassEpoch() || state.v2_push_layout != VkPipelineLayout(layout)) {
        state.v2_push_cb_epoch = scheduler.CommandBufferEpoch();
        state.v2_push_pass_epoch = scheduler.PassEpoch();
        state.v2_push_layout = VkPipelineLayout(layout);
        state.v2_push_mask = 0;
        state.v2_bound_set2 = VK_NULL_HANDLE;
        state.v2_bound_set1 = VK_NULL_HANDLE;
        ForgetV2Set0(state);
    }
    state.push_pass_epoch = state.set0_pass_epoch = 0;
    struct Batch {
        std::array<u32, sizeof(Shader::AbiV2::ReadyPushData) / 4> words;
        u32 changed = 0;
        bool bind_set1 = false;
        bool bind_set2 = false;
    } batch;
    static_assert(sizeof(push) == sizeof(batch.words));
    std::memcpy(batch.words.data(), &push, sizeof(push));
    // BB_V2_READY_TSHARP_INDEX: the flag-off range stops at the base block, exactly as before.
    // BB_V2_READY_FLAT_ROOTS adds members 28..29 on top of the index block, and those two words
    // change on every draw while the index block does not: its own block keeps the 28-word push
    // out of the per-draw command.
    const u32 index_end = IndexUsable() ? Shader::AbiV2::ReadyIndexPushBytes / 4
                                        : Shader::AbiV2::ReadyBasePushBytes / 4;
    const std::array<u32, 5> ends{
        0, 16, 32, FlatRootsUsable() ? Shader::AbiV2::ReadyIndexPushBytes / 4 : index_end,
        FlatRootsUsable() ? Shader::AbiV2::ReadyFlatPushBytes / 4 : index_end};
    const u32 block_count = FlatRootsUsable() ? 4u : 3u;
    for (u32 block = 0; block < block_count; ++block) {
        const u32 first = ends[block], count = ends[block + 1] - first;
        const u64 mask = ((u64{1} << count) - 1) << first;
        if ((state.v2_push_mask & mask) != mask ||
            std::memcmp(state.v2_push_words.data() + first, batch.words.data() + first, count * 4) != 0) {
            batch.changed |= 1u << block;
            std::copy_n(batch.words.data() + first, count, state.v2_push_words.data() + first);
            state.v2_push_mask |= mask;
        }
    }
    const auto set1 = Bindless::Available() ? Bindless::Set() : vk::DescriptorSet{};
    const auto set2 = Set();
    batch.bind_set1 = static_cast<bool>(set1) && state.v2_bound_set1 != VkDescriptorSet(set1);
    batch.bind_set2 = static_cast<bool>(set2) && state.v2_bound_set2 != VkDescriptorSet(set2);
    if (batch.bind_set1) {
        state.v2_bound_set1 = VkDescriptorSet(set1);
    }
    if (batch.bind_set2) {
        state.v2_bound_set2 = VkDescriptorSet(set2);
    }
    if (batch.changed || batch.bind_set1 || batch.bind_set2)
        scheduler.Record([batch, layout, set1, set2, ends, block_count](vk::CommandBuffer cmd) {
        if (batch.bind_set1) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout,
                                   Shader::AbiV2::BindlessSet, set1, {});
        }
        if (batch.bind_set2) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 2, set2, {});
        }
        for (u32 block = 0; block < block_count; ++block) if (batch.changed & (1u << block)) {
            cmd.pushConstants(layout, AllGraphicsStageBits, ends[block] * 4,
                              (ends[block + 1] - ends[block]) * 4, batch.words.data() + ends[block]);
        }
    });
}
}
