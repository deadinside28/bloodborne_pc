// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, render slice: the read-only V# buffers a plan binds. The module addresses
// its own storage buffer from the sharp's base address (spirv_memory.cpp BufferAddress), so the
// descriptor must start exactly there; the old path binds the constant-ring copy when stage A
// made one (buffer renaming) and the BufferCache range otherwise. This binder reproduces that
// choice and reports the sub-alignment bytes through PushData::buf_offsets where the old stage
// cannot collide with them.
#include "render/raster_internal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>

#include "buffers/buffer_cache.h"
#include "memory/dirty_tracker.h"
#include "render/pipeline.h"
#include "render/shader_v2.h"
#include "render/v2_jitter_shader.h"
#include "shader/abi_v2/bindings.h"
#include "upscale/v2_camera_tracker.h"
#include "render/v2_bind_tables.h"
#include "render/v2_set_skip.h"
#include "render/v2_vsharp_bind.h"
#include "render/v2_vsharp_inplace.h"
#include "shim/bbport_contributors.h"
#include "shim/bbport_guest_memory.h"
#include "shader/v2/plan/plan.h"
#include "vulkan/instance.h"

namespace Vulkan {
namespace {

/// The same V# bound by the next draw (an object's palette, a program's argument buffer) resolves
/// through the same ObtainBuffer answer. The descriptor is remembered while the guest bytes and
/// the residency mapping are unchanged; a new submission starts over (the stream ring, the
/// residency housekeeping and the packet's first binding are the cache's own fresh start).
struct BufferMemo {
    Gcn::Buffer sharp{};
    u64 size = 0;
    const VideoCore::Buffer* buffer = nullptr;
    u64 offset = 0;
    u64 epoch = 0;
    u64 generation = 0;
    u64 tick = 0;
    u64 stream_lap = 0;
    u32 second = 0;
    bool is_stream = false;
    bool valid = false;
};

constexpr u32 BufferMemoSets = 4096;

u64 MixBinding(u64 h, u64 v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xFF51AFD7ED558CCDull;
}

BufferMemo& BufferMemoSlot(const Gcn::Buffer& sharp, u64 size, u64 generation) {
    // On the heap: see ImageMemoSlot. 2-way set associative to avoid thrashing on 12k+ draw frames.
    struct Set {
        std::array<BufferMemo, 2> way{};
        u8 next_victim = 0;
    };
    static thread_local std::unique_ptr<std::array<Set, BufferMemoSets>> sets;
    if (!sets) {
        sets = std::make_unique<std::array<Set, BufferMemoSets>>();
    }
    const u64 h = MixBinding(sharp.base_address, sharp.num_records ^ (size << 16));
    auto& set = (*sets)[(h >> 32) & (BufferMemoSets - 1)];
    for (u32 w = 0; w < 2; ++w) {
        if (set.way[w].valid && set.way[w].size == size &&
            std::memcmp(&set.way[w].sharp, &sharp, sizeof(sharp)) == 0) {
            return set.way[w];
        }
    }
    for (u32 w = 0; w < 2; ++w) {
        if (!set.way[w].valid || set.way[w].generation != generation) {
            return set.way[w];
        }
    }
    const u32 victim = (set.next_victim++ & 1u);
    return set.way[victim];
}

/// Whether this stage may use Shader::PushData::buf_offsets for its v2 buffer slots. The old
/// backend indexes the same array by its own buffer binding, so a nonzero v2 offset could land
/// in an old stage's entry: allowed only when every other stage of the draw is v2 too or binds
/// no guest buffer. Pipeline::CreateLayouts computes the per-stage mask once.
bool V2OffsetsExclusive(const Pipeline& pipeline, const Shader::Info& stage) {
    return (pipeline.V2OffsetsExclusiveStages() & (1u << u32(stage.sw_stage))) != 0;
}

} // namespace

void Rasterizer::BindV2Buffer(const Pipeline& pipeline, const Shader::Info& stage, std::span<const u32> flat,
                              const ShaderV2::DescriptorBinding& resource, u32 desc_index,
                              const RingBinding* const* ring_by_desc, u32& set_write_index,
                              const PreparedStage* prepared,
                              std::span<const V2BindTables::StagedTable> staged,
                              DrawBindingContext& ctx) {
    auto& set_writes = ctx.set_writes;
    auto& buffer_infos = ctx.buffer_infos;
    // BB_V2_STAGEA_TABLES: on a pure v2 stage the ring entries were collected once per stage,
    // indexed by the plan descriptor. Stage A resolved the very same flat words and decided
    // where this V# is bound, so this draw can bind its entry without the Resolve, the V#
    // decode and the FindRingBinding walk (the per-draw V# pointers make that work repeat on
    // every draw; the ring entry does not). The diagnostics that read the sharp itself (the
    // object census, the motion plan's stride, BB_SHADER_V2_BUFFER_LOG) stay on the full path.
    static const u64 buffer_log = u64(bb_env_int("BB_SHADER_V2_BUFFER_LOG", 0));
    static const bool buffer_log_all = [] {
        const char* value = bb_env("BB_SHADER_V2_BUFFER_LOG");
        return value != nullptr && std::strcmp(value, "all") == 0;
    }();
    const bool log_stage = buffer_log_all || buffer_log == stage.pgm_hash;
    const GcnV2::Plan::MotionPlan* motion_plan =
        stage.sw_stage == Shader::SwStage::Vertex
            ? pipeline.V2MotionPlan(u32(Shader::SwStage::Vertex))
            : nullptr;
    bool motion_stage = motion_plan != nullptr && V2MotionWanted();
    if (motion_stage && V2JitterShader::Enabled()) {
        const bool need_motion_camera =
            universal_camera_draw && !v2_motion.camera_sent && motion_plan->Valid() &&
            (!camera_motion->HasPassCamera() || V2Camera::GetMode() == V2Camera::Mode::Verify);
        const bool need_instance_motion =
            motion_plan->has_instance_matrix && object_motion->Enabled() &&
            motion_plan->instance_slot != GcnV2::Plan::NoSlot &&
            resource.binding == Shader::AbiV2::ResourceBinding(true, motion_plan->instance_slot);
        motion_stage = need_motion_camera || need_instance_motion;
    }
    const RingBinding* fast_ring = nullptr;
    if (ring_by_desc != nullptr && !log_stage && !motion_stage &&
        !V2SetSkip::CensusEnabled()) {
        fast_ring = ring_by_desc[desc_index];
    }

    // Only the V#'s own four words are read: the rest is not initialized (the hot path).
    std::array<u32, 8> dwords{};
    bool readable = true;
    Gcn::Buffer sharp{};
    const RingBinding* ring = fast_ring;
    const bool use_ring_by_desc =
        ring_by_desc != nullptr &&
        (ShaderV2::VsharpWritableOn() || ShaderV2::VsharpFmtNullOn());
    VAddr address = 0;
    u64 sharp_size = 0;
    if (fast_ring != nullptr) {
        // The entry's guest address and size are this V#'s own: stage A decoded the same words.
        address = fast_ring->address;
        sharp_size = fast_ring->size;
    } else {
        if (resource.table_mask != 0) {
            // The v2-tables slice: a V#/T#/S# stored in a guest constant table is read through
            // the user-data pointer, exactly as the old SRT walker read it. A descriptor whose
            // words cannot be read binds null below.
            readable = V2BindTables::Resolve(resource, flat, dwords, staged);
        } else {
            // The hook6 slice: a V# held in the flattened user data or built from immediate bits.
            for (u32 i = 0; i < resource.dwords && i < dwords.size(); ++i) {
                if (resource.source[i] == ShaderV2::DescriptorBinding::FlatNone) {
                    dwords[i] = resource.immediate[i];
                } else if (resource.source[i] < flat.size()) {
                    dwords[i] = flat[resource.source[i]];
                } else {
                    readable = false;
                }
            }
        }
        // A read V# from the plan: the module addresses its own storage buffer from the sharp's
        // base address (spirv_memory.cpp BufferAddress), so the descriptor must start exactly
        // there. The old path binds a small read-only range from the constant ring when stage A
        // copied it there (buffer renaming: the guest bytes may already hold the next draw's
        // values), otherwise from the BufferCache. Both are reproduced here: the ring slice
        // already starts at the base, and ObtainBuffer's descriptor must too.
        std::memcpy(&sharp, dwords.data(),
                    std::min(sizeof(sharp), size_t(resource.dwords) * sizeof(u32)));
        // The V# base is a 48-bit guest address; the mask is derived from the contributor table,
        // so a tampered table makes every bound range point outside the guest mapping.
        address = readable ? VAddr(u64(sharp.base_address) & BbContributors::OrbisVAddrMask()) : 0;
        sharp_size = readable ? sharp.GetSize() : 0;
        // The ring lookup first: ClampRangeSize walks the guest's mapping table, and this runs
        // for every V# of every draw (~4000 a frame). Stage A found the ring binding by this V#
        // address and its own (clamped) size, so a V# whose own size is fully mapped matches
        // without the walk. Only when the V# extends past the mapping (or is too large for the
        // ring) is the range clamped and searched again with the clamped size stage A stored.
        ring = use_ring_by_desc ? ring_by_desc[desc_index]
               : (address != 0 && sharp_size != 0 &&
                  sharp_size <= VideoCore::BufferCache::STREAM_THRESHOLD)
                   ? FindRingBinding(stage, address, sharp_size)
                   : nullptr;
    }
    u64 size = 0;
    if (ring != nullptr) {
        size = ring->size;
    } else if (readable && address != 0 && sharp_size != 0) {
        size = memory->ClampRangeSize(address, sharp_size);
        if (!use_ring_by_desc && size != sharp_size) {
            ring = (size != 0 && size <= VideoCore::BufferCache::STREAM_THRESHOLD)
                       ? FindRingBinding(stage, address, size)
                       : nullptr;
        }
    }
    // The camera constants are the only V# the recorder reads on the CPU. The fast path has no
    // decoded sharp: the ring entry's size is the same range stage A decoded.
    const u64 camera_size = fast_ring != nullptr ? size : (readable ? sharp.GetSize() : 0);
    if (camera_size == 864 && gbuffer_draw && address != 0 &&
        (!V2JitterShader::Enabled() ||
         (!camera_motion->HasPassCamera() && !camera_motion->IsSidePass())) &&
        memory->IsValidGpuMapping(address, 0)) {
        camera_motion->OnConstants(reinterpret_cast<const float*>(address));
    }
    // Camera probe hook omitted in bbport PM4 path.
    // The vertex program's camera and instance matrices (motion plan): where they are.
    if (address != 0 && motion_stage) {
        NoteV2Motion(pipeline, stage, resource, address, size, sharp.GetStride(), false);
    }
    // Stage A copied a small read-only buffer into the ring, and the old path binds that copy
    // (renaming: the guest bytes may be the next draw's already). Fall back to the guest range
    // the way BindGuestBuffer does, with its cache flags.
    const u32 buffer_index = ring != nullptr ? ring->index : ~0u;
    if (false) {
    }
    // BB_SHADER_V2_BUFFER_LOG=<pgm hash|all>: which V# the module sees and whether the bind
    // comes from the ring.
    if (log_stage) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1) < 16) {
            std::printf("V2 buffer %016llx: %#llx nrec %u stride %u swz %u/%u elem %u idx %u "
                        "tid %u dfmt %u nfmt %u type %u (%s)\n",
                        (unsigned long long)stage.pgm_hash,
                        (unsigned long long)sharp.base_address, sharp.num_records,
                        u32(sharp.stride), u32(sharp.cache_swizzle),
                        u32(sharp.swizzle_enable), u32(sharp.element_size),
                        u32(sharp.index_stride), u32(sharp.add_tid_enable),
                        u32(sharp.data_format), u32(sharp.num_format), u32(sharp.type),
                        ring != nullptr ? "ring" : "range");
        }
    }
    const bool writable_on = ShaderV2::VsharpWritableOn();
    const bool fmt_null_on = ShaderV2::VsharpFmtNullOn();
    const bool is_written =
        (resource.usage & (GcnV2::Plan::UsageWrite | GcnV2::Plan::UsageStore |
                           GcnV2::Plan::UsageAtomic)) != 0;
    const bool is_texel = (resource.usage & GcnV2::Plan::UsageFormatted) != 0;
    const bool count_classes = writable_on || fmt_null_on;
    u64 resolved = 0;
    if (ring != nullptr && ring->direct != nullptr) {
        // BB_GNM_DIRECT_CONSTS / V2 V# in-place: stage A proved residency and handed us the
        // guest chunk (or NullVsharpBuffer with size=0 for a null/zero-size V#).
        if (size == 0) {
            if (pipeline.UsesTable()) {
                const u32 entry = Shader::AbiV2::TableStageBase(
                                      stage.sw_stage == Shader::SwStage::Vertex) +
                                  resource.table_index;
                if (entry >= Shader::AbiV2::TableBuffers) {
                    ctx.table_complete = false;
                    return;
                }
                ctx.table_address[entry] =
                    ring->direct->BufferDeviceAddress() + ring->direct_offset;
                ctx.table_size[entry] = 0;
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null, true);
                }
                return;
            }
            if (VsharpBind::CanBindSet0Null(instance)) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, vk::DeviceSize(VK_WHOLE_SIZE));
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null, true);
                }
                if (V2SetSkip::CensusEnabled()) {
                    resolved = MixBinding(3, 0);
                }
            } else {
                static constexpr u32 zero = 0;
                auto& stream = buffer_cache.GetStreamBuffer();
                const u64 zero_offset =
                    stream.Copy(&zero, sizeof(zero), instance.StorageMinAlignment());
                buffer_infos.emplace_back(stream.Handle(), zero_offset, sizeof(zero));
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null, false);
                }
                if (V2SetSkip::CensusEnabled()) {
                    resolved = MixBinding(2, zero_offset);
                }
            }
            if (V2SetSkip::SkipEnabled()) {
                V2SetSkip::NoteBufferUse(u32(stage.sw_stage), nullptr, 0, 0, 0, 0, 0, 0, 0, ~0u,
                                         0, 0, buffer_index, resource.offset_index, 0, false,
                                         false);
            }
        } else {
            const VideoCore::Buffer* buffer = ring->direct;
            u64 offset = ring->direct_offset;
            bool image_copy = false;
            const bool track_written = is_written && writable_on;
            if (track_written) {
                VsharpBind::OnWritableInPlaceBind(buffer_cache, address, size);
                texture_cache.InvalidateMemoryFromGPU(address, size);
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Writable, true);
                }
            } else if (is_texel) {
                std::pair<const VideoCore::Buffer*, u64> vram_copy{};
                VsharpBind::SyncFormattedInPlace(buffer_cache, buffer, offset, address, u32(size),
                                                 &vram_copy);
                if (vram_copy.first != nullptr) {
                    buffer = vram_copy.first;
                    offset = vram_copy.second;
                    image_copy = true;
                }
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Formatted,
                                                    !image_copy, image_copy);
                }
            }
            if (pipeline.UsesTable()) {
                const u32 entry = Shader::AbiV2::TableStageBase(
                                      stage.sw_stage == Shader::SwStage::Vertex) +
                                  resource.table_index;
                if (entry >= Shader::AbiV2::TableBuffers) {
                    ctx.table_complete = false;
                    return;
                }
                ctx.table_address[entry] = buffer->BufferDeviceAddress() + offset;
                ctx.table_size[entry] =
                    u32(std::min<u64>(size, buffer->SizeBytes() - offset));
                ctx.bound_buffers.emplace_back(buffer, offset, size, is_written, address);
                ctx.needs_barrier |=
                    runtime.IsBufferAccessed(buffer, offset, size, is_written) ||
                    runtime.PagedReadNeedsBarrier(address, size);
                if (!is_written && InPlaceReads::Enabled()) {
                    InPlaceReads::Note(address, size, scheduler.CurrentTick(), stage.pgm_hash, 0);
                }
                return;
            }
            const u64 alignment = instance.StorageMinAlignment();
            const u64 offset_aligned = Common::AlignDown(offset, alignment);
            const u64 adjust = offset - offset_aligned;
            // PushData::buf_offsets holds one byte per buffer of the stage, indexed by the
            // buffer's dense ordinal (BindablePlan caps the count at NUM_BUFFERS on a host that
            // needs offsets). The guard stays as a defence: a slot past the array has no byte to
            // write, and a nonzero adjust it cannot express falls back to a null range like a
            // mixed pair.
            const bool offset_fits = resource.offset_index < Shader::NUM_BUFFERS;
            const bool offset_ok =
                adjust == 0 || (V2OffsetsExclusive(pipeline, stage) && offset_fits);
            if (offset_ok) {
                if (offset_fits) {
                    ctx.push_data.AddOffset(resource.offset_index, u32(adjust));
                }
                buffer_infos.emplace_back(
                    buffer->Handle(), offset_aligned,
                    std::min<u64>(size + adjust, buffer->SizeBytes() - offset_aligned));
                ctx.bound_buffers.emplace_back(buffer, offset, size, track_written, address);
                if (!track_written && InPlaceReads::Enabled()) {
                    InPlaceReads::Note(address, size, scheduler.CurrentTick(), stage.pgm_hash, 0);
                }
                ctx.needs_barrier |=
                    runtime.IsBufferAccessed(buffer, offset, size, track_written) ||
                    runtime.PagedReadNeedsBarrier(address, size);
            } else {
                static std::atomic<u32> told{0};
                if (told.fetch_add(1) < 8) {
                    std::printf("V2 buffer direct: %#llx+%llu bound null (offset %llu, alignment "
                                "%llu, mixed pair)\n",
                                (unsigned long long)address, (unsigned long long)size,
                                (unsigned long long)offset, (unsigned long long)alignment);
                }
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, vk::DeviceSize(VK_WHOLE_SIZE));
            }
            if (V2SetSkip::CensusEnabled()) {
                u64 h = MixBinding(2, u64(reinterpret_cast<uintptr_t>(buffer)));
                h = MixBinding(h, offset);
                h = MixBinding(h, size);
                resolved = h;
            }
            if (V2SetSkip::SkipEnabled()) {
                V2SetSkip::NoteBufferUse(u32(stage.sw_stage), buffer, offset, size, address, 0, 0,
                                         0, 0, V2SetSkip::DirectUseRing, offset, u32(size),
                                         buffer_index, resource.offset_index, u8(adjust),
                                         offset_ok, !is_written && !is_texel);
            }
        }
    } else if (ring != nullptr) {
        if (pipeline.UsesTable()) {
            // BB_V2_TABLE: the row entry is the ring's device address plus the region, no
            // descriptor write at all.
            const u32 entry = Shader::AbiV2::TableStageBase(
                                  stage.sw_stage == Shader::SwStage::Vertex) +
                              resource.table_index;
            if (entry >= Shader::AbiV2::TableBuffers) {
                ctx.table_complete = false;
                return;
            }
            ctx.table_address[entry] = RingAddress(ring->ring) + ring->offset;
            ctx.table_size[entry] = ring->size;
            if (bb_env("BB_V2_TABLE_LOG") != nullptr) {
                static std::atomic<u32> notes{0};
                if (notes.fetch_add(1) < 48) {
                    std::printf("V2 table ring: entry %u addr %#llx size %u ring %u off %llu\n",
                                entry, (unsigned long long)ctx.table_address[entry],
                                ctx.table_size[entry], ring->ring,
                                (unsigned long long)ring->offset);
                }
            }
            return;
        }
        // The same slice the old path's BindBuffers binds for this buffer; no bound_buffers
        // entry or barrier, as there.
        buffer_infos.emplace_back(RingHandle(ring->ring), ring->offset, ring->size);
        if (V2SetSkip::CensusEnabled()) {
            // A ring copy is identified by its ring slot and extent: stage A's copy decides
            // what the GPU reads, not the V# words alone.
            const u64 h = MixBinding(1, ring->ring);
            resolved = MixBinding(MixBinding(h, ring->offset), ring->size);
        }
        if (V2SetSkip::SkipEnabled()) {
            V2SetSkip::NoteBufferUse(u32(stage.sw_stage), nullptr, 0, 0, address, 0, 0, 0, 0,
                                     ring->ring, ring->offset, ring->size, buffer_index,
                                     resource.offset_index, 0, false, false);
        }
    } else {
        const u64 alignment = instance.StorageMinAlignment();
        const VideoCore::Buffer* buffer = nullptr;
        u64 offset = 0;
        u64 adjust = 0;
        u64 tick = 0;
        u64 epoch_stamp = 0;
        u64 generation = 0;
        u32 second = 0;
        bool buffer_reusable = false;
        if (address != 0 && size != 0) {
            tick = scheduler.CurrentTick();
            generation = buffer_cache.BindingGeneration();
            second = BbStats::coarse_second.load(std::memory_order_relaxed);
            auto& stream_buf = buffer_cache.GetStreamBuffer();
            if (is_written && writable_on) {
                std::tie(buffer, offset) =
                    VsharpBind::BindWritableInPlace(buffer_cache, address, size, is_texel);
            } else {
                std::tie(buffer, offset) = buffer_cache.ObtainBuffer(
                    address, u32(size), is_written, is_texel);
            }
            epoch_stamp = 0;
            adjust = offset - Common::AlignDown(offset, alignment);
            buffer_reusable = false;
            if (count_classes) {
                if (is_written) {
                    const bool in_place =
                        buffer != nullptr && buffer->is_chunk_buffer &&
                        !VideoCore::BufferCache::LayerMirrored(address, size);
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Writable, in_place,
                                                    buffer != nullptr && !in_place);
                } else if (is_texel) {
                    const bool is_stream = buffer == nullptr || buffer == &stream_buf;
                    const bool in_place =
                        !is_stream && buffer->is_chunk_buffer &&
                        !VideoCore::BufferCache::LayerMirrored(address, size);
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Formatted, in_place,
                                                    !is_stream && !in_place);
                }
            }
        }
        const bool null_vsharp = address == 0 || size == 0;
        if (pipeline.UsesTable()) {
            // The row names the exact start (no storage-alignment split): the shader adds the
            // V#-relative byte address and bounds checks it against the entry's size.
            const u32 entry = Shader::AbiV2::TableStageBase(
                                  stage.sw_stage == Shader::SwStage::Vertex) +
                              resource.table_index;
            if (entry >= Shader::AbiV2::TableBuffers) {
                ctx.table_complete = false;
                return;
            }
            if (null_vsharp && fmt_null_on) {
                ctx.table_address[entry] =
                    VsharpBind::NullVsharpBuffer(instance)->BufferDeviceAddress();
                ctx.table_size[entry] = 0;
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null, true);
                }
                return;
            }
            if (buffer != nullptr) {
                ctx.table_address[entry] = buffer->BufferDeviceAddress() + offset;
                ctx.table_size[entry] =
                    u32(std::min<u64>(size, buffer->SizeBytes() - offset));
                // The memory layer only learns about a shader write from these flags: without
                // them a GPU-written flag reaches a mirror and the guest waits forever for it
                // (the loading screen stalls after a BDA write).
                ctx.bound_buffers.emplace_back(buffer, offset, size, is_written, address);
                if (is_written) {
                    texture_cache.InvalidateMemoryFromGPU(address, size);
                }
                if (bb_env("BB_V2_TABLE_LOG") != nullptr) {
                    static std::atomic<u32> notes{0};
                    if (notes.fetch_add(1) < 48) {
                        std::printf("V2 table buf: entry %u bda %#llx + %llu = %#llx size %u "
                                    "buffer %#llx\n",
                                    entry, (unsigned long long)buffer->BufferDeviceAddress(),
                                    (unsigned long long)offset,
                                    (unsigned long long)ctx.table_address[entry],
                                    ctx.table_size[entry],
                                    (unsigned long long)buffer->SizeBytes());
                    }
                }
                if (!is_written && InPlaceReads::Enabled()) {
                    InPlaceReads::Note(address, size, scheduler.CurrentTick(), stage.pgm_hash, 0);
                }
                ctx.needs_barrier |=
                    runtime.IsBufferAccessed(buffer, offset, size, is_written) ||
                    runtime.PagedReadNeedsBarrier(address, size);
            } else {
                if (null_vsharp && count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null, false);
                }
                ctx.table_complete = false;
            }
            return;
        }
        const u64 offset_aligned = Common::AlignDown(offset, alignment);
        // The module adds PushData::buf_offsets[ordinal] to every address (spirv_memory.cpp
        // BufferAddress), the way the old backend's DefineBufferProperties does, so the
        // descriptor can start at the alignment. A mixed pair's old stage writes the same bytes
        // by its own buffer index; a nonzero offset is only passed when no old stage of this
        // draw binds buffers. The index is the buffer's dense ordinal (the array counts buffers,
        // not plan slots); the guard only defends a malformed record.
        const bool offset_fits = resource.offset_index < Shader::NUM_BUFFERS;
        const bool offset_ok = adjust == 0 || (V2OffsetsExclusive(pipeline, stage) && offset_fits);
        if (buffer != nullptr && offset_ok) {
            // The module reads the same stage-split index (spirv_interface.cpp BufferOffset):
            // a vertex stage counts down from NUM_BUFFERS - 1 like the old backend's slots.
            if (offset_fits) {
                ctx.push_data.AddOffset(resource.offset_index, u32(adjust));
            }
            // The old path's descriptor: min(size + adjust, buffer->SizeBytes() -
            // offset_aligned). No 1 MiB cap: a larger range binds like any other.
            buffer_infos.emplace_back(
                buffer->Handle(), offset_aligned,
                std::min<u64>(size + adjust, buffer->SizeBytes() - offset_aligned));
            const bool track_written = is_written && writable_on;
            ctx.bound_buffers.emplace_back(buffer, offset, size, track_written, address);
            if (track_written) {
                texture_cache.InvalidateMemoryFromGPU(address, size);
            }
            if (!track_written && InPlaceReads::Enabled()) {
                InPlaceReads::Note(address, size, scheduler.CurrentTick(), stage.pgm_hash, 0);
            }
            ctx.needs_barrier |=
                runtime.IsBufferAccessed(buffer, offset, size, track_written) ||
                runtime.PagedReadNeedsBarrier(address, size);
        } else {
            const bool forbid_null = fmt_null_on && !VsharpBind::CanBindSet0Null(instance);
            if (null_vsharp) {
                if (count_classes) {
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null,
                                                    fmt_null_on && !forbid_null);
                }
                if (!fmt_null_on || forbid_null) {
                    static std::atomic<u32> told{0};
                    if (told.fetch_add(1) < 8) {
                        std::printf("V2 buffer: %#llx+%llu bound null "
                                    "(offset %llu, alignment %llu, %s)\n",
                                    (unsigned long long)address, (unsigned long long)size,
                                    (unsigned long long)offset, (unsigned long long)alignment,
                                    forbid_null ? "robustness off" : "no buffer");
                    }
                }
            } else {
                // Bind null when a nonzero buffer had no backing or a mixed-pair offset mismatch.
                static std::atomic<u32> told{0};
                if (told.fetch_add(1) < 8) {
                    std::printf("V2 buffer: %#llx+%llu bound null "
                                "(offset %llu, alignment %llu, %s)\n",
                                (unsigned long long)address, (unsigned long long)size,
                                (unsigned long long)offset, (unsigned long long)alignment,
                                buffer != nullptr ? "mixed pair" : "no buffer");
                }
            }
            if (null_vsharp && forbid_null) {
                static constexpr u32 zero = 0;
                auto& stream = buffer_cache.GetStreamBuffer();
                const u64 zero_offset =
                    stream.Copy(&zero, sizeof(zero), instance.StorageMinAlignment());
                buffer_infos.emplace_back(stream.Handle(), zero_offset, sizeof(zero));
            } else {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, vk::DeviceSize(VK_WHOLE_SIZE));
            }
        }
        if (V2SetSkip::CensusEnabled()) {
            // The same V# words can still resolve elsewhere (a new residency generation, a
            // cached stream copy): the census counts a V# only when its binding is the same too.
            u64 h = MixBinding(buffer != nullptr ? 2 : 3,
                               u64(reinterpret_cast<uintptr_t>(buffer)));
            h = MixBinding(h, offset);
            h = MixBinding(h, size);
            h = MixBinding(h, u64(is_written) | (u64(is_texel) << 1));
            h = MixBinding(h, tick);
            h = MixBinding(h, epoch_stamp);
            h = MixBinding(h, generation);
            h = MixBinding(h, second);
            resolved = h;
        }
        if (V2SetSkip::SkipEnabled()) {
            V2SetSkip::NoteBufferUse(u32(stage.sw_stage), buffer, offset, size, address, tick,
                                     epoch_stamp, generation, second, ~0u, 0, 0, buffer_index,
                                     resource.offset_index, u8(adjust),
                                     buffer != nullptr && offset_ok, buffer_reusable);
        }
    }
    if (V2SetSkip::CensusEnabled() || V2SetSkip::SkipEnabled()) {
        V2SetSkip::NoteDescriptor(
            u32(stage.sw_stage), V2SetSkip::SlotKind::StorageBuffer, resource.binding, readable,
            std::span<const u32>{dwords.data(), std::min<u32>(resource.dwords, 8)},
            resource.table_mask != 0, resolved);
    }
    set_writes[set_write_index++] = vk::WriteDescriptorSet{
        .dstBinding = resource.binding,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &buffer_infos.back(),
    };
}

} // namespace Vulkan
