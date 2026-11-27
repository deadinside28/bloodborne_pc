// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_ready_gpu_prep.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "bbgpu/shaders/ready_flat_prep_comp.h"
#include "buffers/buffer.h"
#include "resources/ready_bindless_index.h"
#include "common/assert.h"
#include "render/pipeline.h"
#include "render/multi_draw.h"
#include "render/rasterizer.h"
#include "render/scheduler.h"
#include "render/shader_v2.h"
#include "render/v2_ready.h"
#include "render/v2_ready_ce_ring.h"
#include "render/v2_ready_flat.h"
#include "render/vk_gpu_profiler.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "shim/bb_env.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan::V2Ready {
namespace {

using Shader::AbiV2::ReadyAuxSlotDomain;
using Shader::AbiV2::ReadyAuxSlotGeometry;
using Shader::AbiV2::ReadyAuxSlotHull;
using Shader::AbiV2::ReadyFlatArgs;
using Shader::AbiV2::ReadyGpuDrawRow;
using Shader::AbiV2::ReadyGpuMultiDrawRow;
using Shader::AbiV2::ReadyGpuPrepDispatchPush;
using Shader::AbiV2::ReadyGpuPrepInput;
using Shader::AbiV2::ReadyGpuPrepPlan;
using Shader::AbiV2::ReadyGpuPrepPlanStride;
using Shader::AbiV2::ReadyGpuPrepResolve;
using Shader::AbiV2::ReadyGpuPrepStage;
using Shader::AbiV2::ReadyMultiStageFlatArgs;
using Shader::AbiV2::ReadyGpuRowBytes;

/// BB_GPU_PROFILE_PREP: the prep dispatch and both of its barriers take a timestamp of their
/// own, so a profile run charges their GPU time to this label instead of to the game's previous
/// dispatch or the next pass.
// The profiler's own reserved ranges end at 0x5B336 (the scheduler's submission gaps
// 0x5B317..0x5B336): a key there would be renamed by the first mark and counted as a gap.
constexpr u64 PrepProfileKey = 0x5B340ull;
constexpr u64 PrepBatchProfileKey = 0x5B341ull;

bool PrepProfileWanted() {
    static const bool on = bb_env_on("BB_GPU_PROFILE_PREP") != 0;
    return on;
}

/// The graphics stages a row consumer mask names. The barrier after the prep dispatch must make
/// the row writes visible to exactly these; a mask without a known stage keeps the broad
/// all-graphics fallback.
vk::PipelineStageFlags2 RowConsumerStages(u32 stage_mask) {
    using Shader::SwStage;
    vk::PipelineStageFlags2 stages{};
    if (stage_mask & (1u << u32(SwStage::Fragment))) {
        stages |= vk::PipelineStageFlagBits2::eFragmentShader;
    }
    if (stage_mask & (1u << u32(SwStage::TessellationControl))) {
        stages |= vk::PipelineStageFlagBits2::eTessellationControlShader;
    }
    if (stage_mask & (1u << u32(SwStage::TessellationEval))) {
        stages |= vk::PipelineStageFlagBits2::eTessellationEvaluationShader;
    }
    if (stage_mask & (1u << u32(SwStage::Vertex))) {
        stages |= vk::PipelineStageFlagBits2::eVertexShader;
    }
    if (stage_mask & (1u << u32(SwStage::Geometry))) {
        stages |= vk::PipelineStageFlagBits2::eGeometryShader;
    }
    if (!stages) {
        // No known consumer bit: keep the broad dependency rather than a stage set that might
        // miss a reader.
        stages = vk::PipelineStageFlagBits2::eAllGraphics;
    }
    return stages;
}

constexpr u32 PlanCount = GpuPrepPlanCapacity;
constexpr u32 InputCount = GpuPrepInputCapacity;
constexpr u32 DeviceRowsSingle = GpuPrepDeviceSingleCapacity;
constexpr u32 DeviceRowsMulti = GpuPrepDeviceMultiCapacity;
constexpr u32 HostRowsSingle = GpuPrepHostSingleCapacity;
constexpr u32 HostRowsMulti = GpuPrepHostMultiCapacity;
static_assert(u64(DeviceRowsSingle) * ReadyGpuRowBytes(false, true) +
                  u64(DeviceRowsMulti) * ReadyGpuRowBytes(true, true) <=
              (64ull << 20));

/// One front-to-back ring: a slot is only reused when the submission that read it finished. The
/// wait is per slot and never flushes: a host row may be reserved inside an open render pass,
/// where no submission can be recorded.
struct Ring {
    std::unique_ptr<VideoCore::Buffer> buffer;
    u32 count = 0;
    u32 bytes = 0;
    u32 cursor = 0;
    std::vector<u64> ticks;
    std::mutex mutex;

    bool Valid() const noexcept { return buffer != nullptr && buffer->Valid(); }
    u64 BaseBda() const noexcept { return buffer->BufferDeviceAddress(); }
};

struct Me {
    const Instance* instance = nullptr;
    Scheduler* scheduler = nullptr;
    vk::UniqueDescriptorSetLayout empty_layout;
    vk::UniquePipelineLayout compute_layout;
    vk::UniquePipeline pipeline;
    std::unique_ptr<VideoCore::Buffer> plans;
    std::unique_ptr<VideoCore::Buffer> control;
    Ring inputs;
    Ring device_single;
    Ring device_multi;
    Ring host_single;
    Ring host_multi;
    std::mutex plan_mutex;
    std::unordered_map<const Pipeline*, u32> plan_ids;
    u32 plan_count = 0;
    std::atomic<u64> deleted{0};
    std::atomic<u64> published{0};
    std::atomic<u32> gpu_draws{0};
    std::atomic<u32> host_draws{0};
    std::atomic<u32> prepare_failures{0};
    std::atomic<u32> prepare_plan_full{0};
    std::atomic<u32> prepare_input_ring_full{0};
    std::atomic<u32> dispatch_failures{0};
    std::atomic<u32> dispatch_unsafe{0};
    std::atomic<u32> dispatch_row_ring_full{0};
    std::atomic<u32> verify_skipped{0};
};

std::unique_ptr<Me> me;

void MakeRing(Ring& ring, const Instance& instance, u32 count, u32 bytes,
              VideoCore::MemoryType type, std::string_view name) {
    ring.count = count;
    ring.bytes = bytes;
    ring.ticks.assign(count, 0);
    ring.buffer = std::make_unique<VideoCore::Buffer>(instance, 0, u64(count) * bytes, type,
                                                      name);
    if (!ring.Valid()) {
        ring.buffer.reset();
        ring.ticks.clear();
        ring.count = 0;
    }
}

/// O(1) per slot: the previous submission that read it is waited for, and a slot the current
/// tick still reads is refused (a wrap there would overwrite a row an already-recorded dispatch
/// has not executed yet). No flush: host rows are reserved inside open render passes.
bool Alloc(Ring& ring, Scheduler& scheduler, u32& index) {
    if (!ring.Valid() || ring.count == 0) {
        return false;
    }
    std::scoped_lock lock{ring.mutex};
    const u64 current_tick = scheduler.CurrentTick();
    u32 slot = 0;
    u64 wait_tick = 0;
    if (!GpuPrepRingSlotForUnitTest(ring.cursor, ring.count, ring.ticks.data(), current_tick,
                                    slot, wait_tick)) {
        return false;
    }
    if (wait_tick != 0) {
        if (!scheduler.IsFree(wait_tick)) {
            scheduler.Wait(wait_tick);
        }
        if (!scheduler.IsFree(wait_tick)) {
            return false;
        }
    }
    index = slot;
    ring.cursor = (slot + 1u) % ring.count;
    ring.ticks[slot] = current_tick;
    return true;
}

void FillResolve(const ShaderV2::DescriptorBinding& descriptor, ReadyGpuPrepResolve& out) {
    out = {};
    out.dwords = std::min<u32>(descriptor.dwords, Shader::AbiV2::ReadyGpuPrepResolveWords);
    out.table_mask = descriptor.table_mask;
    for (u32 i = 0; i < Shader::AbiV2::ReadyGpuPrepResolveWords; ++i) {
        out.source[i] = descriptor.source[i];
        out.immediate[i] = descriptor.immediate[i];
        out.table_offset[i] = descriptor.table_offset[i];
    }
}

bool BuildPlan(const Pipeline& pipeline, ReadyGpuPrepPlan& plan) {
    plan = {};
    plan.version = Shader::AbiV2::ReadyGpuPrepPlanVersion;
    const bool multistage = pipeline.IsMultiStageReady();
    const bool typed_hw = ShaderV2::ReadyTypedHwWanted() && FlatRootsUsable() && !multistage;
    const bool nested_srt = ShaderV2::ReadyNestedSrtWanted() && FlatRootsUsable();
    plan.flags = (multistage ? Shader::AbiV2::ReadyGpuPrepPlanMultistage : 0u) |
                 (typed_hw ? Shader::AbiV2::ReadyGpuPrepPlanTypedHw : 0u) |
                 (nested_srt ? Shader::AbiV2::ReadyGpuPrepPlanNestedSrt : 0u);
    plan.row_stride = ReadyGpuRowBytes(multistage, nested_srt);
    if (typed_hw && !multistage && pipeline.VertexPulled() && !pipeline.IsCompute()) {
        // BB_V2_READY_TYPED_HW: the pulled attributes' V# locations are per pipeline; the prep
        // shader reads their words from the draw's user data once and stores the resolved base.
        const auto& fetch = static_cast<const GraphicsPipeline&>(pipeline).GetFetchShader();
        if (fetch.has_value()) {
            plan.pull.stage = u32(Shader::SwStage::Vertex);
            for (const auto& attrib : fetch->attributes) {
                if (plan.pull.count >= Shader::AbiV2::ReadyGpuPrepMaxPulled ||
                    attrib.sgpr_base >= 15) {
                    break;
                }
                plan.pull.attr[plan.pull.count++] = Shader::AbiV2::ReadyGpuPrepPullAttr{
                    .sgpr_base = attrib.sgpr_base,
                    .dword_offset = attrib.dword_offset,
                };
            }
        }
    }
    const auto stages = pipeline.GetStages();
    for (u32 sw = 0; sw < Shader::AbiV2::ReadyGpuPrepMaxStages; ++sw) {
        const Shader::Info* info = stages[sw];
        if (info == nullptr) {
            continue;
        }
        ReadyGpuPrepStage& stage = plan.stages[sw];
        stage.root_mask = pipeline.ReadyRootMask(sw);
        const auto bytes = pipeline.ReadyRootBytes(sw);
        for (u32 i = 0; i < stage.root_bytes.size(); ++i) {
            stage.root_bytes[i] = i < bytes.size() ? bytes[i] : 0u;
        }
        if (sw == u32(Shader::SwStage::TessellationControl)) {
            stage.aux_slot = ReadyAuxSlotHull;
        } else if (sw == u32(Shader::SwStage::TessellationEval)) {
            stage.aux_slot = ReadyAuxSlotDomain;
        } else if (sw == u32(Shader::SwStage::Geometry)) {
            stage.aux_slot = ReadyAuxSlotGeometry;
        }
        const bool force_degamma = pipeline.ReadyForceDegamma(sw);
        u32 image_ordinal = 0;
        u32 sampler_ordinal = 0;
        const int ext_idx =
            sw == u32(Shader::SwStage::Vertex)
                ? 0
                : (sw == u32(Shader::SwStage::Fragment) ? 1 : -1);
        const auto fill_nested = [](const ShaderV2::DescriptorBinding& d,
                                    Shader::AbiV2::ReadyGpuPrepNestedDesc& out) {
            out.nested_mask = d.nested_mask;
            for (u32 i = 0; i < Shader::AbiV2::ReadyGpuPrepResolveWords; ++i) {
                out.ptr_offset[i] = d.ptr_offset[i];
            }
        };
        if (nested_srt && ext_idx >= 0) {
            auto& ext = plan.ext[ext_idx];
            const auto ns = pipeline.ReadyNestedSrts(sw);
            ext.nested_srt_count =
                u32(std::min<size_t>(ns.size(), ext.nested_srt.size()));
            for (u32 i = 0; i < ext.nested_srt_count; ++i) {
                ext.nested_srt[i] = Shader::AbiV2::ReadyGpuPrepNestedSrtEntry{
                    .root = ns[i].root,
                    .ptr_offset = ns[i].ptr_offset,
                    .bytes = ns[i].bytes,
                };
            }
        }
        for (const auto& descriptor : pipeline.V2Descriptors(sw)) {
            using ShaderV2::DescriptorKind;
            if (descriptor.kind == DescriptorKind::StorageBuffer) {
                if (descriptor.table_index < Shader::AbiV2::ReadyFlatVSharpSlots) {
                    if (stage.vsharp_count >= stage.vsharp.size()) {
                        continue;
                    }
                    auto& slot = stage.vsharp[stage.vsharp_count++];
                    slot.slot = descriptor.table_index;
                    FillResolve(descriptor, slot.resolve);
                    if (nested_srt && ext_idx >= 0) {
                        fill_nested(descriptor, plan.ext[ext_idx].vsharp_nested[slot.slot]);
                    }
                } else if (nested_srt && ext_idx >= 0 &&
                           descriptor.table_index < Shader::AbiV2::ReadyFlatTotalVSharpSlots) {
                    auto& ext = plan.ext[ext_idx];
                    if (ext.vsharp_ext_count < ext.vsharp_ext.size()) {
                        auto& slot = ext.vsharp_ext[ext.vsharp_ext_count++];
                        slot.slot = descriptor.table_index;
                        FillResolve(descriptor, slot.resolve);
                        fill_nested(descriptor, ext.vsharp_nested[slot.slot]);
                    }
                }
                continue;
            }
            const bool image = descriptor.kind == DescriptorKind::SampledImage ||
                               descriptor.kind == DescriptorKind::StorageImage;
            const bool sampler = descriptor.kind == DescriptorKind::Sampler;
            if (!image && !sampler) {
                continue;
            }
            const u32 ordinal = image ? image_ordinal++ : sampler_ordinal++;
            if (ordinal >= Shader::AbiV2::ReadyGpuPrepMaxIndices) {
                continue;
            }
            auto& slots = image ? stage.images : stage.samplers;
            auto& count = image ? stage.image_count : stage.sampler_count;
            auto& slot = slots[count++];
            slot.ordinal = ordinal;
            FillResolve(descriptor, slot.resolve);
            if (nested_srt && ext_idx >= 0) {
                auto& ext = plan.ext[ext_idx];
                fill_nested(descriptor, image ? ext.image_nested[ordinal]
                                              : ext.sampler_nested[ordinal]);
            }
            // The module's specialization key is fixed at compile time; resolving the first
            // draw's live T#/S# here used to freeze a null or unresolved key into the immutable
            // plan for every later draw of the pipeline.
            if (descriptor.has_ready_spec_key) {
                slot.spec_key = descriptor.ready_spec_key;
            }
            if (descriptor.apply_scene_mip_bias) {
                slot.flags |= Shader::AbiV2::ReadyGpuPrepIndexApplySceneMipBias;
            }
            if (force_degamma) {
                slot.flags |= Shader::AbiV2::ReadyGpuPrepIndexForceDegamma;
            }
        }
        plan.stage_mask |= 1u << sw;
    }
    return plan.stage_mask != 0;
}

bool PlanId(const Pipeline& pipeline, u32& out_id) {
    if (!me) {
        return false;
    }
    {
        std::scoped_lock lock{me->plan_mutex};
        const auto it = me->plan_ids.find(&pipeline);
        if (it != me->plan_ids.end()) {
            out_id = it->second;
            return true;
        }
    }
    ReadyGpuPrepPlan plan;
    if (!BuildPlan(pipeline, plan)) {
        return false;
    }
    // The plan becomes visible only with the buffer contents: another thread reading the id
    // after emplace must never see a slot that has not been written and flushed yet.
    std::scoped_lock lock{me->plan_mutex};
    const auto it = me->plan_ids.find(&pipeline);
    if (it != me->plan_ids.end()) {
        out_id = it->second;
        return true;
    }
    if (me->plan_count >= PlanCount) {
        return false;
    }
    const u32 id = me->plan_count;
    const u64 offset = u64(id) * ReadyGpuPrepPlanStride;
    if (me->plans->mapped_data.size() < offset + sizeof(plan)) {
        return false;
    }
    std::memcpy(me->plans->mapped_data.data() + offset, &plan, sizeof(plan));
    me->plans->Flush(offset, sizeof(plan));
    me->plan_ids.emplace(&pipeline, id);
    me->plan_count = id + 1u;
    out_id = id;
    return true;
}

/// The lookup state a verify row's answer depends on, in one value: the layer fingerprint, the
/// bindless-mirror generation and the table epoch/masks. Only equality is read. Splitmix64 is
/// applied to the running accumulator per part: a plain XOR would annihilate two equal parts, and
/// two different states must not collide into "unchanged". Zero is reserved for "not taken".
u64 VerifySnapshot(VideoCore::BufferCache& buffer_cache, u32 epoch, u32 masks) noexcept {
    const u64 parts[4] = {ResolveSnapshot(buffer_cache), IndexGeneration(), u64(epoch), u64(masks)};
    u64 h = 0x9E3779B97F4A7C15ull;
    for (const u64 part : parts) {
        h += part + 0x9E3779B97F4A7C15ull;
        h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
        h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
        h ^= h >> 31;
    }
    return h != 0 ? h : 1ull;
}

} // namespace

bool SafeForGpu() {
    return me != nullptr && me->deleted.load(std::memory_order_acquire) ==
                                 me->published.load(std::memory_order_acquire) &&
           !V2Ready::NeedsEpochSync();
}

bool GpuPrepInitialize(const Instance& instance, Scheduler& scheduler,
                vk::DescriptorSetLayout ready_set_layout, vk::DeviceAddress zero_bda) {
    (void)zero_bda;
    if (me) {
        return true;
    }
    if (!ShaderV2::ReadyGpuFlatPrepWanted()) {
        return false;
    }
    auto created = std::make_unique<Me>();
    created->instance = &instance;
    created->scheduler = &scheduler;
    created->plans = std::make_unique<VideoCore::Buffer>(
        instance, 0, u64(PlanCount) * ReadyGpuPrepPlanStride, VideoCore::MemoryType::HostCached,
        "v2 gpu prep plans");
    created->control = std::make_unique<VideoCore::Buffer>(
        instance, 0, sizeof(Shader::AbiV2::ReadyGpuPrepControl),
        VideoCore::MemoryType::HostCached, "v2 gpu prep verify");
    MakeRing(created->inputs, instance, InputCount, sizeof(ReadyGpuPrepInput),
             VideoCore::MemoryType::HostCached, "v2 gpu prep inputs");
    const bool nested_srt = ShaderV2::ReadyNestedSrtWanted();
    MakeRing(created->device_single, instance, DeviceRowsSingle,
             ReadyGpuRowBytes(false, nested_srt), VideoCore::MemoryType::DeviceLocal,
             "v2 gpu prep rows");
    MakeRing(created->device_multi, instance, DeviceRowsMulti,
             ReadyGpuRowBytes(true, nested_srt), VideoCore::MemoryType::DeviceLocal,
             "v2 gpu prep multi rows");
    MakeRing(created->host_single, instance, HostRowsSingle,
             ReadyGpuRowBytes(false, nested_srt), VideoCore::MemoryType::Stream,
             "v2 gpu prep host rows");
    MakeRing(created->host_multi, instance, HostRowsMulti,
             ReadyGpuRowBytes(true, nested_srt), VideoCore::MemoryType::Stream,
             "v2 gpu prep multi host rows");
    if (!created->plans->Valid() || !created->control->Valid() || !created->inputs.Valid() ||
        !created->device_single.Valid() || !created->device_multi.Valid() ||
        !created->host_single.Valid() || !created->host_multi.Valid()) {
        std::printf("V2 GPU flat prep: disabled (allocation failed)\n");
        return false;
    }
    std::memset(created->plans->mapped_data.data(), 0,
                created->plans->mapped_data.size());
    std::memset(created->control->mapped_data.data(), 0,
                created->control->mapped_data.size());
    std::memset(created->inputs.buffer->mapped_data.data(), 0,
                created->inputs.buffer->mapped_data.size());

    const vk::Device device = instance.GetDevice();
    {
        auto [res, empty] = device.createDescriptorSetLayoutUnique({});
        if (res != vk::Result::eSuccess) {
            std::printf("V2 GPU flat prep: disabled (empty layout: %s)\n",
                        vk::to_string(res).c_str());
            return false;
        }
        created->empty_layout = std::move(empty);
    }
    // The compute block is 32 bytes and must not share the graphics push range: a single range
    // covering AllGraphicsStageBits|eCompute makes every graphics push violate the compute
    // range's end (VUID-vkCmdPushConstants-offset-01796). Set 2 is the same descriptor set
    // layout; sets 0 and 1 are unused by the shader.
    const vk::PushConstantRange compute_push{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = u32(sizeof(ReadyGpuPrepDispatchPush)),
    };
    const std::array<vk::DescriptorSetLayout, 3> compute_sets{
        *created->empty_layout, *created->empty_layout, ready_set_layout};
    {
        auto [res, layout] = device.createPipelineLayoutUnique({
            .setLayoutCount = static_cast<u32>(compute_sets.size()),
            .pSetLayouts = compute_sets.data(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &compute_push,
        });
        if (res != vk::Result::eSuccess) {
            std::printf("V2 GPU flat prep: disabled (compute layout: %s)\n",
                        vk::to_string(res).c_str());
            return false;
        }
        created->compute_layout = std::move(layout);
    }
    const vk::ShaderModule module = CompileSPV(READY_FLAT_PREP_COMP, device);
    if (!module) {
        std::printf("V2 GPU flat prep: disabled (compute shader module failed)\n");
        return false;
    }
    auto [res, pipeline] = device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *created->compute_layout,
            });
    device.destroyShaderModule(module);
    if (res != vk::Result::eSuccess) {
        std::printf("V2 GPU flat prep: disabled (compute pipeline: %s)\n",
                    vk::to_string(res).c_str());
        return false;
    }
    created->pipeline = std::move(pipeline);
    me = std::move(created);
    V2Ready::SetGpuPrepControl(me->control.get());
    std::printf("V2 GPU flat prep: %u plans, %u inputs, %u+%u device rows, %u+%u host rows\n",
                PlanCount, InputCount, DeviceRowsSingle, DeviceRowsMulti, HostRowsSingle,
                HostRowsMulti);
    return true;
}

void GpuPrepShutdown() noexcept {
    me.reset();
}

bool GpuPrepAvailable() noexcept {
    return me != nullptr && me->pipeline;
}

vk::Pipeline GpuPrepComputePipeline() noexcept {
    return GpuPrepAvailable() ? *me->pipeline : vk::Pipeline{};
}

vk::PipelineLayout GpuPrepComputeLayout() noexcept {
    return GpuPrepAvailable() ? *me->compute_layout : vk::PipelineLayout{};
}

u64 GpuPrepPlanBufferBda() noexcept {
    return GpuPrepAvailable() ? me->plans->BufferDeviceAddress() : 0;
}

bool GpuPrepEnsurePlanId(const Pipeline& pipeline, u32& out_plan_id) {
    return GpuPrepAvailable() && PlanId(pipeline, out_plan_id);
}

const VideoCore::Buffer* GpuPrepControlBuffer() noexcept {
    return me != nullptr ? me->control.get() : nullptr;
}

bool GpuPrepPrepare(Rasterizer& rasterizer, const Pipeline& pipeline,
             std::span<const u32> vs_ud, std::span<const u32> ps_ud,
             const std::array<std::array<u32, 16>, 3>& aux_ud, u32 table_epoch,
             u32 table_masks, u32 page_shift, bool verify, GpuPrepDraw& out) {
    out = {};
    if (!GpuPrepAvailable() || !SafeForGpu()) {
        return false;
    }
    u32 plan_id = 0;
    if (!PlanId(pipeline, plan_id)) {
        me->prepare_failures.fetch_add(1, std::memory_order_relaxed);
        me->prepare_plan_full.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const u64 plan_offset = u64(plan_id) * ReadyGpuPrepPlanStride;
    if (me->plans->mapped_data.size() < plan_offset + sizeof(ReadyGpuPrepPlan)) {
        return false;
    }
    const auto* plan =
        reinterpret_cast<const ReadyGpuPrepPlan*>(me->plans->mapped_data.data() + plan_offset);
    out.stage_mask = plan->stage_mask;
    u32 slot = 0;
    if (!Alloc(me->inputs, *me->scheduler, slot)) {
        me->prepare_failures.fetch_add(1, std::memory_order_relaxed);
        me->prepare_input_ring_full.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    ReadyGpuPrepInput input{};
    input.plan_id = plan_id;
    // Verify is raised by GpuPrepDispatch once the CPU reference row exists and its fingerprint
    // matches the dispatch's: the shader must never compare against a row that was not built.
    input.flags = 0u;
    input.table_epoch = table_epoch;
    input.table_masks = table_masks;
    input.page_shift = page_shift;
    input.aux_stage_mask = 0;
    std::copy_n(vs_ud.begin(), std::min<size_t>(vs_ud.size(), input.vs_ud.size()),
                input.vs_ud.begin());
    std::copy_n(ps_ud.begin(), std::min<size_t>(ps_ud.size(), input.ps_ud.size()),
                input.ps_ud.begin());
    for (u32 i = 0; i < input.aux_ud.size(); ++i) {
        std::copy_n(aux_ud[i].begin(), input.aux_ud[i].size(), input.aux_ud[i].begin());
    }
    if (V2ReadyCeRing::Enabled()) {
        std::array<V2ReadyCeRing::OverrideEntry, 6> overrides{};
        u32 ov_count = 0;
        const u64 tick = me->scheduler->CurrentTick();
        for (const Shader::Info* stage : pipeline.GetStages()) {
            if (stage == nullptr || ov_count >= 6) {
                continue;
            }
            const u32 st = u32(stage->sw_stage);
            const u16 mask = pipeline.ReadyConstOnlyRootMask(st);
            if (mask == 0) {
                continue;
            }
            std::span<const u32> ud;
            switch (stage->sw_stage) {
            case Shader::SwStage::Vertex: ud = input.vs_ud; break;
            case Shader::SwStage::Fragment: ud = input.ps_ud; break;
            case Shader::SwStage::TessellationControl:
                ud = input.aux_ud[Shader::AbiV2::ReadyAuxSlotHull];
                break;
            case Shader::SwStage::TessellationEval:
                ud = input.aux_ud[Shader::AbiV2::ReadyAuxSlotDomain];
                break;
            case Shader::SwStage::Geometry:
                ud = input.aux_ud[Shader::AbiV2::ReadyAuxSlotGeometry];
                break;
            default: break;
            }
            const auto bytes = pipeline.ReadyRootBytes(st);
            for (u32 r = 0; r < 16 && r < bytes.size() && ov_count < 6; ++r) {
                if ((mask & (1u << r)) == 0 || bytes[r] == 0 || r + 1 >= ud.size()) {
                    continue;
                }
                const VAddr guest_va = u64(ud[r]) | (u64(ud[r + 1] & 0xFFFFu) << 32);
                const u64 snap_bda = V2ReadyCeRing::Lookup(guest_va, bytes[r], tick);
                if (snap_bda != 0) {
                    overrides[ov_count++] = {u8(st), u8(r), snap_bda};
                }
            }
        }
        if (ov_count > 0) {
            const u64 ov_bda = V2ReadyCeRing::AllocOverrides(
                std::span<const V2ReadyCeRing::OverrideEntry>{overrides.data(), ov_count}, tick);
            input.ce_override_bda_lo = u32(ov_bda & 0xFFFFFFFFull);
            input.ce_override_bda_hi = u32(ov_bda >> 32);
        }
    }
    const u64 offset = u64(slot) * sizeof(ReadyGpuPrepInput);
    std::memcpy(me->inputs.buffer->mapped_data.data() + offset, &input, sizeof(input));
    me->inputs.buffer->Flush(offset, sizeof(input));
    out.enabled = true;
    out.verify = verify;
    out.multistage = pipeline.IsMultiStageReady();
    out.plan_id = plan_id;
    out.input = slot;
    out.table_epoch = table_epoch;
    out.dispatch_snapshot = 0;
    out.dispatch_tick = 0;
    return true;
}

u64 GpuPrepLookupSnapshot(VideoCore::BufferCache& buffer_cache, u32 epoch,
                          u32 masks) noexcept {
    return VerifySnapshot(buffer_cache, epoch, masks);
}

bool GpuPrepRingSlotForUnitTest(u32 cursor, u32 count, const u64* ticks, u64 current_tick,
                                u32& slot, u64& wait_tick) {
    wait_tick = 0;
    if (count == 0 || ticks == nullptr) {
        return false;
    }
    slot = cursor % count;
    const u64 slot_tick = ticks[slot];
    if (slot_tick == 0) {
        return true;
    }
    if (slot_tick >= current_tick) {
        return false; // still read by a dispatch of the tick being recorded
    }
    wait_tick = slot_tick;
    return true;
}

bool GpuPrepDispatch(Rasterizer& rasterizer, Scheduler& scheduler, bool multistage, GpuPrepDraw& out) {
    if (!GpuPrepAvailable() || !out.enabled) {
        return false;
    }
    if (!SafeForGpu()) {
        me->dispatch_failures.fetch_add(1, std::memory_order_relaxed);
        me->dispatch_unsafe.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Ring& rows = multistage ? me->device_multi : me->device_single;
    u32 row_id = 0;
    if (!Alloc(rows, scheduler, row_id)) {
        me->dispatch_failures.fetch_add(1, std::memory_order_relaxed);
        me->dispatch_row_ring_full.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const u64 input_offset = u64(out.input) * sizeof(ReadyGpuPrepInput);
    auto* input = reinterpret_cast<ReadyGpuPrepInput*>(
        me->inputs.buffer->mapped_data.data() + input_offset);
    input->row_id = row_id;
    input->motion_param = out.motion_param;
    // The gate wrote the epoch/masks it saw; the pass's prepare step may have published a new
    // epoch or grown a table since. The compute shader must look up under the same epoch the
    // graphics push below carries, or its row would hold an index the module discards.
    const u32 epoch = V2Ready::PublishedEpoch();
    const u32 masks = V2Ready::PublishedTableMasks();
    input->table_epoch = epoch;
    input->table_masks = masks;
    if (out.verify) {
        // Only a verifying draw pays for the fingerprint. The reference row was built before
        // this dispatch (PrepareVerifyReferenceRow); the input record is complete before its
        // flush, so nothing rewrites this slot after the command buffer may read it.
        const u64 snapshot = VerifySnapshot(rasterizer.GetBufferCache(), epoch, masks);
        out.dispatch_snapshot = snapshot;
        out.dispatch_tick = scheduler.CurrentTick();
        if (out.reference_bda != 0) {
            if (out.reference_snapshot == snapshot) {
                input->flags |= Shader::AbiV2::ReadyGpuPrepInputVerify;
                input->verify_row_bda_lo = u32(out.reference_bda);
                input->verify_row_bda_hi = u32(out.reference_bda >> 32);
            } else {
                me->verify_skipped.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    me->inputs.buffer->Flush(input_offset, sizeof(*input));

    // The shader adds first_input * InputStride itself (the batch below passes the same base):
    // an offset here made every single dispatch read the record `slot` entries further on.
    const u64 input_bda = me->inputs.BaseBda();
    // The shader adds plan_id * PlanStride itself (the batch below passes the same base): the
    // window used to arrive pre-offset here too, so every plan past the first was read twice as
    // far and the row came out of another plan (or past the buffer).
    const u64 plan_bda = me->plans->BufferDeviceAddress();
    const u64 rows_bda = rows.BaseBda();
    const ReadyGpuPrepDispatchPush push{
        .input_bda_lo = u32(input_bda),
        .input_bda_hi = u32(input_bda >> 32),
        .plan_bda_lo = u32(plan_bda),
        .plan_bda_hi = u32(plan_bda >> 32),
        .rows_bda_lo = u32(rows_bda),
        .rows_bda_hi = u32(rows_bda >> 32),
        .num_draws = 1,
        .first_input = out.input,
    };
    const bool verify = out.verify;
    vk::PipelineStageFlags2 after_stages =
        ShaderV2::ReadyGpuFlatPrepNarrowWanted() ? RowConsumerStages(out.stage_mask)
                                                 : vk::PipelineStageFlagBits2::eAllGraphics;
    vk::AccessFlags2 after_access = vk::AccessFlagBits2::eShaderRead |
                                    vk::AccessFlagBits2::eUniformRead;
    if (verify) {
        // The host reads the verify counters and the reference row: make the dispatched writes
        // available to host reads too.
        after_stages |= vk::PipelineStageFlagBits2::eHost;
        after_access |= vk::AccessFlagBits2::eHostRead;
    }
    const vk::Pipeline pipeline = *me->pipeline;
    const vk::PipelineLayout layout = *me->compute_layout;
    const vk::DescriptorSet set = V2Ready::Set();
    GpuProfiler* const profiler = PrepProfileWanted() ? GpuProfiler::Get() : nullptr;
    // Current() is 0 only before the run's first mark: without a label to resume, the prep
    // segment would take the next segment's time.
    const u64 profile_prev = profiler != nullptr ? profiler->Current() : 0;
    if (profiler != nullptr && profile_prev != 0) {
        profiler->Mark(PrepProfileKey, [] {
            return std::string{"prep compute ready_flat_prep.comp + its barriers (single draw)"};
        });
    }
    scheduler.Record([pipeline, layout, set, push, after_stages, after_access](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eHost |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eHostWrite |
                             vk::AccessFlagBits2::eShaderStorageWrite |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        if (set) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, layout,
                                   Shader::AbiV2::ReadySet, set, {});
        }
        cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        cmd.dispatch(1, 1, 1);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = after_stages,
            .dstAccessMask = after_access,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
    if (profiler != nullptr && profile_prev != 0) {
        profiler->Resume(profile_prev);
    }
    // The compute pipeline has its own layout now, but push constants are one block per command
    // buffer: after this 32-byte compute push the cached graphics words no longer describe what
    // the command buffer holds. Force the next push path to rewrite its blocks (v2's own mask and
    // the generic push/set-0 epoch).
    scheduler.GetMultiDrawState().v2_push_mask = 0;
    scheduler.GetMultiDrawState().push_pass_epoch = 0;
    out.gpu = true;
    out.row_id = row_id;
    out.rows_base = rows_bda;
    out.table_epoch = epoch;
    me->gpu_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void GpuPrepBatchBegin(GpuPrepBatch& batch) noexcept {
    batch.active = true;
    batch.count = 0;
    batch.draws.clear();
}

u32 GpuPrepBatchAdd(GpuPrepBatch& batch, const GpuPrepDraw& draw) noexcept {
    if (!batch.active || !draw.enabled) {
        return ~0u;
    }
    batch.draws.push_back(draw);
    batch.count = u32(batch.draws.size());
    return batch.count - 1u;
}

namespace {

/// Reserves rows for the longest prefix of `count` entries that both rings take now. The first
/// refusal ends the prefix: the entries after it are never touched, so they keep `gpu == false`
/// and no ring tick is written for them. A batch may mix the row shapes; `is_multi` names each
/// entry's arena. The unit hook below shares this loop rather than keeping a copy of it.
template <typename IsMulti, typename TakeSingle, typename TakeMulti>
u32 ReserveBatchPrefix(u32 count, IsMulti&& is_multi, TakeSingle&& take_single,
                       TakeMulti&& take_multi) {
    u32 prefix = 0;
    for (; prefix < count; ++prefix) {
        if (!(is_multi(prefix) ? take_multi(prefix) : take_single(prefix))) {
            break;
        }
    }
    return prefix;
}

} // namespace

u32 GpuPrepBatchReserveForUnitTest(std::span<const bool> multistage, u32& single_cursor,
                                   u32 single_count, u64* single_ticks, u32& multi_cursor,
                                   u32 multi_count, u64* multi_ticks, u64 current_tick,
                                   std::span<u32> slots) noexcept {
    const auto take = [&](bool multi, u32 index) -> bool {
        u32& cursor = multi ? multi_cursor : single_cursor;
        const u32 count = multi ? multi_count : single_count;
        u64* const ticks = multi ? multi_ticks : single_ticks;
        u32 slot = 0;
        u64 wait = 0;
        if (!GpuPrepRingSlotForUnitTest(cursor, count, ticks, current_tick, slot, wait)) {
            return false;
        }
        cursor = (slot + 1u) % count;
        ticks[slot] = current_tick;
        if (index < slots.size()) {
            slots[index] = slot;
        }
        return true;
    };
    return ReserveBatchPrefix(u32(multistage.size()), [&](u32 i) { return multistage[i]; },
                              [&](u32 index) { return take(false, index); },
                              [&](u32 index) { return take(true, index); });
}

bool GpuPrepBatchDispatch(GpuPrepBatch& batch, Rasterizer& rasterizer, Scheduler& scheduler) {
    if (!GpuPrepAvailable() || !batch.active || batch.draws.empty()) {
        return false;
    }
    batch.active = false;
    const u32 draws = u32(batch.draws.size());
    if (!SafeForGpu()) {
        me->dispatch_failures.fetch_add(draws, std::memory_order_relaxed);
        me->dispatch_unsafe.fetch_add(draws, std::memory_order_relaxed);
        return false;
    }
    // The rows come from the arena each entry's own shape names. A long pass may exhaust one ring
    // before the other: the reserved prefix is still dispatched, the tail keeps the host-row
    // fallback (its gpu flag stays false), and Alloc leaves the ticks of the unused slots alone.
    thread_local std::vector<u32> row_ids;
    row_ids.resize(draws);
    const u32 prefix = ReserveBatchPrefix(
        draws, [&](u32 i) { return batch.draws[i].multistage; },
        [&](u32 i) { return Alloc(me->device_single, scheduler, row_ids[i]); },
        [&](u32 i) { return Alloc(me->device_multi, scheduler, row_ids[i]); });
    if (prefix == 0) {
        me->dispatch_failures.fetch_add(draws, std::memory_order_relaxed);
        me->dispatch_row_ring_full.fetch_add(draws, std::memory_order_relaxed);
        return false;
    }
    if (prefix < draws) {
        me->dispatch_failures.fetch_add(draws - prefix, std::memory_order_relaxed);
        me->dispatch_row_ring_full.fetch_add(draws - prefix, std::memory_order_relaxed);
    }
    const u64 single_bda = me->device_single.BaseBda();
    const u64 multi_bda = me->device_multi.BaseBda();
    const u32 epoch = V2Ready::PublishedEpoch();
    const u32 masks = V2Ready::PublishedTableMasks();
    bool verify = false;
    for (u32 i = 0; i < prefix; ++i) {
        GpuPrepDraw& draw = batch.draws[i];
        const u64 offset = u64(draw.input) * sizeof(ReadyGpuPrepInput);
        auto* input = reinterpret_cast<ReadyGpuPrepInput*>(
            me->inputs.buffer->mapped_data.data() + offset);
        input->row_id = row_ids[i];
        input->motion_param = draw.motion_param;
        input->table_epoch = epoch;
        input->table_masks = masks;
        if (draw.verify) {
            verify = true;
            const u64 snapshot = VerifySnapshot(rasterizer.GetBufferCache(), epoch, masks);
            draw.dispatch_snapshot = snapshot;
            draw.dispatch_tick = scheduler.CurrentTick();
            if (draw.reference_bda != 0) {
                if (draw.reference_snapshot == snapshot) {
                    input->flags |= Shader::AbiV2::ReadyGpuPrepInputVerify;
                    input->verify_row_bda_lo = u32(draw.reference_bda);
                    input->verify_row_bda_hi = u32(draw.reference_bda >> 32);
                } else {
                    me->verify_skipped.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        me->inputs.buffer->Flush(offset, sizeof(*input));
        draw.row_id = row_ids[i];
        draw.rows_base = draw.multistage ? multi_bda : single_bda;
        // The record phase only reuses the row while the GPU still holds the epoch the dispatch
        // resolved its indices under; PreparePass may have published a newer one since Prepare.
        draw.table_epoch = epoch;
        draw.gpu = true;
    }
    // One dispatch per run of consecutive input slots with the same row arena: the shader scales
    // the slot by first_input + gid, so a wrap of the input ring inside one batch splits it, and
    // a single-stage draw between multistage ones splits the row arena.
    struct BatchRun {
        bool multistage = false;
        u32 first_input = 0;
        u32 count = 0;
    };
    thread_local std::vector<BatchRun> runs;
    runs.clear();
    for (u32 i = 0; i < prefix; ++i) {
        const GpuPrepDraw& draw = batch.draws[i];
        if (!runs.empty() && runs.back().multistage == draw.multistage &&
            draw.input == runs.back().first_input + runs.back().count) {
            ++runs.back().count;
        } else {
            runs.push_back({draw.multistage, draw.input, 1});
        }
    }
    std::vector<ReadyGpuPrepDispatchPush> pushes;
    pushes.reserve(runs.size());
    const u64 input_bda = me->inputs.BaseBda();
    const u64 plan_bda = me->plans->BufferDeviceAddress();
    for (const BatchRun& run : runs) {
        const u64 rows_bda = run.multistage ? multi_bda : single_bda;
        pushes.push_back(ReadyGpuPrepDispatchPush{
            .input_bda_lo = u32(input_bda),
            .input_bda_hi = u32(input_bda >> 32),
            .plan_bda_lo = u32(plan_bda),
            .plan_bda_hi = u32(plan_bda >> 32),
            .rows_bda_lo = u32(rows_bda),
            .rows_bda_hi = u32(rows_bda >> 32),
            .num_draws = run.count,
            .first_input = run.first_input,
        });
    }
    vk::PipelineStageFlags2 after_stages = vk::PipelineStageFlagBits2::eAllGraphics;
    if (ShaderV2::ReadyGpuFlatPrepNarrowWanted()) {
        u32 stage_mask = 0;
        for (u32 i = 0; i < prefix; ++i) {
            stage_mask |= batch.draws[i].stage_mask;
        }
        after_stages = RowConsumerStages(stage_mask);
    }
    vk::AccessFlags2 after_access = vk::AccessFlagBits2::eShaderRead |
                                    vk::AccessFlagBits2::eMemoryRead;
    if (verify) {
        // The host reads the verify counters and the reference row: make the dispatched writes
        // available to host reads too.
        after_stages |= vk::PipelineStageFlagBits2::eHost;
        after_access |= vk::AccessFlagBits2::eHostRead;
    }
    const vk::Pipeline pipeline = *me->pipeline;
    const vk::PipelineLayout layout = *me->compute_layout;
    const vk::DescriptorSet set = V2Ready::Set();
    GpuProfiler* const profiler = PrepProfileWanted() ? GpuProfiler::Get() : nullptr;
    const u64 profile_prev = profiler != nullptr ? profiler->Current() : 0;
    if (profiler != nullptr && profile_prev != 0) {
        profiler->Mark(PrepBatchProfileKey, [] {
            return std::string{"prep compute ready_flat_prep.comp + its barriers (pass batch)"};
        });
    }
    scheduler.Record([pipeline, layout, set, pushes, after_stages, after_access](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eHost |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eHostWrite |
                             vk::AccessFlagBits2::eShaderStorageWrite |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        if (set) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, layout,
                                   Shader::AbiV2::ReadySet, set, {});
        }
        for (const auto& push : pushes) {
            cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
            cmd.dispatch((push.num_draws + 63u) / 64u, 1, 1);
        }
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = after_stages,
            .dstAccessMask = after_access,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
    if (profiler != nullptr && profile_prev != 0) {
        profiler->Resume(profile_prev);
    }
    scheduler.GetMultiDrawState().v2_push_mask = 0;
    scheduler.GetMultiDrawState().push_pass_epoch = 0;
    me->gpu_draws.fetch_add(prefix, std::memory_order_relaxed);
    return true;
}

void GpuPrepBatchReset(GpuPrepBatch& batch) noexcept {
    batch.active = false;
    batch.count = 0;
    batch.draws.clear();
}

bool GpuPrepReserveHostRow(Scheduler& scheduler, bool multistage, u32& row_id,
                           u64& rows_base) {
    if (!GpuPrepAvailable()) {
        return false;
    }
    Ring& rows = multistage ? me->host_multi : me->host_single;
    if (!Alloc(rows, scheduler, row_id)) {
        return false;
    }
    rows_base = rows.BaseBda();
    me->host_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

u8* GpuPrepHostRowPtr(u32 row_id, bool multistage) {
    if (!GpuPrepAvailable()) {
        return nullptr;
    }
    Ring& rows = multistage ? me->host_multi : me->host_single;
    if (!rows.Valid() || row_id >= rows.count || rows.bytes == 0) {
        return nullptr;
    }
    return rows.buffer->mapped_data.data() + u64(row_id) * rows.bytes;
}

void GpuPrepFlushHostRow(u32 row_id, bool multistage) {
    if (!GpuPrepAvailable()) {
        return;
    }
    Ring& rows = multistage ? me->host_multi : me->host_single;
    if (!rows.Valid() || row_id >= rows.count) {
        return;
    }
    rows.buffer->Flush(u64(row_id) * rows.bytes, rows.bytes);
}

u64 GpuPrepRowBda(u64 rows_base, u32 row_id, bool multistage) noexcept {
    return rows_base + u64(row_id) * ReadyGpuRowBytes(multistage, ShaderV2::ReadyNestedSrtWanted());
}

void GpuPrepNoteImageDeleted() noexcept {
    if (me) {
        me->deleted.fetch_add(1, std::memory_order_release);
    }
}

u64 GpuPrepDeletedSnapshot() noexcept {
    return me != nullptr ? me->deleted.load(std::memory_order_acquire) : 0;
}

void GpuPrepNoteTablesPublished(u64 seen_deleted) noexcept {
    if (me) {
        me->published.store(seen_deleted, std::memory_order_release);
    }
}

void GpuPrepFrameBoundaryReport() {
    if (!me || !ShaderV2::ReadyGpuFlatPrepVerify()) {
        return;
    }
    static auto next = std::chrono::steady_clock::now();
    static u32 last_mismatch = ~0u;
    const auto now = std::chrono::steady_clock::now();
    const auto* control = reinterpret_cast<const Shader::AbiV2::ReadyGpuPrepControl*>(
        me->control->mapped_data.data());
    me->control->Invalidate(0, sizeof(Shader::AbiV2::ReadyGpuPrepControl));
    if (control->mismatch_count != last_mismatch || now >= next) {
        last_mismatch = control->mismatch_count;
        next = now + std::chrono::seconds(30);
        std::printf("gpu_flat_mismatch = %u (checked %u, seen %u/%u, skipped %u, last row %u "
                    "word %u: %08x vs %08x), gpu rows %u, host rows %u\n",
                    control->mismatch_count, control->checked_count, control->reserved[1],
                    control->reserved[0], me->verify_skipped.load(std::memory_order_relaxed),
                    control->last_row_id, control->last_word, control->expected, control->actual,
                    me->gpu_draws.load(std::memory_order_relaxed),
                    me->host_draws.load(std::memory_order_relaxed));
    }
}

void GpuPrepPrintSummary(bool final) {
    static std::atomic<bool> printed{false};
    if (!me || (!final && printed.exchange(true, std::memory_order_acq_rel))) {
        return;
    }
    // A periodic print must not hide the shutdown one: the shutdown counters are read after the
    // scheduler finished, so they are the ones a verify run is judged by.
    printed.store(true, std::memory_order_release);
    const auto* control = reinterpret_cast<const Shader::AbiV2::ReadyGpuPrepControl*>(
        me->control->mapped_data.data());
    me->control->Invalidate(0, sizeof(Shader::AbiV2::ReadyGpuPrepControl));
    std::printf("GPU flat prep: gpu_flat_mismatch = %u (checked %u, seen %u/%u, skipped "
                "(state moved) %u, last row %u word %u: %08x vs %08x), gpu rows %u, host "
                "rows %u, prepare fails %u (plan_full=%u, input_ring_full=%u), dispatch fails %u "
                "(unsafe=%u, row_ring_full=%u)\n",
                control->mismatch_count, control->checked_count, control->reserved[1],
                control->reserved[0], me->verify_skipped.load(std::memory_order_relaxed),
                control->last_row_id, control->last_word, control->expected, control->actual,
                me->gpu_draws.load(std::memory_order_relaxed),
                me->host_draws.load(std::memory_order_relaxed),
                me->prepare_failures.load(std::memory_order_relaxed),
                me->prepare_plan_full.load(std::memory_order_relaxed),
                me->prepare_input_ring_full.load(std::memory_order_relaxed),
                me->dispatch_failures.load(std::memory_order_relaxed),
                me->dispatch_unsafe.load(std::memory_order_relaxed),
                me->dispatch_row_ring_full.load(std::memory_order_relaxed));
}

} // namespace Vulkan::V2Ready
