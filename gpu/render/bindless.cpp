// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/bindless.h"

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>
#include <vector>

#include "common/assert.h"
#include "render/pipeline.h"
#include "render/scheduler.h"
#include "render/shader_v2.h"
#include "resources/ready_value_epoch.h"
#include "shim/bb_env.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"

namespace Vulkan::Bindless {

bool Requested() {
    static const bool on = !bb_env_off("BB_V2_BINDLESS");
    return on;
}

bool ReadyTickWanted() {
    static const bool on = !bb_env_off("BB_BINDLESS_READY_TICK");
    return on;
}

namespace {

/// BB_BINDLESS_TICK_CHECK=1: count (and print the first few) releases whose retire tick the GPU
/// already passed while the Port was still recording: such a slot may be handed out again at
/// once, while the commands recorded after the retire tick may still run.
bool TickCheckWanted() {
    static const bool on = bb_env_on("BB_BINDLESS_TICK_CHECK") != 0;
    return on;
}

std::atomic<u64> g_release_epoch{1};

using Shader::AbiV2::BindlessImageKind;
using Shader::AbiV2::BindlessImageKindCount;

struct ViewSlots {
    /// The live (view, layout) keys of this view in each image array, so a destroyed view can
    /// retire all of them. A view normally has one or two layouts (sampled, general/feedback).
    std::array<std::vector<u64>, BindlessImageKindCount> keys;
};

struct State {
    const Instance* instance = nullptr;
    vk::Device device;
    vk::DescriptorSetLayout layout;
    vk::DescriptorPool pool;
    vk::DescriptorSet set;
    /// The slot-0 sampler for an unreadable S#: a null sampler is not a valid descriptor.
    vk::Sampler fallback_sampler;
    std::mutex mutex;
    std::array<std::unique_ptr<IndexPool>, BindlessImageKindCount> images;
    std::unique_ptr<IndexPool> samplers;
    tsl::robin_map<u64, ViewSlots> view_slots;
    tsl::robin_map<u64, u32> external_view_ids;
    u32 next_external_id = 0x80000000u;
    std::atomic<u64> tick{1};
    std::atomic<u64> gpu_tick{0};
    /// BB_BINDLESS_TICK_CHECK: the newest recording position PollGpu saw (not the retire tick:
    /// the question is whether the GPU had caught up with what was being recorded).
    std::atomic<u64> recording_tick{0};
    u64 collected_gpu_tick = 0;
    bool ready = false;
};

State* state = nullptr;
std::mutex init_mutex;

u64 HandleBits(vk::Sampler sampler) {
    return u64(static_cast<VkSampler>(sampler));
}

vk::ImageLayout NullImageLayout(BindlessImageKind kind) {
    return (kind == BindlessImageKind::Depth2D || kind == BindlessImageKind::Depth2DArray)
               ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
               : vk::ImageLayout::eShaderReadOnlyOptimal;
}

/// A pool that ran out is a visible limit, not a silent black texture: count it, say it once,
/// and let every later bind still name slot 0.
void NotePoolFull(const char* what, u32 capacity) {
    BbStats::v2_bindless_pool_full.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<bool> told{false};
    if (!told.exchange(true, std::memory_order_relaxed)) {
        std::printf("V2 bindless: %s pool full (%u slots), the extra binds use slot 0\n", what,
                    capacity);
    }
}

void WriteImage(State& s, BindlessImageKind kind, u32 index, vk::ImageView view,
                vk::ImageLayout layout) {
    const vk::DescriptorImageInfo info{
        .sampler = VK_NULL_HANDLE,
        .imageView = view,
        .imageLayout = layout,
    };
    const vk::WriteDescriptorSet write{
        .dstSet = s.set,
        .dstBinding = Shader::AbiV2::BindlessImageBinding(kind),
        .dstArrayElement = index,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eSampledImage,
        .pImageInfo = &info,
    };
    s.device.updateDescriptorSets(write, {});
}

void WriteSampler(State& s, u32 index, vk::Sampler sampler) {
    const vk::DescriptorImageInfo info{
        .sampler = sampler,
        .imageView = VK_NULL_HANDLE,
        .imageLayout = vk::ImageLayout::eUndefined,
    };
    const vk::WriteDescriptorSet write{
        .dstSet = s.set,
        .dstBinding = Shader::AbiV2::BindlessSamplerBinding,
        .dstArrayElement = index,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eSampler,
        .pImageInfo = &info,
    };
    s.device.updateDescriptorSets(write, {});
}

/// Slots the GPU is done with become free; their descriptors were already cleared when the
/// handle went away, this is the second half of the handshake.
void Collect(State& s) {
    const u64 known = s.gpu_tick.load(std::memory_order_acquire);
    if (known == s.collected_gpu_tick) {
        return;
    }
    s.collected_gpu_tick = known;
    std::vector<u32> freed;
    for (u32 i = 0; i < BindlessImageKindCount; ++i) {
        const auto kind = BindlessImageKind(i);
        s.images[i]->Collect(known, &freed);
        for (const u32 index : freed) {
            WriteImage(s, kind, index, VK_NULL_HANDLE, NullImageLayout(kind));
        }
        freed.clear();
    }
    s.samplers->Collect(known, &freed);
    for (const u32 index : freed) {
        WriteSampler(s, index, s.fallback_sampler);
    }
}

/// The key of one element: the view and the layout its descriptor names. The layout is part of
/// the key because an element's descriptor is written once and never while commands may still
/// name it: a different layout is another element.
u64 ImageKey(u64 view_id, vk::ImageLayout layout) {
    return (view_id << 32) | u64(static_cast<u32>(layout));
}

} // namespace

bool Initialize(const Instance& instance) {
    if (!Requested()) {
        return false;
    }
    std::scoped_lock lock{init_mutex};
    if (state != nullptr && state->ready) {
        return true;
    }
    if (!instance.SupportsBindless()) {
        std::printf("V2 bindless: the device lacks descriptor indexing or the array limits\n");
        return false;
    }
    auto created = std::make_unique<State>();
    created->instance = &instance;
    created->device = instance.GetDevice();

    const vk::ShaderStageFlags stage_flags =
        ShaderV2::ReadyWanted()
            ? (ShaderV2::ReadyGeomTessWanted()
                   ? AllGraphicsStageBits
                   : (vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment))
            : vk::ShaderStageFlags(vk::ShaderStageFlagBits::eFragment);
    std::array<vk::DescriptorSetLayoutBinding, BindlessImageKindCount + 1> bindings{};
    std::array<vk::DescriptorBindingFlags, BindlessImageKindCount + 1> binding_flags{};
    for (u32 i = 0; i < BindlessImageKindCount; ++i) {
        bindings[i] = vk::DescriptorSetLayoutBinding{
            .binding = Shader::AbiV2::BindlessImageBinding(BindlessImageKind(i)),
            .descriptorType = vk::DescriptorType::eSampledImage,
            .descriptorCount = Shader::AbiV2::BindlessImageCapacity[i],
            .stageFlags = stage_flags,
        };
        binding_flags[i] = vk::DescriptorBindingFlagBits::eUpdateAfterBind |
                           vk::DescriptorBindingFlagBits::ePartiallyBound;
    }
    bindings[BindlessImageKindCount] = vk::DescriptorSetLayoutBinding{
        .binding = Shader::AbiV2::BindlessSamplerBinding,
        .descriptorType = vk::DescriptorType::eSampler,
        .descriptorCount = Shader::AbiV2::BindlessSamplerCapacity,
        .stageFlags = stage_flags,
    };
    binding_flags[BindlessImageKindCount] = vk::DescriptorBindingFlagBits::eUpdateAfterBind |
                                            vk::DescriptorBindingFlagBits::ePartiallyBound;
    const vk::DescriptorSetLayoutBindingFlagsCreateInfo flags{
        .bindingCount = u32(binding_flags.size()),
        .pBindingFlags = binding_flags.data(),
    };
    auto [layout_result, layout] = created->device.createDescriptorSetLayoutUnique({
        .pNext = &flags,
        // Required with UPDATE_AFTER_BIND binding flags (VUID-VkDescriptorSetLayoutCreateInfo-
        // flags-03000); the pool at the allocation site carries the same bit.
        .flags = vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data(),
    });
    if (layout_result != vk::Result::eSuccess) {
        std::printf("V2 bindless: set layout: %s\n", vk::to_string(layout_result).c_str());
        return false;
    }
    created->layout = *layout;
    layout.release();
    std::array<vk::DescriptorPoolSize, BindlessImageKindCount + 1> sizes{};
    for (u32 i = 0; i < BindlessImageKindCount; ++i) {
        sizes[i] = vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage,
                                          Shader::AbiV2::BindlessImageCapacity[i]};
    }
    sizes[BindlessImageKindCount] =
        vk::DescriptorPoolSize{vk::DescriptorType::eSampler,
                               Shader::AbiV2::BindlessSamplerCapacity};
    auto [pool_result, pool] = created->device.createDescriptorPoolUnique({
        .flags = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind,
        .maxSets = 1,
        .poolSizeCount = u32(sizes.size()),
        .pPoolSizes = sizes.data(),
    });
    if (pool_result != vk::Result::eSuccess) {
        std::printf("V2 bindless: pool: %s\n", vk::to_string(pool_result).c_str());
        return false;
    }
    created->pool = *pool;
    pool.release();
    const vk::DescriptorSetLayout set_layouts[1]{created->layout};
    auto [set_result, set] = created->device.allocateDescriptorSets({
        .descriptorPool = created->pool,
        .descriptorSetCount = 1,
        .pSetLayouts = set_layouts,
    });
    if (set_result != vk::Result::eSuccess) {
        std::printf("V2 bindless: set: %s\n", vk::to_string(set_result).c_str());
        return false;
    }
    created->set = set.front();

    for (u32 i = 0; i < BindlessImageKindCount; ++i) {
        created->images[i] = std::make_unique<IndexPool>(Shader::AbiV2::BindlessImageCapacity[i]);
    }
    created->samplers = std::make_unique<IndexPool>(Shader::AbiV2::BindlessSamplerCapacity);
    // Slot 0 is the fallback an unreadable T#/S# names: a null image view is the robustness2
    // null descriptor, but RADV dereferences a null VkSampler in a SAMPLER descriptor.
    const auto [sampler_result, fallback] = created->device.createSampler({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    });
    if (sampler_result != vk::Result::eSuccess) {
        std::printf("V2 bindless: fallback sampler: %s\n", vk::to_string(sampler_result).c_str());
        return false;
    }
    created->fallback_sampler = fallback;
    for (u32 i = 0; i < BindlessImageKindCount; ++i) {
        const auto kind = BindlessImageKind(i);
        WriteImage(*created, kind, 0, VK_NULL_HANDLE, NullImageLayout(kind));
    }
    WriteSampler(*created, 0, fallback);
    created->ready = true;
    state = created.release();
    std::printf("V2 bindless: images %u in %u arrays, samplers %u, set %u\n",
                Shader::AbiV2::BindlessImageCapacityTotal, Shader::AbiV2::BindlessImageKindCount,
                Shader::AbiV2::BindlessSamplerCapacity, Shader::AbiV2::BindlessSet);
    return true;
}

bool Available() {
    return state != nullptr && state->ready;
}

vk::DescriptorSetLayout Layout() {
    return Available() ? state->layout : vk::DescriptorSetLayout{};
}

vk::DescriptorSet Set() {
    return Available() ? state->set : vk::DescriptorSet{};
}

namespace {

u32 AcquireImageLocked(State& s, BindlessImageKind kind, u64 view_id, vk::ImageView view,
                       vk::ImageLayout layout, bool* created) {
    const u32 kind_index = u32(kind);
    Collect(s);
    bool new_slot = false;
    const u32 index = s.images[kind_index]->Acquire(ImageKey(view_id, layout), &new_slot);
    if (index == InvalidIndex) {
        NotePoolFull("image", s.images[kind_index]->Capacity());
        return InvalidIndex;
    }
    if (!new_slot) {
        return index;
    }
    WriteImage(s, kind, index, view, layout);
    auto& keys = s.view_slots[view_id].keys[kind_index];
    if (created != nullptr) {
        *created = true;
        // The first layout of a view is not a "layout change": the statistics of step 2 count
        // binds that needed another element because this view was already sampled elsewhere.
        if (!keys.empty()) {
            BbStats::v2_bindless_relayouts.fetch_add(1, std::memory_order_relaxed);
        }
    }
    keys.push_back(ImageKey(view_id, layout));
    return index;
}

/// BB_BINDLESS_TICK_CHECK: a release whose retire tick is not newer than the GPU's known tick
/// may be collected (and its index reused) at the very next Acquire. `live` additionally says
/// the Port was still recording beyond the GPU at the last PollGpu, so commands that could name
/// the slot may be in flight.
void NoteRetireCheck(State& s, u64 tick, bool sampler) {
    const u64 gpu = s.gpu_tick.load(std::memory_order_relaxed);
    if (tick > gpu) {
        return;
    }
    (sampler ? BbStats::v2_bindless_stale_retire_smp : BbStats::v2_bindless_stale_retire_img)
        .fetch_add(1, std::memory_order_relaxed);
    const u64 recording = s.recording_tick.load(std::memory_order_relaxed);
    if (recording <= gpu) {
        return;
    }
    BbStats::v2_bindless_stale_retire_live.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<u32> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::printf("Bindless tick check: %s slot retired at tick %llu <= GPU %llu while recording "
                    "%llu; it may be reused before the GPU passed the recording\n",
                    sampler ? "sampler" : "image", (unsigned long long)tick,
                    (unsigned long long)gpu, (unsigned long long)recording);
        std::fflush(stdout);
    }
}

/// Releases every bindless slot of a view. True when a slot was actually freed (and may be
/// handed out again, which is what invalidates a cached index). `clear_now`: write the null
/// element before the caller destroys the view.
///
/// A guest view is released from TextureCache's DeferOperation, which runs only once the GPU
/// finished the tick captured at the deletion; the image is already untracked and unregistered
/// there, so no draw recorded after the deletion can resolve it, and the view handle is destroyed
/// right after this call. With BB_BINDLESS_READY_TICK the element may therefore keep the old view
/// until Collect clears it: no submitted command names the slot, and Collect runs before the
/// index is handed out again (past the recording tick in the same mode).
bool ReleaseViewLocked(State& s, u64 view_id, bool clear_now) {
    const auto it = s.view_slots.find(view_id);
    if (it == s.view_slots.end()) {
        return false;
    }
    const u64 tick = s.tick.load(std::memory_order_relaxed);
    const bool check = TickCheckWanted();
    bool released = false;
    for (u32 i = 0; i < BindlessImageKindCount; ++i) {
        const auto kind = BindlessImageKind(i);
        for (const u64 key : it->second.keys[i]) {
            const u32 index = s.images[i]->ReleaseKey(key, tick);
            if (index != InvalidIndex) {
                released = true;
                if (check) {
                    NoteRetireCheck(s, tick, false);
                }
                if (clear_now) {
                    // The handle dies now; the element must not name it even for the few frames
                    // before Collect hands the index out again.
                    WriteImage(s, kind, index, VK_NULL_HANDLE, NullImageLayout(kind));
                }
            }
        }
    }
    s.view_slots.erase(it);
    return released;
}

} // namespace

u32 AcquireImage(Shader::AbiV2::BindlessImageKind kind, u64 view_id, vk::ImageView view,
                 vk::ImageLayout layout, bool* created) {
    if (created != nullptr) {
        *created = false;
    }
    if (!Available() || !view || view_id == 0) {
        return InvalidIndex;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    return AcquireImageLocked(s, kind, view_id, view, layout, created);
}

u32 AcquireExternalImage(Shader::AbiV2::BindlessImageKind kind, vk::ImageView view,
                         vk::ImageLayout layout, bool* created) {
    if (created != nullptr) {
        *created = false;
    }
    if (!Available() || !view) {
        return InvalidIndex;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    const u64 handle = u64(static_cast<VkImageView>(view));
    auto [it, inserted] = s.external_view_ids.emplace(handle, 0u);
    if (inserted) {
        if (s.next_external_id < 0x80000000u) {
            s.next_external_id = 0x80000000u;
        }
        it.value() = s.next_external_id++;
    }
    return AcquireImageLocked(s, kind, it->second, view, layout, created);
}

u32 AcquireSampler(u64 key, vk::Sampler sampler) {
    if (!Available() || !sampler || key == 0) {
        return InvalidIndex;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    Collect(s);
    bool created = false;
    const u32 index = s.samplers->Acquire(key, &created);
    if (index == InvalidIndex) {
        NotePoolFull("sampler", s.samplers->Capacity());
        return InvalidIndex;
    }
    if (created) {
        WriteSampler(s, index, sampler);
    }
    return index;
}

void ReleaseView(u64 view_id) {
    if (!Available() || view_id == 0) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    // The epoch is what invalidates a cached index: bump it only when the pool can hand the
    // slot out again. A release of a view that held none (the guest drops an image the binder
    // never sampled) must not wipe every v2 binding memo for the next frame.
    // BB_BINDLESS_READY_TICK: this call runs from the deferred image cleanup (the GPU finished
    // the submission the view was last recorded in), so the element may stay until Collect.
    if (ReleaseViewLocked(s, view_id, !ReadyTickWanted())) {
        g_release_epoch.fetch_add(1, std::memory_order_relaxed);
        // The Ready registry's memos hold bindless indices: a released slot invalidates them,
        // and its memo stamp carries that (the memo hit does not read the release epoch).
        BbResources::ReadyValues::NoteMemoEpoch();
    }
}

void ReleaseExternalView(vk::ImageView view) {
    if (!Available() || !view) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    const auto it = s.external_view_ids.find(u64(static_cast<VkImageView>(view)));
    if (it == s.external_view_ids.end()) {
        return;
    }
    const u32 view_id = it->second;
    s.external_view_ids.erase(it);
    // Host-owned views are destroyed right after this call (the upscaler's view cache rotates
    // them without waiting for the GPU), so the element must be cleared now. BB_BINDLESS_READY_TICK
    // still invalidates every memo that cached the slot index: the external id range can hand
    // the slot to another view while a recorded command still names the old element.
    const bool released = ReleaseViewLocked(s, view_id, true);
    if (released && ReadyTickWanted()) {
        g_release_epoch.fetch_add(1, std::memory_order_relaxed);
        BbResources::ReadyValues::NoteMemoEpoch();
    }
}

void ReleaseSampler(vk::Sampler sampler) {
    if (!Available() || !sampler) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    const u64 tick = s.tick.load(std::memory_order_relaxed);
    const u32 index = s.samplers->ReleaseKey(HandleBits(sampler), tick);
    if (index != InvalidIndex) {
        if (TickCheckWanted()) {
            NoteRetireCheck(s, tick, true);
        }
        g_release_epoch.fetch_add(1, std::memory_order_relaxed);
        BbResources::ReadyValues::NoteMemoEpoch();
        // The sampler cache destroys the handle right after this call, so the element must not
        // keep naming it (a sampler descriptor with a dead VkSampler hangs RADV). Only the slot's
        // reuse is deferred: with BB_BINDLESS_READY_TICK it waits for the recording tick.
        WriteSampler(s, index, s.fallback_sampler);
    }
}

u64 ReleaseEpoch() noexcept {
    return g_release_epoch.load(std::memory_order_relaxed);
}

void NotifyTick(u64 tick) {
    if (state != nullptr) {
        // Monotonic: a pass worker (or a publisher running in order later) may report an older
        // recording position after the sequencer reported a newer one, and a retire tick that
        // falls backwards would let a slot be reused under commands already recorded.
        u64 known = state->tick.load(std::memory_order_relaxed);
        while (known < tick &&
               !state->tick.compare_exchange_weak(known, tick, std::memory_order_relaxed)) {
        }
    }
}

void NotifyGpuTick(u64 tick) {
    if (state != nullptr) {
        u64 known = state->gpu_tick.load(std::memory_order_relaxed);
        while (known < tick &&
               !state->gpu_tick.compare_exchange_weak(known, tick, std::memory_order_release)) {
        }
    }
}

void PollGpu(Scheduler& scheduler) {
    if (!Available()) {
        return;
    }
    const u64 submitted = scheduler.CurrentTick();
    if (TickCheckWanted()) {
        state->recording_tick.store(submitted, std::memory_order_relaxed);
    }
    if (submitted <= 1) {
        return;
    }
    const u64 target = submitted - 1; // the newest tick that may have reached the GPU
    u64 known = state->gpu_tick.load(std::memory_order_relaxed);
    if (known >= target || !scheduler.IsFree(known + 1)) {
        return;
    }
    // Binary search the newest reached tick; the timeline's read is throttled, so the probes
    // after the first one cost an atomic load.
    u64 free = known + 1;
    u64 busy = target + 1; // never checked: the invariant is IsFree(free), !IsFree(busy)
    while (busy - free > 1) {
        const u64 mid = free + (busy - free) / 2;
        if (scheduler.IsFree(mid)) {
            free = mid;
        } else {
            busy = mid;
        }
    }
    NotifyGpuTick(free);
}

} // namespace Vulkan::Bindless
