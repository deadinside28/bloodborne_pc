// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <utility>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "common/assert.h"
#include "common/serdes.h"
#include "games/game_profile.h"
#include "render/bindless.h"
#include "render/gcn_to_vk.h"
#include "render/multi_draw.h"
#include "render/pipeline.h"
#include "render/scheduler.h"
#include "render/shader_stats.h"
#include "shader/abi_v2/bindings.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/info.h"
#include "shader/resource.h"
#include "render/pipeline_cache.h"
#include "render/driver_pcache.h"
#include "render/shader_v2.h"
#include "render/v2_table.h"
#include "render/v2_ready.h"
#include "render/v2_vsharp_bind.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

/// Vulkan stage bits by software stage.
vk::ShaderStageFlagBits StageBit(Shader::SwStage stage) {
    switch (stage) {
    case Shader::SwStage::Fragment:
        return vk::ShaderStageFlagBits::eFragment;
    case Shader::SwStage::TessellationControl:
        return vk::ShaderStageFlagBits::eTessellationControl;
    case Shader::SwStage::TessellationEval:
        return vk::ShaderStageFlagBits::eTessellationEvaluation;
    case Shader::SwStage::Vertex:
        return vk::ShaderStageFlagBits::eVertex;
    case Shader::SwStage::Geometry:
        return vk::ShaderStageFlagBits::eGeometry;
    case Shader::SwStage::Compute:
        return vk::ShaderStageFlagBits::eCompute;
    }
    UNREACHABLE();
}

} // namespace

// Pipeline

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, bool is_compute_)
    : instance{instance_}, scheduler{scheduler_}, profile{profile_}, desc_heap{desc_heap_},
      is_compute{is_compute_} {}

// A deferred compile's worker ends before the pipelines do (PipelineCache::compiler is joined
// first); a compile dropped at exit leaves the pipeline empty.
Pipeline::~Pipeline() {}

void Pipeline::WaitCompiled() const {
    std::unique_lock lock{compile_mutex};
    compile_cv.wait(lock, [this] { return compiled.load(std::memory_order_relaxed); });
}

void Pipeline::MarkCompiled() {
    {
        std::scoped_lock lock{compile_mutex};
        compiled.store(true, std::memory_order_release);
    }
    compile_cv.notify_all();
}

void Pipeline::BuildOrDefer(const Deferral* deferral, std::function<void()> build) {
    if (deferral == nullptr) {
        build();
        return;
    }
    compiled.store(false, std::memory_order_relaxed);
    deferred = true;
    deferral->submit([this, task = std::move(build)] {
        task();
        MarkCompiled();
    });
}

void Pipeline::CreateLayouts(vk::ShaderStageFlags push_stages, const char* kind,
                             const std::string& debug_name) {
    // BB_V2_BINDLESS: a stage's sampled images and samplers are elements of the set-1 arrays
    // (BindlessWanted), so the plan slots of that stage are not declared at all: the binder
    // writes an index into the push block instead of a per-draw descriptor.
    has_bindless = false;
    v2_storage_buffer_stages = 0;
    v2_offsets_exclusive_stages = 0;
    v2_stage_summaries = {};
    for (u32 s = 0; s < Shader::MaxStageTypes; ++s) {
        const auto& stage_descriptors = v2_descriptors[s];
        auto& summary = v2_stage_summaries[s];
        summary.material_flat_mask = 0;
        summary.material_inline_flat_mask = 0;
        summary.material_table_mask = 0;
        summary.material_spans.clear();
        bool material_all_bindless = true;
        bool material_flat_ok = true;
        for (const auto& resource : stage_descriptors) {
            if (resource.kind != ShaderV2::DescriptorKind::SampledImage &&
                resource.kind != ShaderV2::DescriptorKind::Sampler) {
                // The binder's fast paths must bind tables, buffers and GDS without walking the
                // image descriptors again: keep the descriptor order, only the indices.
                summary.non_image_descriptors.push_back(
                    u16(&resource - stage_descriptors.data()));
            }
            if (!resource.bindless) {
                ++summary.non_bindless_count;
            } else {
                summary.stage_has_bindless = true;
            }
            if (resource.kind == ShaderV2::DescriptorKind::SampledImage ||
                resource.kind == ShaderV2::DescriptorKind::Sampler) {
                ++summary.num_img_smp;
                if (!resource.bindless) {
                    material_all_bindless = false;
                }
                // BB_V2_MATERIAL_MEMO: the words this descriptor's sharp is built from. The
                // cache rehashes them per draw instead of resolving the sharp again; a table
                // word also needs its pointer pair in the identity and its range in the digest.
                for (u32 i = 0; i < resource.dwords && i < resource.source.size(); ++i) {
                    const bool from_table = (resource.table_mask & (1u << i)) != 0;
                    if (from_table) {
                        const u32 root = resource.source[i];
                        if (root + 1 >= Shader::NUM_USER_DATA_REGS ||
                            resource.table_offset[i] > 0xFFFF0000u) {
                            material_flat_ok = false;
                            continue;
                        }
                        summary.material_flat_mask |= u16(1u << root) | u16(1u << (root + 1));
                        summary.material_table_mask |= u16(1u << root);
                        // Only the words the descriptor reads: the S#/T# halves are contiguous,
                        // the dynamic per-draw V# pointers between them are not part of a span.
                        summary.material_spans.push_back(
                            {u8(root), 0, 4, resource.table_offset[i]});
                        const u32 end = (resource.table_offset[i] + u32(sizeof(u32)) + 3u) & ~3u;
                        summary.pending_read_bytes[root] =
                            std::max(summary.pending_read_bytes[root], end);
                        summary.pending_read_mask |= (1u << root);
                    } else if (resource.source[i] != ShaderV2::DescriptorBinding::FlatNone) {
                        const u32 root = resource.source[i];
                        if (root >= Shader::NUM_USER_DATA_REGS) {
                            material_flat_ok = false;
                            continue;
                        }
                        summary.material_flat_mask |= u16(1u << root);
                        summary.material_inline_flat_mask |= u16(1u << root);
                    }
                }
                continue;
            }
            if (resource.kind == ShaderV2::DescriptorKind::StorageImage) {
                summary.has_storage_img = true;
                if (resource.table_mask != 0) {
                    for (u32 i = 0; i < resource.dwords && i < resource.source.size(); ++i) {
                        if ((resource.table_mask & (1u << i)) == 0) {
                            continue;
                        }
                        const u32 root = resource.source[i];
                        if (root < summary.pending_read_bytes.size()) {
                            const u32 end = (resource.table_offset[i] + u32(sizeof(u32)) + 3u) & ~3u;
                            summary.pending_read_bytes[root] =
                                std::max(summary.pending_read_bytes[root], end);
                            summary.pending_read_mask |= (1u << root);
                        }
                    }
                }
                continue;
            }
            if (resource.kind == ShaderV2::DescriptorKind::Constants) {
                const u32 root = resource.source[0];
                if (root < summary.root_max_bytes.size()) {
                    const u32 table_size =
                        (resource.immediate[0] + u32(resource.dwords) * sizeof(u32) + 3u) & ~3u;
                    summary.root_max_bytes[root] =
                        std::max(summary.root_max_bytes[root], table_size);
                    summary.pending_read_bytes[root] =
                        std::max(summary.pending_read_bytes[root], table_size);
                    summary.pending_read_mask |= (1u << root);
                }
                continue;
            }
            if (resource.kind != ShaderV2::DescriptorKind::StorageBuffer ||
                resource.table_mask == 0) {
                continue;
            }
            for (u32 i = 0; i < resource.dwords && i < resource.source.size(); ++i) {
                if ((resource.table_mask & (1u << i)) == 0) {
                    continue;
                }
                const u32 root = resource.source[i];
                if (root >= summary.tables.size()) {
                    continue;
                }
                const u32 end = resource.table_offset[i] + u32(sizeof(u32));
                const u32 aligned_end = (end + 3u) & ~3u;
                // No root_max_bytes: this V# table is only read on the CPU (V2BindTables::Resolve
                // and stage A's snapshot), so stage A copies it into the packet blob instead of
                // allocating and flushing a constant-ring slice no GPU descriptor names.
                summary.pending_read_bytes[root] =
                    std::max(summary.pending_read_bytes[root], aligned_end);
                summary.pending_read_mask |= (1u << root);
                u32 slot = 0;
                while (slot < summary.table_count && summary.tables[slot].root != root) {
                    ++slot;
                }
                if (slot == summary.table_count) {
                    summary.tables[summary.table_count++] = {root, end};
                } else {
                    summary.tables[slot].bytes = std::max(summary.tables[slot].bytes, end);
                }
            }
        }
        // Merge the image/sampler words into the contiguous ranges the material key hashes. The
        // sort is by (root, offset): the spans become the key's byte list, so their order must
        // not depend on descriptor order. Overlapping words (an S# read by two descriptors) and
        // adjacent words of one sharp merge; a gap (the game's dynamic V# pointers) stays out.
        std::ranges::sort(summary.material_spans, [](const MaterialTableSpan& a,
                                                   const MaterialTableSpan& b) {
            return a.root != b.root ? a.root < b.root : a.offset < b.offset;
        });
        u32 merged = 0;
        for (const MaterialTableSpan& span : summary.material_spans) {
            if (merged != 0) {
                MaterialTableSpan& last = summary.material_spans[merged - 1];
                const u64 end = std::max<u64>(last.End(), u64(span.offset) + span.size);
                if (last.root == span.root && u32(span.offset) <= last.End() &&
                    end - last.offset <= 0xFFFFu) {
                    last.size = u16(end - last.offset);
                    continue;
                }
            }
            summary.material_spans[merged++] = span;
        }
        summary.material_spans.resize(merged);
        // BB_V2_MATERIAL_MEMO: a bundle is only meaningful when every image and sampler is a
        // set-1 index (so the whole bind is the push block) and no storage image can alias a
        // render target through it. The binder adds the fragment-stage and runtime-mode gates.
        summary.material_eligible =
            material_flat_ok && material_all_bindless && summary.stage_has_bindless &&
            summary.num_img_smp > 0 &&
            summary.num_img_smp <= Shader::AbiV2::BindlessMaxStageImages &&
            !summary.has_storage_img;
        has_bindless |= summary.stage_has_bindless;
        const Shader::Info* st = stages[s];
        if (st != nullptr && (v2_stages & (1u << s)) != 0) {
            if (VsharpBind::StageNeedsStorageBuffers(stage_descriptors, *st,
                                                     ShaderV2::VsharpWritableOn())) {
                v2_storage_buffer_stages |= (1u << s);
            }
        }
    }
    // The old backend indexes PushData::buf_offsets by its own buffer binding, so a nonzero v2
    // offset could land in an old stage's entry: allowed only when every other stage of the draw
    // is v2 too or binds no guest buffer. Computed once per pipeline: the binder asks per V#.
    for (u32 s = 0; s < Shader::MaxStageTypes; ++s) {
        if (stages[s] == nullptr || (v2_stages & (1u << s)) == 0) {
            continue;
        }
        bool exclusive = true;
        for (u32 other = 0; other < Shader::MaxStageTypes && exclusive; ++other) {
            const Shader::Info* info = stages[other];
            if (info == nullptr || other == s || (v2_stages & (1u << other)) != 0) {
                continue;
            }
            exclusive = info->buffers.empty();
        }
        if (exclusive) {
            v2_offsets_exclusive_stages |= (1u << s);
        }
    }
    // BB_V2_BINDLESS image census: which sampled-image classes of the fragment stage stay on
    // their set-0 descriptor (a stage that is not bindless at all contributes its images too).
    bindless_image_miss_mask = 0;
    for (const auto& descriptor : v2_descriptors[u32(Shader::SwStage::Fragment)]) {
        if (descriptor.kind == ShaderV2::DescriptorKind::SampledImage &&
            descriptor.bindless_miss != 0) {
            bindless_image_miss_mask |= u8(1u << (descriptor.bindless_miss - 1));
        }
    }
    // BB_V2_BINDLESS census: the first reason this pipeline's draws stay on per-slot
    // descriptors. The stage decides toggles/allowlist; its plan descriptors then tell the
    // plan reasons (no sampled image, storage image, the 24/8 push-block limits).
    bindless_refusal = ShaderV2::BindlessRefusal::None;
    if (!has_bindless) {
        constexpr u32 fragment_stage = u32(Shader::SwStage::Fragment);
        const Shader::Info* fs = stages[fragment_stage];
        if (fs == nullptr || (v2_stages & (1u << fragment_stage)) == 0) {
            bindless_refusal = ShaderV2::BindlessRefusal::FragmentNotV2;
        } else if (const auto stage_reason = ShaderV2::BindlessRefusalFor(*fs);
                   stage_reason != ShaderV2::BindlessRefusal::None) {
            bindless_refusal = stage_reason;
        } else {
            u32 images = 0;
            u32 samplers = 0;
            bool storage_image = false;
            for (const auto& descriptor : v2_descriptors[fragment_stage]) {
                switch (descriptor.kind) {
                case ShaderV2::DescriptorKind::SampledImage:
                    ++images;
                    break;
                case ShaderV2::DescriptorKind::StorageImage:
                    storage_image = true;
                    break;
                case ShaderV2::DescriptorKind::Sampler:
                    ++samplers;
                    break;
                default:
                    break;
                }
            }
            if (storage_image) {
                bindless_refusal = ShaderV2::BindlessRefusal::StorageImage;
            } else if (images == 0) {
                bindless_refusal = ShaderV2::BindlessRefusal::NoImages;
            } else if (images > Shader::AbiV2::BindlessMaxStageImages) {
                bindless_refusal = ShaderV2::BindlessRefusal::ImageLimit;
            } else if (samplers > Shader::AbiV2::BindlessMaxStageSamplers) {
                bindless_refusal = ShaderV2::BindlessRefusal::SamplerLimit;
            } else {
                // The plan would have been BindlessCompatible; a mixed image type fails the
                // module and leaves no fragment v2 module (FragmentNotV2 above).
                bindless_refusal = ShaderV2::BindlessRefusal::Other;
            }
        }
    }
    if (UsesReady()) {
        ready_layout = V2Ready::PipelineLayout();
        ASSERT(ready_layout);
        return;
    }
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> layout_bindings;
    // A V# stored in a guest constant table is read at run time through the table pointer at
    // Shader::AbiV2::ConstantTableBinding(stage, SGPR) (spirv_resource.cpp ConstantVar;
    // BufferStride uses it for an indexed buffer's stride). The table binder resolves the V#
    // itself, but the module also names that binding, so the layout must declare it. The stage's
    // own range keeps the two user-data records from sharing a binding.
    boost::container::small_vector<std::pair<u32, vk::ShaderStageFlags>, 16> v2_tables;
    u32 next_binding{};
    u32 descriptor_count{};
    for (const Shader::Info* stage : stages) {
        if (stage == nullptr) {
            continue;
        }
        const auto vulkan_stage = StageBit(stage->sw_stage);
        // BB_SHADER_V2=on: the stage's layout is the v2 ABI's: set 0, the Plan resources at
        // their stage range (AbiV2::ResourceBinding) and its user-data record as a storage
        // buffer at a binding above the old backend's range.
        if ((v2_stages & (1u << u32(stage->sw_stage))) != 0) {
            if (!uses_table &&
                (v2_stages & Shader::AbiV2::FlatStageBit(u32(stage->sw_stage))) != 0) {
                layout_bindings.push_back({
                    .binding = ShaderV2::UserDataBinding(u32(stage->sw_stage)),
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .descriptorCount = 1,
                    .stageFlags = vulkan_stage,
                });
                ++descriptor_count;
            }
            // The module's own resources: binding = Plan slot, the type the generator picked.
            for (const auto& descriptor : v2_descriptors[u32(stage->sw_stage)]) {
                if (descriptor.bindless) {
                    continue; // set 1 (Bindless::Layout), indexed from the push block
                }
                // A storage buffer's V# words may be read through a guest constant table; its
                // pointer is a descriptor of its own (16384 + root) and stays in the layout in
                // table mode too, where only the buffer descriptors themselves are dropped.
                if (descriptor.kind == ShaderV2::DescriptorKind::StorageBuffer) {
                    for (u32 i = 0; i < descriptor.dwords && i < descriptor.source.size(); ++i) {
                        if ((descriptor.table_mask & (1u << i)) == 0) {
                            continue;
                        }
                        const u32 table_binding = Shader::AbiV2::ConstantTableBindingForSlot(
                            ShaderV2::StageSlot(u32(stage->sw_stage)), descriptor.source[i]);
                        const auto it = std::find_if(v2_tables.begin(), v2_tables.end(),
                                                     [table_binding](const auto& entry) {
                                                         return entry.first == table_binding;
                                                     });
                        if (it == v2_tables.end()) {
                            v2_tables.emplace_back(table_binding, vulkan_stage);
                        } else {
                            it->second |= vulkan_stage;
                        }
                    }
                }
                if (uses_table &&
                    descriptor.kind == ShaderV2::DescriptorKind::StorageBuffer) {
                    continue; // set 2: the row's {address, size} entries, no descriptor
                }
                layout_bindings.push_back({
                    .binding = descriptor.binding,
                    .descriptorType =
                        descriptor.kind == ShaderV2::DescriptorKind::Sampler
                            ? vk::DescriptorType::eSampler
                            : descriptor.kind == ShaderV2::DescriptorKind::SampledImage
                                  ? vk::DescriptorType::eSampledImage
                                  : descriptor.kind == ShaderV2::DescriptorKind::StorageImage
                                        ? vk::DescriptorType::eStorageImage
                                        : vk::DescriptorType::eStorageBuffer,
                    .descriptorCount = 1,
                    .stageFlags = vulkan_stage,
                });
                ++descriptor_count;
            }
            continue;
        }
        // The vertex stage's descriptors at their fixed base (Shader::Backend::VertexStart).
        const bool vertex = stage->sw_stage == Shader::SwStage::Vertex && !is_compute;
        const u32 before = next_binding;
        if (vertex) {
            next_binding = Shader::Backend::VertexUnifiedBase;
        }
        const auto add = [&](vk::DescriptorType type, u32 count) {
            layout_bindings.push_back({
                .binding = next_binding,
                .descriptorType = type,
                .descriptorCount = count,
                .stageFlags = vulkan_stage,
            });
            next_binding += count;
            descriptor_count += count;
        };
        for (size_t i = 0; i < stage->buffers.size(); ++i) {
            add(vk::DescriptorType::eStorageBuffer, 1);
        }
        for (const auto& image : stage->images) {
            add(image.is_written ? vk::DescriptorType::eStorageImage
                                 : vk::DescriptorType::eSampledImage,
                image.NumBindings(*stage));
        }
        for (size_t i = 0; i < stage->samplers.size(); ++i) {
            add(vk::DescriptorType::eSampler, 1);
        }
        if (vertex) {
            next_binding = before;
        }
    }
    for (const auto& [table_binding, table_stages] : v2_tables) {
        layout_bindings.push_back({
            .binding = table_binding,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = table_stages,
        });
        ++descriptor_count;
    }
    uses_push_descriptors = descriptor_count < instance.MaxPushDescriptors();
    if (v2_stages != 0 && !uses_push_descriptors) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
            std::printf("V2 pipeline layout: %s %u descriptors, max push %u: descriptor set, not "
                        "push descriptors\n",
                        kind, descriptor_count, instance.MaxPushDescriptors());
        }
    }
    const auto device = instance.GetDevice();
    auto [layout_result, layout] = device.createDescriptorSetLayoutUnique({
        .flags = uses_push_descriptors ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                                       : vk::DescriptorSetLayoutCreateFlagBits{},
        .bindingCount = static_cast<u32>(layout_bindings.size()),
        .pBindings = layout_bindings.data(),
    });
    ASSERT_MSG(layout_result == vk::Result::eSuccess,
               "Failed to create {} descriptor set layout: {}", kind,
               vk::to_string(layout_result));
    desc_layout = std::move(layout);

    // The mod block follows the 128-byte PushData; a device below the 208 bytes cannot bind the
    // pipeline, and the selection refuses the injection before it gets here.
    const bool mod_push = (v2_stages & Shader::AbiV2::ModPushStageBit) != 0;
    ASSERT_MSG(!(mod_push && has_bindless),
               "{}: the mod injection and bindless both write push offset {}", kind,
               Shader::AbiV2::BindlessPushOffset);
    ASSERT_MSG(!mod_push || instance.MaxPushConstants() >=
                                Shader::AbiV2::ModPushOffset + Shader::AbiV2::ModPushSize,
               "{}: mod push block needs {} bytes, the device has {}", kind,
               Shader::AbiV2::ModPushOffset + Shader::AbiV2::ModPushSize,
               instance.MaxPushConstants());
    const u32 bindless_push_size = Shader::AbiV2::BindlessPushOffset +
                                   u32(sizeof(Shader::AbiV2::BindlessPushData));
    ASSERT_MSG(!has_bindless || instance.MaxPushConstants() >= bindless_push_size,
               "{}: bindless push block needs {} bytes, the device has {}", kind,
               bindless_push_size, instance.MaxPushConstants());
    // One range per pipeline layout: Vulkan forbids two push-constant ranges from naming the same
    // stage, and the graphics layout covers every graphics stage. A mod's vertex block extends
    // the one range; the other stages simply never read past their own members.
    const vk::PushConstantRange push_constants[1]{
        {
            .stageFlags = push_stages,
            .offset = 0,
            .size = uses_table ? (has_bindless ? bindless_push_size
                                              : u32(sizeof(u32)))
                    : has_bindless ? bindless_push_size
                    : mod_push     ? Shader::AbiV2::ModPushOffset + Shader::AbiV2::ModPushSize
                                   : u32(sizeof(Shader::PushData)),
        },
    };
    const vk::DescriptorSetLayout set = *desc_layout;
    // Set 1 is the global sampled-image and sampler arrays: one layout object, one persistent
    // descriptor set the binder binds with the per-draw indices. Set 2 is the per-draw table;
    // when the pipeline has no set 1, an empty layout keeps the table at index 2.
    const vk::DescriptorSetLayout bindless_layout =
        has_bindless ? Bindless::Layout() : vk::DescriptorSetLayout{};
    if (uses_table && !has_bindless) {
        auto [gap_result, gap] = device.createDescriptorSetLayoutUnique({});
        ASSERT_MSG(gap_result == vk::Result::eSuccess,
                   "{}: empty descriptor set layout: {}", kind, vk::to_string(gap_result));
        table_gap_layout = std::move(gap);
    }
    const vk::DescriptorSetLayout set_layouts[3]{
        set, has_bindless ? bindless_layout : table_gap_layout ? *table_gap_layout
                                                                  : vk::DescriptorSetLayout{},
        uses_table ? V2Table::Layout() : vk::DescriptorSetLayout{}};
    auto [pipeline_result, created_layout] = device.createPipelineLayoutUnique({
        .setLayoutCount = uses_table ? 3U : has_bindless ? 2U : 1U,
        .pSetLayouts = set_layouts,
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = push_constants,
    });
    ASSERT_MSG(pipeline_result == vk::Result::eSuccess,
               "Failed to create {} pipeline layout: {}", kind,
               vk::to_string(pipeline_result));
    pipeline_layout = std::move(created_layout);
    SetObjectName(device, *pipeline_layout, "{} PipelineLayout {}", kind, debug_name);
}

void Pipeline::BindResources(DescriptorWrites& writes, const Shader::PushData& push,
                             std::span<const vk::DescriptorImageInfo> image_spans,
                             std::span<const vk::DescriptorBufferInfo> buffer_spans,
                             std::span<const vk::DescriptorBufferInfo> table_spans,
                             const Shader::AbiV2::ModPushData* mod_push_ptr,
                             const Shader::AbiV2::BindlessPushData* bindless_push_ptr,
                             u32 table_row) const {
    const vk::PipelineBindPoint bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const vk::ShaderStageFlags stage_flags =
        IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    bool skip_set0_writes = false;
    if (!MultiDrawRecordResources(scheduler, *this, uses_push_descriptors, writes, push, table_row,
                                  mod_push_ptr, bindless_push_ptr, skip_set0_writes)) {
        const bool push_mod = mod_push_ptr != nullptr;
        const bool push_bindless = bindless_push_ptr != nullptr;
        const vk::DescriptorSet bindless_set =
            has_bindless ? Bindless::Set() : vk::DescriptorSet{};
        const vk::DescriptorSet table_set = uses_table ? V2Table::Set() : vk::DescriptorSet{};
        // BB_V2_TABLE_DRAW_ID: the row is the series' base and comes from
        // MultiDrawEnsureTableRow, once per run; a per-draw push would break the run.
        const bool push_table = uses_table && !table_draw_id;
        if (!push_table && !push_mod && !table_set) {
            if (push_bindless) {
                struct CombinedPush {
                    Shader::PushData base;
                    Shader::AbiV2::BindlessPushData bindless;
                };
                static_assert(sizeof(CombinedPush) ==
                              Shader::AbiV2::BindlessPushOffset +
                                  sizeof(Shader::AbiV2::BindlessPushData));
                const CombinedPush combined{push, *bindless_push_ptr};
                scheduler.Record([layout, stage_flags, combined, bindless_set,
                                  bind_point](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(combined), &combined);
                    if (bindless_set) {
                        cmdbuf.bindDescriptorSets(bind_point, layout, Shader::AbiV2::BindlessSet,
                                                  bindless_set, {});
                    }
                });
            } else {
                scheduler.Record([layout, stage_flags, push, bindless_set,
                                  bind_point](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push), &push);
                    if (bindless_set) {
                        cmdbuf.bindDescriptorSets(bind_point, layout, Shader::AbiV2::BindlessSet,
                                                  bindless_set, {});
                    }
                });
            }
        } else {
            const Shader::AbiV2::ModPushData mod =
                mod_push_ptr != nullptr ? *mod_push_ptr : Shader::AbiV2::ModPushData{};
            const Shader::AbiV2::BindlessPushData bindless =
                bindless_push_ptr != nullptr ? *bindless_push_ptr
                                             : Shader::AbiV2::BindlessPushData{};
            const bool push_base = !uses_table;
            scheduler.Record([layout, stage_flags, push, mod, push_mod, bindless, push_bindless,
                              bindless_set, table_set, push_table, push_base, table_row,
                              bind_point](vk::CommandBuffer cmdbuf) {
                if (push_table) {
                    // The row index is the only draw state in the push block; the module reads the
                    // rest from the row.
                    cmdbuf.pushConstants(layout, stage_flags, 0u, u32(sizeof(u32)), &table_row);
                } else if (push_base) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push), &push);
                }
                if (push_mod) {
                    cmdbuf.pushConstants(layout, stage_flags, Shader::AbiV2::ModPushOffset,
                                         sizeof(mod), &mod);
                }
                if (push_bindless) {
                    cmdbuf.pushConstants(layout, stage_flags, Shader::AbiV2::BindlessPushOffset,
                                         sizeof(bindless), &bindless);
                }
                if (bindless_set) {
                    cmdbuf.bindDescriptorSets(bind_point, layout, Shader::AbiV2::BindlessSet,
                                              bindless_set, {});
                }
                if (table_set) {
                    cmdbuf.bindDescriptorSets(bind_point, layout, Shader::AbiV2::TableSet,
                                              table_set, {});
                }
            });
        }
    }
    if (writes.empty() || skip_set0_writes) {
        return;
    }
    if (!uses_push_descriptors) {
        // Descriptor set updates are device calls: they stay on this thread.
        const auto desc_set = desc_heap.Commit(*desc_layout);
        for (auto& write : writes) {
            write.dstSet = desc_set;
        }
        instance.GetDevice().updateDescriptorSets(writes, {});
        scheduler.Record([bind_point, layout, desc_set](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindDescriptorSets(bind_point, layout, 0, desc_set, {});
        });
        return;
    }
    if (!scheduler.IsRecordingDeferred()) {
        scheduler.Record([&](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
        return;
    }
    // Deferred recording: the writes and the infos they point to are copied into the recording
    // chunk with the pointers aimed at the copies. When every write points into the caller's
    // info arrays (draws and dispatches), each array is copied once and the pointers rebased
    // (a copy per descriptor cost the recording thread ~3% of its time).
    const auto within = [](const auto* p, u32 count, const auto& array) {
        return p >= array.data() && p + count <= array.data() + array.size();
    };
    // A v2 draw's table descriptors point into their own array; a write belongs to exactly one
    // info array, so the rebase picks the array it was found in.
    const bool bulk =
        (!image_spans.empty() || !buffer_spans.empty() || !table_spans.empty()) &&
        std::ranges::all_of(writes, [&](const vk::WriteDescriptorSet& write) {
            return !write.pTexelBufferView &&
                   (!write.pImageInfo ||
                    within(write.pImageInfo, write.descriptorCount, image_spans)) &&
                   (!write.pBufferInfo ||
                    within(write.pBufferInfo, write.descriptorCount, buffer_spans) ||
                    within(write.pBufferInfo, write.descriptorCount, table_spans));
        });
    std::span<const vk::WriteDescriptorSet> recorded;
    if (bulk) {
        scheduler.ReserveRecordData(writes.size() * sizeof(vk::WriteDescriptorSet) +
                                    image_spans.size_bytes() + buffer_spans.size_bytes() +
                                    table_spans.size_bytes() + 256);
        recorded = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{writes});
        const auto images = scheduler.RecordData(image_spans);
        const auto buffers = scheduler.RecordData(buffer_spans);
        const auto tables = scheduler.RecordData(table_spans);
        for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(recorded.data()),
                                     recorded.size()}) {
            if (write.pImageInfo) {
                write.pImageInfo = images.data() + (write.pImageInfo - image_spans.data());
            }
            if (write.pBufferInfo) {
                write.pBufferInfo =
                    within(write.pBufferInfo, write.descriptorCount, buffer_spans)
                        ? buffers.data() + (write.pBufferInfo - buffer_spans.data())
                        : tables.data() + (write.pBufferInfo - table_spans.data());
            }
        }
    } else {
        size_t bytes = writes.size() * sizeof(vk::WriteDescriptorSet) + 64;
        for (const auto& write : writes) {
            bytes += write.descriptorCount *
                         (sizeof(vk::DescriptorBufferInfo) + sizeof(vk::DescriptorImageInfo) +
                          sizeof(vk::BufferView)) +
                     32;
        }
        scheduler.ReserveRecordData(bytes);
        recorded = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{writes});
        for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(recorded.data()),
                                     recorded.size()}) {
            if (write.pBufferInfo) {
                write.pBufferInfo =
                    scheduler.RecordData(std::span{write.pBufferInfo, write.descriptorCount}).data();
            }
            if (write.pImageInfo) {
                write.pImageInfo =
                    scheduler.RecordData(std::span{write.pImageInfo, write.descriptorCount}).data();
            }
            if (write.pTexelBufferView) {
                write.pTexelBufferView =
                    scheduler.RecordData(std::span{write.pTexelBufferView, write.descriptorCount})
                        .data();
            }
        }
    }
    scheduler.Record([bind_point, layout, recorded](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, recorded);
    });
}

std::string Pipeline::GetDebugString() const {
    std::string names;
    for (const Shader::Info* stage : stages) {
        if (stage != nullptr) {
            const auto name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            names = names.empty() ? name : fmt::format("{},{}", names, name);
        }
    }
    return names;
}

} // namespace Vulkan
