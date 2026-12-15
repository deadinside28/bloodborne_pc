// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: GPU-side "ready" draw state manager (BB_V2_READY).
#include "render/v2_ready.h"
#include "render/v2_ready_gpu_prep.h"
#include "render/v2_ready_ce.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "buffers/buffer.h"
#include "buffers/buffer_cache.h"
#include "common/assert.h"
#include "render/bindless.h"
#include "render/pipeline.h"
#include "render/rasterizer.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/shader_v2.h"
#include "render/v2_ready_ce_ring.h"
#include "render/v2_ready_cpu.h"
#include "render/v2_ready_index_block.h"
#include "resources/ready_bindless_index.h"
#include "resources/ready_value_epoch.h"
#include "resources/ready_value_registry.h"
#include "shader/abi_v2/ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "shader/info.h"
#include "shader/profile.h"
#include "shim/bb_env.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"
#include "vulkan/staging_pool.h"
// After the Vulkan headers of the video core (their configuration).
#include "layer/bblayer_gpu_memory.h"

namespace Vulkan::V2Ready {

namespace {

using namespace Shader::AbiV2;

static_assert((u64{1} << (36 - ReadyCeChunkShift)) == ReadyCeChunkCount);
static_assert((Shader::PageTableSpan >> ReadyCeChunkShift) == ReadyCeChunkCount);

struct PendingImgKey {
    std::array<u32, 8> tsharp{};
    u32 spec_key = 0;
    bool operator==(const PendingImgKey&) const = default;
};

struct PendingImgHash {
    size_t operator()(const PendingImgKey& k) const noexcept {
        return size_t(ReadyHashTSharp(k.tsharp, k.spec_key)) ^ (size_t(k.tsharp[0]) << 32);
    }
};

struct PendingSmpKey {
    std::array<u32, 4> ssharp{};
    u32 spec_key = 0;
    bool operator==(const PendingSmpKey&) const = default;
};

struct PendingSmpHash {
    size_t operator()(const PendingSmpKey& k) const noexcept {
        return size_t(ReadyHashSSharp(k.ssharp, k.spec_key)) ^ (size_t(k.ssharp[0]) << 32);
    }
};

struct RetiredTable {
    u64 tick = 0;
    vk::DescriptorPool pool{};
    vk::DescriptorSet set{};
    std::unique_ptr<VideoCore::Buffer> buffer;
};

struct State {
    const Instance* instance = nullptr;
    Scheduler* scheduler = nullptr;
    Runtime* runtime = nullptr;
    VideoCore::BufferCache* buffer_cache = nullptr;

    vk::UniqueDescriptorSetLayout empty_set0_layout;
    vk::UniqueDescriptorSetLayout layout;
    vk::UniquePipelineLayout pipeline_layout;
    std::vector<vk::UniqueDescriptorPool> pools;
    vk::DescriptorPool current_pool{};
    u32 pool_alloc_count = 0;
    vk::DescriptorPool set_pool{};
    vk::DescriptorSet set{};
    std::vector<RetiredTable> retired_tables;

    std::unique_ptr<VideoCore::Buffer> image_table_buffer;
    std::unique_ptr<VideoCore::Buffer> sampler_table_buffer;
    std::unique_ptr<VideoCore::Buffer> control_buffer;
    vk::DeviceAddress zero_bda = 0;

    std::mutex mutex;
    std::atomic<u32> current_epoch{1};
    std::atomic<u32> published_epoch{1};
    std::atomic<u32> published_table_masks{
        ReadyPackTableMasks(ReadyImageSets - 1u, ReadySamplerSets - 1u)};
    std::atomic<u32> extra_epoch_salt{0};
    std::atomic<u64> warmup_epoch{1};
    std::atomic<u64> invalidation_epoch{1};
    std::atomic<bool> has_unready_programs{false};
    std::atomic<bool> context_unavailable_atomic{false};
    std::atomic<bool> has_pending_admissions{false};
    std::atomic<bool> dirty_or_pending_flush{false};
    std::atomic<bool> scene_mip_bias_active{false};
    std::atomic<u32> scene_mip_bias_bits{0};
    std::atomic<u64> published_seq{0};

    u32 image_sets = ReadyImageSets;
    u32 sampler_sets = ReadySamplerSets;
    bool context_unavailable = false;
    bool gpu_flat_usable = false;
    /// BB_V2_GPU_FLAT_PREP: the compute prep's verify control buffer; binding 4 is rewritten with
    /// every Set 2 reallocation, when the descriptor set itself changes.
    const VideoCore::Buffer* gpu_prep_control = nullptr;
    bool dirty_any = false;
    bool epoch_dirty = false;
    bool mask_dirty = false;
    bool table_needs_zero = false;
    bool image_table_needs_realloc = false;
    bool sampler_table_needs_realloc = false;

    u64 reg_seq = 0;
    std::atomic<u64> reg_seq_published{0};
    u64 dirty_max_seq = 0;
    u64 staged_published_seq = 0;
    std::unordered_map<PendingImgKey, u64, PendingImgHash> pending_image_map;
    std::unordered_map<PendingSmpKey, u64, PendingSmpHash> pending_sampler_map;
    std::vector<PendingImageSlot> pending_images;
    std::vector<PendingSamplerSlot> pending_samplers;

    std::vector<ReadyImageEntry> shadow_images;
    std::vector<ReadySamplerEntry> shadow_samplers;
    std::vector<VideoCore::ImageId> image_tags;
    std::unordered_map<u32, std::unordered_set<u32>> image_refs;
    std::unordered_set<u64> unready_programs;
    std::vector<u8> dirty_image_buckets;
    std::vector<u8> dirty_sampler_buckets;

    // Stage-5 runtime tracking:
    std::atomic<bool> bound_this_pass{false};
    CeTracker ce;
    std::mutex modified_mutex;
    std::unordered_set<u32> written_targets;
    std::unordered_set<u32> modified_images;
    std::atomic<bool> modified_images_pending{false};
    std::atomic<bool> written_targets_pending{false};
    /// Re-arms the per-thread write dedup below, once a collect has consumed the written set; the
    /// by-value registry's memo no longer reads it (it keys on the per-image generation).
    std::atomic<u64> written_targets_gen{1};
    std::atomic<u32> registered_image_count{0};

    static constexpr u32 kBackedMemoSlots = 16384;
    std::unique_ptr<std::atomic<u64>[]> backed_memo;
    std::atomic<BackingCheckFn> test_backing_fn{nullptr};

    u64 harvested_misses = 0;
    u64 harvested_index_mismatch = 0;
    u64 harvested_flat_mismatch = 0;
    /// BB_V2_READY_TSHARP_INDEX: the flag is on and the push limit covers ReadyPushData.
    bool index_usable = false;
    /// BB_V2_READY_FLAT_ROOTS: the index block is usable and the push limit covers the flat BDA.
    bool flat_usable = false;
    bool ready = false;
};

State* state = nullptr;

std::atomic<u64> stat_selections_ready{0};
std::atomic<u64> stat_selections_fallback{0};
std::atomic<u64> stat_draws_ready{0};
std::atomic<u64> stat_draws_fallback{0};
std::atomic<u64> stat_record_fallbacks{0};
std::atomic<u64> stat_misses{0};
std::mutex reason_mutex;
std::map<std::string, u64> fallback_reasons;
ReadyVerifyMiss last_verify_miss{};
/// Serialises PrintSummary with Shutdown: the window thread prints on close and then calls
/// std::_Exit, while the main thread may be tearing down the state and the prep buffers both
/// of them read.
std::mutex summary_mutex;
/// Guards last_verify_miss between HarvestVerifyMisses (render thread) and PrintSummary.
std::mutex verify_miss_mutex;

// BB_V2_READY_B_COUNTERS: the cost of PreparePass and why each call happened. The atomics are
// only touched behind BCounters(); Print exchanges them per frame-stats window.
bool BCounters() {
    static const bool on = bb_env_on("BB_V2_READY_B_COUNTERS");
    return on;
}
struct PrepareCallCounters {
    std::atomic<u64> calls[u32(PrepareSite::Count)]{};
    std::atomic<u64> ended_pass[u32(PrepareSite::Count)]{};
    std::atomic<u64> not_rendering[u32(PrepareSite::Count)]{};
    std::atomic<u64> will_begin[u32(PrepareSite::Count)]{};
    std::atomic<u64> pending[u32(PrepareSite::Count)]{};
    std::atomic<u64> epoch[u32(PrepareSite::Count)]{};
    std::atomic<u64> pending_bits[6]{};
    std::atomic<u64> layer_updated{0};
    std::atomic<u64> published_slots{0};
    std::atomic<u64> flush_work{0};
    std::atomic<u64> barriers{0};
    std::atomic<u64> idle_calls{0};
    std::atomic<u64> layer_calls{0};   ///< calls that ran the page-table step
    std::atomic<u64> publish_calls{0}; ///< calls that ran PublishReadyResources
    std::atomic<u64> flush_calls{0};   ///< calls that ran FlushDirtyTables
    std::atomic<u64> ticks_layer{0};
    std::atomic<u64> ticks_publish{0};
    std::atomic<u64> ticks_flush{0};
    std::atomic<u64> ticks_barrier{0};
};
PrepareCallCounters prepare_counters;

void AddTicks(std::atomic<u64>& counter, u64 start, u64 end) noexcept {
    counter.fetch_add(end - start, std::memory_order_relaxed);
}

// BB_V2_READY_B_PASS_TRACE: who ends render passes between two Ready draws. The observer runs
// inside Scheduler::EndRendering on the recording threads; the map covers the gap since the
// previous Ready draw, so a caller here closed a pass the next Ready draw would have reused.
bool PassTraceEnabled() {
    static const bool on = bb_env_on("BB_V2_READY_B_PASS_TRACE");
    return on;
}
std::mutex pass_trace_mutex;
std::unordered_map<void*, u64> pass_end_gap;
std::unordered_map<void*, u64> pass_end_window;
u64 pass_end_gap_calls = 0;
u64 pass_gap_draws = 0;
u64 pass_gap_without_end = 0;

void NotePassEndImpl(void* caller) noexcept {
    if (!PassTraceEnabled()) {
        return;
    }
    std::scoped_lock lock{pass_trace_mutex};
    ++pass_end_gap[caller];
    ++pass_end_gap_calls;
}

/// Every input change that can change a registration answer bumps the by-value registry's memo
/// stamp; the memo hit then compares one counter instead of capturing nine atomics.
void NoteTableInvalidated(State& s) noexcept {
    s.invalidation_epoch.fetch_add(1, std::memory_order_release);
    BbResources::ReadyValues::NoteMemoEpoch();
}

void UpdatePendingFlushFlagLocked(State& s) noexcept {
    const bool work = s.dirty_any || s.epoch_dirty || s.mask_dirty || s.table_needs_zero ||
                      s.image_table_needs_realloc || s.sampler_table_needs_realloc ||
                      s.dirty_max_seq != 0 || s.staged_published_seq != 0 ||
                      !s.pending_images.empty() || !s.pending_samplers.empty();
    if (s.dirty_or_pending_flush.exchange(work, std::memory_order_acq_rel) == work) {
        return;
    }
    // A quiet<->busy transition changes what a memo may trust: while a dirty bucket or an epoch
    // sync waits for its publish the direct PreRegister answers Pending, so the stamp moves.
    BbResources::ReadyValues::NoteMemoEpoch();
}

/// A bucket becomes dirty while the flush flag may already be set for another reason: the memo of a
/// key in that bucket moves from PublishedEligible to Pending even though the flag does not
/// transition, so the stamp must move here too. Over-invalidating is safe; leaving a memo keyed on
/// a stale PublishedEligible is not.
void NoteBucketDirty(std::vector<u8>& buckets, u32 bucket) noexcept {
    if (buckets[bucket] != 0) {
        return;
    }
    buckets[bucket] = 1;
    BbResources::ReadyValues::NoteMemoEpoch();
}

u64 NextRegSeq(State& s) noexcept {
    const u64 seq = ++s.reg_seq;
    s.reg_seq_published.store(seq, std::memory_order_release);
    BbResources::ReadyValues::NoteMemoEpoch();
    return seq;
}

void ReclaimRetiredLocked(State& s) {
    if (s.scheduler == nullptr || s.instance == nullptr || s.retired_tables.empty()) {
        return;
    }
    const vk::Device device = s.instance->GetDevice();
    for (auto it = s.retired_tables.begin(); it != s.retired_tables.end();) {
        if (it->tick == 0 || s.scheduler->IsFree(it->tick)) {
            if (it->set && it->pool) {
                (void)device.freeDescriptorSets(it->pool, it->set);
            }
            it = s.retired_tables.erase(it);
        } else {
            ++it;
        }
    }
}

void EnsureEpochLocked(State& s) {
    const u32 bindless_ep = s.scheduler != nullptr ? u32(Bindless::ReleaseEpoch()) : 0u;
    const u32 epoch = bindless_ep + 1u + s.extra_epoch_salt.load(std::memory_order_acquire);
    if (epoch == s.current_epoch.load(std::memory_order_relaxed)) {
        return;
    }
    s.current_epoch.store(epoch, std::memory_order_release);
    s.warmup_epoch.fetch_add(1, std::memory_order_release);
    NoteTableInvalidated(s);
    s.context_unavailable = false;
    s.context_unavailable_atomic.store(false, std::memory_order_release);
    std::fill(s.shadow_images.begin(), s.shadow_images.end(), ReadyImageEntry{});
    std::fill(s.shadow_samplers.begin(), s.shadow_samplers.end(), ReadySamplerEntry{});
    std::fill(s.image_tags.begin(), s.image_tags.end(), VideoCore::ImageId{});
    s.image_refs.clear();
    // BB_V2_READY_TSHARP_INDEX: every mirror entry was resolved under the old epoch; the GPU
    // table it described is gone, so drop the keys instead of keeping stale ones forever.
    DropImageIndices();
    s.registered_image_count.store(0, std::memory_order_release);
    std::fill(s.dirty_image_buckets.begin(), s.dirty_image_buckets.end(), u8{0});
    std::fill(s.dirty_sampler_buckets.begin(), s.dirty_sampler_buckets.end(), u8{0});
    s.table_needs_zero = true;
    s.dirty_any = true;
    s.epoch_dirty = true;
    UpdatePendingFlushFlagLocked(s);
}

void TagImageLocked(State& s, u32 slot, VideoCore::ImageId image_id) {
    if (const auto old = s.image_tags[slot]; old) {
        auto it = s.image_refs.find(old.index);
        if (it != s.image_refs.end()) {
            it->second.erase(slot);
            if (it->second.empty()) {
                s.image_refs.erase(it);
            }
        }
    }
    s.image_tags[slot] = image_id;
    if (image_id) {
        s.image_refs[image_id.index].insert(slot);
    }
    s.registered_image_count.store(u32(s.image_refs.size()), std::memory_order_release);
}

const ReadyImageEntry* FindImageLocked(const State& s, const std::array<u32, 8>& tsharp,
                                       u32 spec_key, u32* out_slot = nullptr,
                                       u32* out_bucket = nullptr) noexcept {
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    const u32 bucket = ReadyHashTSharp(tsharp, spec_key) & (s.image_sets - 1u);
    const u32 base = bucket * ReadyImageWays;
    for (u32 w = 0; w < ReadyImageWays; ++w) {
        const auto& e = s.shadow_images[base + w];
        const bool alive = e.epoch == cur_epoch && (e.flags & ReadyEntryValid) != 0;
        if (alive && e.spec_key == spec_key && e.tsharp == tsharp) {
            if (out_slot != nullptr) {
                *out_slot = base + w;
            }
            if (out_bucket != nullptr) {
                *out_bucket = bucket;
            }
            return &e;
        }
    }
    return nullptr;
}

const ReadySamplerEntry* FindSamplerLocked(const State& s, const std::array<u32, 4>& ssharp,
                                           u32 spec_key, u32* out_slot = nullptr,
                                           u32* out_bucket = nullptr) noexcept {
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    const u32 bucket = ReadyHashSSharp(ssharp, spec_key) & (s.sampler_sets - 1u);
    const u32 base = bucket * ReadySamplerWays;
    for (u32 w = 0; w < ReadySamplerWays; ++w) {
        const auto& e = s.shadow_samplers[base + w];
        const bool alive = e.epoch == cur_epoch && (e.flags & ReadyEntryValid) != 0;
        if (alive && e.spec_key == spec_key && e.ssharp == ssharp) {
            if (out_slot != nullptr) {
                *out_slot = base + w;
            }
            if (out_bucket != nullptr) {
                *out_bucket = bucket;
            }
            return &e;
        }
    }
    return nullptr;
}

bool GrowImageTableLocked(State& s) {
    if (s.image_sets >= ReadyMaxImageSets) {
        return false;
    }
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    u32 new_sets = s.image_sets * 2u;
    while (new_sets <= ReadyMaxImageSets) {
        std::vector<ReadyImageEntry> new_shadow(u64(new_sets) * ReadyImageWays);
        std::vector<VideoCore::ImageId> new_tags(u64(new_sets) * ReadyImageWays);
        std::vector<u8> counts(new_sets, 0);
        bool overflow = false;
        for (u32 slot = 0; slot < s.shadow_images.size(); ++slot) {
            const auto& e = s.shadow_images[slot];
            if (e.epoch != cur_epoch || (e.flags & ReadyEntryValid) == 0) {
                continue;
            }
            const u32 b = ReadyHashTSharp(e.tsharp, e.spec_key) & (new_sets - 1u);
            if (counts[b] >= ReadyImageWays) {
                overflow = true;
                break;
            }
            const u32 dst_slot = b * ReadyImageWays + counts[b]++;
            new_shadow[dst_slot] = e;
            new_tags[dst_slot] = s.image_tags[slot];
        }
        if (!overflow) {
            s.shadow_images = std::move(new_shadow);
            s.image_tags = std::move(new_tags);
            s.image_refs.clear();
            for (u32 slot = 0; slot < s.image_tags.size(); ++slot) {
                if (s.image_tags[slot]) {
                    s.image_refs[s.image_tags[slot].index].insert(slot);
                }
            }
            s.registered_image_count.store(u32(s.image_refs.size()), std::memory_order_release);
            s.image_sets = new_sets;
            s.dirty_image_buckets.assign(new_sets, 0);
            for (u32 b = 0; b < new_sets; ++b) {
                if (counts[b] != 0) {
                    s.dirty_image_buckets[b] = 1;
                }
            }
            s.image_table_needs_realloc = true;
            s.mask_dirty = true;
            s.dirty_any = true;
            s.warmup_epoch.fetch_add(1, std::memory_order_release);
            // Every key's answer is Pending while the realloc waits for its publish, even where the
            // bucket flag above cannot tell the memo: the stamp must move with the request.
            BbResources::ReadyValues::NoteMemoEpoch();
            UpdatePendingFlushFlagLocked(s);
            return true;
        }
        if (new_sets >= ReadyMaxImageSets) {
            break;
        }
        new_sets *= 2u;
    }
    return false;
}

bool GrowSamplerTableLocked(State& s) {
    if (s.sampler_sets >= ReadyMaxSamplerSets) {
        return false;
    }
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    u32 new_sets = s.sampler_sets * 2u;
    while (new_sets <= ReadyMaxSamplerSets) {
        std::vector<ReadySamplerEntry> new_shadow(u64(new_sets) * ReadySamplerWays);
        std::vector<u8> counts(new_sets, 0);
        bool overflow = false;
        for (const auto& e : s.shadow_samplers) {
            if (e.epoch != cur_epoch || (e.flags & ReadyEntryValid) == 0) {
                continue;
            }
            const u32 b = ReadyHashSSharp(e.ssharp, e.spec_key) & (new_sets - 1u);
            if (counts[b] >= ReadySamplerWays) {
                overflow = true;
                break;
            }
            const u32 dst_slot = b * ReadySamplerWays + counts[b]++;
            new_shadow[dst_slot] = e;
        }
        if (!overflow) {
            s.shadow_samplers = std::move(new_shadow);
            s.sampler_sets = new_sets;
            s.dirty_sampler_buckets.assign(new_sets, 0);
            for (u32 b = 0; b < new_sets; ++b) {
                if (counts[b] != 0) {
                    s.dirty_sampler_buckets[b] = 1;
                }
            }
            s.sampler_table_needs_realloc = true;
            s.mask_dirty = true;
            s.dirty_any = true;
            s.warmup_epoch.fetch_add(1, std::memory_order_release);
            BbResources::ReadyValues::NoteMemoEpoch();
            UpdatePendingFlushFlagLocked(s);
            return true;
        }
        if (new_sets >= ReadyMaxSamplerSets) {
            break;
        }
        new_sets *= 2u;
    }
    return false;
}

bool InsertImageLocked(State& s, const std::array<u32, 8>& tsharp, u32 spec_key, u32 bindless_index,
                       VideoCore::ImageId image_id, bool written_target) {
    if (s.context_unavailable) {
        return false;
    }
    const u32 new_flags = ReadyEntryValid | (written_target ? ReadyEntryWrittenTarget : 0u);
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    for (;;) {
        const u32 h = ReadyHashTSharp(tsharp, spec_key);
        const u32 bucket = h & (s.image_sets - 1u);
        const u32 base = bucket * ReadyImageWays;
        u32 free_way = ReadyImageWays;
        for (u32 w = 0; w < ReadyImageWays; ++w) {
            auto& e = s.shadow_images[base + w];
            const bool alive = e.epoch == cur_epoch && (e.flags & ReadyEntryValid) != 0;
            if (alive && e.spec_key == spec_key && e.tsharp == tsharp) {
                if (e.bindless_index == bindless_index && e.flags == new_flags &&
                    s.image_tags[base + w] == image_id) {
                    return true;
                }
                e.bindless_index = bindless_index;
                e.flags = new_flags;
                TagImageLocked(s, base + w, image_id);
                NoteBucketDirty(s.dirty_image_buckets, bucket);
                s.dirty_any = true;
                UpdatePendingFlushFlagLocked(s);
                return true;
            }
            if (!alive && free_way == ReadyImageWays) {
                free_way = w;
            }
        }
        if (free_way < ReadyImageWays) {
            auto& dst = s.shadow_images[base + free_way];
            dst.tsharp = tsharp;
            dst.spec_key = spec_key;
            dst.bindless_index = bindless_index;
            dst.flags = new_flags;
            dst.epoch = cur_epoch;
            TagImageLocked(s, base + free_way, image_id);
            NoteBucketDirty(s.dirty_image_buckets, bucket);
            s.dirty_any = true;
            UpdatePendingFlushFlagLocked(s);
            return true;
        }
        if (!GrowImageTableLocked(s)) {
            s.context_unavailable = true;
            s.context_unavailable_atomic.store(true, std::memory_order_release);
            NoteTableInvalidated(s);
            return false;
        }
    }
    return false;
}

bool InsertSamplerLocked(State& s, const std::array<u32, 4>& ssharp, u32 spec_key,
                         u32 bindless_index) {
    if (s.context_unavailable) {
        return false;
    }
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    for (;;) {
        const u32 h = ReadyHashSSharp(ssharp, spec_key);
        const u32 bucket = h & (s.sampler_sets - 1u);
        const u32 base = bucket * ReadySamplerWays;
        u32 free_way = ReadySamplerWays;
        for (u32 w = 0; w < ReadySamplerWays; ++w) {
            auto& e = s.shadow_samplers[base + w];
            const bool alive = e.epoch == cur_epoch && (e.flags & ReadyEntryValid) != 0;
            if (alive && e.spec_key == spec_key && e.ssharp == ssharp) {
                if (e.bindless_index == bindless_index) {
                    return true;
                }
                e.bindless_index = bindless_index;
                NoteBucketDirty(s.dirty_sampler_buckets, bucket);
                s.dirty_any = true;
                UpdatePendingFlushFlagLocked(s);
                return true;
            }
            if (!alive && free_way == ReadySamplerWays) {
                free_way = w;
            }
        }
        if (free_way < ReadySamplerWays) {
            auto& dst = s.shadow_samplers[base + free_way];
            dst.ssharp = ssharp;
            dst.spec_key = spec_key;
            dst.bindless_index = bindless_index;
            dst.flags = ReadyEntryValid;
            dst.epoch = cur_epoch;
            NoteBucketDirty(s.dirty_sampler_buckets, bucket);
            s.dirty_any = true;
            UpdatePendingFlushFlagLocked(s);
            return true;
        }
        if (!GrowSamplerTableLocked(s)) {
            s.context_unavailable = true;
            s.context_unavailable_atomic.store(true, std::memory_order_release);
            NoteTableInvalidated(s);
            return false;
        }
    }
    return false;
}

vk::DescriptorPool CreateReadyPoolLocked(State& s, vk::Device device) {
    const vk::DescriptorPoolSize pool_size{
        .type = vk::DescriptorType::eStorageBuffer,
        .descriptorCount = 64u * 4u,
    };
    auto [res, pool] = device.createDescriptorPoolUnique({
        .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 64,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    });
    ASSERT_MSG(res == vk::Result::eSuccess, "V2 ready: descriptor pool: {}", vk::to_string(res));
    s.pools.push_back(std::move(pool));
    s.current_pool = *s.pools.back();
    s.pool_alloc_count = 0;
    return s.current_pool;
}

vk::DescriptorSet AllocateReadySetLocked(State& s, vk::Device device, vk::DescriptorPool& out_pool) {
    if (!s.current_pool || s.pool_alloc_count >= 64) {
        CreateReadyPoolLocked(s, device);
    }
    const vk::DescriptorSetLayout set_layout = *s.layout;
    auto [res, sets] = device.allocateDescriptorSets({
        .descriptorPool = s.current_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout,
    });
    if (res == vk::Result::eErrorOutOfPoolMemory || res == vk::Result::eErrorFragmentedPool) {
        CreateReadyPoolLocked(s, device);
        auto retry = device.allocateDescriptorSets({
            .descriptorPool = s.current_pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &set_layout,
        });
        res = retry.result;
        sets = std::move(retry.value);
    }
    ASSERT_MSG(res == vk::Result::eSuccess && sets.size() == 1,
               "V2 ready: allocate descriptor set: {}", vk::to_string(res));
    ++s.pool_alloc_count;
    out_pool = s.current_pool;
    return sets[0];
}

void UpdateSet4Bindings(vk::Device device, vk::DescriptorSet dst_set,
                        const VideoCore::Buffer* pt_buf, const VideoCore::Buffer* img_buf,
                        const VideoCore::Buffer* smp_buf, const VideoCore::Buffer* ctrl_buf,
                        u64 img_bytes, u64 smp_bytes,
                        const VideoCore::Buffer* gpu_prep_ctrl = nullptr) {
    const std::array<vk::DescriptorBufferInfo, 5> buf_infos{{
        {.buffer = pt_buf->Handle(), .offset = 0, .range = pt_buf->SizeBytes() / 2},
        {.buffer = img_buf->Handle(), .offset = 0, .range = img_bytes},
        {.buffer = smp_buf->Handle(), .offset = 0, .range = smp_bytes},
        {.buffer = ctrl_buf->Handle(), .offset = 0, .range = sizeof(ReadyControlBuffer)},
        {.buffer = gpu_prep_ctrl != nullptr ? gpu_prep_ctrl->Handle() : ctrl_buf->Handle(),
         .offset = 0,
         .range = sizeof(ReadyGpuPrepControl)},
    }};
    std::array<vk::WriteDescriptorSet, 5> writes{};
    for (u32 i = 0; i < 5; ++i) {
        writes[i] = vk::WriteDescriptorSet{
            .dstSet = dst_set,
            .dstBinding = i,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &buf_infos[i],
        };
    }
    device.updateDescriptorSets(writes, {});
}

} // namespace

void SetGpuPrepControl(const VideoCore::Buffer* buffer) noexcept {
    if (!Available() || buffer == nullptr) {
        return;
    }
    const vk::DescriptorBufferInfo info{
        .buffer = buffer->Handle(), .offset = 0, .range = sizeof(ReadyGpuPrepControl)};
    const vk::WriteDescriptorSet write{
        .dstSet = state->set,
        .dstBinding = Shader::AbiV2::ReadyGpuPrepControlBinding,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &info,
    };
    state->instance->GetDevice().updateDescriptorSets(write, {});
}

void NotePassEnd(void* caller) noexcept {
    NotePassEndImpl(caller);
}

namespace {

/// BB_V2_READY_TRACE_IMG/SMP: a comma separated list of sharp word0 values, parsed once.
struct TraceWords {
    std::vector<u32> words;
    bool parsed = false;
};

TraceWords& TraceList(const char* name) noexcept {
    static TraceWords image;
    static TraceWords sampler;
    TraceWords& list = std::strcmp(name, "BB_V2_READY_TRACE_SMP") == 0 ? sampler : image;
    if (!list.parsed) {
        list.parsed = true;
        const char* const env = bb_env(name);
        if (env != nullptr) {
            const char* at = env;
            while (*at != '\0') {
                char* end = nullptr;
                const unsigned long value = std::strtoul(at, &end, 0);
                if (end == at) {
                    break;
                }
                list.words.push_back(u32(value));
                at = end;
                while (*at == ',' || *at == ' ') {
                    ++at;
                }
            }
        }
    }
    return list;
}

bool TraceListHas(const char* name, u32 word0) noexcept {
    const auto& words = TraceList(name).words;
    return std::ranges::find(words, word0) != words.end();
}

void TraceLine(std::atomic<u32>& lines, const char* sharp, const char* where, u64 pgm_hash,
               u32 sw_stage, u32 plan_slot, const u32* words, u32 count, u32 spec_key,
               int status) noexcept {
    // Per sharp kind: a sampler trace must not starve the image trace of a mixed run. The
    // bound only keeps a pathologically hot sharp from filling the log.
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 20000) {
        return;
    }
    std::printf("V2 trace %s %s: pgm=%016llx stage=%u slot=%u w0=%#x w1=%#x", sharp, where,
                static_cast<unsigned long long>(pgm_hash), sw_stage, plan_slot, words[0],
                count > 1 ? words[1] : 0u);
    for (u32 i = 2; i < count; ++i) {
        std::printf(" w%u=%#x", i, words[i]);
    }
    std::printf(" spec=%#x status=%d\n", spec_key, status);
}

} // namespace

void TraceImageKey(const char* where, u64 pgm_hash, u32 sw_stage, u32 plan_slot,
                   const std::array<u32, 8>& tsharp, u32 spec_key, int status) noexcept {
    if (!TraceListHas("BB_V2_READY_TRACE_IMG", tsharp[0])) {
        return;
    }
    static std::atomic<u32> lines{0};
    TraceLine(lines, "img", where, pgm_hash, sw_stage, plan_slot, tsharp.data(), 8, spec_key,
              status);
    if (std::strcmp(where, "record") == 0 && state != nullptr) {
        static std::atomic<u32> state_lines{0};
        if (state_lines.fetch_add(1, std::memory_order_relaxed) >= 2000) {
            return;
        }
        State& s = *state;
        std::scoped_lock lock{s.mutex};
        const u32 epoch = s.current_epoch.load(std::memory_order_relaxed);
        if (const auto* e = FindImageLocked(s, tsharp, spec_key)) {
            std::printf("V2 trace img state: found=1 entry_epoch=%u bindless=%u flags=%#x "
                        "epoch=%u published=%u\n",
                        e->epoch, e->bindless_index, e->flags, epoch,
                        s.published_epoch.load(std::memory_order_relaxed));
        } else {
            std::printf("V2 trace img state: found=0 epoch=%u published=%u\n", epoch,
                        s.published_epoch.load(std::memory_order_relaxed));
        }
    }
}

bool TraceImageWanted() noexcept {
    return !TraceList("BB_V2_READY_TRACE_IMG").words.empty();
}

bool TraceSamplerWanted() noexcept {
    return !TraceList("BB_V2_READY_TRACE_SMP").words.empty();
}

void TraceSamplerKey(const char* where, u64 pgm_hash, u32 sw_stage, u32 plan_slot,
                     const std::array<u32, 4>& ssharp, u32 spec_key, int status) noexcept {
    if (!TraceListHas("BB_V2_READY_TRACE_SMP", ssharp[0])) {
        return;
    }
    static std::atomic<u32> lines{0};
    TraceLine(lines, "smp", where, pgm_hash, sw_stage, plan_slot, ssharp.data(), 4, spec_key,
              status);
    if (std::strcmp(where, "record") == 0 && state != nullptr) {
        // The record-time shadow entry: present here but missing on the GPU (a later epoch's
        // miss) is a different bug from never having been registered at all.
        static std::atomic<u32> state_lines{0};
        if (state_lines.fetch_add(1, std::memory_order_relaxed) >= 2000) {
            return;
        }
        State& s = *state;
        std::scoped_lock lock{s.mutex};
        const u32 epoch = s.current_epoch.load(std::memory_order_relaxed);
        if (const auto* e = FindSamplerLocked(s, ssharp, spec_key)) {
            std::printf("V2 trace smp state: found=1 entry_epoch=%u bindless=%u flags=%#x "
                        "epoch=%u published=%u\n",
                        e->epoch, e->bindless_index, e->flags, epoch,
                        s.published_epoch.load(std::memory_order_relaxed));
        } else {
            std::printf("V2 trace smp state: found=0 epoch=%u published=%u\n", epoch,
                        s.published_epoch.load(std::memory_order_relaxed));
        }
    }
}

void Initialize(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                VideoCore::BufferCache& buffer_cache) {
    if (state != nullptr) {
        return;
    }
    if (!ShaderV2::ReadyWanted()) {
        return;
    }
    const char* jitter = bb_env("BB_INF_TAA_JITTER");
    if (jitter && (std::strcmp(jitter, "game") == 0 || std::strtoul(jitter, nullptr, 0) == 5)) {
        // This mode observes camera buffers on stage A; Ready does not enumerate them.
        std::printf("V2 ready: disabled (game jitter requires the camera probe)\n");
        return;
    }
    if (!instance.SupportsBufferDeviceAddress() || !instance.IsShaderInt64Supported()) {
        std::printf("V2 ready: disabled (buffer device addresses or shader int64 unavailable)\n");
        return;
    }
    if (!VideoCore::BufferCache::LayerPagedActive() ||
        buffer_cache.GetBdaPageTableBuffer() == nullptr) {
        std::printf("V2 ready: disabled (paged BDA page table unavailable)\n");
        return;
    }
    if (instance.MaxPushConstants() <
        (IndexRequested() ? Shader::AbiV2::ReadyIndexPushBytes
                          : Shader::AbiV2::ReadyBasePushBytes)) {
        if (IndexRequested() &&
            instance.MaxPushConstants() >= Shader::AbiV2::ReadyBasePushBytes) {
            // The index block alone does not fit: Ready keeps the 168-byte layout and the hash
            // lookup, and the stage state (bit 14) selects no index module.
            std::printf("V2 ready: T#/S# index off (maxPushConstantsSize %u < %u)\n",
                        instance.MaxPushConstants(), Shader::AbiV2::ReadyIndexPushBytes);
        } else {
            std::printf("V2 ready: disabled (maxPushConstantsSize %u < %zu)\n",
                        instance.MaxPushConstants(),
                        IndexRequested() ? size_t(Shader::AbiV2::ReadyIndexPushBytes)
                                         : size_t(Shader::AbiV2::ReadyBasePushBytes));
            return;
        }
    }

    auto created = std::make_unique<State>();
    created->instance = &instance;
    created->scheduler = &scheduler;
    created->runtime = &runtime;
    created->buffer_cache = &buffer_cache;
    created->index_usable =
        IndexRequested() && instance.MaxPushConstants() >= Shader::AbiV2::ReadyIndexPushBytes;
    created->flat_usable = created->index_usable && ShaderV2::ReadyFlatRootsWanted() &&
                           instance.MaxPushConstants() >= Shader::AbiV2::ReadyFlatPushBytes;
    created->gpu_flat_usable = created->flat_usable && ShaderV2::ReadyGpuFlatPrepWanted();
    if (ShaderV2::ReadyFlatRootsWanted() && !created->flat_usable) {
        std::printf("V2 ready: flat roots off (index=%d, maxPushConstantsSize %u < %u)\n",
                    int(created->index_usable), instance.MaxPushConstants(),
                    Shader::AbiV2::ReadyFlatPushBytes);
    }

    VideoCore::Buffer* zero_buf = buffer_cache.GetOrCreateReadyZeroBuffer();
    VideoCore::Buffer* pt_buf = buffer_cache.GetBdaPageTableBuffer();
    if (zero_buf == nullptr || !zero_buf->Valid() || pt_buf == nullptr || !pt_buf->Valid()) {
        std::printf("V2 ready: disabled (page table or zero buffer unavailable)\n");
        return;
    }
    created->zero_bda = zero_buf->BufferDeviceAddress();

    const vk::Device device = instance.GetDevice();
    {
        auto [res, empty] = device.createDescriptorSetLayoutUnique({});
        ASSERT_MSG(res == vk::Result::eSuccess, "V2 ready: empty set 0 layout: {}",
                   vk::to_string(res));
        created->empty_set0_layout = std::move(empty);
    }

    const vk::ShaderStageFlags ready_stages =
        (ShaderV2::ReadyGeomTessWanted()
             ? AllGraphicsStageBits
             : (vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment)) |
        (ShaderV2::ReadyGpuFlatPrepWanted() ? vk::ShaderStageFlagBits::eCompute
                                             : vk::ShaderStageFlags{});
    const std::array<vk::DescriptorSetLayoutBinding, 5> bindings{{
        {.binding = ReadyPageTableBinding,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = ready_stages},
        {.binding = ReadyImageTableBinding,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = ready_stages},
        {.binding = ReadySamplerTableBinding,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = ready_stages},
        {.binding = ReadyControlBinding,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = ready_stages},
        // BB_V2_GPU_FLAT_PREP: the compute prep's verify counters; a graphics module has no such
        // binding, and the binding stays declared (with a placeholder descriptor) when the flag
        // is off.
        {.binding = ReadyGpuPrepControlBinding,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    {
        auto [res, layout] = device.createDescriptorSetLayoutUnique({
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        ASSERT_MSG(res == vk::Result::eSuccess, "V2 ready: set 2 layout: {}", vk::to_string(res));
        created->layout = std::move(layout);
    }

    const std::array<vk::DescriptorSetLayout, 3> set_layouts{
        *created->empty_set0_layout,
        Bindless::Available() ? Bindless::Layout() : *created->empty_set0_layout,
        *created->layout,
    };
    // The compute prep has its own layout and 32-byte range (GpuPrepInitialize): a single range
    // with eCompute here made every graphics push exceed the compute range and trip
    // VUID-vkCmdPushConstants-offset-01796.
    const vk::PushConstantRange push_range{
        .stageFlags = AllGraphicsStageBits,
        .offset = 0,
        .size = created->flat_usable
                    ? u32(Shader::AbiV2::ReadyFlatPushBytes)
                    : created->index_usable ? u32(Shader::AbiV2::ReadyIndexPushBytes)
                                            : u32(Shader::AbiV2::ReadyBasePushBytes),
    };
    {
        auto [res, pipe_layout] = device.createPipelineLayoutUnique({
            .setLayoutCount = static_cast<u32>(set_layouts.size()),
            .pSetLayouts = set_layouts.data(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        });
        ASSERT_MSG(res == vk::Result::eSuccess, "V2 ready: pipeline layout: {}",
                   vk::to_string(res));
        created->pipeline_layout = std::move(pipe_layout);
    }

    (void)CreateReadyPoolLocked(*created, device);
    created->set = AllocateReadySetLocked(*created, device, created->set_pool);

    const u64 image_bytes = u64(created->image_sets) * ReadyImageWays * sizeof(ReadyImageEntry);
    const u64 sampler_bytes = u64(created->sampler_sets) * ReadySamplerWays * sizeof(ReadySamplerEntry);
    created->image_table_buffer = std::make_unique<VideoCore::Buffer>(
        instance, 0, image_bytes, VideoCore::MemoryType::DeviceLocal, "v2 ready images");
    created->sampler_table_buffer = std::make_unique<VideoCore::Buffer>(
        instance, 0, sampler_bytes, VideoCore::MemoryType::DeviceLocal, "v2 ready samplers");
    created->control_buffer = std::make_unique<VideoCore::Buffer>(
        instance, 0, 256u, VideoCore::MemoryType::HostCached, "v2 ready control");
    if (!created->image_table_buffer->Valid() || !created->sampler_table_buffer->Valid() ||
        !created->control_buffer->Valid()) {
        std::printf("V2 ready: disabled (table buffer allocation failed)\n");
        return;
    }

    UpdateSet4Bindings(device, created->set, pt_buf, created->image_table_buffer.get(),
                       created->sampler_table_buffer.get(), created->control_buffer.get(),
                       image_bytes, sampler_bytes);

    // Zero-initialize tables and publish initial control block in GPU stream order.
    runtime.FillBuffer(created->image_table_buffer.get(), 0, image_bytes, 0u);
    runtime.FillBuffer(created->sampler_table_buffer.get(), 0, sampler_bytes, 0u);
    runtime.FillBuffer(created->control_buffer.get(), 0, 256u, 0u);
    ReadyControlBuffer ctrl{};
    ctrl.epoch = u32(Bindless::ReleaseEpoch()) + 1u;
    ctrl.image_set_mask = created->image_sets - 1u;
    ctrl.sampler_set_mask = created->sampler_sets - 1u;
    ctrl.zero_bda_lo = u32(created->zero_bda & 0xFFFFFFFFull);
    ctrl.zero_bda_hi = u32(created->zero_bda >> 32);
    created->current_epoch.store(ctrl.epoch, std::memory_order_relaxed);
    created->published_epoch.store(ctrl.epoch, std::memory_order_relaxed);
    created->published_table_masks.store(
        ReadyPackTableMasks(ctrl.image_set_mask, ctrl.sampler_set_mask), std::memory_order_relaxed);
    runtime.UpdateBuffer(created->control_buffer.get(), 0,
                         std::span<const u8>{reinterpret_cast<const u8*>(&ctrl), sizeof(ctrl)});

    created->shadow_images.resize(u64(created->image_sets) * ReadyImageWays);
    created->shadow_samplers.resize(u64(created->sampler_sets) * ReadySamplerWays);
    created->image_tags.resize(u64(created->image_sets) * ReadyImageWays);
    created->dirty_image_buckets.assign(created->image_sets, 0);
    created->dirty_sampler_buckets.assign(created->sampler_sets, 0);
    created->backed_memo = std::make_unique<std::atomic<u64>[]>(State::kBackedMemoSlots);
    created->ready = true;
    state = created.release();
    if (state->gpu_flat_usable) {
        state->gpu_flat_usable =
            GpuPrepInitialize(instance, scheduler, *state->layout, state->zero_bda);
        state->gpu_prep_control =
            state->gpu_flat_usable ? GpuPrepControlBuffer() : nullptr;
    }
    Scheduler::SetPassEndObserver(+[](void* caller) { NotePassEnd(caller); });

    static const bool atexit_reg = [] {
        std::atexit(+[] { PrintSummary(true); });
        return true;
    }();
    (void)atexit_reg;

    std::printf("V2 ready: image table %ux%u (%llu KiB), sampler table %ux%u (%llu KiB), "
                "push %zu B%s, zero_bda %#llx\n",
                ReadyImageSets, ReadyImageWays, (unsigned long long)(image_bytes >> 10),
                ReadySamplerSets, ReadySamplerWays, (unsigned long long)(sampler_bytes >> 10),
                size_t(state->flat_usable
                           ? Shader::AbiV2::ReadyFlatPushBytes
                           : state->index_usable ? Shader::AbiV2::ReadyIndexPushBytes
                                                 : Shader::AbiV2::ReadyBasePushBytes),
                state->flat_usable   ? " (T#/S# index, flat roots)"
                : state->index_usable ? " (T#/S# index)"
                                      : "",
                (unsigned long long)state->zero_bda);
}

bool Available() noexcept {
    return state != nullptr && state->ready;
}

bool IndexRequested() noexcept {
    static const bool on = [] {
        if (bb_env_on("BB_V2_READY_TSHARP_INDEX")) {
            return true;
        }
        return (ShaderV2::ReadyFlatRootsWanted() || ShaderV2::ReadyGpuFlatPrepWanted()) &&
               !bb_env_off("BB_V2_READY_TSHARP_INDEX");
    }();
    return on;
}

bool IndexUsable() noexcept {
    return Available() && state->index_usable;
}

bool FlatRootsRequested() noexcept {
    static const bool on = ShaderV2::ReadyFlatRootsWanted();
    return on;
}

bool FlatRootsUsable() noexcept {
    return Available() && state->flat_usable;
}

bool GpuFlatPrepRequested() noexcept {
    return ShaderV2::ReadyGpuFlatPrepWanted();
}

bool GpuFlatPrepUsable() noexcept {
    return Available() && state->gpu_flat_usable;
}

bool IndexOnWorkersWanted() noexcept {
    // The worker only builds the block when the device can carry it; with the switch off, or the
    // block not usable, every draw keeps its own walk and no slot carries a block at all.
    static const bool wanted = bb_env_on("BB_V2_READY_INDEX_ON_WORKERS") != 0;
    return wanted && IndexUsable();
}

vk::DescriptorSetLayout Layout() noexcept {
    return Available() ? *state->layout : vk::DescriptorSetLayout{};
}

vk::DescriptorSetLayout EmptySet0Layout() noexcept {
    return Available() ? *state->empty_set0_layout : vk::DescriptorSetLayout{};
}

vk::PipelineLayout PipelineLayout() noexcept {
    return Available() ? *state->pipeline_layout : vk::PipelineLayout{};
}

vk::DescriptorSet Set() noexcept {
    return Available() ? state->set : vk::DescriptorSet{};
}

vk::DeviceAddress ZeroBda() noexcept {
    return Available() ? state->zero_bda : 0;
}

u32 CurrentEpoch() noexcept {
    if (!Available()) {
        return 0;
    }
    return state->current_epoch.load(std::memory_order_acquire);
}

u32 PublishedEpoch() noexcept {
    if (!Available()) {
        return 0;
    }
    return state->published_epoch.load(std::memory_order_acquire);
}

u32 PublishedTableMasks() noexcept {
    if (!Available()) {
        return 0;
    }
    return state->published_table_masks.load(std::memory_order_acquire);
}

u64 WarmupEpoch() noexcept {
    if (!Available()) {
        return 0;
    }
    return state->warmup_epoch.load(std::memory_order_acquire);
}

u64 PublishedSeq() noexcept {
    return Available() ? state->published_seq.load(std::memory_order_acquire) : 0;
}

bool IsPublishedSeqCovered(u64 required_seq) noexcept {
    if (!Available()) {
        return false;
    }
    return required_seq == 0 ||
           state->published_seq.load(std::memory_order_acquire) >= required_seq;
}

u64 InvalidationEpoch() noexcept {
    return Available() ? state->invalidation_epoch.load(std::memory_order_acquire) : 0;
}

u64 RegistrationSeq() noexcept {
    return Available() ? state->reg_seq_published.load(std::memory_order_acquire) : 0;
}

bool ContextUnavailable() noexcept {
    return !Available() || state->context_unavailable_atomic.load(std::memory_order_acquire);
}

bool HasPendingAdmissions() noexcept {
    return Available() && state->has_pending_admissions.load(std::memory_order_acquire);
}

bool HasPendingWork() noexcept {
    if (!Available()) {
        return false;
    }
    const State& s = *state;
    if (s.dirty_or_pending_flush.load(std::memory_order_acquire) ||
        s.has_pending_admissions.load(std::memory_order_acquire) ||
        s.modified_images_pending.load(std::memory_order_acquire) ||
        (s.runtime != nullptr && s.runtime->HasPendingWrites())) {
        return true;
    }
    return s.buffer_cache != nullptr && s.buffer_cache->LayerHasReadyPageTablePending();
}

u32 PendingWorkMask() noexcept {
    if (!Available()) {
        return 0;
    }
    const State& s = *state;
    u32 mask = 0;
    if (s.dirty_or_pending_flush.load(std::memory_order_acquire)) {
        mask |= PendingDirtyFlush;
    }
    if (s.has_pending_admissions.load(std::memory_order_acquire)) {
        mask |= PendingAdmissions;
    }
    if (s.modified_images_pending.load(std::memory_order_acquire)) {
        mask |= PendingModifiedImages;
    }
    if (s.written_targets_pending.load(std::memory_order_acquire)) {
        mask |= PendingWrittenTargets;
    }
    if (s.runtime != nullptr && s.runtime->HasPendingWrites()) {
        mask |= PendingRuntimeWrites;
    }
    if (s.buffer_cache != nullptr && s.buffer_cache->LayerHasReadyPageTablePending()) {
        mask |= PendingPageTable;
    }
    return mask;
}

bool HasWrittenTargets() noexcept {
    return Available() && state->written_targets_pending.load(std::memory_order_acquire);
}

bool HasPublishWork() noexcept {
    if (!Available()) {
        return false;
    }
    const State& s = *state;
    return s.has_pending_admissions.load(std::memory_order_acquire) ||
           s.modified_images_pending.load(std::memory_order_acquire) ||
           s.written_targets_pending.load(std::memory_order_acquire);
}

bool NeedsEpochSync() noexcept {
    if (!Available()) {
        return false;
    }
    const State& s = *state;
    if (s.scheduler == nullptr) {
        return false;
    }
    const u32 bindless_ep = u32(Bindless::ReleaseEpoch());
    const u32 expected = bindless_ep + 1u + s.extra_epoch_salt.load(std::memory_order_acquire);
    return expected != s.current_epoch.load(std::memory_order_acquire);
}

bool HasTableFlushWork() noexcept {
    if (!Available()) {
        return false;
    }
    return state->dirty_or_pending_flush.load(std::memory_order_acquire) || NeedsEpochSync();
}

bool RecordAllowed(u64 ready_inv_epoch, u64 ready_req_seq,
                   std::string_view* out_reason) noexcept {
    const auto fail = [&](std::string_view reason) {
        if (out_reason != nullptr) {
            *out_reason = reason;
        }
        return false;
    };
    if (!Available() || ContextUnavailable()) {
        return fail("context_unavailable");
    }
    State& s = *state;
    if (ready_inv_epoch == 0 ||
        s.invalidation_epoch.load(std::memory_order_acquire) != ready_inv_epoch) {
        return fail("epoch");
    }
    if (ready_req_seq != 0 &&
        s.published_seq.load(std::memory_order_acquire) < ready_req_seq) {
        return fail("sequence");
    }
    return true;
}

bool RecordAllowed(const GraphicsPipeline& pipeline, u64 ready_inv_epoch,
                   u64 ready_req_seq, std::string_view* out_reason) noexcept {
    if (!RecordAllowed(ready_inv_epoch, ready_req_seq, out_reason)) {
        return false;
    }
    State& s = *state;
    if (pipeline.UsesReadyImages() &&
        std::popcount(pipeline.GetGraphicsKey().mrt_mask & 0xffu) >= 5) {
        const bool mismatch =
            SceneMipBiasActive()
                ? (!ShaderV2::ReadyMipBiasWanted() || !pipeline.UsesReadySceneMipBias() ||
                   pipeline.StageHasReadyResources(u32(Shader::SwStage::Vertex)))
                : pipeline.UsesReadySceneMipBias();
        if (mismatch) {
            if (out_reason != nullptr) {
                *out_reason = "scene_mip_bias";
            }
            return false;
        }
    }
    if (s.has_unready_programs.load(std::memory_order_acquire)) {
        std::scoped_lock lock{s.mutex};
        for (const auto* stage : pipeline.GetStages()) {
            if (stage != nullptr && s.unready_programs.contains(stage->pgm_hash)) {
                if (out_reason != nullptr) {
                    *out_reason = "program_unready";
                }
                return false;
            }
        }
    }
    return true;
}

void Shutdown() noexcept {
    std::scoped_lock summary_lock{summary_mutex};
    if (state == nullptr) {
        return;
    }
    // A verify read of the GPU counters is only meaningful after the GPU finished; the print
    // must run while the prep buffers (and this state) still exist, before GpuPrepShutdown.
    if (state->ready && state->scheduler != nullptr &&
        (ShaderV2::ReadyVerifyWanted() || ShaderV2::ReadyGpuFlatPrepVerify())) {
        state->scheduler->Finish();
    }
    if (state->ready) {
        (void)HarvestVerifyMisses();
    }
    GpuPrepPrintSummary(true);
    // BB_V2_GPU_FLAT_PREP: the compute prep's buffers, pipeline and pipeline layout must be gone
    // before the Ready pipeline layout and the device that own them.
    GpuPrepShutdown();
    Scheduler::SetPassEndObserver(nullptr);
    std::unique_ptr<State> owned(state);
    state = nullptr;
    std::scoped_lock lock{owned->mutex};
    owned->ready = false;
    owned->retired_tables.clear();
    owned->image_table_buffer.reset();
    owned->sampler_table_buffer.reset();
    owned->control_buffer.reset();
    owned->pools.clear();
    owned->pipeline_layout.reset();
    owned->layout.reset();
    owned->empty_set0_layout.reset();
}

ReadyRegisterResult PreRegisterImageSlot(const std::array<u32, 8>& tsharp, u32 spec_key) {
    TraceImageKey("prereg", 0, 0, 0, tsharp, spec_key);
    if (!Available()) {
        return {RegStatus::Missing, 0};
    }
    if (ReadyIsNullTSharp(tsharp[0], tsharp[1], tsharp[3])) {
        return {RegStatus::PublishedEligible, Shader::AbiV2::ReadyNoIndex, 0};
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    EnsureEpochLocked(s);
    if (s.context_unavailable) {
        return {RegStatus::ContextUnavailable, Shader::AbiV2::ReadyNoIndex, 0};
    }
    u32 bucket = 0;
    u32 slot = 0;
    if (const auto* e = FindImageLocked(s, tsharp, spec_key, &slot, &bucket)) {
        // The by-value registry keys the memo's written-target input on this tag and generation:
        // a write to another image leaves this answer alone (I1, per image).
        const u32 image_tag = s.image_tags[slot] ? s.image_tags[slot].index + 1u : 0u;
        const u64 image_gen = BbResources::ReadyValues::ImageWriteGen(image_tag);
        const bool dirty = s.image_table_needs_realloc || s.table_needs_zero || s.epoch_dirty ||
                           s.dirty_image_buckets[bucket] != 0;
        const bool slot_stable =
            !s.image_table_needs_realloc && !s.table_needs_zero && !s.epoch_dirty;
        const u16 stable_slot =
            slot_stable ? u16(e->bindless_index) : Shader::AbiV2::ReadyNoIndex;
        if (!dirty) {
            return {RegStatus::PublishedEligible, stable_slot, 0, image_tag, image_gen};
        }
        if (s.dirty_max_seq == 0) {
            s.dirty_max_seq = NextRegSeq(s);
        }
        UpdatePendingFlushFlagLocked(s);
        return {RegStatus::Pending, stable_slot, s.dirty_max_seq, image_tag, image_gen};
    }
    const PendingImgKey key{tsharp, spec_key};
    if (const auto it = s.pending_image_map.find(key); it != s.pending_image_map.end()) {
        return {RegStatus::Pending, Shader::AbiV2::ReadyNoIndex, it->second};
    }
    const u64 seq = NextRegSeq(s);
    s.pending_images.push_back({tsharp, spec_key, seq});
    s.pending_image_map.emplace(key, seq);
    s.has_pending_admissions.store(true, std::memory_order_release);
    UpdatePendingFlushFlagLocked(s);
    return {RegStatus::Pending, Shader::AbiV2::ReadyNoIndex, seq};
}

ReadyRegisterResult PreRegisterSamplerSlot(const std::array<u32, 4>& ssharp, u32 spec_key) {
    TraceSamplerKey("prereg", 0, 0, 0, ssharp, spec_key);
    if (!Available()) {
        return {RegStatus::Missing, 0};
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    EnsureEpochLocked(s);
    if (s.context_unavailable) {
        return {RegStatus::ContextUnavailable, 0};
    }
    u32 bucket = 0;
    if (const auto* e = FindSamplerLocked(s, ssharp, spec_key, nullptr, &bucket)) {
        const bool dirty = s.sampler_table_needs_realloc || s.table_needs_zero || s.epoch_dirty ||
                           s.dirty_sampler_buckets[bucket] != 0;
        const bool slot_stable =
            !s.sampler_table_needs_realloc && !s.table_needs_zero && !s.epoch_dirty;
        const u16 stable_slot =
            slot_stable ? u16(e->bindless_index) : Shader::AbiV2::ReadyNoIndex;
        if (!dirty) {
            return {RegStatus::PublishedEligible, stable_slot, 0};
        }
        if (s.dirty_max_seq == 0) {
            s.dirty_max_seq = NextRegSeq(s);
        }
        UpdatePendingFlushFlagLocked(s);
        return {RegStatus::Pending, stable_slot, s.dirty_max_seq};
    }
    const PendingSmpKey key{ssharp, spec_key};
    if (const auto it = s.pending_sampler_map.find(key); it != s.pending_sampler_map.end()) {
        return {RegStatus::Pending, Shader::AbiV2::ReadyNoIndex, it->second};
    }
    const u64 seq = NextRegSeq(s);
    s.pending_samplers.push_back({ssharp, spec_key, seq});
    s.pending_sampler_map.emplace(key, seq);
    s.has_pending_admissions.store(true, std::memory_order_release);
    UpdatePendingFlushFlagLocked(s);
    return {RegStatus::Pending, Shader::AbiV2::ReadyNoIndex, seq};
}

void TakePendingAdmissions(std::vector<PendingImageSlot>& out_images,
                           std::vector<PendingSamplerSlot>& out_samplers) {
    out_images.clear();
    out_samplers.clear();
    if (!Available()) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    out_images.swap(s.pending_images);
    out_samplers.swap(s.pending_samplers);
    s.pending_image_map.clear();
    s.pending_sampler_map.clear();
    s.has_pending_admissions.store(false, std::memory_order_release);
    UpdatePendingFlushFlagLocked(s);
}

void StagePublishedSeq(u64 max_reg_seq) noexcept {
    if (!Available() || max_reg_seq == 0) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    if (s.context_unavailable) {
        return;
    }
    if (max_reg_seq > s.staged_published_seq) {
        s.staged_published_seq = max_reg_seq;
    }
    UpdatePendingFlushFlagLocked(s);
}

void CommitPublishedSeq(u64 max_reg_seq) noexcept {
    if (!Available() || max_reg_seq == 0) {
        return;
    }
    State& s = *state;
    u64 cur = s.published_seq.load(std::memory_order_acquire);
    if (cur >= max_reg_seq) {
        return;
    }
    while (cur < max_reg_seq &&
           !s.published_seq.compare_exchange_weak(cur, max_reg_seq, std::memory_order_release,
                                                  std::memory_order_acquire)) {
    }
    // A published sequence turns a Pending memo answer into PublishedEligible: the memo must be
    // refilled, not reused.
    BbResources::ReadyValues::NoteMemoEpoch();
}

void RegisterImage(const std::array<u32, 8>& tsharp, u32 spec_key, u32 bindless_index,
                   VideoCore::ImageId image_id, bool written_target, bool allow_zero) {
    TraceImageKey("register", 0, 0, 0, tsharp, spec_key, int(bindless_index));
    if (!Available() || (!allow_zero && bindless_index == 0) ||
        ReadyIsNullTSharp(tsharp[0], tsharp[1], tsharp[3])) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    EnsureEpochLocked(s);
    if (!InsertImageLocked(s, tsharp, spec_key, bindless_index, image_id, written_target)) {
        return;
    }
    // BB_V2_READY_TSHARP_INDEX: the draw's own record path reads this mirror instead of hashing
    // the sharp again. It is updated under the same lock and epoch as the GPU table entry, and
    // only while an index module can exist (the flag off costs the publication path nothing).
    if (IndexUsable()) {
        NoteImageIndex(tsharp, spec_key, bindless_index,
                       s.current_epoch.load(std::memory_order_relaxed), image_id);
    }
    if (s.dirty_max_seq == 0) {
        s.dirty_max_seq = NextRegSeq(s);
    }
    // HasTableFlushWork() reads only the atomic flag: a sequence left here without it would
    // survive a STEP_GATE flush step and delay the published sequence (review 4.6).
    UpdatePendingFlushFlagLocked(s);
}

void RegisterSampler(const std::array<u32, 4>& ssharp, u32 spec_key, u32 bindless_index,
                     bool allow_zero) {
    TraceSamplerKey("register", 0, 0, 0, ssharp, spec_key, int(bindless_index));
    if (!Available() || (!allow_zero && bindless_index == 0)) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    EnsureEpochLocked(s);
    if (!InsertSamplerLocked(s, ssharp, spec_key, bindless_index)) {
        return;
    }
    if (IndexUsable()) {
        NoteSamplerIndex(ssharp, spec_key, bindless_index,
                         s.current_epoch.load(std::memory_order_relaxed));
    }
    if (s.dirty_max_seq == 0) {
        s.dirty_max_seq = NextRegSeq(s);
    }
    UpdatePendingFlushFlagLocked(s);
}

bool FlushDirtyTables(bool inside_pass) {
    if (!Available() || inside_pass) {
        return false;
    }
    State& s = *state;
    static constexpr u64 ImgBucketBytes = u64(ReadyImageWays) * sizeof(ReadyImageEntry);
    static constexpr u64 SmpBucketBytes = u64(ReadySamplerWays) * sizeof(ReadySamplerEntry);

    std::scoped_lock lock{s.mutex};
    ReclaimRetiredLocked(s);
    EnsureEpochLocked(s);
    // BB_V2_GPU_FLAT_PREP: NoteImageDeleted bumps its counter under this same mutex after marking
    // the bucket dirty, so every deletion seen here is covered by this flush. Publishing the
    // snapshot below releases the compute path (SafeForGpu) even when the flush has no work left.
    const u64 seen_deleted = GpuPrepDeletedSnapshot();
    if (s.context_unavailable) {
        return false;
    }
    if (!s.dirty_any && !s.epoch_dirty && !s.mask_dirty && !s.table_needs_zero &&
        !s.image_table_needs_realloc && !s.sampler_table_needs_realloc) {
        GpuPrepNoteTablesPublished(seen_deleted);
        const u64 flushed_seq = std::exchange(s.dirty_max_seq, 0);
        const u64 staged_seq = std::exchange(s.staged_published_seq, 0);
        UpdatePendingFlushFlagLocked(s);
        const u64 commit_seq = std::max(flushed_seq, staged_seq);
        if (commit_seq != 0 && s.pending_images.empty() && s.pending_samplers.empty()) {
            CommitPublishedSeq(commit_seq);
            return true;
        }
        return false;
    }

    const u64 image_bytes = u64(s.image_sets) * ImgBucketBytes;
    const u64 sampler_bytes = u64(s.sampler_sets) * SmpBucketBytes;
    const u64 tick = s.scheduler != nullptr ? s.scheduler->CurrentTick() : 0;

    if (s.image_table_needs_realloc || s.sampler_table_needs_realloc) {
        std::unique_ptr<VideoCore::Buffer> new_img;
        std::unique_ptr<VideoCore::Buffer> new_smp;
        if (s.image_table_needs_realloc) {
            new_img = std::make_unique<VideoCore::Buffer>(
                *s.instance, 0, image_bytes, VideoCore::MemoryType::DeviceLocal, "v2 ready images");
            if (!new_img->Valid()) {
                s.context_unavailable = true;
                s.context_unavailable_atomic.store(true, std::memory_order_release);
                NoteTableInvalidated(s);
                return false;
            }
        }
        if (s.sampler_table_needs_realloc) {
            new_smp = std::make_unique<VideoCore::Buffer>(*s.instance, 0, sampler_bytes,
                                                          VideoCore::MemoryType::DeviceLocal,
                                                          "v2 ready samplers");
            if (!new_smp->Valid()) {
                s.context_unavailable = true;
                s.context_unavailable_atomic.store(true, std::memory_order_release);
                NoteTableInvalidated(s);
                return false;
            }
        }
        const vk::Device device = s.instance->GetDevice();
        vk::DescriptorPool new_pool{};
        const vk::DescriptorSet new_set = AllocateReadySetLocked(s, device, new_pool);
        const vk::DescriptorPool old_pool = std::exchange(s.set_pool, new_pool);
        const vk::DescriptorSet old_set = std::exchange(s.set, new_set);
        bool wrote_table_transfer = false;
        if (new_img) {
            auto old_buf = std::exchange(s.image_table_buffer, std::move(new_img));
            s.retired_tables.push_back({tick, old_pool, old_set, std::move(old_buf)});
            s.runtime->FillBuffer(s.image_table_buffer.get(), 0, image_bytes, 0u);
            wrote_table_transfer = true;
        } else if (old_set) {
            s.retired_tables.push_back({tick, old_pool, old_set, nullptr});
        }
        if (new_smp) {
            auto old_buf = std::exchange(s.sampler_table_buffer, std::move(new_smp));
            s.retired_tables.push_back({tick, {}, {}, std::move(old_buf)});
            s.runtime->FillBuffer(s.sampler_table_buffer.get(), 0, sampler_bytes, 0u);
            wrote_table_transfer = true;
        }
        if (wrote_table_transfer) {
                }
        VideoCore::Buffer* pt_buf = s.buffer_cache->GetBdaPageTableBuffer();
        UpdateSet4Bindings(device, s.set, pt_buf, s.image_table_buffer.get(),
                           s.sampler_table_buffer.get(), s.control_buffer.get(), image_bytes,
                           sampler_bytes, s.gpu_prep_control);
        s.image_table_needs_realloc = false;
        s.sampler_table_needs_realloc = false;
    }

    if (s.table_needs_zero) {
        s.runtime->FillBuffer(s.image_table_buffer.get(), 0, image_bytes, 0u);
        s.runtime->FillBuffer(s.sampler_table_buffer.get(), 0, sampler_bytes, 0u);
        s.table_needs_zero = false;
        }

    const auto collect_runs = [](std::vector<u8>& dirty, u32 count,
                                 std::vector<std::pair<u32, u32>>& out) {
        u32 b = 0;
        while (b < count) {
            while (b < count && dirty[b] == 0) {
                ++b;
            }
            if (b >= count) {
                break;
            }
            const u32 start = b;
            while (b < count && dirty[b] != 0) {
                dirty[b] = 0;
                ++b;
            }
            out.emplace_back(start, b);
        }
    };

    std::vector<std::pair<u32, u32>> img_runs;
    std::vector<std::pair<u32, u32>> smp_runs;
    collect_runs(s.dirty_image_buckets, s.image_sets, img_runs);
    collect_runs(s.dirty_sampler_buckets, s.sampler_sets, smp_runs);

    u64 img_count = 0;
    u64 total_bytes = 0;
    for (const auto& [a, b] : img_runs) {
        img_count += u64(b - a) * ReadyImageWays;
        total_bytes += u64(b - a) * ImgBucketBytes;
    }
    u64 smp_count = 0;
    for (const auto& [a, b] : smp_runs) {
        smp_count += u64(b - a) * ReadySamplerWays;
        total_bytes += u64(b - a) * SmpBucketBytes;
    }

    if (total_bytes != 0) {
        std::vector<ReadyImageEntry> img_staging;
        std::vector<ReadySamplerEntry> smp_staging;
        img_staging.reserve(img_count);
        for (const auto& [a, b] : img_runs) {
            const auto* ptr = s.shadow_images.data() + u64(a) * ReadyImageWays;
            img_staging.insert(img_staging.end(), ptr, ptr + u64(b - a) * ReadyImageWays);
        }
        smp_staging.reserve(smp_count);
        for (const auto& [a, b] : smp_runs) {
            const auto* ptr = s.shadow_samplers.data() + u64(a) * ReadySamplerWays;
            smp_staging.insert(smp_staging.end(), ptr, ptr + u64(b - a) * ReadySamplerWays);
        }

        const auto staging =
            s.runtime->GetStagingPool().Request(total_bytes, VideoCore::MemoryType::HostUncached);
        u64 off = 0;
        if (!img_runs.empty()) {
            std::vector<vk::BufferCopy> copies;
            copies.reserve(img_runs.size());
            const u64 bytes = img_staging.size() * sizeof(ReadyImageEntry);
            std::memcpy(staging.mapped + off, img_staging.data(), bytes);
            u64 src_cursor = staging.offset + off;
            for (const auto& [a, b] : img_runs) {
                const u64 run_bytes = u64(b - a) * ImgBucketBytes;
                copies.push_back({src_cursor, u64(a) * ImgBucketBytes, run_bytes});
                src_cursor += run_bytes;
            }
            off += bytes;
            staging.Flush();
            s.runtime->CopyBuffer(staging.buffer, s.image_table_buffer.get(), copies);
                }
        if (!smp_runs.empty()) {
            std::vector<vk::BufferCopy> copies;
            copies.reserve(smp_runs.size());
            const u64 bytes = smp_staging.size() * sizeof(ReadySamplerEntry);
            std::memcpy(staging.mapped + off, smp_staging.data(), bytes);
            u64 src_cursor = staging.offset + off;
            for (const auto& [a, b] : smp_runs) {
                const u64 run_bytes = u64(b - a) * SmpBucketBytes;
                copies.push_back({src_cursor, u64(a) * SmpBucketBytes, run_bytes});
                src_cursor += run_bytes;
            }
            staging.Flush();
            s.runtime->CopyBuffer(staging.buffer, s.sampler_table_buffer.get(), copies);
                }
    }

    if (s.epoch_dirty || s.mask_dirty) {
        const std::array<u32, 3> ctrl_header{
            s.current_epoch.load(std::memory_order_relaxed),
            s.image_sets - 1u,
            s.sampler_sets - 1u,
        };
        s.runtime->UpdateBuffer(
            s.control_buffer.get(), offsetof(ReadyControlBuffer, epoch),
            std::span<const u8>{reinterpret_cast<const u8*>(ctrl_header.data()),
                                sizeof(ctrl_header)});
            s.epoch_dirty = false;
        s.mask_dirty = false;
    }

    s.dirty_any = false;
    s.published_epoch.store(s.current_epoch.load(std::memory_order_relaxed),
                            std::memory_order_release);
    s.published_table_masks.store(ReadyPackTableMasks(s.image_sets - 1u, s.sampler_sets - 1u),
                                  std::memory_order_release);
    const u64 flushed_seq = std::exchange(s.dirty_max_seq, 0);
    const u64 staged_seq = std::exchange(s.staged_published_seq, 0);
    UpdatePendingFlushFlagLocked(s);
    const u64 commit_seq = std::max(flushed_seq, staged_seq);
    if (commit_seq != 0 && s.pending_images.empty() && s.pending_samplers.empty()) {
        CommitPublishedSeq(commit_seq);
    }
    GpuPrepNoteTablesPublished(seen_deleted);
    return true;
}

void MarkBoundThisPass() noexcept {
    if (state != nullptr) {
        state->bound_this_pass.store(true, std::memory_order_relaxed);
        state->runtime->AccessGlobal(vk::PipelineStageFlagBits2::eAllGraphics,
                                     vk::AccessFlagBits2::eShaderRead);
    }
}

bool NoteCeDump(VAddr dst_va, u64 size) noexcept {
    return Available() && state->ce.Note(dst_va, size);
}

bool TouchesCeRange(VAddr dst_va, u64 size) noexcept {
    return Available() && state->ce.Touches(dst_va, size);
}

bool NonReadyAdmitWanted() noexcept {
    static const bool on = bb_env_on("BB_GAME_VK_DIRECT_NONREADY_ADMIT") != 0;
    return on;
}

bool CeRingWanted() noexcept {
    static const bool on = bb_env_on("BB_V2_READY_CE_RING") != 0;
    return on;
}

void ResetCeForUnitTest() noexcept {
    if (Available()) {
        state->ce.ResetForUnitTest();
    }
}

bool StageTouchesCe(u16 root_ptr_mask, std::span<const u32> ud,
                    std::span<const u32> root_read_bytes) noexcept {
    if (!Available() || !state->ce.Any()) {
        return false;
    }
    for (u32 root = 0; root < 16; ++root) {
        if ((root_ptr_mask & (1u << root)) == 0) {
            continue;
        }
        // An unknown span cannot prove independence. Checking only the root's first chunk
        // misses a table crossing a CE chunk boundary.
        if (root + 1 >= ud.size() || root >= root_read_bytes.size() || root_read_bytes[root] == 0) {
            return true;
        }
        const VAddr address = u64(ud[root]) | (u64(ud[root + 1] & 0xFFFFu) << 32);
        if (state->ce.Touches(address, root_read_bytes[root])) {
            return true;
        }
    }
    return false;
}

void NotePageTableUnmapped() noexcept {
    V2ReadyCeRing::Clear();
    if (!Available()) {
        return;
    }
    state->warmup_epoch.fetch_add(1, std::memory_order_release);
    NoteTableInvalidated(*state);
}

bool IsReadyRangeBacked(VAddr addr, u64 size) noexcept {
    if (size == 0) {
        return true;
    }
    if (!Available()) {
        return false;
    }
    State& s = *state;
    if (const auto fn = s.test_backing_fn.load(std::memory_order_acquire); fn != nullptr) {
        return fn(addr, size);
    }
    if (s.buffer_cache == nullptr) {
        return true;
    }
    if (!VideoCore::BufferCache::LayerPagedActive()) {
        return false;
    }
    if (addr < Shader::PageTableBase || size > Shader::PageTableSpan ||
        addr - Shader::PageTableBase > Shader::PageTableSpan - size) {
        return false;
    }
    const u64 gen_mix =
        (s.buffer_cache->UnmapsQueued() * 0x9E3779B97F4A7C15ull) ^
        (s.buffer_cache->ReadyMapsQueued() * 0xBF58476D1CE4E5B9ull) ^
        (BbLayer::GpuMemory::Get().SourceVersion() * 0x94D049BB133111EBull);
    const u64 gen43 =
        ((((gen_mix >> 21) ^ (gen_mix & 0x1FFFFFull)) & ((1ull << 43) - 1ull)) | 1ull);
    const u64 first_rel = (addr - Shader::PageTableBase) >> 16;
    const u64 last_rel = (addr + size - 1 - Shader::PageTableBase) >> 16;
    if (last_rel - first_rel <= 8 && s.backed_memo != nullptr) {
        for (u64 rel = first_rel; rel <= last_rel; ++rel) {
            const u32 slot = u32(((rel * 0x9E3779B1u) >> 18) & (State::kBackedMemoSlots - 1));
            const u64 word = s.backed_memo[slot].load(std::memory_order_acquire);
            if ((word >> 21) == gen43 && (word & 0xFFFFFull) == rel) {
                if (((word >> 20) & 1ull) == 0) {
                    return false;
                }
                continue;
            }
            const bool ok = BbLayer::GpuMemory::Get().IsRangeBackedForPageTable(
                Shader::PageTableBase + (rel << 16), 1ull << 16);
            s.backed_memo[slot].store((gen43 << 21) | (u64(ok) << 20) | rel,
                                      std::memory_order_release);
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    return BbLayer::GpuMemory::Get().IsRangeBackedForPageTable(addr, size);
}

bool AnyReadyRangeBacked(VAddr addr, u64 size) noexcept {
    if (size == 0) {
        return false;
    }
    if (!Available()) {
        return true; // nothing to prove: keep the caller's conservative answer
    }
    State& s = *state;
    if (const auto fn = s.test_backing_fn.load(std::memory_order_acquire); fn != nullptr) {
        return fn(addr, size);
    }
    if (s.buffer_cache == nullptr || !VideoCore::BufferCache::LayerPagedActive()) {
        return true;
    }
    // A Ready module reads guest memory only through the page table's window; a range outside it
    // is not read by any Ready draw, resolved or not (`IsReadyRangeBacked`, the "all" predicate,
    // would also be false for a range that only partly leaves the window: this one is the "any").
    const VAddr window_end = Shader::PageTableBase + Shader::PageTableSpan;
    if (addr >= window_end) {
        return false;
    }
    // The part of the write inside the window (a write larger than the window keeps its inside
    // part; clamping first also keeps `addr + size` from overflowing).
    const VAddr start = std::max<VAddr>(addr, Shader::PageTableBase);
    const VAddr end = addr + std::min<u64>(size, u64(window_end - addr));
    if (start >= end) {
        return false;
    }
    // The page table has one entry per GpuMemory block (not necessarily 64 KiB: the sparse
    // buffer's alignment); a block's entry exists only when the whole block is a backed import,
    // so asking "is this block backed" is exactly "can a Ready read land in it". No memo table
    // here: the admission memo is keyed at 64 KiB, which the block shift may not be.
    const u32 shift = BbLayer::GpuMemory::Get().BlockShift();
    if (shift < 12 || shift > 24) {
        return true; // an unexpected granularity: keep the old wait
    }
    const u64 block_size = u64{1} << shift;
    const u64 first = start >> shift;
    const u64 last = (end - 1) >> shift;
    for (u64 block = first; block <= last; ++block) {
        if (BbLayer::GpuMemory::Get().IsRangeBackedForPageTable(block << shift, block_size)) {
            return true;
        }
    }
    return false;
}

bool StageRootsBacked(u16 root_ptr_mask, std::span<const u32> ud,
                      std::span<const u32> root_read_bytes) noexcept {
    if (!Available()) {
        return false;
    }
    if (root_ptr_mask == 0) {
        return true;
    }
    for (u32 root = 0; root < 16; ++root) {
        if ((root_ptr_mask & (1u << root)) == 0) {
            continue;
        }
        if (root + 1 >= ud.size() || root >= root_read_bytes.size() || root_read_bytes[root] == 0) {
            return false;
        }
        const VAddr address = u64(ud[root]) | (u64(ud[root + 1] & 0xFFFFu) << 32);
        if (!IsReadyRangeBacked(address, root_read_bytes[root])) {
            return false;
        }
    }
    return true;
}

bool StageInlineBuffersBacked(std::span<const ShaderV2::DescriptorBinding> descriptors,
                              std::span<const u32> ud) noexcept {
    if (!Available()) {
        return false;
    }
    for (const auto& desc : descriptors) {
        if (desc.kind != ShaderV2::DescriptorKind::StorageBuffer || desc.table_mask != 0 ||
            desc.dwords < 3) {
            continue;
        }
        std::array<u32, 3> d{};
        for (u32 j = 0; j < 3; ++j) {
            if (desc.source[j] == ShaderV2::DescriptorBinding::FlatNone) {
                d[j] = desc.immediate[j];
            } else if (desc.source[j] < ud.size()) {
                d[j] = ud[desc.source[j]];
            } else {
                return false;
            }
        }
        const VAddr base = u64(d[0]) | (u64(d[1] & 0xFFu) << 32);
        const u32 stride = (d[1] >> 16) & 0x3FFFu;
        const u64 size = stride == 0 ? u64(d[2]) : u64(u32(d[2] * stride));
        if (base != 0 && size > 0 && size < (64ull << 20) && !IsReadyRangeBacked(base, size)) {
            return false;
        }
    }
    return true;
}

void NoteImageDeleted(VideoCore::ImageId image_id) {
    if (!Available() || !image_id) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    const auto found = s.image_refs.find(image_id.index);
    if (found == s.image_refs.end()) {
        return;
    }
    for (const u32 slot : found->second) {
        s.shadow_images[slot] = {};
        s.image_tags[slot] = {};
        s.dirty_image_buckets[slot / ReadyImageWays] = 1;
    }
    // BB_V2_GPU_FLAT_PREP: only a real mirror removal can make a compute lookup miss an entry the
    // CPU reference still pushes; an image without slots must not keep the GPU path off.
    GpuPrepNoteImageDeleted();
    s.image_refs.erase(found);
    s.registered_image_count.store(u32(s.image_refs.size()), std::memory_order_release);
    // BB_V2_READY_TSHARP_INDEX: the GPU entries above are cleared without an epoch change, so
    // the host mirror has to drop the same keys (a stale index would name another image).
    if (IndexUsable()) {
        NoteImageIndexDeleted(image_id);
    }
    s.dirty_any = true;
    s.warmup_epoch.fetch_add(1, std::memory_order_release);
    NoteTableInvalidated(s);
    UpdatePendingFlushFlagLocked(s);
}

void MarkProgramUnready(u64 program_hash) {
    if (!Available()) {
        return;
    }
    std::scoped_lock lock{state->mutex};
    if (state->unready_programs.insert(program_hash).second) {
        state->has_unready_programs.store(true, std::memory_order_release);
        state->warmup_epoch.fetch_add(1, std::memory_order_release);
    }
}

bool IsProgramUnready(u64 program_hash) {
    if (!Available()) {
        return true;
    }
    if (!state->has_unready_programs.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock{state->mutex};
    return state->unready_programs.contains(program_hash);
}

void NoteWrittenTarget(VideoCore::ImageId image_id) noexcept {
    if (!Available() || !image_id) {
        return;
    }
    State& s = *state;
    if (s.registered_image_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    static thread_local u32 last_id = ~0u;
    static thread_local u64 last_gen = 0;
    const u64 gen = s.written_targets_gen.load(std::memory_order_acquire);
    if (last_id == image_id.index && last_gen == gen) {
        return;
    }
    std::scoped_lock lock{s.modified_mutex};
    const bool inserted = s.written_targets.insert(image_id.index).second;
    if (inserted) {
        // I1, per image: the by-value registry's memo stores the image tag of its T# and that
        // image's write generation, so this bump stales only the memos of the T#s that point at
        // this target. Not gated on a registry switch: the record admission's fold reads these
        // memos whenever it runs, and a gate narrower than the readers would leave a memo
        // trusting an answer the write has invalidated.
        BbResources::ReadyValues::NoteImageWritten(image_id.index);
    }
    // BB_V2_READY_B_STEP_GATE: a written target is work for PublishReadyResources even when no
    // NoteImageModified arrived (this is the common per-draw case).
    s.written_targets_pending.store(true, std::memory_order_release);
    last_id = image_id.index;
    last_gen = s.written_targets_gen.load(std::memory_order_acquire);
}

void NoteImageModified(VideoCore::ImageId image_id) noexcept {
    if (!Available() || !image_id) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.modified_mutex};
    s.modified_images.insert(image_id.index);
    s.modified_images_pending.store(true, std::memory_order_release);
}

void CollectModifiedRegisteredImages(std::vector<PendingImageSlot>& out_slots) {
    out_slots.clear();
    if (!Available()) {
        return;
    }
    State& s = *state;
    std::unordered_set<u32> ids;
    {
        std::scoped_lock lock{s.modified_mutex};
        ids.swap(s.written_targets);
        // The collect consumed the written set: re-arm every thread's write dedup so the next
        // write of a target it already saw is recorded again (as the global generation did when
        // the memo keyed on it).
        s.written_targets_gen.fetch_add(1, std::memory_order_release);
        for (const u32 id : s.modified_images) {
            ids.insert(id);
        }
        s.modified_images.clear();
        s.modified_images_pending.store(false, std::memory_order_release);
        s.written_targets_pending.store(false, std::memory_order_release);
    }
    if (ids.empty()) {
        return;
    }
    std::scoped_lock lock{s.mutex};
    const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
    std::unordered_set<PendingImgKey, PendingImgHash> seen;
    for (const u32 img_index : ids) {
        const auto it = s.image_refs.find(img_index);
        if (it == s.image_refs.end()) {
            continue;
        }
        for (const u32 slot : it->second) {
            const auto& e = s.shadow_images[slot];
            if (e.epoch != cur_epoch || (e.flags & ReadyEntryValid) == 0) {
                continue;
            }
            if (seen.emplace(PendingImgKey{e.tsharp, e.spec_key}).second) {
                out_slots.push_back({e.tsharp, e.spec_key, 0});
            }
        }
    }
}

bool IsImageRegistered(VideoCore::ImageId image_id) noexcept {
    if (!Available() || !image_id) {
        return false;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    return s.image_refs.contains(image_id.index);
}

bool PreparePass(Rasterizer& rasterizer) {
    if (!Available()) {
        return false;
    }
    const bool counters = BCounters();
    // BB_V2_READY_B_STEP_GATE: each step runs only when its own cheap flag (an atomic or the
    // layer's pending bit) says it has work. The flags stay set until the step consumes them, so
    // a skipped step is retried by the next PreparePass; no work is lost.
    static const bool step_gate = bb_env_int("BB_V2_READY_B_STEP_GATE", 1) != 0;
    // The gate's mip-bias flag is per-frame state, not a table step: PublishReadyResources used
    // to set it on every call, and its steps may now be skipped.
    rasterizer.UpdateReadyMipBias();
    bool updated = false;
    const u64 t0 = counters ? CpuNow() : 0;
    const bool layer_work = !step_gate || state->buffer_cache->LayerHasReadyPageTablePending();
    if (layer_work) {
        state->buffer_cache->LayerPrepareReadyPageTable(&updated);
    }
    const u64 t1 = counters ? CpuNow() : 0;
    const bool publish_work = !step_gate || HasPublishWork();
    const u32 slots = publish_work ? rasterizer.PublishReadyResources() : 0;
    const u64 t2 = counters ? CpuNow() : 0;
    const bool flush_work = !step_gate || HasTableFlushWork();
    // BB_V2_GPU_FLAT_PREP: the flush publishes its own deletion snapshot (under s.mutex).
    const bool flushed = flush_work ? FlushDirtyTables(false) : false;
    const u64 t3 = counters ? CpuNow() : 0;
    // The barrier is the coarse-coherence contract of Ready writes: a page-table upload or a
    // shader write through the table must be visible before the next draw reads it.
    const bool barrier = updated || state->runtime->HasPendingWrites();
    if (barrier) {
        state->runtime->FlushBarriers();
    }
    const u64 t4 = counters ? CpuNow() : 0;
    if (counters) {
        AddTicks(prepare_counters.ticks_layer, t0, t1);
        AddTicks(prepare_counters.ticks_publish, t1, t2);
        AddTicks(prepare_counters.ticks_flush, t2, t3);
        AddTicks(prepare_counters.ticks_barrier, t3, t4);
        if (layer_work) {
            prepare_counters.layer_calls.fetch_add(1, std::memory_order_relaxed);
        }
        if (publish_work) {
            prepare_counters.publish_calls.fetch_add(1, std::memory_order_relaxed);
        }
        if (flush_work) {
            prepare_counters.flush_calls.fetch_add(1, std::memory_order_relaxed);
        }
        if (updated) {
            prepare_counters.layer_updated.fetch_add(1, std::memory_order_relaxed);
        }
        prepare_counters.published_slots.fetch_add(slots, std::memory_order_relaxed);
        if (flushed) {
            prepare_counters.flush_work.fetch_add(1, std::memory_order_relaxed);
        }
        if (barrier) {
            prepare_counters.barriers.fetch_add(1, std::memory_order_relaxed);
        }
        if (!updated && slots == 0 && !flushed && !barrier) {
            prepare_counters.idle_calls.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return barrier;
}

void NotePrepareCall(PrepareSite site, u32 reasons, u32 pending_masks, bool ended_pass) noexcept {
    if (!BCounters()) {
        return;
    }
    const u32 index = u32(site);
    if (index >= u32(PrepareSite::Count)) {
        return;
    }
    prepare_counters.calls[index].fetch_add(1, std::memory_order_relaxed);
    if (ended_pass) {
        prepare_counters.ended_pass[index].fetch_add(1, std::memory_order_relaxed);
    }
    if ((reasons & CallNotRendering) != 0) {
        prepare_counters.not_rendering[index].fetch_add(1, std::memory_order_relaxed);
    }
    if ((reasons & CallWillBegin) != 0) {
        prepare_counters.will_begin[index].fetch_add(1, std::memory_order_relaxed);
    }
    if ((reasons & CallPending) != 0) {
        prepare_counters.pending[index].fetch_add(1, std::memory_order_relaxed);
    }
    if ((reasons & CallEpoch) != 0) {
        prepare_counters.epoch[index].fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 bit = 0; bit < 6; ++bit) {
        if ((pending_masks & (1u << bit)) != 0) {
            prepare_counters.pending_bits[bit].fetch_add(1, std::memory_order_relaxed);
        }
    }
}

bool PrepareCountersEnabled() noexcept {
    return BCounters();
}

void PrintPrepareCounters() {
    if (!BCounters() || !Available()) {
        return;
    }
    const auto take = [](std::atomic<u64>& value) {
        return value.exchange(0, std::memory_order_relaxed);
    };
    std::array<u64, u32(PrepareSite::Count)> calls{}, ended{}, not_rendering{}, will_begin{},
        pending{}, epoch{};
    for (u32 i = 0; i < u32(PrepareSite::Count); ++i) {
        calls[i] = take(prepare_counters.calls[i]);
        ended[i] = take(prepare_counters.ended_pass[i]);
        not_rendering[i] = take(prepare_counters.not_rendering[i]);
        will_begin[i] = take(prepare_counters.will_begin[i]);
        pending[i] = take(prepare_counters.pending[i]);
        epoch[i] = take(prepare_counters.epoch[i]);
    }
    std::array<u64, 6> bits{};
    for (u32 i = 0; i < bits.size(); ++i) {
        bits[i] = take(prepare_counters.pending_bits[i]);
    }
    const u64 layer_updated = take(prepare_counters.layer_updated);
    const u64 published = take(prepare_counters.published_slots);
    const u64 flush_work = take(prepare_counters.flush_work);
    const u64 barriers = take(prepare_counters.barriers);
    const u64 idle = take(prepare_counters.idle_calls);
    const u64 layer_calls = take(prepare_counters.layer_calls);
    const u64 publish_calls = take(prepare_counters.publish_calls);
    const u64 flush_calls = take(prepare_counters.flush_calls);
    const u64 ticks_layer = take(prepare_counters.ticks_layer);
    const u64 ticks_publish = take(prepare_counters.ticks_publish);
    const u64 ticks_flush = take(prepare_counters.ticks_flush);
    const u64 ticks_barrier = take(prepare_counters.ticks_barrier);
    static u64 last_ready = 0;
    const u64 ready = stat_draws_ready.load(std::memory_order_relaxed);
    const u64 ready_delta = ready - last_ready;
    last_ready = ready;
    const u64 total_calls = calls[0] + calls[1] + calls[2];
    if (total_calls == 0) {
        return;
    }
    const double hz = double(TscHz());
    // ns per executed step (each step is timed once per PreparePass that ran it).
    const auto ns_step = [hz](u64 ticks, u64 step_calls) {
        return hz > 0.0 && step_calls != 0 ? 1e9 * double(ticks) / hz / double(step_calls) : 0.0;
    };
    std::printf("Ready B prepare: %llu calls, %llu Ready draws (%.2f per draw); ended pass %llu "
                "(gate %llu, begin %llu); sites begin/gate/frame %llu/%llu/%llu\n",
                (unsigned long long)total_calls, (unsigned long long)ready_delta,
                ready_delta != 0 ? double(total_calls) / double(ready_delta) : 0.0,
                (unsigned long long)(ended[0] + ended[1] + ended[2]),
                (unsigned long long)ended[1], (unsigned long long)ended[0],
                (unsigned long long)calls[0], (unsigned long long)calls[1],
                (unsigned long long)calls[2]);
    std::printf("  reasons begin nr/wb/pend/epoch %llu/%llu/%llu/%llu; gate %llu/%llu/%llu/%llu; "
                "frame %llu/%llu/%llu/%llu; pending bits dirty/adm/mod/writes/pt/wtarget "
                "%llu/%llu/%llu/%llu/%llu/%llu\n",
                (unsigned long long)not_rendering[0], (unsigned long long)will_begin[0],
                (unsigned long long)pending[0], (unsigned long long)epoch[0],
                (unsigned long long)not_rendering[1], (unsigned long long)will_begin[1],
                (unsigned long long)pending[1], (unsigned long long)epoch[1],
                (unsigned long long)not_rendering[2], (unsigned long long)will_begin[2],
                (unsigned long long)pending[2], (unsigned long long)epoch[2],
                (unsigned long long)bits[0], (unsigned long long)bits[1],
                (unsigned long long)bits[2], (unsigned long long)bits[3],
                (unsigned long long)bits[4], (unsigned long long)bits[5]);
    std::printf("  work: layer updated %llu, published slots %llu, flush %llu, barrier %llu, "
                "idle %llu; steps layer/publish/flush %llu/%llu/%llu calls; ns/call layer %.0f "
                "publish %.0f flush %.0f barrier %.0f\n",
                (unsigned long long)layer_updated, (unsigned long long)published,
                (unsigned long long)flush_work, (unsigned long long)barriers,
                (unsigned long long)idle, (unsigned long long)layer_calls,
                (unsigned long long)publish_calls, (unsigned long long)flush_calls,
                ns_step(ticks_layer, layer_calls), ns_step(ticks_publish, publish_calls),
                ns_step(ticks_flush, flush_calls), ns_step(ticks_barrier, total_calls));
}

void PrintPassTrace() {
    if (!PassTraceEnabled()) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    u64 draws = 0;
    u64 without_end = 0;
    u64 ends = 0;
    {
        std::scoped_lock lock{pass_trace_mutex};
        draws = std::exchange(pass_gap_draws, 0);
        without_end = std::exchange(pass_gap_without_end, 0);
        for (const auto& [caller, count] : pass_end_window) {
            ends += count;
            if (count != 0) {
                top.emplace_back(count, caller);
            }
        }
        pass_end_window.clear();
    }
    if (draws == 0) {
        return;
    }
    std::ranges::sort(top, std::greater{});
    std::printf("Ready pass trace: %llu Ready draws, %llu pass ends between them (%.2f a draw), "
                "%llu gaps without an end\n",
                (unsigned long long)draws, (unsigned long long)ends,
                draws != 0 ? double(ends) / double(draws) : 0.0,
                (unsigned long long)without_end);
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
        Dl_info info{};
        dladdr(top[i].second, &info);
        std::printf("  gap end caller: %llu x %s+0x%lx\n",
                    (unsigned long long)top[i].first, info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
}

void OnFrameBoundary(Rasterizer& rasterizer) {
    GpuPrepFrameBoundaryReport();
    if (!Available()) {
        return;
    }
    if (ContextUnavailable()) {
        State& s = *state;
        std::scoped_lock lock{s.mutex};
        s.extra_epoch_salt.fetch_add(1, std::memory_order_release);
        EnsureEpochLocked(s);
    }
    if (ShaderV2::ReadyVerifyWanted()) {
        (void)HarvestVerifyMisses();
    }
    // The mip-bias flag also gates the selection of new Ready pipelines (PipelineAllowed); with
    // BB_V2_READY_B_SKIP_IDLE no PreparePass may run for a whole frame, so refresh it once here.
    // RecordAllowed's per-draw refresh in the gate covers a change inside the frame.
    rasterizer.UpdateReadyMipBias();
    if (HasPendingWork()) {
        const bool ended = state->scheduler != nullptr && state->scheduler->IsRendering();
        if (ended) {
            state->scheduler->EndRendering();
        }
        if (BCounters()) {
            NotePrepareCall(PrepareSite::Frame, CallPending, PendingWorkMask(), ended);
        }
        (void)PreparePass(rasterizer);
    }
}

void SetSceneMipBias(float bias) noexcept {
    if (state == nullptr) {
        return;
    }
    State& s = *state;
    const u32 bits = bias != 0.0f ? std::bit_cast<u32>(bias) : 0u;
    const u32 prev = s.scene_mip_bias_bits.exchange(bits, std::memory_order_acq_rel);
    s.scene_mip_bias_active.store(bits != 0u, std::memory_order_release);
    if (prev == bits) {
        return;
    }
    BbResources::ReadyValues::NoteMemoEpoch();
    // Changing between two non-zero upscaler presets keeps spec_key bit 8 = 1 while changing the
    // VkSampler mipLodBias magnitude: advance the Ready table epoch so biased entries republish.
    if (prev != 0u && bits != 0u && ShaderV2::ReadyMipBiasWanted()) {
        std::scoped_lock lock{s.mutex};
        s.extra_epoch_salt.fetch_add(1, std::memory_order_release);
        EnsureEpochLocked(s);
    }
}

void SetSceneMipBiasActive(bool active) noexcept {
    SetSceneMipBias(active ? -1.0f : 0.0f);
}

bool SceneMipBiasActive() noexcept {
    return Available() && state->scene_mip_bias_active.load(std::memory_order_acquire);
}

ReadyVerifyMiss HarvestVerifyMisses() {
    if (!Available() || !state->control_buffer ||
        state->control_buffer->mapped_data.size() < sizeof(ReadyControlBuffer)) {
        std::scoped_lock miss_lock{verify_miss_mutex};
        return last_verify_miss;
    }
    State& s = *state;
    s.control_buffer->Invalidate(0, sizeof(ReadyControlBuffer));
    ReadyControlBuffer ctrl{};
    std::memcpy(&ctrl, s.control_buffer->mapped_data.data(), sizeof(ctrl));
    std::scoped_lock lock{s.mutex, verify_miss_mutex};
    const bool new_miss_key =
        ctrl.miss_kind != 0 &&
        (ctrl.miss_kind != last_verify_miss.kind || ctrl.miss_word0 != last_verify_miss.word0 ||
         ctrl.miss_word1 != last_verify_miss.word1 || ctrl.miss_spec_key != last_verify_miss.spec_key ||
         ctrl.miss_epoch != last_verify_miss.push_epoch);
    if (u64(ctrl.miss_count) > s.harvested_misses) {
        const u64 delta = u64(ctrl.miss_count) - s.harvested_misses;
        s.harvested_misses = u64(ctrl.miss_count);
        stat_misses.fetch_add(delta, std::memory_order_relaxed);
    }
    // BB_V2_READY_TSHARP_INDEX verify oracle: the GPU compared each pushed index with the hash
    // lookup of the same sharp; the difference is a CPU bug or a stale epoch, never a miss.
    if (u64(ctrl.index_mismatch) > s.harvested_index_mismatch) {
        const u64 delta = u64(ctrl.index_mismatch) - s.harvested_index_mismatch;
        s.harvested_index_mismatch = u64(ctrl.index_mismatch);
        BbStats::v2_ready_index_mismatch.fetch_add(delta, std::memory_order_relaxed);
    }
    // BB_V2_READY_FLAT_ROOTS verify oracle: the module read each flat root word or typed element
    // both ways; a disagreement is a stale resolution or a module bug, never a miss.
    if (u64(ctrl.flat_mismatch_count) > s.harvested_flat_mismatch) {
        const u64 delta = u64(ctrl.flat_mismatch_count) - s.harvested_flat_mismatch;
        s.harvested_flat_mismatch = u64(ctrl.flat_mismatch_count);
        BbStats::v2_ready_flat_mismatch.fetch_add(delta, std::memory_order_relaxed);
    }
    if (new_miss_key && TraceListHas(ctrl.miss_kind == ReadyMissSampler ? "BB_V2_READY_TRACE_SMP"
                                                                        : "BB_V2_READY_TRACE_IMG",
                                     ctrl.miss_word0)) {
        const u32 cur_epoch = s.current_epoch.load(std::memory_order_relaxed);
        std::printf("V2 trace miss-table: kind=%u w0=%#x w1=%#x w2=%#x w3=%#x spec=%#x "
                    "push_epoch=%u count=%llu epoch=%u published=%u image_sets=%u "
                    "sampler_sets=%u images=%zu samplers=%zu\n",
                    ctrl.miss_kind, ctrl.miss_word0, ctrl.miss_word1, ctrl.miss_word2,
                    ctrl.miss_word3, ctrl.miss_spec_key, ctrl.miss_epoch,
                    static_cast<unsigned long long>(ctrl.miss_count), cur_epoch,
                    s.published_epoch.load(std::memory_order_relaxed), s.image_sets,
                    s.sampler_sets, s.shadow_images.size(), s.shadow_samplers.size());
        if (ctrl.miss_kind == ReadyMissImage) {
            u32 shown = 0;
            for (const auto& e : s.shadow_images) {
                if ((e.flags & ReadyEntryValid) == 0 || e.tsharp[0] != ctrl.miss_word0) {
                    continue;
                }
                std::printf("  img entry w0=%#x w1=%#x w2=%#x w3=%#x w4=%#x w5=%#x w6=%#x w7=%#x "
                            "spec=%#x flags=%#x epoch=%u\n",
                            e.tsharp[0], e.tsharp[1], e.tsharp[2], e.tsharp[3], e.tsharp[4],
                            e.tsharp[5], e.tsharp[6], e.tsharp[7], e.spec_key, e.flags, e.epoch);
                if (++shown >= 8) {
                    break;
                }
            }
            if (shown == 0) {
                std::printf("  img entry: none with this w0\n");
            }
        } else {
            u32 shown = 0;
            for (const auto& e : s.shadow_samplers) {
                if ((e.flags & ReadyEntryValid) == 0 || e.ssharp[0] != ctrl.miss_word0) {
                    continue;
                }
                std::printf("  smp entry w0=%#x w1=%#x w2=%#x w3=%#x spec=%#x flags=%#x epoch=%u\n",
                            e.ssharp[0], e.ssharp[1], e.ssharp[2], e.ssharp[3], e.spec_key,
                            e.flags, e.epoch);
                if (++shown >= 8) {
                    break;
                }
            }
            if (shown == 0) {
                std::printf("  smp entry: none with this w0\n");
            }
        }
    }
    last_verify_miss = {
        s.harvested_misses,
        ctrl.miss_kind,
        ctrl.miss_word0,
        ctrl.miss_word1,
        ctrl.miss_spec_key,
        ctrl.miss_word2,
        ctrl.miss_word3,
        ctrl.miss_epoch,
    };
    return last_verify_miss;
}

bool TestGrowTableForUnitTest(bool images, u32 insert_count, u32& out_sets, bool& out_unavailable) {
    State s{};
    s.current_epoch.store(1, std::memory_order_relaxed);
    s.shadow_images.resize(u64(s.image_sets) * ReadyImageWays);
    s.image_tags.resize(u64(s.image_sets) * ReadyImageWays);
    s.dirty_image_buckets.assign(s.image_sets, 0);
    s.shadow_samplers.resize(u64(s.sampler_sets) * ReadySamplerWays);
    s.dirty_sampler_buckets.assign(s.sampler_sets, 0);

    const bool test_overflow = (insert_count == ~0u);
    const u32 target = test_overflow ? 9u : insert_count;
    if (images) {
        const u32 collide_mask = test_overflow ? (ReadyMaxImageSets - 1u) : (ReadyImageSets - 1u);
        std::vector<std::array<u32, 8>> inserted;
        inserted.reserve(target);
        for (u32 v = 1; inserted.size() < target; ++v) {
            std::array<u32, 8> tsharp{};
            tsharp[0] = v;
            tsharp[1] = 0x100000u;
            tsharp[3] = 0x80000000u;
            if ((ReadyHashTSharp(tsharp, 1u) & collide_mask) != 0) {
                continue;
            }
            const u32 bindless_idx = u32(inserted.size()) + 1u;
            const bool ok = InsertImageLocked(s, tsharp, 1u, bindless_idx, {}, false);
            if (test_overflow && inserted.size() == 8u) {
                if (ok || !s.context_unavailable) {
                    return false;
                }
                break;
            }
            if (!ok) {
                return false;
            }
            inserted.push_back(tsharp);
        }
        for (size_t i = 0; i < inserted.size(); ++i) {
            const auto* found = FindImageLocked(s, inserted[i], 1u);
            if (found == nullptr || found->bindless_index != u32(i) + 1u) {
                return false;
            }
        }
        out_sets = s.image_sets;
    } else {
        const u32 collide_mask =
            test_overflow ? (ReadyMaxSamplerSets - 1u) : (ReadySamplerSets - 1u);
        std::vector<std::array<u32, 4>> inserted;
        inserted.reserve(target);
        for (u32 v = 1; inserted.size() < target; ++v) {
            std::array<u32, 4> ssharp{v, 1u, 0u, 0u};
            if ((ReadyHashSSharp(ssharp, 1u) & collide_mask) != 0) {
                continue;
            }
            const u32 bindless_idx = u32(inserted.size()) + 1u;
            const bool ok = InsertSamplerLocked(s, ssharp, 1u, bindless_idx);
            if (test_overflow && inserted.size() == 8u) {
                if (ok || !s.context_unavailable) {
                    return false;
                }
                break;
            }
            if (!ok) {
                return false;
            }
            inserted.push_back(ssharp);
        }
        for (size_t i = 0; i < inserted.size(); ++i) {
            const auto* found = FindSamplerLocked(s, inserted[i], 1u);
            if (found == nullptr || found->bindless_index != u32(i) + 1u) {
                return false;
            }
        }
        out_sets = s.sampler_sets;
    }
    out_unavailable = s.context_unavailable;
    return true;
}

void NoteReadySelection(bool ready, std::string_view reason) noexcept {
    if (ready) {
        stat_selections_ready.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    stat_selections_fallback.fetch_add(1, std::memory_order_relaxed);
    if (!reason.empty()) {
        std::scoped_lock lock{reason_mutex};
        ++fallback_reasons[std::string(reason)];
    }
}

void NoteReadyDraw(bool ready) noexcept {
    if (ready) {
        stat_draws_ready.fetch_add(1, std::memory_order_relaxed);
        if (PassTraceEnabled()) {
            // Close the gap: the pass ends since the previous Ready draw belong to this pair.
            std::scoped_lock lock{pass_trace_mutex};
            ++pass_gap_draws;
            if (pass_end_gap_calls == 0) {
                ++pass_gap_without_end;
            }
            for (const auto& [caller, count] : pass_end_gap) {
                pass_end_window[caller] += count;
            }
            pass_end_gap.clear();
            pass_end_gap_calls = 0;
        }
    } else {
        stat_draws_fallback.fetch_add(1, std::memory_order_relaxed);
    }
}

void NoteMissHandled() noexcept {
    stat_misses.fetch_add(1, std::memory_order_relaxed);
}

void NoteRecordFallback() noexcept {
    stat_record_fallbacks.fetch_add(1, std::memory_order_relaxed);
}

void SetBackingCheckForUnitTest(BackingCheckFn fn) noexcept {
    if (state != nullptr) {
        state->test_backing_fn.store(fn, std::memory_order_release);
    }
}

void BumpInvalidationEpochForUnitTest() noexcept {
    if (!Available()) {
        return;
    }
    State& s = *state;
    std::scoped_lock lock{s.mutex};
    s.extra_epoch_salt.fetch_add(1, std::memory_order_release);
    EnsureEpochLocked(s);
}

void PrintSummary(bool final) {
    std::scoped_lock summary_lock{summary_mutex};
    // On close the window thread prints and then calls std::_Exit: no Flush()/Finish() may be
    // recorded from here, but the counters are only meaningful once the GPU has finished the
    // submissions already in flight. Shutdown() does Finish() and takes the same mutex.
    if (final && (ShaderV2::ReadyVerifyWanted() || ShaderV2::ReadyGpuFlatPrepVerify()) &&
        state != nullptr && state->ready && state->scheduler != nullptr) {
        const u64 sub = state->scheduler->SubmittedTick();
        if (sub != 0 && state->scheduler->GetWorkSemaphore() != nullptr) {
            state->scheduler->GetWorkSemaphore()->Wait(sub);
        }
    }
    GpuPrepPrintSummary(final);
    if (!ShaderV2::ReadyWanted()) {
        return;
    }
    const u64 rd = stat_draws_ready.load(std::memory_order_relaxed);
    const u64 fb = stat_draws_fallback.load(std::memory_order_relaxed);
    const u64 tot = rd + fb;
    const double pct = tot != 0 ? (100.0 * double(rd) / double(tot)) : 0.0;
    const u64 miss = stat_misses.load(std::memory_order_relaxed);
    const u64 rec_fb = stat_record_fallbacks.load(std::memory_order_relaxed);
    std::printf("V2 ready summary: ready_draws=%llu fallback_draws=%llu (%.2f%% ready) "
                "sel_ready=%llu sel_fallback=%llu rec_fb=%llu misses=%llu bindless_epoch=%llu\n",
                (unsigned long long)rd, (unsigned long long)fb, pct,
                (unsigned long long)stat_selections_ready.load(std::memory_order_relaxed),
                (unsigned long long)stat_selections_fallback.load(std::memory_order_relaxed),
                (unsigned long long)rec_fb, (unsigned long long)miss,
                (unsigned long long)Bindless::ReleaseEpoch());
    ReadyVerifyMiss verify_miss{};
    {
        std::scoped_lock miss_lock{verify_miss_mutex};
        verify_miss = last_verify_miss;
    }
    if (miss != 0 && verify_miss.kind != 0) {
        std::printf("  V2 ready first miss: kind=%u w0=%#x w1=%#x w2=%#x w3=%#x spec=%#x "
                    "push_epoch=%u\n",
                    verify_miss.kind, verify_miss.word0, verify_miss.word1, verify_miss.word2,
                    verify_miss.word3, verify_miss.spec_key, verify_miss.push_epoch);
    }
    if (IndexRequested()) {
        std::printf("  V2 ready T#/S# index: usable=%d entries=%llu/%llu pushed=%llu "
                    "hash_fallback=%llu (resolve %llu, spec %llu, no entry %llu) "
                    "mismatches=%llu gate=%llu gate_plain=%llu record_missing=%llu\n",
                    int(IndexUsable()),
                    (unsigned long long)ImageIndexEntries(),
                    (unsigned long long)SamplerIndexEntries(),
                    (unsigned long long)BbStats::v2_ready_index_pushed.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_fallback.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_fb_resolve.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_fb_match.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_fb_lookup.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_mismatch.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_gate_used.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_gate_plain.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_record_missing.load(
                        std::memory_order_relaxed));
    }
    if (bb_env_on("BB_V2_READY_INDEX_ON_WORKERS") != 0) {
        std::printf("  V2 ready index on workers: used=%llu no_block=%llu epoch=%llu "
                    "generation=%llu\n",
                    (unsigned long long)BbStats::v2_ready_index_worker_used.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_worker_no_block.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_worker_epoch.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_index_worker_generation.load(
                        std::memory_order_relaxed));
    }
    if (FlatRootsRequested()) {
        std::printf("  V2 ready flat roots: usable=%d rows=%llu root_entries=%llu "
                    "vsharp_entries=%llu empty_draws=%llu memo_hits=%llu flat_mismatch=%llu\n",
                    int(FlatRootsUsable()),
                    (unsigned long long)BbStats::v2_ready_flat_rows.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_flat_roots.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_flat_vsharp.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_flat_empty.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_flat_memo_hits.load(
                        std::memory_order_relaxed),
                    (unsigned long long)BbStats::v2_ready_flat_mismatch.load(
                        std::memory_order_relaxed));
    }
    if (ShaderV2::ReadyLog()) {
        std::scoped_lock lock{reason_mutex};
        for (const auto& [r, c] : fallback_reasons) {
            std::printf("  V2 ready fallback [%s]: %llu\n", r.c_str(), (unsigned long long)c);
        }
    }
    std::fflush(stdout);
    std::fflush(stderr);
}

void InitializeForUnitTest() noexcept {
    Shutdown();
    auto created = std::make_unique<State>();
    created->current_epoch.store(1, std::memory_order_relaxed);
    created->published_epoch.store(1, std::memory_order_relaxed);
    created->published_table_masks.store(
        ReadyPackTableMasks(created->image_sets - 1u, created->sampler_sets - 1u),
        std::memory_order_relaxed);
    created->shadow_images.resize(u64(created->image_sets) * ReadyImageWays);
    created->image_tags.resize(u64(created->image_sets) * ReadyImageWays);
    created->dirty_image_buckets.assign(created->image_sets, 0);
    created->shadow_samplers.resize(u64(created->sampler_sets) * ReadySamplerWays);
    created->dirty_sampler_buckets.assign(created->sampler_sets, 0);
    created->ready = true;
    state = created.release();
}

} // namespace Vulkan::V2Ready
