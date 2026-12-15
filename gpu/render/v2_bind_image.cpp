// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, runtime binder: one v2 stage's plan descriptors. The old path's
// BindTextures is the reference for every variant: the T# is rebuilt from the flattened user
// data and turned into a view by ImageViewInfo (2D/array/cube/depth), the S# gets the edits
// the shader made plus the gather-LZ clone, and constant tables are copied at bind time (the
// old SRT walker's snapshot) rather than bound as live guest ranges.
#include "render/v2_bind_image.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <xxhash.h>

#include "bbport_button_prompts.h"
#include "memory/dirty_tracker.h"
#include "render/pipeline.h"
#include "render/bindless.h"
#include "render/raster_internal.h"
#include "render/shader_v2.h"
#include "render/v2_jitter_shader.h"
#include "shader/backend/bindings.h"
#include "render/v2_bind_tables.h"
#include "render/v2_cost.h"
#include "render/v2_flat_stats.h"
#include "render/v2_material_memo.h"
#include "render/v2_set_skip.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/plan/sampler_edits.h"
#include "shim/bb_env.h"
#include "upscale/upscaler_hints.h"
#include "upscale/v2_camera_tracker.h"
#include "upscale/vk_frame_generation.h"

namespace Vulkan::V2BindImage {

SamplerChoice PrepareSampler(u32 usage, u32 sampler_edits, Gcn::Sampler sharp, bool depth,
                             float extra_lod_bias, bool surface_uv) {
    sharp = GcnV2::Plan::ApplySamplerEdits(sharp, sampler_edits);
    const bool gather_lz = (usage & u32(GcnV2::Plan::UsageGatherLevelZero)) != 0;
    if (gather_lz) {
        // The lowering's four explicit-LOD samples are exact only with point taps at the texel
        // centres and the clone's own min/bias fields at zero (plan/sampler_edits.h).
        sharp = GcnV2::Plan::GatherLevelZeroSampler(sharp);
    }
    // The old path's BindSamplers passes the upscaler's scene bias to plain samplers only; the
    // clone's explicit Lod 0 must not move either.
    const bool keep_bias = !depth && !gather_lz && surface_uv;
    return SamplerChoice{sharp, keep_bias ? extra_lod_bias : 0.0f};
}

} // namespace Vulkan::V2BindImage

namespace Vulkan {

namespace {

/// BB_STREAM_STATS: which part of the v2 binder fills the stream ring (bytes per stage draw).
bool StreamStats() {
    static const bool on = bb_env_on("BB_STREAM_STATS");
    return on;
}

/// A sampled T# that resolved to the same image while nothing over its range changed: the
/// description, the image it found and the view are reused without the image-description cache
/// lookup and FindTexture. The generation and the image's own up-to-date state are rechecked on
/// every hit, so an upload or a new view still goes through the normal path.
struct alignas(64) ImageMemo {
    std::array<u64, 4> sharp{};
    VAddr guest_address = 0;
    u64 guest_size = 0;
    u64 generation = 0;
    u64 wide_generation = 0;
    u64 bindless_epoch = 0;
    VideoCore::ImageId raw_image_id{};
    VideoCore::ImageId bound_image_id{};
    VideoCore::TextureCache::ViewMemo view;
    vk::ImageView cached_view{};
    VideoCore::ImageViewInfo view_info{};
    u32 flags = 0;
    u32 bindless_index = Bindless::InvalidIndex;
    vk::ImageLayout bindless_layout = vk::ImageLayout::eUndefined;
    u8 bindless_kind = 0xFF;
    bool valid = false;
};

constexpr u32 ImageMemoSlots = 8192;

struct V2SamplerMemo {
    u64 raw_lo = 0;
    u64 raw_hi = 0;
    u64 params = 0;
    VAddr border_base = 0;
    u64 bindless_epoch = 0;
    vk::Sampler sampler{};
    Gcn::Sampler processed_sharp{};
    float extra_lod_bias = 0.0f;
    u32 bindless_index = Bindless::InvalidIndex;
    bool valid = false;
};

constexpr u32 V2SamplerMemoSlots = 512;

V2SamplerMemo& V2SamplerMemoSlot(u64 raw_lo, u64 raw_hi, u64 params) {
    static thread_local std::unique_ptr<std::array<V2SamplerMemo, V2SamplerMemoSlots>> slots;
    if (!slots) {
        slots = std::make_unique<std::array<V2SamplerMemo, V2SamplerMemoSlots>>();
    }
    u64 hash = (raw_lo ^ (raw_hi * 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
    hash = (hash ^ params) * 0x94D049BB133111EBull;
    hash ^= hash >> 32;
    return (*slots)[hash & (V2SamplerMemoSlots - 1)];
}

/// The 32 bytes of a T# as the memo keys them.
[[nodiscard]] std::array<u64, 4> SharpKey(const Gcn::Image& sharp) {
    std::array<u64, 4> words;
    std::memcpy(words.data(), &sharp, sizeof(words));
    return words;
}

/// Whether a memo key is `words`. A 32-byte memcmp is a libc call at this size (only small
/// constant compares inline); four loads and compares are not.
[[nodiscard]] bool SameKey(const std::array<u64, 4>& key, const std::array<u64, 4>& words) {
    return key[0] == words[0] && key[1] == words[1] && key[2] == words[2] && key[3] == words[3];
}

ImageMemo& ImageMemoSlot(const std::array<u64, 4>& words, u32 flags) {
    // On the heap: a thread_local array this large counts into static TLS, which is carved out
    // of the top of every guest thread's stack (64 KiB + margin); the audio thread then has no
    // room for its own HLE frames.
    static thread_local std::unique_ptr<std::array<ImageMemo, ImageMemoSlots>> slots;
    if (!slots) {
        slots = std::make_unique<std::array<ImageMemo, ImageMemoSlots>>();
    }
    // The T# address is 256-byte aligned, and images are often allocated on much larger
    // boundaries: (address >> 6) & 255 used only the low six bits of the 38-bit base address
    // (64 slots, four for page-aligned textures), so distinct textures kept evicting each
    // other. Hash the whole T# and the depth/array flags like the descriptor cache does; the
    // memo's own key still decides whether a slot matches.
    u64 hash = u64(flags) * 0x9E3779B97F4A7C15ull;
    for (const u64 word : words) {
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        hash ^= hash >> 32;
    }
    return (*slots)[hash & (ImageMemoSlots - 1)];
}

/// The flattened user data of a stage repeats from one draw to the next far more often than the
/// draw does (a program's table pointers and constants stay put while objects change). The copy
/// into the stream ring is skipped while the words are identical: an offset mapped in this
/// submission cannot be handed out again before the submission completes (StreamBuffer sections
/// remember the tick), so the descriptor may keep pointing at it.
struct FlatMemo {
    u64 stream_lap = 0;
    u32 size = 0;
    u64 offset = 0;
    XXH128_hash_t hash{};
};

constexpr u32 FlatMemoSlots = 1024;

FlatMemo& FlatMemoSlot(const XXH128_hash_t& hash) {
    static thread_local std::unique_ptr<std::array<FlatMemo, FlatMemoSlots>> slots;
    if (!slots) {
        slots = std::make_unique<std::array<FlatMemo, FlatMemoSlots>>();
    }
    return (*slots)[hash.low64 & (FlatMemoSlots - 1)];
}

extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);

inline bool IsRangeMappedFast(VAddr address, u32 bytes) {
    if (address == 0 || bytes == 0) {
        return false;
    }
    static thread_local std::array<uintptr_t, 4> cached_pages{~uintptr_t(0), ~uintptr_t(0),
                                                              ~uintptr_t(0), ~uintptr_t(0)};
    const uintptr_t p0 = uintptr_t(address) & ~uintptr_t(0xFFF);
    const uintptr_t p1 = uintptr_t(address + bytes - 1) & ~uintptr_t(0xFFF);
    if (p0 == p1) {
        const size_t idx = (p0 >> 12) & 3u;
        if (cached_pages[idx] == p0) [[likely]] {
            return true;
        }
        if (!runtime_memory_is_mapped(address, bytes)) [[unlikely]] {
            return false;
        }
        cached_pages[idx] = p0;
        return true;
    }
    return runtime_memory_is_mapped(address, bytes) != 0;
}

struct TableMemo {
    u64 draw_serial = 0;
    u64 stream_lap = 0;
    u64 cpu_epoch = 0;
    VAddr address = 0;
    VAddr prev_address = 0;
    u32 bytes = 0;
    u32 verified_bytes = 0;
    u64 offset = 0;
    bool has_snapshot = false;
    std::array<u32, 64> inline_words{};
    std::vector<u32> overflow_words;

    u32* Data(u32 byte_count) {
        const u32 words = byte_count / sizeof(u32);
        if (words <= inline_words.size()) {
            return inline_words.data();
        }
        if (overflow_words.size() < words) {
            overflow_words.resize(words);
        }
        return overflow_words.data();
    }
};

constexpr u32 TableMemoSets = 1024;

TableMemo& TableMemoSlot(VAddr address, u64 cur_lap) {
    struct Set {
        std::array<TableMemo, 2> way{};
        u8 victim = 0;
    };
    static thread_local std::unique_ptr<std::array<Set, TableMemoSets>> sets;
    if (!sets) {
        sets = std::make_unique<std::array<Set, TableMemoSets>>();
    }
    const u64 hash = (address >> 4) * 0x9E3779B97F4A7C15ull;
    auto& set = (*sets)[(hash >> 54) & (TableMemoSets - 1)];
    for (u32 w = 0; w < 2; ++w) {
        if (set.way[w].address == address || set.way[w].prev_address == address) {
            return set.way[w];
        }
    }
    for (u32 w = 0; w < 2; ++w) {
        if (set.way[w].address == 0 || set.way[w].stream_lap != cur_lap) {
            return set.way[w];
        }
    }
    // Protect verified repeat tables (pass/camera/material SRTs) from one-shot per-draw tables.
    if (set.way[0].has_snapshot != set.way[1].has_snapshot) {
        return set.way[set.way[0].has_snapshot ? 1 : 0];
    }
    return set.way[(set.victim++ & 1u)];
}

u64 SnapshotTableMemoized(VideoCore::StreamBuffer& stream, u64 alignment, u64 tick, u64 draw_serial,
                          VAddr address, u32 bytes, u32 hint_bytes, bool stream_stats) {
    address &= 0xFFFFFFFFFFFFull;
    if (IsRangeMappedFast(address, bytes)) {
        const u64 cur_lap = stream.Lap();
        auto& memo = TableMemoSlot(address, cur_lap);
        if (memo.draw_serial == draw_serial && memo.address == address && memo.bytes >= bytes &&
            stream.Touch(memo.offset, memo.bytes, memo.stream_lap, tick)) {
            return memo.offset;
        }
        const void* src = reinterpret_cast<const void*>(address);
        // Untrapped CPU-hot pages do not bump cpu_change_epoch on guest stores, so cross-draw
        // reuse always verifies the snapshot bytes directly in L1 (~3 ns for 64..256 B).
        if (memo.address == address && memo.bytes >= bytes && memo.has_snapshot &&
            stream.Touch(memo.offset, memo.bytes, memo.stream_lap, tick)) {
            const u32 check_bytes = std::min(memo.bytes, std::max(bytes, hint_bytes));
            if (std::memcmp(memo.Data(check_bytes), src, check_bytes) == 0) {
                memo.verified_bytes = check_bytes;
                memo.draw_serial = draw_serial;
                return memo.offset;
            }
        }
        const bool seen_before = (memo.prev_address == address);
        memo.prev_address = address;
        u32 copy_bytes = std::max(bytes, hint_bytes);
        if (copy_bytes > bytes && !IsRangeMappedFast(address, copy_bytes)) {
            copy_bytes = bytes;
        }
        if (stream_stats) {
            BbStats::v2_table_bytes.fetch_add(copy_bytes, std::memory_order_relaxed);
            BbStats::v2_table_copies.fetch_add(1, std::memory_order_relaxed);
        }
        const auto [mapped, offset] = stream.Map(copy_bytes, alignment);
        ASSERT_MSG(mapped != nullptr, "v2 table: no room in the stream buffer");
        std::memcpy(mapped, src, copy_bytes);
        stream.Commit();
        const u64 new_lap = stream.Lap();
        memo.draw_serial = draw_serial;
        memo.stream_lap = new_lap;
        memo.address = address;
        memo.bytes = copy_bytes;
        memo.offset = offset;
        if (seen_before) {
            memo.verified_bytes = copy_bytes;
            memo.has_snapshot = true;
            std::memcpy(memo.Data(copy_bytes), src, copy_bytes);
        } else {
            memo.verified_bytes = 0;
            memo.has_snapshot = false;
        }
        return offset;
    }
    if (stream_stats) {
        BbStats::v2_table_bytes.fetch_add(bytes, std::memory_order_relaxed);
        BbStats::v2_table_copies.fetch_add(1, std::memory_order_relaxed);
    }
    const auto [mapped, offset] = stream.Map(bytes, alignment);
    ASSERT_MSG(mapped != nullptr, "v2 table: no room in the stream buffer");
    V2BindTables::Snapshot(address, bytes,
                           std::span<u32>{reinterpret_cast<u32*>(mapped), bytes / sizeof(u32)});
    stream.Commit();
    return offset;
}

constexpr u32 MaxTexSetDescriptors = 64;
constexpr u32 MaxTexSetImages = 48;
constexpr u32 MaxTexSetWords = MaxTexSetDescriptors * 8;
constexpr u32 V2TexSetMemoSlots = 2048;

struct V2TexSetImageEntry {
    VideoCore::ImageId raw_id{};
    VideoCore::ImageId image_id{};
    const void* backing = nullptr;
    VAddr guest_address = 0;
    u64 guest_size = 0;
    u64 generation = 0;
    vk::ImageLayout expected_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
};

struct V2TexSetMemo {
    u64 pgm_hash = 0;
    u64 state_sig = 0;
    VAddr border_base = 0;
    u64 readable_mask = 0;
    u64 wide_gen = 0;
    u64 release_epoch = 0;
    /// BB_V2_PASS_IMAGE_FAST: the pass serial and image-state epoch of the last full validation
    /// (all layouts checked, all images marked found in that pass).
    u64 validated_pass = 0;
    u64 validated_img_epoch = 0;
    u32 word_count = 0;
    u16 num_valid_images = 0;
    u16 non_bindless_count = 0;
    bool bindless = false;
    bool valid = false;
    Shader::AbiV2::BindlessPushData bindless_push{};
    std::array<u32, MaxTexSetWords> words{};
    std::array<V2TexSetImageEntry, MaxTexSetImages> valid_images{};
    std::array<vk::DescriptorImageInfo, MaxTexSetDescriptors> infos{};
    std::array<u32, MaxTexSetDescriptors> bindings{};
    std::array<vk::DescriptorType, MaxTexSetDescriptors> types{};
};

V2TexSetMemo& V2TexSetMemoSlot(u64 hash) {
    static thread_local std::unique_ptr<std::array<V2TexSetMemo, V2TexSetMemoSlots>> slots;
    if (!slots) {
        slots = std::make_unique<std::array<V2TexSetMemo, V2TexSetMemoSlots>>();
    }
    return (*slots)[hash & (V2TexSetMemoSlots - 1)];
}

struct V2TexSetScratch {
    std::array<u32, MaxTexSetWords> pre_resolved_words{};
    std::array<V2TexSetImageEntry, MaxTexSetImages> set_image_entries{};
    std::array<vk::DescriptorImageInfo, MaxTexSetDescriptors> set_infos{};
    std::array<u32, MaxTexSetDescriptors> set_bindings{};
    std::array<vk::DescriptorType, MaxTexSetDescriptors> set_types{};
};

V2TexSetScratch& GetV2TexSetScratch() {
    static thread_local std::unique_ptr<V2TexSetScratch> scratch;
    if (!scratch) {
        scratch = std::make_unique<V2TexSetScratch>();
    }
    return *scratch;
}

/// A descriptor whose words lie in the flattened user data or in immediate bits: the same reads
/// V2BindTables::Resolve makes for that case, without scanning for a table pointer. Every word of
/// the sharp is written, so the caller does not have to zero the array first.
bool ResolveFlat(const ShaderV2::DescriptorBinding& binding, std::span<const u32> flat,
                 std::array<u32, 8>& dwords) {
    bool readable = true;
    for (u32 i = 0; i < binding.dwords && i < dwords.size(); ++i) {
        if (binding.source[i] == ShaderV2::DescriptorBinding::FlatNone) {
            dwords[i] = binding.immediate[i];
        } else if (binding.source[i] < flat.size()) {
            dwords[i] = flat[binding.source[i]];
        } else {
            dwords[i] = 0;
            readable = false;
        }
    }
    return readable;
}

} // namespace

Rasterizer::V2FlatBinding Rasterizer::PrepareV2Flat(const Shader::Info& stage, u32 stage_index,
                                                    const RingStage* ring_stage) {
    // The v2 ABI: what is not a packed SGPR (the flattened SRT record) stays in a storage buffer
    // at the stage's own binding, copied per draw into the stream buffer like the old backend's
    // Flatbuf resource. A module whose slots cover every read never names it.
    const auto flat = stage.FlatUserData();
    if (V2SetSkip::CensusEnabled() || V2SetSkip::SkipEnabled()) {
        V2SetSkip::StageBegin(stage_index, stage.pgm_hash, flat);
    }
    V2FlatStats::Report();
    // Stage A already copied the same words into the constant ring for this packet (the flat
    // record of a v2 stage, one copy guest->ring): bind that region, no copy on stage B. The
    // entry comes from the stage's RingStage, which BindV2Descriptors found once.
    if (ring_stage != nullptr) {
        const RingBinding* flat_ring = nullptr;
        for (u32 i = 0; i < ring_stage->count; ++i) {
            const RingBinding& binding = ring_stage->bindings[i];
            if (binding.index != FlatRingIndex) {
                continue;
            }
            if (binding.direct != nullptr || binding.offset < RingCpuOnlyRoot) {
                flat_ring = &binding;
            }
            break;
        }
        if (flat_ring != nullptr) {
            if (V2FlatStats::Enabled()) {
                V2FlatStats::ring_hits.fetch_add(1, std::memory_order_relaxed);
            }
            return {RingHandle(flat_ring->ring), flat_ring->offset, flat_ring->size,
                    RingAddress(flat_ring->ring) + flat_ring->offset};
        }
        if (V2FlatStats::Enabled()) {
            V2FlatStats::no_entry.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (V2FlatStats::Enabled()) {
        V2FlatStats::no_ring_stage.fetch_add(1, std::memory_order_relaxed);
    }
    // At least the SGPR word the module may index, zero-filled: a descriptor range of zero
    // bytes is not a valid storage buffer.
    std::array<u32, Shader::NUM_USER_DATA_REGS> padded;
    const u32* data = flat.data();
    size_t words = flat.size();
    if (words < padded.size()) {
        std::ranges::copy(flat, padded.begin());
        // Only the words the stage did not supply need zeros: the full array was cleared on
        // every draw before (the binder's memset).
        std::fill(padded.begin() + words, padded.end(), 0u);
        data = padded.data();
        words = padded.size();
    }
    const u32 size = u32(words * sizeof(u32));
    auto& stream = buffer_cache.GetStreamBuffer();
    const XXH128_hash_t fhash = XXH3_128bits(data, size);
    auto& flat_memo = FlatMemoSlot(fhash);
    const u64 tick = scheduler.CurrentTick();
    bool flat_copied = false;
    const u64 offset = [&] {
        BB_SECTION(V2Flat);
        if (flat_memo.size == size && XXH128_isEqual(flat_memo.hash, fhash) &&
            stream.Touch(flat_memo.offset, size, flat_memo.stream_lap, tick)) {
            return flat_memo.offset;
        }
        const u64 copied = stream.Copy(data, size, instance.StorageMinAlignment());
        flat_memo.stream_lap = stream.Lap();
        flat_memo.size = size;
        flat_memo.offset = copied;
        flat_memo.hash = fhash;
        flat_copied = true;
        return copied;
    }();
    if (StreamStats() && flat_copied) {
        BbStats::v2_flat_bytes.fetch_add(size, std::memory_order_relaxed);
    }
    return {stream.Handle(), offset, size, stream.BufferDeviceAddress() + offset};
}

void Rasterizer::BindV2Descriptors(const Pipeline& pipeline, const Shader::Info& stage, u32 stage_index,
                                   std::span<const ShaderV2::DescriptorBinding> descriptors,
                                   Shader::Backend::Bindings& binding, Shader::PushData& push_data,
                                   bool& uses_dma, u32& write_index, const PreparedStage* prepared,
                                   DrawBindingContext& ctx) {
    auto& set_writes = ctx.set_writes;
    auto& buffer_infos = ctx.buffer_infos;
    auto& image_infos = ctx.image_infos;
    const u32 image_begin = image_infos.size();
    const u32 buffer_begin = buffer_infos.size();
    const u32 write_begin = write_index;
    const auto flat = stage.FlatUserData();
    // Bloodborne's display pass (fragment shader 0x38d65b32): image 1 is the LUT every byte of
    // the finished frame goes through, sampler 0 reads it. The old path notes it in
    // Rasterizer::NoteDisplayLut from its image_infos; the v2 plan orders its slots by first
    // use, not by the old info's index, so the LUT is matched by its T# type (the stage's only
    // 1-D array image) and its only sampler. The sharp words themselves are not compared: the
    // old info's GetSharp applies the sharp post ops, which the resolved dwords do not have.
    constexpr u64 display_lut_program = 0x38d65b32ull;
    const bool note_display_lut = stage.pgm_hash == display_lut_program &&
                                  stage.images.size() == 2 && stage.samplers.size() == 1;
    vk::ImageView display_lut_view{};
    vk::Sampler display_lut_sampler_handle{};
    vk::ImageLayout display_lut_layout = vk::ImageLayout::eUndefined;
    // BB_V2_STAGEA_TABLES: the SRT root tables as stage A saw them (the constant engine has
    // rewritten the live guest ring by now). Every table-based descriptor word below reads these.
    // The stage's ring entries are found once here: the old code rescanned every stage of the
    // packet for each root (and the buffer arm searched them per V#).
    const RingStage* const ring_stage = FindRingStage(stage);
    std::array<V2BindTables::StagedTable, Shader::NUM_USER_DATA_REGS> staged_storage{};
    const u32 staged_count = CollectV2StagedTables(ring_stage, staged_storage);
    const std::span<const V2BindTables::StagedTable> staged{staged_storage.data(), staged_count};
    // Whether this stage pushes its flat record as the stage's first buffer info: the skip
    // pairs the storage-buffer infos from there (a stage without the record starts at 0).
    const bool flat_bound = (pipeline.V2FlatStages() & (1u << stage_index)) != 0;

    // A v2-only pipeline never calls BindTextures, whose slow path clears the overflow list and
    // advances the pin epoch. Left at epoch 0, the cache's default pinned looks pinned: every
    // collision lands in the overflow and the 65th throws (inFAMOUS' load). The old path uses
    // its pins only inside one BindTextures call, so a fresh epoch per v2 bind is safe.
    image_desc_overflow.clear();
    ++bind_epoch;

    // Everything this stage can append, reserved once before the two resize() calls: the flat
    // record, at most one table per user-data register and one write per plan descriptor. A
    // resize that grows the vector moves the writes earlier stages appended (the memmove in the
    // draw cost profile), which the reserve makes impossible. The info arrays are
    // static_vectors: fixed capacity, they never reallocate.
    set_writes.reserve(set_writes.size() + 1 + descriptors.size() + Shader::NUM_USER_DATA_REGS);

    // The SGPR entry values the module reads are packed into PushData::ud_regs with the same
    // slot order its generator used (Info::ud_mask), so the push constant is one uniform load
    // per register instead of a storage-buffer read per invocation.
    if (stage.V2PacksUserData()) {
        stage.PushUd(binding, push_data);
    }
    // A module that never reads a SGPR outside its packed slots declares no flat record: it
    // gets no copy, no descriptor write and (table) an empty flat entry.
    if (flat_bound) {
        // The scope ends here: left at function scope it measured the whole descriptor loop
        // below (and read as a ~1 us "flat record" that was never the copy).
        BB_V2_COST_SCOPE(Flat);
        const V2FlatBinding flat_binding = PrepareV2Flat(stage, stage_index, ring_stage);
        if (pipeline.UsesTable()) {
            // The module reads its flat record (SGPRs outside its packed mask) through the row's
            // flat entry, so set 0 has no per-draw user-data write at all.
            const u32 entry =
                Shader::AbiV2::TableFlatEntry(stage.sw_stage == Shader::SwStage::Vertex);
            ctx.table_address[entry] = flat_binding.address;
            ctx.table_size[entry] = flat_binding.size;
        } else {
            set_writes.resize(set_writes.size() + 1);
            buffer_infos.emplace_back(flat_binding.buffer, flat_binding.offset, flat_binding.size);
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = ShaderV2::UserDataBinding(stage_index),
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buffer_infos.back(),
            };
        }
    } else {
        // No record: no stage-A copy, no descriptor write, and the table's flat entry stays
        // {0, 0}. The reuse census still needs the stage's program and user-data hash.
        if (V2SetSkip::CensusEnabled() || V2SetSkip::SkipEnabled()) {
            V2SetSkip::StageBegin(stage_index, stage.pgm_hash, flat);
        }
        V2FlatStats::Report();
    }
    uses_dma |= stage.uses_dma;

    // Precomputed once at Pipeline::CreateLayouts instead of scanning all descriptors per draw.
    using TableRange = V2SetSkip::TableBindingMemo;
    const auto& stage_summary = pipeline.GetV2StageSummary(stage_index);
    const auto& tables = stage_summary.tables;
    const auto& root_max_bytes = stage_summary.root_max_bytes;
    const u32 table_count = stage_summary.table_count;
    const u32 num_img_smp = stage_summary.num_img_smp;
    const u32 non_bindless_count = stage_summary.non_bindless_count;
    const bool has_storage_img = stage_summary.has_storage_img;
    const bool stage_has_bindless = stage_summary.stage_has_bindless;

    if (descriptors.empty()) {
        if (V2SetSkip::SkipEnabled()) {
            V2SetSkip::CaptureStage(stage_index, flat_bound,
                                    std::span<const TableRange>(tables.data(), table_count),
                                    image_infos.data(), image_begin,
                                    image_infos.size() - image_begin, buffer_infos.data(),
                                    buffer_begin, buffer_infos.size() - buffer_begin, write_begin,
                                    set_writes.size() - write_begin, stage.uses_dma,
                                    u64(std::bit_cast<u32>(ctx.sampler_lod_bias)),
                                    ForceAnisoWanted(), Regs().ta_bc_base.Address<VAddr>());
        }
        return;
    }
    static thread_local u64 v2_draw_serial_gen = 0;
    const u64 draw_serial = ++v2_draw_serial_gen;

    // BB_V2_STAGEA_TABLES: stage A indexed a pure v2 stage's ring entries by the plan descriptor
    // (desc_index), so one pass collects them into a direct lookup. BindV2Buffer then binds the
    // entry with an array read instead of decoding the V# and scanning the ring: the per-draw V#
    // pointers change every draw, the ring entry stage A already resolved does not. A mixed stage
    // (old-path buffer indices) keeps the old lookup, unless BB_V2_PLAN_RING made stage A index it
    // by the plan descriptor as well. Left null for the BB_GNM object diagnostics (they read the
    // sharp words) and when stage A made no entries for this stage.
    std::array<const RingBinding*, V2RootRingBase> ring_by_desc{};
    const RingBinding* const* ring_by_desc_ptr = nullptr;
    if (ring_stage != nullptr &&
        (stage.buffers.empty() || ring_stage->indexed_by_v2_desc)) {
        for (u32 i = 0; i < ring_stage->count; ++i) {
            const RingBinding& binding = ring_stage->bindings[i];
            if (binding.index >= ring_by_desc.size()) {
                continue;
            }
            // The same rule as FindRingBinding: an entry a resolve worker left pending, or a
            // range stage A bound in place, is not a ring copy this fast path can bind.
            if (binding.direct != nullptr || binding.offset < RingCpuOnlyRoot) {
                ring_by_desc[binding.index] = &binding;
            }
        }
        ring_by_desc_ptr = ring_by_desc.data();
    }

    // The module's own sampled images and samplers: rebuild each sharp from the stage's
    // flattened user data (the same record the SSBO carries) and bind it at its Plan slot.
    if (!stage_has_bindless || V2SetSkip::SkipEnabled()) {
        image_infos.reserve(image_infos.size() + num_img_smp + (has_storage_img ? descriptors.size() : 0));
    }
    set_writes.resize(set_writes.size() + non_bindless_count + table_count);
    for (u32 i = 0; i < table_count; ++i) {
        BB_SECTION(V2Table);
        const u32 root = tables[i].root;
        const u32 bytes = (tables[i].bytes + 3u) & ~3u;
        VAddr address = 0;
        if (root + 1 < flat.size()) {
            address = (VAddr(flat[root]) | (VAddr(flat[root + 1]) << 32)) & 0xFFFFFFFFFFFFull;
        }
        // The old path's SRT walker copies the table words the draw saw into the flat buffer;
        // binding the live guest range would let the GPU read a later draw's rewrite. Stage A
        // already put this draw's words in the constant ring (BB_V2_STAGEA_TABLES): bind them.
        const V2RootView root_view = FindV2Root(stage, root);
        if (root_view.binding != nullptr && root_view.binding->size >= bytes &&
            root_view.binding->offset < RingCpuOnlyRoot) {
            ctx.constant_table_infos.emplace_back(RingHandle(root_view.binding->ring),
                                                  root_view.binding->offset,
                                                  root_view.binding->size);
        } else {
            // No snapshot (BB_V2_STAGEA_TABLES=0, ring full, or a table larger than the cap):
            // the copy goes straight into the stream ring, as before.
            auto& table_stream = buffer_cache.GetStreamBuffer();
            const u32 hint_bytes =
                root < root_max_bytes.size() ? std::max(bytes, root_max_bytes[root]) : bytes;
            const u64 table_stream_offset =
                SnapshotTableMemoized(table_stream, instance.StorageMinAlignment(),
                                      scheduler.CurrentTick(), draw_serial, address, bytes,
                                      hint_bytes, StreamStats());
            ctx.constant_table_infos.emplace_back(table_stream.Handle(), table_stream_offset,
                                                  bytes);
        }
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = Shader::AbiV2::ConstantTableBindingForSlot(
                ShaderV2::StageSlot(stage_index), root),
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &ctx.constant_table_infos.back(),
        };
    }

    static const bool tex_set_memo_env = !bb_env_off("BB_V2_TEX_SET_MEMO");
    // The display pass is the one stage whose bind is also observed: the set memo replays the
    // descriptor writes without the per-slot choices, so its LUT view and sampler would never be
    // noted. Its descriptors are two, and the shader runs once per frame.
    const bool use_tex_set_memo =
        tex_set_memo_env && stage.pgm_hash != display_lut_program &&
        num_img_smp >= 2 && num_img_smp <= MaxTexSetDescriptors &&
        !has_storage_img && stage.hw_stage != Shader::HwStage::Compute &&
        !BbToggle::Disabled(BbToggle::TextureBindingMemo) && !V2SetSkip::CensusEnabled() &&
        !V2SetSkip::SkipEnabled();

    const auto bind_non_image_resource = [&](const ShaderV2::DescriptorBinding& resource,
                                             u32 desc_index) {
        if (resource.kind == ShaderV2::DescriptorKind::BdaPageTable) {
            // BB_LAYER_MEMORY: the compute module follows the page table of every paged buffer
            // slot. The table is one allocation for the session; only its contents change.
            const auto* table = buffer_cache.GetBdaPageTableBuffer();
            if (table != nullptr) {
                buffer_infos.emplace_back(table->Handle(), 0, table->SizeBytes());
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = resource.binding,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &buffer_infos.back(),
                };
            }
            return;
        }
        if (resource.kind == ShaderV2::DescriptorKind::Constants) {
            BB_V2_COST_SCOPE(Tables);
            if (V2SetSkip::CensusEnabled()) {
                V2SetSkip::NoteOther(stage_index, V2SetSkip::SlotKind::Constants,
                                     resource.binding);
            }
            BB_SECTION(V2Table);
            const u32 root = resource.source[0];
            VAddr address = 0;
            if (root + 1 < flat.size()) {
                address = VAddr(flat[root]) | (VAddr(flat[root + 1]) << 32);
            }
            const u32 table_size =
                (resource.immediate[0] + u32(resource.dwords) * sizeof(u32) + 3u) & ~3u;
            // Stage A's snapshot of this root: correct even though the constant engine has
            // replaced the live table, and what the CPU-side camera read must use as well.
            const V2RootView root_view = FindV2Root(stage, root);
            const bool root_staged = root_view.binding != nullptr &&
                                     root_view.binding->size >= table_size &&
                                     root_view.binding->offset < RingCpuOnlyRoot &&
                                     root_view.data != nullptr;
            const bool skip_v2_motion =
                V2JitterShader::Enabled() &&
                (!universal_camera_draw || v2_motion.camera_sent ||
                 (camera_motion->HasPassCamera() && V2Camera::GetMode() != V2Camera::Mode::Verify));
            if (address != 0 && stage.sw_stage == Shader::SwStage::Vertex && V2MotionWanted() &&
                !skip_v2_motion && pipeline.V2MotionPlan(u32(Shader::SwStage::Vertex)) != nullptr) {
                NoteV2Motion(pipeline, stage, resource, address, table_size, 0, true,
                             root_staged ? root_view.data : nullptr,
                             root_staged ? root_view.size : 0);
            }
            if (root_staged) {
                buffer_infos.emplace_back(RingHandle(root_view.binding->ring),
                                          root_view.binding->offset, root_view.binding->size);
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = resource.binding,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &buffer_infos.back(),
                };
                return;
            }
            static const bool table_live = bb_env_on("BB_SHADER_V2_TABLE_LIVE") != 0;
            if (table_live && address != 0) {
                const u64 alignment = instance.StorageMinAlignment();
                const auto [live_buffer, live_offset] =
                    buffer_cache.ObtainBuffer(address, table_size, false, false);
                if (live_buffer != nullptr && live_offset % alignment == 0) {
                    buffer_infos.emplace_back(
                        live_buffer->Handle(), live_offset,
                        std::min<u64>(table_size, live_buffer->SizeBytes() - live_offset));
                    ctx.bound_buffers.emplace_back(live_buffer, live_offset, table_size, false,
                                                   address);
                    ctx.needs_barrier |=
                        runtime.IsBufferAccessed(live_buffer, live_offset, table_size, false) ||
                        runtime.PagedReadNeedsBarrier(address, table_size);
                    set_writes[write_index++] = vk::WriteDescriptorSet{
                        .dstBinding = resource.binding,
                        .dstArrayElement = 0,
                        .descriptorCount = 1,
                        .descriptorType = vk::DescriptorType::eStorageBuffer,
                        .pBufferInfo = &buffer_infos.back(),
                    };
                    static std::atomic<u32> live_notes{0};
                    if (live_notes.fetch_add(1, std::memory_order_relaxed) < 8) {
                        std::printf("V2 table live: %#llx+%u gpu-mod %d offset %llu\n",
                                    (unsigned long long)address, table_size,
                                    int(buffer_cache.IsRegionGpuModified(address, table_size)),
                                    (unsigned long long)live_offset);
                    }
                    return;
                }
                if (live_buffer != nullptr) {
                    auto& live_stream = buffer_cache.GetStreamBuffer();
                    if (const auto dst = live_stream.Reserve(table_size, alignment)) {
                        const vk::BufferCopy copy{.srcOffset = live_offset, .dstOffset = *dst,
                                                  .size = table_size};
                        runtime.CopyBuffer(live_buffer, &live_stream, std::span{&copy, 1});
                        buffer_infos.emplace_back(live_stream.Handle(), *dst, table_size);
                        set_writes[write_index++] = vk::WriteDescriptorSet{
                            .dstBinding = resource.binding,
                            .dstArrayElement = 0,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &buffer_infos.back(),
                        };
                        return;
                    }
                }
            }
            auto& stream = buffer_cache.GetStreamBuffer();
            const u32 hint_bytes = root < root_max_bytes.size()
                                       ? std::max(table_size, root_max_bytes[root])
                                       : table_size;
            const u64 stream_offset =
                SnapshotTableMemoized(stream, instance.StorageMinAlignment(),
                                      scheduler.CurrentTick(), draw_serial, address, table_size,
                                      hint_bytes, StreamStats());
            buffer_infos.emplace_back(stream.Handle(), stream_offset, table_size);
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = resource.binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buffer_infos.back(),
            };
            return;
        }
        if (resource.kind == ShaderV2::DescriptorKind::GdsBuffer) {
            if (V2SetSkip::CensusEnabled()) {
                V2SetSkip::NoteOther(stage_index, V2SetSkip::SlotKind::Gds, resource.binding);
            }
            BindV2GdsBuffer(resource, write_index, ctx);
            return;
        }
        if (resource.kind == ShaderV2::DescriptorKind::StorageBuffer) {
            if (stage.hw_stage == Shader::HwStage::Compute) {
                BindV2ComputeBuffer(stage, flat, resource, write_index, ctx);
            } else {
                BB_SECTION(V2Buffer);
                BB_V2_COST_SCOPE(Buffers);
                BindV2Buffer(pipeline, stage, flat, resource, desc_index, ring_by_desc_ptr,
                             write_index, prepared, staged, ctx);
            }
            return;
        }
    };

    const auto associate = [&](VideoCore::ImageId id) {
        if (const auto depth_image_id =
                texture_cache.GetAssociatedDepth(texture_cache.GetImage(id))) {
            return depth_image_id;
        }
        return id;
    };

    // The per-draw state both stage memos key on: the sampler bias and anisotropy, the upscaler's
    // mode, the scene proxy decision and the stage. A change here changes the view, layout or
    // sampler the binder would choose, so a memo entry must not outlive it. The border-colour
    // table is a separate field of the material key (it is a 48-bit address, not a flag).
    const bool bind_force_aniso = ForceAnisoWanted();
    const VAddr bind_border_base = Regs().ta_bc_base.Address<VAddr>();
    const u64 bind_state_sig =
        u64(std::bit_cast<u32>(ctx.sampler_lod_bias)) | (u64(bind_force_aniso) << 32) |
        (u64(UpscalerHints::SmartMipBias()) << 33) | (u64(upscaler->Enabled()) << 34) |
        (u64(0) << 35) | (u64(scene_targets->Reduced()) << 36) |
        (u64(stage_has_bindless) << 37) | (u64(!BbToggle::Disabled(BbToggle::SampleSceneProxies))
                                          << 39) |
        (u64(stage_index & 7u) << 41);

    // BB_V2_PASS_IMAGE_FAST: a bundle (or a whole tex set) validated once in this exact render
    // pass needs no per-image re-validation on its later hits. RenderPassSerial changes when the
    // pass opens or closes (attachments and targets are then fixed), and every change that could
    // alter one of the validated images — a layout transition, upload progress, the target or
    // redirect flags, a CPU write into its guest memory — bumps ImageStateEpoch. The image
    // ranges' wide generation is part of the hit key below. The diagnostics that record the
    // per-image decisions (the GNM census, set census, the TAA resolve's image list) stay on
    // the full path.
    static const bool pass_image_fast_env = !bb_env_off("BB_V2_PASS_IMAGE_FAST");
    const bool pass_image_fast =
        pass_image_fast_env &&
        !V2SetSkip::CensusEnabled() && !FrameCapture::Active();
    const u64 pass_serial = pass_image_fast ? scheduler.PassEpoch() : 0;
    const u64 image_epoch = 0;

    // BB_V2_MATERIAL_MEMO: a fragment stage whose images and samplers are all set-1 indices binds
    // as one bundle while its material table is unchanged. The key is the user-data words the
    // descriptors read and the ChunkEpoch of the guest tables they name, not the resolved T#/S#
    // words: a hit copies the push block and skips every Resolve, image lookup and sampler
    // lookup of the stage. Everything else (buffers, constants, the flat record, the table row)
    // still binds below.
    V2MaterialBundleCache* material_cache = nullptr;
    u64 material_bucket = 0;
    u64 material_flat_hash = 0;
    u64 material_chunk_hash = 0;
    bool material_populate = false;
    // Only the first material_image_count are read: no zeroing per stage bind.
    std::array<V2MaterialImage, Shader::AbiV2::BindlessMaxStageImages> material_images;
    u32 material_image_count = 0;
    if (BbToggle::V2MaterialMemo() && stage_summary.material_eligible &&
        stage.hw_stage == Shader::HwStage::Fragment && !pipeline.IsCompute() &&
        !V2SetSkip::CensusEnabled() && !V2SetSkip::SkipEnabled() &&
        (flat.size() >= 16u ||
         (u32(stage_summary.material_flat_mask) >> flat.size()) == 0)) {
        if (MaterialMemoKey(stage.pgm_hash, stage_summary.material_inline_flat_mask,
                            stage_summary.material_flat_mask, stage_summary.material_table_mask,
                            stage_summary.material_spans, flat, staged, material_flat_hash,
                            material_chunk_hash)) {
            material_populate = true;
            material_bucket =
                MaterialBucket(stage.pgm_hash, material_flat_hash, material_chunk_hash);
            auto& bundle_cache = ctx.material_bundles[stage_index];
            if (!bundle_cache) {
                bundle_cache = std::make_shared<V2MaterialBundleCache>();
            }
            material_cache = bundle_cache.get();
            const u64 cur_wide = 1;
            const u64 cur_release_epoch = Bindless::ReleaseEpoch();
            V2Cost::MaterialEpoch(cur_release_epoch);
            if (V2MaterialBundleEntry* entry = material_cache->Find(
                    material_bucket, stage.pgm_hash, material_flat_hash, material_chunk_hash,
                    bind_state_sig, cur_release_epoch, bind_border_base)) {
                const bool wide_ok = false;
                if (pass_image_fast && wide_ok && entry->validated_pass == pass_serial &&
                    entry->validated_img_epoch == image_epoch) {
                    // O(1) hit: this bundle's images were validated and marked found earlier in
                    // this very pass, and nothing that could change them has happened since.
                    BB_SECTION(V2Material);
                    V2Cost::MaterialHit();
                    for (const u16 index : stage_summary.non_image_descriptors) {
                        bind_non_image_resource(descriptors[index], index);
                    }
                    ctx.bindless_push = entry->push;
                    set_writes.resize(write_index);
                    return;
                }
                bool holds = true;
                for (u32 k = 0; k < entry->num_images && holds; ++k) {
                    const V2MaterialImage& cached = entry->images[k];
                    // A wide-range invalidation says only that some range moved: the bundle
                    // still holds while every image's own range generation is the one stored.
                    if (!wide_ok &&
                        texture_cache.RangeGeneration(cached.guest_address, cached.guest_size) !=
                            cached.range_generation) {
                        holds = false;
                        break;
                    }
                    const VideoCore::ImageId raw_id = entry->images[k].raw_id;
                    auto& raw = texture_cache.GetImage(raw_id);
                    const VideoCore::ImageId image_id = raw.depth_id ? associate(raw_id) : raw_id;
                    if (image_id != entry->images[k].image_id) {
                        holds = false;
                        break;
                    }
                    auto& image = raw_id == image_id ? raw : texture_cache.GetImage(image_id);
                    const vk::ImageLayout expected =
                        image.info.props.is_depth
                            ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                            : vk::ImageLayout::eShaderReadOnlyOptimal;
                    // The bundle only holds while the exact state the full bind would leave is
                    // still there: no upload owed, no target/storage feedback, no prompt or
                    // upscaler replacement view, and the sampled layout untouched since.
                    if (image.resident_level != 0 || image.scene_proxy ||
                        image.binding.force_general || image.binding.is_target ||
                        image.MaybePromptIcon() || image.prompt_atlas || image.prompt_icon ||
                        upscaler->RedirectsSampled(image_id) ||
                        !texture_cache.IsUpToDate(image_id)) {
                        holds = false;
                    }
                }
                if (holds) {
                    if (!wide_ok) {
                        // The remaining draws of the frame compare against this generation and
                        // pay no per-image RangeGeneration walk.
                        entry->wide_generation = cur_wide;
                    }
                    BB_SECTION(V2Material);
                    V2Cost::MaterialHit();
                    for (const u16 index : stage_summary.non_image_descriptors) {
                        bind_non_image_resource(descriptors[index], index);
                    }
                    ctx.bindless_push = entry->push;
                    for (u32 k = 0; k < entry->num_images; ++k) {
                        texture_cache.MarkFound(entry->images[k].raw_id);
                        auto& image = texture_cache.GetImage(entry->images[k].image_id);
                        image.binding.is_bound = 1u;
                        image.usage.texture = 1u;
                        ctx.bound_images.emplace_back(entry->images[k].image_id);
                    }
                    if (pass_image_fast && scheduler.PassEpoch() == pass_serial) {
                        entry->validated_pass = pass_serial;
                        entry->validated_img_epoch = image_epoch;
                    }
                    set_writes.resize(write_index);
                    return;
                }
                V2Cost::MaterialStale();
            }
            // Eligible but the bundle was not found (or its images moved): the full path binds.
            V2Cost::MaterialMiss(material_flat_hash ^ material_chunk_hash);
        } else {
            // No usable key (a table word outside stage A's snapshot and chunk tracking off).
            V2Cost::MaterialUnhashed();
        }
    }

    V2TexSetScratch* tex_scratch = use_tex_set_memo ? &GetV2TexSetScratch() : nullptr;
    u64 pre_readable_mask = 0;
    u32 pre_word_count = 0;
    V2TexSetMemo* set_memo_ptr = nullptr;
    u64 set_state_sig = 0;
    VAddr set_border_base = 0;
    bool can_populate_set = false;
    u16 set_valid_images = 0;
    u16 set_non_bindless = 0;

    BB_V2_COST_SCOPE(Resources);
    if (use_tex_set_memo) {
        auto& pre_resolved_words = tex_scratch->pre_resolved_words;
        for (const u16 index : stage_summary.non_image_descriptors) {
            bind_non_image_resource(descriptors[index], index);
        }
        {
            BB_SECTION(V2Image);
            BB_V2_COST_SCOPE(Images);
            u32 ord = 0;
            {
                BB_SECTION(V2Resolve);
                for (const auto& resource : descriptors) {
                    if (resource.kind != ShaderV2::DescriptorKind::SampledImage &&
                        resource.kind != ShaderV2::DescriptorKind::Sampler) {
                        continue;
                    }
                    const u32 nw = resource.kind == ShaderV2::DescriptorKind::Sampler ? 4u : 8u;
                    std::array<u32, 8> dwords;
                    const bool ok = resource.table_mask != 0
                                        ? V2BindTables::Resolve(resource, flat, dwords, staged)
                                        : ResolveFlat(resource, flat, dwords);
                    if (ok) {
                        pre_readable_mask |= (1ull << ord);
                        std::memcpy(&pre_resolved_words[pre_word_count], dwords.data(),
                                    nw * sizeof(u32));
                    } else {
                        std::memset(&pre_resolved_words[pre_word_count], 0, nw * sizeof(u32));
                    }
                    pre_word_count += nw;
                    ++ord;
                }
            }
            set_border_base = bind_border_base;
            set_state_sig = bind_state_sig;
            const u64 set_seed =
                stage.pgm_hash ^ set_state_sig ^ set_border_base ^ pre_readable_mask;
            const u64 set_hash =
                XXH3_64bits_withSeed(pre_resolved_words.data(), pre_word_count * sizeof(u32),
                                     set_seed);
            auto& sm = V2TexSetMemoSlot(set_hash);
            const u64 cur_rel_epoch = Bindless::ReleaseEpoch();
            if (sm.valid && sm.pgm_hash == stage.pgm_hash && sm.state_sig == set_state_sig &&
                sm.border_base == set_border_base && sm.readable_mask == pre_readable_mask &&
                sm.word_count == pre_word_count && sm.release_epoch == cur_rel_epoch &&
                std::memcmp(sm.words.data(), pre_resolved_words.data(),
                            pre_word_count * sizeof(u32)) == 0) {
                const u64 cur_wide = 1;
                const bool wide_ok = false;
                if (pass_image_fast && wide_ok && pass_serial != 0 &&
                    sm.validated_pass == pass_serial &&
                    sm.validated_img_epoch == image_epoch) {
                    // O(1) hit: every image below was validated (its layout checked, marked
                    // found) earlier in this very pass, and no image state changed since. The
                    // zero serial is no pass (the sentinel a fresh population stores) and never
                    // takes this path.
                    if (sm.bindless) {
                        ctx.bindless_push = sm.bindless_push;
                    }
                    for (u32 k = 0; k < sm.non_bindless_count; ++k) {
                        image_infos.push_back(sm.infos[k]);
                        set_writes[write_index++] = vk::WriteDescriptorSet{
                            .dstBinding = sm.bindings[k],
                            .dstArrayElement = 0,
                            .descriptorCount = 1,
                            .descriptorType = sm.types[k],
                            .pImageInfo = &image_infos.back(),
                        };
                    }
                    set_writes.resize(write_index);
                    return;
                }
                bool all_ok = true;
                for (u32 k = 0; k < sm.num_valid_images; ++k) {
                    const auto& e = sm.valid_images[k];
                    if (!wide_ok &&
                        texture_cache.RangeGeneration(e.guest_address, e.guest_size) !=
                            e.generation) {
                        all_ok = false;
                        break;
                    }
                    auto& raw_img = texture_cache.GetImage(e.raw_id);
                    const auto assoc_id = raw_img.depth_id ? associate(e.raw_id) : e.raw_id;
                    if (assoc_id != e.image_id) {
                        all_ok = false;
                        break;
                    }
                    auto& img =
                        (e.raw_id == e.image_id) ? raw_img : texture_cache.GetImage(e.image_id);
                    if (img.backing != e.backing || img.resident_level != 0 || img.scene_proxy ||
                        img.binding.force_general || img.binding.is_target ||
                        img.MaybePromptIcon() || img.prompt_atlas || img.prompt_icon ||
                        upscaler->RedirectsSampled(e.image_id) ||
                        !texture_cache.IsUpToDate(e.image_id)) {
                        all_ok = false;
                        break;
                    }
                }
                if (all_ok) {
                    if (!wide_ok) {
                        sm.wide_gen = cur_wide;
                    }
                    for (u32 k = 0; k < sm.num_valid_images; ++k) {
                        const auto& e = sm.valid_images[k];
                        texture_cache.MarkFound(e.raw_id);
                        auto& img = texture_cache.GetImage(e.image_id);
                        img.binding.is_bound = 1u;
                        img.usage.texture = 1u;
                        ctx.bound_images.emplace_back(e.image_id);
                    }
                    // A later hit in this same pass and image-state epoch can replay the set.
                    if (pass_image_fast && scheduler.PassEpoch() == pass_serial) {
                        sm.validated_pass = pass_serial;
                        sm.validated_img_epoch = image_epoch;
                    }
                    if (sm.bindless) {
                        ctx.bindless_push = sm.bindless_push;
                    }
                    // A stage may keep some images on their set-0 descriptors while the rest use
                    // the set-1 arrays (a 1-D/3-D/cube/integer image); those writes are stored
                    // and must be replayed whether or not the stage is bindless.
                    for (u32 k = 0; k < sm.non_bindless_count; ++k) {
                        image_infos.push_back(sm.infos[k]);
                        set_writes[write_index++] = vk::WriteDescriptorSet{
                            .dstBinding = sm.bindings[k],
                            .dstArrayElement = 0,
                            .descriptorCount = 1,
                            .descriptorType = sm.types[k],
                            .pImageInfo = &image_infos.back(),
                        };
                    }
                    set_writes.resize(write_index);
                    return;
                }
            }
            set_memo_ptr = &sm;
            can_populate_set = true;
        }
    }

    // BB_V2_BINDLESS: the dense ordinal of each sampled image and sampler in the plan, the same
    // ordinal the module's set-1 array access uses (BindlessOrdinal in spirv_resource.cpp). A
    // storage image or another kind does not count. The pipeline's layout refuses no slot.
    u32 bindless_image = 0;
    u32 bindless_sampler = 0;
    u32 pre_ord = 0;
    u32 pre_cursor = 0;
    const bool keep_image_infos = !stage_has_bindless || V2SetSkip::SkipEnabled();
    for (u32 desc_index = 0; desc_index < descriptors.size(); ++desc_index) {
        const auto& resource = descriptors[desc_index];
        if (resource.kind == ShaderV2::DescriptorKind::Constants ||
            resource.kind == ShaderV2::DescriptorKind::GdsBuffer ||
            resource.kind == ShaderV2::DescriptorKind::BdaPageTable ||
            resource.kind == ShaderV2::DescriptorKind::StorageBuffer) {
            if (!use_tex_set_memo) {
                bind_non_image_resource(resource, desc_index);
            }
            continue;
        }
        BB_SECTION(V2Image);
        BB_V2_COST_SCOPE(Images);
        // Every word of the kind's sharp is written below (the plan fixes dwords at 8 for an
        // image, 4 for a sampler), so the array needs no zero fill on the hot path.
        std::array<u32, 8> dwords;
        bool readable = false;
        if (use_tex_set_memo) {
            const u32 nw = resource.kind == ShaderV2::DescriptorKind::Sampler ? 4u : 8u;
            readable = (pre_readable_mask & (1ull << pre_ord)) != 0;
            std::memcpy(dwords.data(), &tex_scratch->pre_resolved_words[pre_cursor],
                        nw * sizeof(u32));
            pre_cursor += nw;
            ++pre_ord;
        } else {
            BB_SECTION(V2Resolve);
            readable = resource.table_mask != 0
                           ? V2BindTables::Resolve(resource, flat, dwords, staged)
                           : ResolveFlat(resource, flat, dwords);
        }
        const bool depth = (resource.usage & u32(GcnV2::Plan::UsageCompare)) != 0;
        // The compute gate's store-only image: a storage image whose format comes from the guest
        // T# view (the module declares none). Atomics and sampled uses stay on the other kinds.
        const bool storage = resource.kind == ShaderV2::DescriptorKind::StorageImage;
        if (V2SetSkip::CensusEnabled() || V2SetSkip::SkipEnabled()) {
            const auto kind = resource.kind == ShaderV2::DescriptorKind::Sampler
                                  ? V2SetSkip::SlotKind::Sampler
                                  : storage ? V2SetSkip::SlotKind::StorageImage
                                            : V2SetSkip::SlotKind::Image;
            V2SetSkip::NoteDescriptor(
                stage_index, kind, resource.binding, readable,
                std::span<const u32>{dwords.data(), std::min<u32>(resource.dwords, 8)},
                resource.table_mask != 0, 0);
        }
        const vk::ImageLayout null_layout =
            storage ? vk::ImageLayout::eGeneral : vk::ImageLayout::eShaderReadOnlyOptimal;
        const vk::DescriptorType image_type =
            storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        if (resource.kind == ShaderV2::DescriptorKind::Sampler) {
            Gcn::Sampler sharp{};
            vk::Sampler sampler{};
            V2SamplerMemo* hit_smemo = nullptr;
            const u64 cur_rel_epoch = Bindless::ReleaseEpoch();
            if (readable) {
                u64 raw_lo = 0;
                u64 raw_hi = 0;
                std::memcpy(&raw_lo, &dwords[0], sizeof(u64));
                std::memcpy(&raw_hi, &dwords[2], sizeof(u64));
                const bool surface_uv = resource.surface_uv || !UpscalerHints::SmartMipBias();
                const bool force_aniso = ForceAnisoWanted();
                const VAddr border_base = Regs().ta_bc_base.Address<VAddr>();
                const u64 params = u64(resource.usage) | (u64(resource.sampler_edits) << 8) |
                                   (u64(depth) << 16) | (u64(surface_uv) << 17) |
                                   (u64(force_aniso) << 18) |
                                   (u64(std::bit_cast<u32>(ctx.sampler_lod_bias)) << 32);
                auto& smemo = V2SamplerMemoSlot(raw_lo, raw_hi, params);
                hit_smemo = &smemo;
                if (smemo.valid && smemo.raw_lo == raw_lo && smemo.raw_hi == raw_hi &&
                    smemo.params == params && smemo.border_base == border_base &&
                    smemo.bindless_epoch == cur_rel_epoch) {
                    sampler = smemo.sampler;
                    sharp = smemo.processed_sharp;
                    if (ctx.sampler_lod_bias != 0.0f) {
                        UpscalerHints::NoteSampler(smemo.extra_lod_bias != 0.0f);
                    }
                    if (V2SetSkip::SkipEnabled()) {
                        V2SetSkip::NoteSamplerUse(stage_index, sharp, depth, smemo.extra_lod_bias);
                    }
                } else {
                    std::memcpy(&sharp, dwords.data(),
                                std::min(sizeof(sharp), size_t(resource.dwords) * sizeof(u32)));
                    const auto choice = V2BindImage::PrepareSampler(
                        resource.usage, resource.sampler_edits, sharp, depth, ctx.sampler_lod_bias,
                        surface_uv);
                    if (ctx.sampler_lod_bias != 0.0f) {
                        UpscalerHints::NoteSampler(choice.extra_lod_bias != 0.0f);
                    }
                    sharp = choice.sharp;
                    if (V2SetSkip::SkipEnabled()) {
                        // Before ForceAnisotropy: the replay redoes it, so a runtime BB_ANISO
                        // toggle cannot leave a stale sampler key behind.
                        V2SetSkip::NoteSamplerUse(stage_index, sharp, depth, choice.extra_lod_bias);
                    }
                    if (force_aniso) {
                        ForceAnisotropy(sharp, depth);
                    }
                    sampler = texture_cache.GetSampler(sharp, Regs().ta_bc_base, depth,
                                                       choice.extra_lod_bias);
                    smemo.raw_lo = raw_lo;
                    smemo.raw_hi = raw_hi;
                    smemo.params = params;
                    smemo.border_base = border_base;
                    smemo.bindless_epoch = cur_rel_epoch;
                    smemo.sampler = sampler;
                    smemo.processed_sharp = sharp;
                    smemo.extra_lod_bias = choice.extra_lod_bias;
                    smemo.bindless_index = Bindless::InvalidIndex;
                    smemo.valid = true;
                }
            }
            if (note_display_lut && readable) {
                // The stage has one sampler (the old path's sampler 0); the LUT's.
                display_lut_sampler_handle = sampler;
            }
            if (!readable) {
                material_populate = false;
            }
            if (resource.bindless) {
                if (keep_image_infos) {
                    image_infos.emplace_back(sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
                }
                u32 index = 0;
                if (readable) {
                    if (hit_smemo != nullptr &&
                        hit_smemo->bindless_index != Bindless::InvalidIndex &&
                        hit_smemo->bindless_epoch == cur_rel_epoch) {
                        index = hit_smemo->bindless_index;
                    } else {
                        index = Bindless::AcquireSampler(u64(static_cast<VkSampler>(sampler)),
                                                         sampler);
                        if (hit_smemo != nullptr && index != Bindless::InvalidIndex) {
                            hit_smemo->bindless_index = index;
                            hit_smemo->bindless_epoch = cur_rel_epoch;
                        }
                    }
                }
                if (index == Bindless::InvalidIndex) {
                    // A bundle may only cache an index the array really holds: the next bind
                    // would acquire a fresh slot and the entry would name the fallback zero.
                    material_populate = false;
                }
                ctx.bindless_push.sampler[bindless_sampler] =
                    index == Bindless::InvalidIndex ? 0 : index;
                ++bindless_sampler;
                continue;
            }
            material_populate = false;
            const vk::DescriptorImageInfo info{sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral};
            image_infos.push_back(info);
            if (can_populate_set) {
                tex_scratch->set_infos[set_non_bindless] = info;
                tex_scratch->set_bindings[set_non_bindless] = resource.binding;
                tex_scratch->set_types[set_non_bindless] = vk::DescriptorType::eSampler;
                ++set_non_bindless;
            }
            ++bindless_sampler;
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = resource.binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = &image_infos.back(),
            };
            continue;
        }
        Gcn::Image sharp{};
        std::memcpy(&sharp, dwords.data(), sizeof(sharp));
        if (!readable) {
            // No bundle: the normal path binds a null view, and a later draw may see the same
            // words become readable (a mapping appeared) without the table changing.
            material_populate = false;
            if (V2SetSkip::SkipEnabled()) {
                V2SetSkip::NoteImageUse(stage_index, {}, nullptr, 0, 0, 0, {}, false);
            }
            if (resource.bindless) {
                if (keep_image_infos) {
                    image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, null_layout);
                }
                ctx.bindless_push.image[bindless_image] = 0;
                ++bindless_image;
                continue;
            }
            const vk::DescriptorImageInfo info{VK_NULL_HANDLE, VK_NULL_HANDLE, null_layout};
            image_infos.push_back(info);
            if (can_populate_set) {
                tex_scratch->set_infos[set_non_bindless] = info;
                tex_scratch->set_bindings[set_non_bindless] = resource.binding;
                tex_scratch->set_types[set_non_bindless] = image_type;
                ++set_non_bindless;
            }
            ++bindless_image;
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = resource.binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = image_type,
                .pImageInfo = &image_infos.back(),
            };
            continue;
        }
        Shader::ImageResource descriptor{};
        descriptor.is_depth = depth && !storage;
        descriptor.is_written = storage;
        descriptor.is_array = (resource.usage & u32(GcnV2::Plan::UsageArray)) != 0;
        // Normalized-only sampling (no texel load/store/atomic/query/gather-LZ) can read a
        // reduced scene proxy directly; texel/size-dependent accesses keep the native image.
        descriptor.needs_native =
            storage ||
            (resource.usage &
             u32(GcnV2::Plan::UsageLoad | GcnV2::Plan::UsageStore | GcnV2::Plan::UsageAtomic |
                 GcnV2::Plan::UsageQuery | GcnV2::Plan::UsageGatherLevelZero)) != 0;
        const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
        const u32 image_flags = u32(descriptor.is_depth) | (u32(descriptor.is_array) << 1);
        const std::array<u64, 4> sharp_key = SharpKey(sharp);
        auto& image_memo = ImageMemoSlot(sharp_key, image_flags);
        bool from_memo =
            memo_enabled && !storage && image_memo.valid && image_memo.flags == image_flags &&
            SameKey(image_memo.sharp, sharp_key) &&
            image_memo.generation ==
                texture_cache.RangeGeneration(image_memo.guest_address,
                                              image_memo.guest_size);
        VideoCore::ImageId raw_image_id{};
        VideoCore::ImageId image_id{};
        if (from_memo) {
            raw_image_id = image_memo.raw_image_id;
            texture_cache.MarkFound(raw_image_id);
            auto& raw_img = texture_cache.GetImage(raw_image_id);
            image_id = raw_img.depth_id ? associate(raw_image_id) : raw_image_id;
            if (image_id != image_memo.bound_image_id) {
                from_memo = false;
            } else {
                auto& img = raw_image_id == image_id ? raw_img : texture_cache.GetImage(image_id);
                if (img.resident_level != 0 || !image_memo.view.view_id ||
                    image_memo.view.image_id != image_id ||
                    image_memo.view.backing != img.backing ||
                    !texture_cache.IsUpToDate(image_id)) {
                    from_memo = false;
                }
            }
        }
        const VideoCore::TextureCache::ImageDesc* desc = nullptr;
        bool desc_stable = false;
        VideoCore::TextureCache::ViewMemo* entry_view_memo = nullptr;
        const auto resolve = [&] {
            auto& entry = CachedImageDescEntry(sharp, descriptor);
            const VAddr memo_address = entry.desc.info.guest_address;
            const u64 memo_size = entry.desc.info.guest_size;
            const u64 memo_generation = texture_cache.RangeGeneration(memo_address, memo_size);
            const bool memoized = memo_enabled && entry.found_generation == memo_generation;
            VideoCore::ImageId resolved =
                memoized ? entry.found_id : texture_cache.FindImage(entry.desc);
            const u64 after_generation =
                memoized ? memo_generation
                         : texture_cache.RangeGeneration(memo_address, memo_size);
            desc_stable = memoized || memo_generation == after_generation;
            if (!memoized && desc_stable) {
                entry.found_generation = memo_generation;
                entry.found_id = resolved;
                entry.found_desc = entry.desc;
                entry.view_memo = {};
            }
            if (memoized) {
                texture_cache.MarkFound(entry.found_id);
                entry_view_memo = &entry.view_memo;
            }
            desc = &(memoized ? entry.found_desc : entry.desc);
            return resolved;
        };
        if (!from_memo) {
            const bool deterministic_null_sharp =
                sharp.Address() == 0 || sharp.GetDataFmt() == Gcn::DataFormat::FormatInvalid ||
                !IsKnownFormat(sharp.GetDataFmt(), sharp.GetNumberFmt()) ||
                (descriptor.is_depth &&
                 !GcnToVk::IsFormatDepthCompatible(
                     GcnToVk::SurfaceFormat(sharp.GetDataFmt(), sharp.GetNumberFmt())));
            if (deterministic_null_sharp || !memory->IsValidGpuMapping(sharp.Address(), 0)) {
                material_populate = false;
                if (!deterministic_null_sharp) {
                    can_populate_set = false;
                }
                if (V2SetSkip::SkipEnabled()) {
                    V2SetSkip::NoteImageUse(stage_index, {}, nullptr, sharp.Address(), 0, 0, {},
                                            false);
                }
                if (resource.bindless) {
                    if (keep_image_infos) {
                        image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, null_layout);
                    }
                    ctx.bindless_push.image[bindless_image] = 0;
                    ++bindless_image;
                    continue;
                }
                const vk::DescriptorImageInfo null_info{VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                        null_layout};
                image_infos.push_back(null_info);
                if (can_populate_set) {
                    tex_scratch->set_infos[set_non_bindless] = null_info;
                    tex_scratch->set_bindings[set_non_bindless] = resource.binding;
                    tex_scratch->set_types[set_non_bindless] = image_type;
                    ++set_non_bindless;
                }
                ++bindless_image;
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = resource.binding,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = image_type,
                    .pImageInfo = &image_infos.back(),
                };
                continue;
            }
            raw_image_id = resolve();
            image_id = associate(raw_image_id);
        }
        auto& image = texture_cache.GetImage(image_id);
        if (image.binding.is_bound) {
            image.binding.force_general |= descriptor.is_written;
        }
        image.binding.is_bound = 1u;
        ctx.bound_images.emplace_back(image_id);
        VideoCore::TextureCache::ViewMemo view_memo{};
        const bool reuse_view = from_memo;
        vk::ImageView resolved_vk_view{};
        const VideoCore::ImageViewInfo* resolved_view_info = nullptr;
        if (reuse_view) {
            resolved_vk_view = image_memo.cached_view;
            resolved_view_info = &image_memo.view_info;
        } else {
            auto* find_memo = entry_view_memo ? entry_view_memo : &view_memo;
            auto& view = texture_cache.FindTexture(image_id, *desc, find_memo, true);
            if (find_memo != &view_memo) {
                view_memo = *find_memo;
            }
            resolved_vk_view = *view.image_view;
            resolved_view_info = &view.info;
        }
        const bool prompts_active = prompts->Active();
        if (image.MaybePromptIcon() && prompts_active) {
            image.prompt_icon = u8(
                BbPrompts::IconOf(reinterpret_cast<const void*>(image.info.guest_address), 1024));
        }
        bool used_proxy = false;
        const auto choice = V2BindImage::ResolveImageSlot<vk::ImageView, vk::ImageLayout>(
            storage, prompts_active, image.prompt_atlas, image.prompt_icon,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            [&] {
                const vk::ImageView atlas = prompts->AtlasView(runtime, image, *resolved_view_info);
                if (atlas) {
                    image.usage.texture = 1u;
                }
                return atlas;
            },
            [&] {
                const vk::ImageView icon = prompts->View(image.prompt_icon, *resolved_view_info);
                if (icon) {
                    image.usage.texture = 1u;
                }
                return icon;
            },
            [&] {
                if (!descriptor.needs_native && !storage && !image.binding.force_general &&
                    !image.binding.is_target &&
                    !BbToggle::Disabled(BbToggle::SampleSceneProxies) &&
                    scene_targets->Reduced()) {
                    if (const auto proxy =
                            scene_targets->SampleProxy(image, *resolved_view_info)) {
                        image.usage.texture = 1u;
                        ++proxy_samples;
                        used_proxy = true;
                        return std::pair<vk::ImageView, vk::ImageLayout>{proxy->view,
                                                                         proxy->layout};
                    }
                }
                if (reuse_view) {
                    if ((image.binding.force_general || image.binding.is_target) &&
                        !image.info.props.is_depth) {
                        if (instance.IsAttachmentFeedbackLoopLayoutSupported() &&
                            image.binding.is_target) {
                            ctx.needs_barrier |= runtime.Transit(
                                &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                                vk::PipelineStageFlagBits2::eAllGraphics,
                                vk::AccessFlagBits2::eShaderRead);
                        } else {
                            ctx.needs_barrier |= runtime.Transit(
                                &image, vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eAllCommands,
                                vk::AccessFlagBits2::eShaderRead |
                                    vk::AccessFlagBits2::eShaderWrite);
                        }
                    } else {
                        const auto new_layout = image.info.props.is_depth
                                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
                        scene_targets->sampled_access = true;
                        ctx.needs_barrier |= runtime.Transit(
                            &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                            vk::AccessFlagBits2::eShaderRead, resolved_view_info->range);
                        scene_targets->sampled_access = false;
                    }
                } else {
                    ctx.needs_barrier |=
                        TransitSampled(image, resolved_view_info->range, image.binding, storage);
                }
                image.usage.texture |= !storage;
                image.usage.storage |= storage;
                if (!reuse_view && desc_stable && !storage && image.resident_level == 0 &&
                    view_memo.view_id) {
                    const u64 generation = texture_cache.RangeGeneration(desc->info.guest_address,
                                                                         desc->info.guest_size);
                    const u64 wide_gen = 0;
                    image_memo = {sharp_key,
                                  desc->info.guest_address,
                                  desc->info.guest_size,
                                  generation,
                                  wide_gen,
                                  0,
                                  raw_image_id,
                                  image_id,
                                  view_memo,
                                  resolved_vk_view,
                                  *resolved_view_info,
                                  image_flags,
                                  Bindless::InvalidIndex,
                                  vk::ImageLayout::eUndefined,
                                  0xFF,
                                  true};
                }
                return std::pair<vk::ImageView, vk::ImageLayout>{resolved_vk_view,
                                                                 image.backing->state.layout};
            },
            [&](vk::ImageView&, vk::ImageLayout&) {
                return false;
            },
            [&](vk::ImageView& v, vk::ImageLayout& l) {
                return upscaler->Enabled() &&
                       upscaler->RedirectSampled(image_id, *resolved_view_info, v, l);
            });
        if (note_display_lut && readable) {
            // The LUT's T# is a 1-D array (a set-1 element with BB_V2_BINDLESS_ALL, its own
            // set-0 slot otherwise); the frame it reads is a 2-D image.
            ::Gcn::Image lut{};
            std::memcpy(&lut, dwords.data(), sizeof(lut));
            if (lut.Valid() && lut.GetType() == ::Gcn::ImageType::Color1DArray) {
                display_lut_view = choice.view;
                display_lut_layout = choice.layout;
            }
        }
        const bool memo_matches_sharp =
            image_memo.valid && image_memo.flags == image_flags && SameKey(image_memo.sharp, sharp_key);
        if (V2SetSkip::SkipEnabled()) {
            const bool trackable =
                !choice.overridden && memo_matches_sharp && image.resident_level == 0;
            if (trackable && raw_image_id == image_id) {
                V2SetSkip::NoteImageUse(stage_index, image_id, image.backing,
                                        image_memo.guest_address, image_memo.guest_size,
                                        image_memo.generation, resolved_view_info->range, true);
            } else {
                V2SetSkip::MarkStageUnreusable(stage_index);
            }
        }
        const auto expected_layout = image.info.props.is_depth
                                         ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                         : vk::ImageLayout::eShaderReadOnlyOptimal;
        if (material_populate) {
            // Only the exact bind a hit would leave is cacheable: the same conditions the set
            // memo uses, plus the resource really being a set-1 index.
            if (storage || !resource.bindless || choice.overridden || used_proxy ||
                image.resident_level != 0 || image.scene_proxy ||
                image.binding.force_general || image.binding.is_target ||
                image.MaybePromptIcon() || image.prompt_atlas || image.prompt_icon ||
                choice.layout != expected_layout ||
                material_image_count >= material_images.size()) {
                material_populate = false;
            } else {
                const auto& material_raw = texture_cache.GetImage(raw_image_id);
                const VAddr material_address = material_raw.info.guest_address;
                const u64 material_size = material_raw.info.guest_size;
                material_images[material_image_count++] = {
                    raw_image_id, image_id, material_address, material_size,
                    texture_cache.RangeGeneration(material_address, material_size)};
            }
        }
        if (can_populate_set) {
            if (!storage && !choice.overridden && !used_proxy && memo_matches_sharp &&
                image.resident_level == 0 && !image.scene_proxy && !image.binding.force_general &&
                !image.binding.is_target && !image.MaybePromptIcon() && !image.prompt_atlas &&
                !image.prompt_icon && choice.layout == expected_layout &&
                set_valid_images < MaxTexSetImages) {
                tex_scratch->set_image_entries[set_valid_images++] = V2TexSetImageEntry{
                    .raw_id = raw_image_id,
                    .image_id = image_id,
                    .backing = image.backing,
                    .guest_address = image_memo.guest_address,
                    .guest_size = image_memo.guest_size,
                    .generation = image_memo.generation,
                    .expected_layout = expected_layout,
                };
            } else {
                can_populate_set = false;
            }
        }
        if (resource.bindless) {
            if (keep_image_infos) {
                image_infos.emplace_back(VK_NULL_HANDLE, choice.view, choice.layout);
            }
            // The generator stored the set-1 class with the descriptor: the module's image type
            // (dimension, arrayed, depth, sampled type) is module state, not the plan's usage.
            const auto kind = Shader::AbiV2::BindlessImageKind(resource.bindless_kind);
            const VideoCore::ImageViewId bound_view_id =
                reuse_view ? image_memo.view.view_id : view_memo.view_id;
            const bool external_view = choice.overridden || used_proxy;
            const u64 cur_rel_epoch = Bindless::ReleaseEpoch();
            bool created = false;
            u32 index = Bindless::InvalidIndex;
            if (!external_view && memo_matches_sharp &&
                image_memo.bindless_index != Bindless::InvalidIndex &&
                image_memo.bindless_layout == choice.layout &&
                image_memo.bindless_kind == u8(kind) &&
                image_memo.bindless_epoch == cur_rel_epoch) {
                index = image_memo.bindless_index;
            } else {
                index = external_view
                            ? Bindless::AcquireExternalImage(kind, choice.view, choice.layout,
                                                             &created)
                            : Bindless::AcquireImage(kind, u64(bound_view_id.index) + 1,
                                                     choice.view, choice.layout, &created);
                if (!external_view && memo_matches_sharp && index != Bindless::InvalidIndex) {
                    image_memo.bindless_index = index;
                    image_memo.bindless_layout = choice.layout;
                    image_memo.bindless_kind = u8(kind);
                    image_memo.bindless_epoch = cur_rel_epoch;
                }
            }
            ctx.bindless_descriptor_written |= created;
            if (index == Bindless::InvalidIndex) {
                can_populate_set = false;
                material_populate = false;
            }
            ctx.bindless_push.image[bindless_image] =
                index == Bindless::InvalidIndex ? 0 : index;
            ++bindless_image;
            continue;
        }
        material_populate = false;
        const vk::DescriptorImageInfo info{VK_NULL_HANDLE, choice.view, choice.layout};
        image_infos.push_back(info);
        if (can_populate_set) {
            tex_scratch->set_infos[set_non_bindless] = info;
            tex_scratch->set_bindings[set_non_bindless] = resource.binding;
            tex_scratch->set_types[set_non_bindless] = image_type;
            ++set_non_bindless;
        }
        ++bindless_image;
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = resource.binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = image_type,
            .pImageInfo = &image_infos.back(),
        };
    }
    // The same capture the old path makes in BindTextures: the LUT view, its sampler and the
    // layout it was transitioned to (frame generation compares the finished frame through it).
    if (note_display_lut && display_lut_view && display_lut_sampler_handle) {
        if (auto* generation = upscaler->GetFrameGeneration()) {
            generation->NoteDisplayLut(display_lut_view, display_lut_sampler_handle,
                                       display_lut_layout);
        }
    }
    if (can_populate_set && set_memo_ptr != nullptr) {
        auto& sm = *set_memo_ptr;
        sm.pgm_hash = stage.pgm_hash;
        sm.state_sig = set_state_sig;
        sm.border_base = set_border_base;
        sm.readable_mask = pre_readable_mask;
        sm.wide_gen = 0;
        sm.release_epoch = Bindless::ReleaseEpoch();
        // This population's images were bound by the full path, but not all were checked and
        // marked found as a set in this pass: the next hit revalidates before it may stamp.
        sm.validated_pass = 0;
        sm.validated_img_epoch = 0;
        sm.word_count = pre_word_count;
        sm.num_valid_images = set_valid_images;
        sm.non_bindless_count = set_non_bindless;
        sm.bindless = stage_has_bindless;
        if (stage_has_bindless) {
            sm.bindless_push = ctx.bindless_push;
        }
        std::memcpy(sm.words.data(), tex_scratch->pre_resolved_words.data(),
                    pre_word_count * sizeof(u32));
        for (u16 k = 0; k < set_valid_images; ++k) {
            sm.valid_images[k] = tex_scratch->set_image_entries[k];
        }
        for (u16 k = 0; k < set_non_bindless; ++k) {
            sm.infos[k] = tex_scratch->set_infos[k];
            sm.bindings[k] = tex_scratch->set_bindings[k];
            sm.types[k] = tex_scratch->set_types[k];
        }
        sm.valid = true;
    }
    // The bundle is stored after the bind: any view it created is part of the generations
    // stored, so the next draw's lookup compares against a settled state.
    if (material_populate && material_cache != nullptr) {
        V2MaterialBundleEntry& entry = material_cache->Insert(material_bucket);
        entry.pgm_hash = stage.pgm_hash;
        entry.flat_hash = material_flat_hash;
        entry.chunk_hash = material_chunk_hash;
        entry.state_sig = bind_state_sig;
        entry.wide_generation = 0;
        entry.release_epoch = Bindless::ReleaseEpoch();
        entry.border_base = bind_border_base;
        entry.num_images = u16(material_image_count);
        entry.num_samplers = u16(bindless_sampler);
        entry.push = ctx.bindless_push;
        for (u32 k = 0; k < material_image_count; ++k) {
            entry.images[k] = material_images[k];
        }
    }
    // The vector was sized for one write per descriptor; the bindless ones wrote an index into
    // the push block instead, so the unused tail goes (the record phase would push it as a
    // zero-descriptor write).
    set_writes.resize(write_index);
    if (V2SetSkip::SkipEnabled()) {
        V2SetSkip::CaptureStage(stage_index, flat_bound,
                                std::span<const TableRange>(tables.data(), table_count),
                                image_infos.data(), image_begin,
                                image_infos.size() - image_begin, buffer_infos.data(),
                                buffer_begin, buffer_infos.size() - buffer_begin, write_begin,
                                set_writes.size() - write_begin, stage.uses_dma,
                                u64(std::bit_cast<u32>(ctx.sampler_lod_bias)), ForceAnisoWanted(),
                                Regs().ta_bc_base.Address<VAddr>());
    }
}

} // namespace Vulkan
