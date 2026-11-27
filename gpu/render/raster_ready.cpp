// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/raster_internal.h"
#include <algorithm>
#include <cstring>
#include "bbport_button_prompts.h"
#include "render/bindless.h"
#include "render/gcn_to_vk.h"
#include "render/v2_bind_image.h"
#include "render/v2_ready.h"
#include "render/v2_ready_ce_ring.h"
#include "render/v2_ready_cpu.h"
#include "render/v2_ready_flat.h"
#include "render/v2_ready_gpu_prep.h"
#include "render/v2_ready_reads.h"
#include "render/v2_bind_tables.h"
#include "render/shader_v2.h"
#include "resources/ready_bindless_index.h"
#include "resources/ready_index_memo.h"
#include "shader/abi_v2/bindings.h"
#include "shader/abi_v2/ready.h"
#include "shader/v2/plan/plan.h"
#include "shim/bbport_toggles.h"

namespace Vulkan {
namespace {
/// BB_V2_READY_TSHARP_INDEX: resolve this draw's sampled images and samplers by value and put
/// the bindless indices publication already registered into the push block. Every entry starts
/// as ReadyNoIndex; a descriptor the admission did not publish (or a spec key that does not
/// match the module's) keeps it, and the shader then runs the old hash lookup.
///
/// Returns true when a descriptor that did match its Ready spec had no mirror entry at `epoch`:
/// the CPU already knows the GPU hash lookup cannot answer it (NoteImageDeleted and an epoch
/// reset clear entries without changing the epoch), so the draw must not go Ready at all. When
/// `block` is not null the walk's answers and stamps are stored there for the record phase.
bool FillReadyIndexPush(const Pipeline& pipeline, Shader::AbiV2::ReadyPushData& push, u32 epoch,
                        V2Ready::IndexBlock* block) {
    bool missing_entry = false;
    if (block != nullptr) {
        block->ClearEntries();
        block->epoch = epoch;
    }
    if (!V2Ready::IndexUsable()) {
        return false; // the 168-byte push block has no index members: nothing to fill
    }
    // Read before the lookups: a mirror write during the walk must leave the block stale, not
    // looking fresh. The admission worker takes the same stamp before its own lookups.
    const u64 generation = V2Ready::IndexGeneration();
    const bool timed = V2Ready::CpuEnabled();
    const u64 setup_start = timed ? __rdtsc() : 0;
    push.image_index.fill(Shader::AbiV2::ReadyNoIndex |
                          (Shader::AbiV2::ReadyNoIndex << 16));
    push.sampler_index.fill(Shader::AbiV2::ReadyNoIndex |
                            (Shader::AbiV2::ReadyNoIndex << 16));
    // BB_SECTIONS=1: the walk's split, published once per draw (the parts are disjoint, their
    // sum plus the fixed setup is the call's own cost).
    const bool memo_on = V2Ready::IndexMemoWanted();
    std::array<u64, V2Ready::IndexPartCount> parts{};
    u64 entries = 0;
    u64 scanned = 0;
    u64 walk_ticks = 0;
    u64 memo_hits = 0;
    u64 memo_stale = 0;
    u64 local_pushed = 0;
    u64 local_fallback = 0;
    std::array<u64, 3> local_fb{}; ///< resolve, match, no mirror entry
    const auto note_part = [&](u32 part, u64 start) {
        if (timed) {
            parts[part] += __rdtsc() - start;
        }
    };
    if (timed) {
        V2Ready::index_setup_ticks.fetch_add(__rdtsc() - setup_start,
                                             std::memory_order_relaxed);
    }
    for (const auto* stage : pipeline.GetStages()) {
        if (stage == nullptr) {
            continue;
        }
        const u32 st = u32(stage->sw_stage);
        if (stage->sw_stage != Shader::SwStage::Vertex &&
            stage->sw_stage != Shader::SwStage::Fragment) {
            continue; // Ready modules are a VS/FS pair; the pickers name only those stages
        }
        const auto descriptors = pipeline.V2Descriptors(st);
        if (descriptors.empty()) {
            continue;
        }
        const auto ud = stage->UserData();
        const u32 base = stage->sw_stage == Shader::SwStage::Vertex
                             ? Shader::AbiV2::ReadyIndexPerStage
                             : 0;
        const bool force_degamma = pipeline.ReadyForceDegamma(st);
        const u64 walk_start = timed ? __rdtsc() : 0;
        if (timed) {
            scanned += descriptors.size(); // the plan slots an un-memoized walk visits
        }
        u32 image_ordinal = 0;
        u32 sampler_ordinal = 0;
        for (const auto& descriptor : descriptors) {
            using ShaderV2::DescriptorKind;
            const bool image = descriptor.kind == DescriptorKind::SampledImage ||
                               descriptor.kind == DescriptorKind::StorageImage;
            const bool sampler = descriptor.kind == DescriptorKind::Sampler;
            if (!image && !sampler) {
                continue;
            }
            // The picker's dense ordinal counts every plan image (storage-only ones included);
            // this loop sees the same plan order the module was generated from.
            const u32 ordinal = image ? image_ordinal++ : sampler_ordinal++;
            if (ordinal >= Shader::AbiV2::ReadyIndexPerStage) {
                continue;
            }
            std::array<u32, 8> words{};
            u32 index = Shader::AbiV2::ReadyNoIndex;
            u32 reason = 0; // 0 pushed, 1 resolve failed, 2 spec mismatch, 3 no mirror entry
            bool resolved = false;
            bool matched = false;
            ++entries;
            const u64 resolve_start = timed ? __rdtsc() : 0;
            const bool resolved_words = V2BindTables::Resolve(descriptor, ud, words);
            note_part(V2Ready::IndexResolve, resolve_start);
            if (!resolved_words) {
                reason = 1;
            } else {
                // A Ready module reads every sampled image and sampler through the set-1 arrays
                // (its translator runs with bindless off, so DescriptorBinding::bindless says
                // nothing here); the hash lookup it replaces is exactly what this index avoids.
                const std::array<u32, 4> s4{words[0], words[1], words[2], words[3]};
                u32 spec_key = 0;
                // BB_V2_READY_INDEX_MEMO: this thread's answer for the same value, in front of
                // the match and the mirror's lock.
                V2Ready::IndexAnswer memo{};
                V2Ready::IndexMemoResult memo_state = V2Ready::IndexMemoResult::Miss;
                const u64 match_start = timed ? __rdtsc() : 0;
                if (memo_on) {
                    memo_state = image ? V2Ready::RecallImageIndex(words, descriptor.usage,
                                                                   force_degamma, epoch, memo)
                                       : V2Ready::RecallSamplerIndex(
                                             s4, descriptor.usage, descriptor.sampler_edits,
                                             epoch, memo, descriptor.apply_scene_mip_bias);
                }
                if (memo_state == V2Ready::IndexMemoResult::Miss) {
                    if (image) {
                        u8 bindless_kind = 0;
                        bool is_null = false;
                        matched = ShaderV2::MatchReadyImageSlot(
                            std::span<const u32, 8>{words}, descriptor.usage, force_degamma,
                            spec_key, bindless_kind, is_null);
                    } else {
                        bool is_null = false;
                        matched = ShaderV2::MatchReadySamplerSlot(
                            s4, descriptor.usage, descriptor.sampler_edits, spec_key, is_null,
                            descriptor.apply_scene_mip_bias);
                    }
                } else {
                    // Hit or IndexStale: the derivation was remembered, and a stale index still
                    // means the value did match (a remembered non-match is always a hit).
                    matched = true;
                    spec_key = memo.spec_key;
                }
                note_part(V2Ready::IndexMatch, match_start);
                if (matched) {
                    const u64 lookup_start = timed ? __rdtsc() : 0;
                    if (memo_state == V2Ready::IndexMemoResult::Hit) {
                        index = memo.index;
                        resolved = index != Shader::AbiV2::ReadyNoIndex;
                    } else {
                        const u64 generation = memo_on ? V2Ready::IndexGeneration() : 0;
                        if (image) {
                            resolved = V2Ready::LookupImageIndex(words, spec_key, epoch, index);
                        } else {
                            resolved =
                                V2Ready::LookupSamplerIndex(s4, spec_key, epoch, index);
                        }
                        if (memo_on) {
                            const V2Ready::IndexAnswer answer{
                                .matched = matched,
                                .spec_key = spec_key,
                                .index = resolved ? index : Shader::AbiV2::ReadyNoIndex};
                            if (image) {
                                V2Ready::RememberImageIndex(words, descriptor.usage,
                                                            force_degamma, epoch, generation,
                                                            answer);
                            } else {
                                V2Ready::RememberSamplerIndex(
                                    s4, descriptor.usage, descriptor.sampler_edits, epoch,
                                    generation, answer, descriptor.apply_scene_mip_bias);
                            }
                        }
                    }
                    if (timed && memo_on) {
                        if (memo_state == V2Ready::IndexMemoResult::Hit) {
                            memo_hits += 1;
                        } else if (memo_state == V2Ready::IndexMemoResult::IndexStale) {
                            memo_stale += 1;
                        }
                    }
                    note_part(V2Ready::IndexLookup, lookup_start);
                }
                if (!resolved) {
                    reason = matched ? 3 : 2;
                }
            }
            if (!resolved) {
                index = Shader::AbiV2::ReadyNoIndex;
                if (reason == 3) {
                    // Matched, but the mirror has no entry at this epoch: the Ready shader's
                    // ReadyNoIndex would run a hash lookup the GPU table cannot answer.
                    missing_entry = true;
                }
            }
            const u64 stats_start = timed ? __rdtsc() : 0;
            if (memo_on) {
                // One add per draw instead of two per entry: the same counters, published once.
                local_pushed += resolved ? 1u : 0u;
                local_fallback += resolved ? 0u : 1u;
                if (reason != 0) {
                    ++local_fb[reason - 1];
                }
            } else {
                switch (reason) {
                case 0: break;
                case 1:
                    BbStats::v2_ready_index_fb_resolve.fetch_add(1u, std::memory_order_relaxed);
                    break;
                case 2:
                    BbStats::v2_ready_index_fb_match.fetch_add(1u, std::memory_order_relaxed);
                    break;
                default:
                    BbStats::v2_ready_index_fb_lookup.fetch_add(1u, std::memory_order_relaxed);
                    break;
                }
                BbStats::v2_ready_index_pushed.fetch_add(resolved ? 1u : 0u,
                                                         std::memory_order_relaxed);
                BbStats::v2_ready_index_fallback.fetch_add(resolved ? 0u : 1u,
                                                           std::memory_order_relaxed);
            }
            note_part(V2Ready::IndexStats, stats_start);
            const u32 entry = base + ordinal;
            u32& word = image ? push.image_index[entry / 2u] : push.sampler_index[entry / 2u];
            const u32 shift = (entry % 2u) * 16u;
            word = (word & ~(0xFFFFu << shift)) | ((index & 0xFFFFu) << shift);
        }
        if (timed) {
            walk_ticks += __rdtsc() - walk_start;
        }
    }
    const u64 finish_start = timed ? __rdtsc() : 0;
    if (memo_on && (local_pushed != 0 || local_fallback != 0)) {
        BbStats::v2_ready_index_pushed.fetch_add(local_pushed, std::memory_order_relaxed);
        BbStats::v2_ready_index_fallback.fetch_add(local_fallback, std::memory_order_relaxed);
        BbStats::v2_ready_index_fb_resolve.fetch_add(local_fb[0], std::memory_order_relaxed);
        BbStats::v2_ready_index_fb_match.fetch_add(local_fb[1], std::memory_order_relaxed);
        BbStats::v2_ready_index_fb_lookup.fetch_add(local_fb[2], std::memory_order_relaxed);
    }
    if (timed) {
        for (u32 i = 0; i < u32(V2Ready::IndexPartCount); ++i) {
            V2Ready::index_part_ticks[i].fetch_add(parts[i], std::memory_order_relaxed);
        }
        V2Ready::index_part_entries.fetch_add(entries, std::memory_order_relaxed);
        V2Ready::index_memo_hits.fetch_add(memo_hits, std::memory_order_relaxed);
        V2Ready::index_memo_stale.fetch_add(memo_stale, std::memory_order_relaxed);
        V2Ready::index_walk_ticks.fetch_add(walk_ticks, std::memory_order_relaxed);
        V2Ready::index_scan_entries.fetch_add(scanned, std::memory_order_relaxed);
        V2Ready::index_finish_ticks.fetch_add(__rdtsc() - finish_start,
                                              std::memory_order_relaxed);
    }
    if (block != nullptr) {
        block->image = push.image_index;
        block->sampler = push.sampler_index;
        block->generation = generation;
        block->valid = true;
        block->gate_built = true;
    }
    return missing_entry;
}

/// BB_V2_READY_GEOM_TESS: resolves HS/DS/GS T#/S# bindless indices into `out` (stored in the
/// extended flat row at `flat_bda + 512`), returning true when a matched descriptor is missing
/// from the host mirror at `epoch` (sending the draw to its non-Ready multistage fallback).
bool FillReadyAuxIndex(const Pipeline& pipeline, u32 epoch, V2Ready::AuxIndexBlock& out) {
    out = {};
    if (!V2Ready::IndexUsable()) {
        return false;
    }
    const u64 generation = V2Ready::IndexGeneration();
    const bool memo_on = V2Ready::IndexMemoWanted();
    bool missing_entry = false;
    constexpr std::array<std::pair<Shader::SwStage, u32>, 3> kAuxMap{{
        {Shader::SwStage::TessellationControl, Shader::AbiV2::ReadyAuxSlotHull},
        {Shader::SwStage::TessellationEval, Shader::AbiV2::ReadyAuxSlotDomain},
        {Shader::SwStage::Geometry, Shader::AbiV2::ReadyAuxSlotGeometry},
    }};
    for (const auto& [sw, aux_slot] : kAuxMap) {
        const Shader::Info* stage = pipeline.GetStages()[u32(sw)];
        if (stage == nullptr) {
            continue;
        }
        const u32 st = u32(sw);
        const auto descriptors = pipeline.V2Descriptors(st);
        if (descriptors.empty()) {
            continue;
        }
        const auto ud = stage->UserData();
        const bool force_degamma = pipeline.ReadyForceDegamma(st);
        auto& dst = out.aux[aux_slot];
        u32 image_ordinal = 0;
        u32 sampler_ordinal = 0;
        for (const auto& descriptor : descriptors) {
            using ShaderV2::DescriptorKind;
            const bool image = descriptor.kind == DescriptorKind::SampledImage ||
                               descriptor.kind == DescriptorKind::StorageImage;
            const bool sampler = descriptor.kind == DescriptorKind::Sampler;
            if (!image && !sampler) {
                continue;
            }
            const u32 ordinal = image ? image_ordinal++ : sampler_ordinal++;
            if (ordinal >= Shader::AbiV2::ReadyIndexPerStage) {
                continue;
            }
            std::array<u32, 8> words{};
            u32 index = Shader::AbiV2::ReadyNoIndex;
            u32 reason = 0;
            bool resolved = false;
            bool matched = false;
            if (!V2BindTables::Resolve(descriptor, ud, words)) {
                reason = 1;
            } else {
                const std::array<u32, 4> s4{words[0], words[1], words[2], words[3]};
                u32 spec_key = 0;
                V2Ready::IndexAnswer memo{};
                V2Ready::IndexMemoResult memo_state = V2Ready::IndexMemoResult::Miss;
                if (memo_on) {
                    memo_state = image ? V2Ready::RecallImageIndex(words, descriptor.usage,
                                                                   force_degamma, epoch, memo)
                                       : V2Ready::RecallSamplerIndex(
                                             s4, descriptor.usage, descriptor.sampler_edits,
                                             epoch, memo);
                }
                if (memo_state == V2Ready::IndexMemoResult::Miss) {
                    if (image) {
                        u8 bindless_kind = 0;
                        bool is_null = false;
                        matched = ShaderV2::MatchReadyImageSlot(
                            std::span<const u32, 8>{words}, descriptor.usage, force_degamma,
                            spec_key, bindless_kind, is_null);
                    } else {
                        bool is_null = false;
                        matched = ShaderV2::MatchReadySamplerSlot(
                            s4, descriptor.usage, descriptor.sampler_edits, spec_key, is_null);
                    }
                } else {
                    matched = true;
                    spec_key = memo.spec_key;
                }
                if (matched) {
                    if (memo_state == V2Ready::IndexMemoResult::Hit) {
                        index = memo.index;
                        resolved = index != Shader::AbiV2::ReadyNoIndex;
                    } else {
                        const u64 mem_gen = memo_on ? V2Ready::IndexGeneration() : 0;
                        resolved = image
                                       ? V2Ready::LookupImageIndex(words, spec_key, epoch, index)
                                       : V2Ready::LookupSamplerIndex(s4, spec_key, epoch, index);
                        if (memo_on) {
                            const V2Ready::IndexAnswer answer{
                                .matched = matched,
                                .spec_key = spec_key,
                                .index = resolved ? index : Shader::AbiV2::ReadyNoIndex};
                            if (image) {
                                V2Ready::RememberImageIndex(words, descriptor.usage,
                                                            force_degamma, epoch, mem_gen, answer);
                            } else {
                                V2Ready::RememberSamplerIndex(s4, descriptor.usage,
                                                              descriptor.sampler_edits, epoch,
                                                              mem_gen, answer);
                            }
                        }
                    }
                }
                if (!resolved) {
                    reason = matched ? 3 : 2;
                }
            }
            if (!resolved) {
                index = Shader::AbiV2::ReadyNoIndex;
                if (reason == 3) {
                    missing_entry = true;
                }
            }
            u32& word = image ? dst.image[ordinal / 2u] : dst.sampler[ordinal / 2u];
            const u32 shift = (ordinal % 2u) * 16u;
            word = (word & ~(0xFFFFu << shift)) | ((index & 0xFFFFu) << shift);
        }
    }
    out.epoch = epoch;
    out.generation = generation;
    out.valid = true;
    return missing_entry;
}
} // namespace

/// BB_V2_READY_TSHARP_INDEX: the prepare-phase gate of the pushed T#/S# index. The admission
/// worker's block is taken when it is still the mirror's answer; otherwise the descriptors are
/// walked here (the record phase would walk them anyway) and the answer is parked in the
/// context. A matched descriptor that the mirror no longer holds sends the draw to its non-Ready
/// twin: pushing ReadyNoIndex for it would make the shader look up a GPU table entry that was
/// cleared with the mirror entry (NoteImageDeleted, an epoch reset), i.e. a verify miss.
bool Rasterizer::GateReadyIndex(const GraphicsPipeline& pipeline, DrawBindingContext& ctx) {
    ctx.ready_flat_row = {};
    ctx.gpu_prep = {};
    if (pipeline.IsMultiStageReady() && !V2Ready::FlatRootsUsable()) {
        return false;
    }
    // BB_V2_GPU_FLAT_PREP: the plan and the draw's input are ready before the pass boundary; in
    // verify mode the same CPU walk that produced the old block also fills the reference row the
    // compute shader compares against. A failure leaves the ordinary CPU path in charge (the
    // compact module then reads a host row). A draw inside an already open render pass or a pass
    // worker stream cannot dispatch compute in BeginDraw and will take a host row: do not reserve
    // an unused input-ring slot or discard the admission worker's IndexBlock for it.
    bool gpu_prepared = false;
    const bool can_dispatch_single =
        !scheduler.IsRendering() &&
        (ShaderV2::ReadyGpuFlatPrepSingleWanted() || ShaderV2::ReadyGpuFlatPrepVerify());
    if (V2Ready::GpuFlatPrepUsable() && can_dispatch_single) {
        std::array<u32, 16> vs_ud{};
        std::array<u32, 16> ps_ud{};
        std::array<std::array<u32, 16>, 3> aux_ud{};
        const auto copy_stage = [&](Shader::SwStage sw, std::array<u32, 16>& out) {
            const Shader::Info* stage = pipeline.GetStages()[u32(sw)];
            if (stage != nullptr) {
                const auto source = stage->UserData();
                std::copy_n(source.begin(), std::min(out.size(), source.size()), out.begin());
            }
        };
        copy_stage(Shader::SwStage::Vertex, vs_ud);
        copy_stage(Shader::SwStage::Fragment, ps_ud);
        constexpr std::array<std::pair<Shader::SwStage, u32>, 3> kAuxMap{{
            {Shader::SwStage::TessellationControl, Shader::AbiV2::ReadyAuxSlotHull},
            {Shader::SwStage::TessellationEval, Shader::AbiV2::ReadyAuxSlotDomain},
            {Shader::SwStage::Geometry, Shader::AbiV2::ReadyAuxSlotGeometry},
        }};
        for (const auto& [sw, slot] : kAuxMap) {
            copy_stage(sw, aux_ud[slot]);
        }
        const bool verify = ShaderV2::ReadyGpuFlatPrepVerify();
        gpu_prepared = V2Ready::GpuPrepPrepare(
            *this, pipeline, vs_ud, ps_ud, aux_ud, V2Ready::PublishedEpoch(),
            V2Ready::PublishedTableMasks(), pipeline_cache.GetProfile().sparse_page_shift, verify,
            ctx.gpu_prep);
        if (gpu_prepared && !verify) {
            ctx.ready_aux_index = {};
            return true;
        }
    }
    if (!V2Ready::IndexUsable()) {
        if (!pipeline.IsMultiStageReady()) {
            return true;
        }
        return V2Ready::ReserveMultiStageFlatRow(buffer_cache, scheduler.CurrentTick(),
                                                 ctx.ready_flat_row);
    }
    const u32 epoch = V2Ready::PublishedEpoch();
    const u64 generation = V2Ready::IndexGeneration();
    if (!V2Ready::IndexBlockUsable(ctx.ready_index, epoch, generation)) {
        const bool timed = V2Ready::CpuEnabled();
        const u64 start = timed ? V2Ready::CpuNow() : 0;
        Shader::AbiV2::ReadyPushData push;
        V2Ready::IndexBlock block;
        const bool missing = FillReadyIndexPush(pipeline, push, epoch, &block);
        if (start != 0) {
            V2Ready::index_push_ticks.fetch_add(V2Ready::CpuNow() - start,
                                                std::memory_order_relaxed);
            V2Ready::index_push_samples.fetch_add(1u, std::memory_order_relaxed);
        }
        if (missing) {
            BbStats::v2_ready_index_gate_plain.fetch_add(1u, std::memory_order_relaxed);
            ctx.ready_index = {};
            ctx.ready_aux_index = {};
            ctx.gpu_prep = {};
            return false;
        }
        ctx.ready_index = block;
    }
    ctx.ready_aux_index = {};
    if (pipeline.IsMultiStageReady()) {
        // BB_V2_GPU_FLAT_PREP: the compact module reads the pass row (a device row from the
        // dispatch, or the host row the record phase builds for a multistage draw), not the
        // stream flat row. Reserving it here would carve a stream slot the compact path never
        // commits — the draw then pays a second reservation and may even stall on the stream
        // map. Only the non-compact path needs it.
        const bool needs_flat_row = !V2Ready::GpuFlatPrepUsable();
        if (FillReadyAuxIndex(pipeline, epoch, ctx.ready_aux_index) ||
            (needs_flat_row && !ctx.gpu_prep.enabled &&
             !V2Ready::ReserveMultiStageFlatRow(buffer_cache, scheduler.CurrentTick(),
                                                ctx.ready_flat_row))) {
            BbStats::v2_ready_index_gate_plain.fetch_add(1u, std::memory_order_relaxed);
            ctx.ready_index = {};
            ctx.ready_aux_index = {};
            ctx.ready_flat_row = {};
            ctx.gpu_prep = {};
            return false;
        }
    }
    return true;
}

bool Rasterizer::FillReadyCompactHostRow(const Pipeline& pipeline, DrawBindingContext& ctx,
                                         const Shader::AbiV2::ReadyPushData& push, u32& row_id,
                                         u64& rows_base) {
    const bool multistage = pipeline.IsMultiStageReady();
    if (!V2Ready::GpuPrepReserveHostRow(scheduler, multistage, row_id, rows_base)) {
        return false;
    }
    u8* data = V2Ready::GpuPrepHostRowPtr(row_id, multistage);
    if (data == nullptr) {
        return false;
    }
    if (multistage) {
        auto* row = reinterpret_cast<Shader::AbiV2::ReadyGpuMultiDrawRow*>(data);
        std::memset(row, 0, sizeof(*row));
        V2Ready::BuildMultiStageFlatArgs(buffer_cache, pipeline, push.vs_ud, push.ps_ud,
                                         ctx.ready_aux_index, row->flat);
        row->vs_ud = push.vs_ud;
        row->ps_ud = push.ps_ud;
        row->image_index = push.image_index;
        row->sampler_index = push.sampler_index;
        row->motion_param = push.motion_param;
    } else {
        auto* row = reinterpret_cast<Shader::AbiV2::ReadyGpuDrawRow*>(data);
        const bool nested_srt = ShaderV2::ReadyNestedSrtWanted();
        std::memset(row, 0, Shader::AbiV2::ReadyGpuRowBytes(false, nested_srt));
        Shader::AbiV2::ReadyFlatExtArgs* ext =
            nested_srt ? reinterpret_cast<Shader::AbiV2::ReadyFlatExtArgs*>(
                             data + Shader::AbiV2::ReadyGpuRowExtOffset(false))
                       : nullptr;
        (void)V2Ready::BuildFlatRow(buffer_cache, pipeline, push.vs_ud, push.ps_ud, row->flat,
                                    row->pull, true, ext);
        row->vs_ud = push.vs_ud;
        row->ps_ud = push.ps_ud;
        row->image_index = push.image_index;
        row->sampler_index = push.sampler_index;
        row->motion_param = push.motion_param;
    }
    V2Ready::GpuPrepFlushHostRow(row_id, multistage);
    return true;
}

void Rasterizer::CaptureSceneCameraConstants(const GraphicsPipeline& pipeline) {
    if (!gbuffer_draw || camera_motion->HasPassCamera() || camera_motion->IsSidePass()) {
        return;
    }
    const auto& stage = pipeline.GetStage(Shader::SwStage::Vertex);
    const auto ud = stage.UserData();
    const auto descriptors = pipeline.V2Descriptors(u32(stage.sw_stage));
    for (const auto& descriptor : descriptors) {
        if (descriptor.kind != ShaderV2::DescriptorKind::StorageBuffer) {
            continue;
        }
        std::array<u32, 8> words{};
        if (!V2BindTables::Resolve(descriptor, ud, words)) {
            continue;
        }
        Gcn::Buffer sharp{};
        std::memcpy(&sharp, words.data(), sizeof(sharp));
        if (sharp.GetSize() != 864 || sharp.base_address == 0) {
            continue;
        }
        const VAddr address = sharp.base_address;
        if (memory->IsValidGpuMapping(address, 0) &&
            memory->ClampRangeSize(address, 864) == 864) {
            camera_motion->OnConstants(reinterpret_cast<const float*>(address));
            break;
        }
    }
}

void Rasterizer::PrepareReadyResources(const Pipeline& pipeline, DrawBindingContext& ctx) {
    ctx.ClearDescriptorWrites();
    ctx.pipeline_is_compute = false;
    if (pipeline.IsCompute()) {
        return;
    }
    const auto& stage = pipeline.GetStage(Shader::SwStage::Vertex);
    const auto ud = stage.UserData();
    const auto descriptors = pipeline.V2Descriptors(u32(stage.sw_stage));

    // Bloodborne's 864-byte scene camera constants: read once per G-buffer pass when a Ready
    // draw runs in place of BindV2Buffer.
    CaptureSceneCameraConstants(static_cast<const GraphicsPipeline&>(pipeline));

    // Object motion geometry identity for VertexPulled Ready draws (non-pulled Ready draws still
    // run ResolveVertexBuffers, which computes motion_geometry from the bound streams).
    if (motion_draw && pipeline.VertexPulled()) {
        const auto& fetch = static_cast<const GraphicsPipeline&>(pipeline).GetFetchShader();
        if (fetch && !fetch->attributes.empty()) {
            if (packet_vsharps.size() == fetch->attributes.size()) {
                motion_geometry = XXH3_64bits(packet_vsharps.data(),
                                                  packet_vsharps.size() * sizeof(Gcn::Buffer));
            } else {
                std::array<Gcn::Buffer, MaxVertexBufferCount> pulled_sharps{};
                const u32 count =
                    u32(std::min<size_t>(fetch->attributes.size(), pulled_sharps.size()));
                for (u32 i = 0; i < count; ++i) {
                    const auto& attr = fetch->attributes[i];
                    std::array<u32, 4> words{};
                    if (attr.sgpr_base == Shader::IR::NumScalarRegs) {
                        for (u32 w = 0; w < 4 && attr.dword_offset + w < ud.size(); ++w) {
                            words[w] = ud[attr.dword_offset + w];
                        }
                    } else if (attr.sgpr_base + 1u < ud.size()) {
                        const VAddr table =
                            u64(ud[attr.sgpr_base]) | (u64(ud[attr.sgpr_base + 1u] & 0xFFFFu) << 32);
                        V2BindTables::Snapshot(table + u64(attr.dword_offset) * 4u, 16u, words);
                    }
                    Gcn::Buffer sharp{};
                    std::memcpy(&sharp, words.data(), sizeof(sharp));
                    sharp.base_address += attr.inst_offset;
                    if (attr.data_format) {
                        sharp.data_format = attr.data_format;
                        sharp.num_format = attr.num_format;
                    }
                    pulled_sharps[i] = sharp;
                }
                if (count != 0) {
                    motion_geometry =
                        XXH3_64bits(pulled_sharps.data(), count * sizeof(Gcn::Buffer));
                }
            }
        }
        if (motion_geometry == 0) {
            motion_geometry = stage.pgm_hash | 1ull;
        }
    }

    const auto* plan = pipeline.V2MotionPlan(u32(Shader::SwStage::Vertex));
    if (!V2MotionWanted() || !plan) {
        return;
    }
    const bool want_camera = universal_camera_draw && plan->Valid() && !v2_motion.camera_sent;
    const bool want_instance = motion_draw && Regs().num_instances.NumInstances() > 1 &&
                               object_motion->Enabled() && plan->has_instance_matrix &&
                               plan->instance_slot != GcnV2::Plan::NoSlot;
    if (!want_camera && !want_instance) {
        return;
    }
    const auto resolve_motion_slot = [&](u32 slot) {
        if (slot == GcnV2::Plan::NoSlot) {
            return;
        }
        const u32 target_binding = Shader::AbiV2::ResourceBinding(true, slot);
        for (const auto& descriptor : descriptors) {
            if (descriptor.binding != target_binding) {
                continue;
            }
            if (descriptor.kind == ShaderV2::DescriptorKind::Constants) {
                const u32 root = descriptor.source[0];
                if (root + 1 < ud.size()) {
                    const VAddr address = u64(ud[root]) | (u64(ud[root + 1] & 0xFFFFu) << 32);
                    NoteV2Motion(pipeline, stage, descriptor, address,
                                 descriptor.immediate[0] + descriptor.dwords * 4u, 0, true);
                }
            } else if (descriptor.kind == ShaderV2::DescriptorKind::StorageBuffer) {
                std::array<u32, 8> words{};
                if (V2BindTables::Resolve(descriptor, ud, words)) {
                    Gcn::Buffer sharp{};
                    std::memcpy(&sharp, words.data(), sizeof(sharp));
                    const u64 clamped =
                        sharp.base_address != 0 && sharp.GetSize() != 0
                            ? memory->ClampRangeSize(sharp.base_address, sharp.GetSize())
                            : 0;
                    NoteV2Motion(pipeline, stage, descriptor, sharp.base_address, clamped,
                                 sharp.GetStride(), false);
                }
            }
            break;
        }
    };
    if (want_camera) {
        resolve_motion_slot(plan->camera_slot);
        if (plan->projection_slot != plan->camera_slot) {
            resolve_motion_slot(plan->projection_slot);
        }
    }
    if (want_instance &&
        (!want_camera || (plan->instance_slot != plan->camera_slot &&
                          plan->instance_slot != plan->projection_slot))) {
        resolve_motion_slot(plan->instance_slot);
    }
}

bool Rasterizer::PrepareVerifyReferenceRow(const Pipeline& pipeline, DrawBindingContext& ctx) {
    if (!ctx.gpu_prep.enabled || !ctx.gpu_prep.verify) {
        return false;
    }
    Shader::AbiV2::ReadyPushData push;
    push.motion_param = ctx.push_data.motion_param;
    for (const auto* stage : pipeline.GetStages()) {
        if (stage == nullptr) {
            continue;
        }
        if (stage->sw_stage != Shader::SwStage::Vertex &&
            stage->sw_stage != Shader::SwStage::Fragment) {
            continue;
        }
        auto& ud = stage->sw_stage == Shader::SwStage::Vertex ? push.vs_ud : push.ps_ud;
        const auto source = stage->UserData();
        std::copy_n(source.begin(), std::min(ud.size(), source.size()), ud.begin());
    }
    const u32 epoch = V2Ready::PublishedEpoch();
    const u32 masks = V2Ready::PublishedTableMasks();
    // The gate's block was resolved before PreparePass, which may have published a new epoch:
    // rebuild it here, where the dispatch's tables are final, and park it for the record phase
    // so the drawn push block and the reference row answer the same question.
    if (V2Ready::IndexUsable()) {
        if (!ctx.ready_index.valid ||
            !V2Ready::IndexBlockUsable(ctx.ready_index, epoch, V2Ready::IndexGeneration())) {
            V2Ready::IndexBlock block;
            if (FillReadyIndexPush(pipeline, push, epoch, &block)) {
                // A matched descriptor has no mirror entry at this epoch: the reference row would
                // name an index the shader cannot use, so the draw keeps the ordinary path.
                return false;
            }
            ctx.ready_index = block;
        }
        ctx.ready_index.gate_built = true;
        push.image_index = ctx.ready_index.image;
        push.sampler_index = ctx.ready_index.sampler;
    }
    const bool multistage = pipeline.IsMultiStageReady();
    if (multistage &&
        (!ctx.ready_aux_index.valid || ctx.ready_aux_index.epoch != epoch ||
         ctx.ready_aux_index.generation != V2Ready::IndexGeneration())) {
        if (FillReadyAuxIndex(pipeline, epoch, ctx.ready_aux_index)) {
            return false;
        }
    }
    u32 row_id = 0;
    u64 rows_base = 0;
    if (!FillReadyCompactHostRow(pipeline, ctx, push, row_id, rows_base)) {
        return false;
    }
    ctx.gpu_prep.reference_row_id = row_id;
    ctx.gpu_prep.reference_rows_base = rows_base;
    ctx.gpu_prep.reference_bda =
        V2Ready::GpuPrepRowBda(rows_base, row_id, pipeline.IsMultiStageReady());
    ctx.gpu_prep.reference_snapshot =
        V2Ready::GpuPrepLookupSnapshot(buffer_cache, epoch, masks);
    return ctx.gpu_prep.reference_bda != 0;
}

bool Rasterizer::PrepareVerifyReferenceRowFor(const GraphicsPipeline&,
                                              const Shader::Info::UdSnapshot*, u32,
                                              std::span<const Gcn::Buffer>,
                                              V2Ready::GpuPrepDraw&) {
    return false;
}

void Rasterizer::RecordReadyBindings(const Pipeline& pipeline, DrawBindingContext& ctx) {
    // BB_BINDLESS_READY_TICK: a Ready draw's set-1 indices are acquired by PublishReadyResources
    // and named by this push block. Without this, `tick` freezes with BB_V2_READY (and
    // PLAIN_UPGRADE sends almost every draw here) while PollGpu moves gpu_tick: a released slot
    // would retire below the GPU and be handed out again while commands may still name it.
    if (Bindless::ReadyTickWanted()) {
        Bindless::NotifyTick(scheduler.CurrentTick());
    }
    Shader::AbiV2::ReadyPushData push;
    for (const auto* stage : pipeline.GetStages()) {
        if (!stage) continue;
        if (stage->sw_stage != Shader::SwStage::Vertex &&
            stage->sw_stage != Shader::SwStage::Fragment) {
            continue; // HS/DS/GS user data lives in ReadyMultiStageFlatArgs at flat_bda + 512
        }
        auto& ud = stage->sw_stage == Shader::SwStage::Vertex ? push.vs_ud : push.ps_ud;
        const auto source = stage->UserData();
        std::copy_n(source.begin(), std::min(ud.size(), source.size()), ud.begin());
    }
    push.xoffset = ctx.push_data.xoffset;
    push.yoffset = ctx.push_data.yoffset;
    push.xscale = ctx.push_data.xscale;
    push.yscale = ctx.push_data.yscale;
    push.motion_param = ctx.push_data.motion_param;
    push.scene_size = ctx.push_data.scene_size;
    const auto zero = V2Ready::ZeroBda();
    push.zero_bda_lo = u32(zero);
    push.zero_bda_hi = u32(zero >> 32);
    push.table_epoch = V2Ready::PublishedEpoch();
    push.table_masks = V2Ready::PublishedTableMasks();
    // BB_V2_GPU_FLAT_PREP: a draw whose row the compute shader built needs no CPU index walk or
    // flat-args resolve at all; the compact push block below names its row.
    const bool compact = V2Ready::GpuFlatPrepUsable();
    const bool gpu_row = compact && ctx.gpu_prep.enabled && ctx.gpu_prep.gpu;
    // Verify still walks the descriptors: the reference row is built from this push block, and
    // its index halves must be the CPU's answers, not the compute shader's.
    const bool verify = ctx.gpu_prep.enabled && ctx.gpu_prep.verify;
    const bool skip_walk = gpu_row && !verify;
    // The same epoch the push carries: a mirror entry resolved under another one is not used.
    // BB_V2_READY_INDEX_ON_WORKERS: the admission worker already resolved this draw's T#/S#.
    // Its block replaces the walk only while the epoch it looked under is the one the GPU holds
    // now and no mirror write happened since its generation snapshot: every insert, delete and
    // drop moves the generation, so a stale index never reaches the push. The prepare-phase gate
    // (GateReadyIndex) parks the same block when it had to walk the descriptors itself. Every
    // other case is the old FillReadyIndexPush, with a counter naming why.
    bool index_copied = false;
    if (skip_walk) {
        // The compute shader resolves the row's T#/S#; nothing here feeds the compact push.
    } else if (V2Ready::IndexUsable() && ctx.ready_index.valid) {
        const u64 copy_start = V2Ready::CpuEnabled() ? V2Ready::CpuNow() : 0;
        const V2Ready::IndexBlock& block = ctx.ready_index;
        if (block.epoch != push.table_epoch) {
            BbStats::v2_ready_index_worker_epoch.fetch_add(1u, std::memory_order_relaxed);
        } else if (!V2Ready::IndexBlockUsable(block, push.table_epoch,
                                              V2Ready::IndexGeneration())) {
            BbStats::v2_ready_index_worker_generation.fetch_add(1u, std::memory_order_relaxed);
        } else {
            push.image_index = block.image;
            push.sampler_index = block.sampler;
            index_copied = true;
            if (block.gate_built) {
                BbStats::v2_ready_index_gate_used.fetch_add(1u, std::memory_order_relaxed);
            } else {
                BbStats::v2_ready_index_worker_used.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (copy_start != 0) {
            V2Ready::index_copy_ticks.fetch_add(V2Ready::CpuNow() - copy_start,
                                                std::memory_order_relaxed);
            V2Ready::index_copy_samples.fetch_add(1u, std::memory_order_relaxed);
        }
    } else if (V2Ready::IndexUsable()) {
        // The prepare-phase gate always parks a block for a Ready draw; this counts the draws it
        // did not see (a path that records without DrawRecord) for the diagnostics.
        BbStats::v2_ready_index_worker_no_block.fetch_add(1u, std::memory_order_relaxed);
    }
    // BB_SECTIONS=1 publishes the block's own cost (the flag is off in ordinary runs). The walk
    // here runs only when the gate's block went stale between prepare and record; a matched
    // sharp it cannot find is the residual race the counters must expose in a verify run.
    if (skip_walk) {
        // No walk: the row's index halves came from the compute shader.
    } else if (index_copied) {
        // The block already carries ReadyNoIndex for every entry the worker could not answer.
    } else if (V2Ready::CpuEnabled() && V2Ready::IndexUsable()) {
        const u64 start = V2Ready::CpuNow();
        if (FillReadyIndexPush(pipeline, push, push.table_epoch, nullptr)) {
            BbStats::v2_ready_index_record_missing.fetch_add(1u, std::memory_order_relaxed);
        }
        V2Ready::index_push_ticks.fetch_add(V2Ready::CpuNow() - start,
                                            std::memory_order_relaxed);
        V2Ready::index_push_samples.fetch_add(1u, std::memory_order_relaxed);
    } else if (FillReadyIndexPush(pipeline, push, push.table_epoch, nullptr)) {
        BbStats::v2_ready_index_record_missing.fetch_add(1u, std::memory_order_relaxed);
    }
    if (V2Ready::TraceImageWanted() || V2Ready::TraceSamplerWanted()) {
        // BB_V2_READY_TRACE_*: resolve the same T#/S# the module will look up, from the pushed
        // user data, so a miss can be tied to the recording draw and its program.
        for (const auto* stage : pipeline.GetStages()) {
            if (stage == nullptr) {
                continue;
            }
            const auto ud = stage->UserData();
            u32 index = 0;
            for (const auto& desc : pipeline.V2Descriptors(u32(stage->sw_stage))) {
                std::array<u32, 8> words{};
                if (!V2BindTables::Resolve(desc, ud, words)) {
                    ++index;
                    continue;
                }
                if (desc.kind == ShaderV2::DescriptorKind::SampledImage) {
                    u32 spec_key = 0;
                    u8 bindless_kind = 0;
                    bool is_null = false;
                    if (ShaderV2::MatchReadyImageSlot(std::span<const u32, 8>{words}, desc.usage,
                                                      false, spec_key, bindless_kind, is_null)) {
                        V2Ready::TraceImageKey("record", stage->pgm_hash, u32(stage->sw_stage),
                                               index, words, spec_key, is_null ? -2 : 0);
                    }
                } else if (desc.kind == ShaderV2::DescriptorKind::Sampler) {
                    const std::array<u32, 4> s4{words[0], words[1], words[2], words[3]};
                    u32 spec_key = 0;
                    bool is_null = false;
                    if (ShaderV2::MatchReadySamplerSlot(s4, desc.usage, desc.sampler_edits,
                                                        spec_key, is_null,
                                                        desc.apply_scene_mip_bias)) {
                        V2Ready::TraceSamplerKey("record", stage->pgm_hash,
                                                 u32(stage->sw_stage), index, s4, spec_key,
                                                 is_null ? -2 : 0);
                    }
                }
                ++index;
            }
        }
    }
    if (compact) {
        // BB_V2_GPU_FLAT_PREP: 48 bytes of pass constants (already deduplicated by
        // RecordCompactPushes) and the draw's row id. A host row is the CPU fallback for a draw
        // recorded inside an open pass or one whose compute dispatch could not be reserved; its
        // flat args and indices came from the same CPU walk as the pushed-block paths.
        Shader::AbiV2::ReadyCompactPassPush cpass{};
        cpass.xoffset = push.xoffset;
        cpass.yoffset = push.yoffset;
        cpass.xscale = push.xscale;
        cpass.yscale = push.yscale;
        cpass.motion_param = push.motion_param;
        cpass.scene_size = push.scene_size;
        cpass.zero_bda_lo = push.zero_bda_lo;
        cpass.zero_bda_hi = push.zero_bda_hi;
        cpass.table_epoch = push.table_epoch;
        cpass.table_masks = push.table_masks;
        u32 row_id = Shader::AbiV2::ReadyCompactNoRow;
        u64 rows_base = 0;
        const bool multistage = pipeline.IsMultiStageReady();
        if (multistage && !skip_walk && (!ctx.ready_aux_index.valid ||
                           ctx.ready_aux_index.epoch != push.table_epoch ||
                           ctx.ready_aux_index.generation != V2Ready::IndexGeneration())) {
            if (FillReadyAuxIndex(pipeline, push.table_epoch, ctx.ready_aux_index)) {
                BbStats::v2_ready_index_record_missing.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        // BB_V2_GPU_FLAT_PREP=verify: the CPU row was built before the dispatch (its BDA is
        // already in the input record), drawn by this frame and compared word for word by the
        // compute shader. Otherwise a dispatched row is read directly; a draw inside an open
        // pass (or one whose dispatch failed) gets a host row built the same CPU way.
        if (!verify && gpu_row) {
            row_id = ctx.gpu_prep.row_id;
            rows_base = ctx.gpu_prep.rows_base;
        } else if (verify && gpu_row && ctx.gpu_prep.reference_bda != 0) {
            row_id = ctx.gpu_prep.reference_row_id;
            rows_base = ctx.gpu_prep.reference_rows_base;
        } else if (!FillReadyCompactHostRow(pipeline, ctx, push, row_id, rows_base)) {
            row_id = Shader::AbiV2::ReadyCompactNoRow;
            rows_base = 0;
        }
        cpass.rows_base_bda_lo = u32(rows_base);
        cpass.rows_base_bda_hi = u32(rows_base >> 32);
        V2Ready::MarkBoundThisPass();
        V2Ready::RecordCompactPushes(scheduler, cpass, row_id);
        V2ReadyCeRing::TouchActiveSegments(scheduler.CurrentTick());
        V2ReadyReads::NoteDraw(pipeline, push.vs_ud, push.ps_ud, scheduler.CurrentTick());
        BbStats::v2_ready_draws.fetch_add(1, std::memory_order_relaxed);
        V2Ready::NoteReadyDraw(true);
        // The prep state belongs to this draw: a later draw on the same context (including a
        // non-Ready one that never runs the gate) must not inherit its dispatch or row.
        ctx.gpu_prep = {};
        return;
    }
    V2Ready::MarkBoundThisPass();
    // BB_V2_READY_FLAT_ROOTS / BB_V2_READY_GEOM_TESS: the row goes last, after the push block is
    // complete; a multistage draw always carves ReadyMultiStageFlatArgs for HS/DS/GS data.
    u64 flat = 0;
    if (pipeline.IsMultiStageReady()) {
        if (!ctx.ready_aux_index.valid || ctx.ready_aux_index.epoch != push.table_epoch ||
            ctx.ready_aux_index.generation != V2Ready::IndexGeneration()) {
            if (FillReadyAuxIndex(pipeline, push.table_epoch, ctx.ready_aux_index)) {
                BbStats::v2_ready_index_record_missing.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (ctx.ready_flat_row.data != nullptr) {
            flat = V2Ready::CommitMultiStageFlatRow(buffer_cache, pipeline, push.vs_ud, push.ps_ud,
                                                    ctx.ready_aux_index, ctx.ready_flat_row);
            ctx.ready_flat_row = {};
        } else {
            flat = V2Ready::RecordMultiStageFlatArgs(buffer_cache, pipeline, push.vs_ud,
                                                     push.ps_ud, ctx.ready_aux_index,
                                                     scheduler.CurrentTick());
        }
    } else {
        flat = V2Ready::RecordFlatArgs(buffer_cache, pipeline, push.vs_ud, push.ps_ud,
                                       scheduler.CurrentTick());
    }
    push.flat_bda_lo = u32(flat);
    push.flat_bda_hi = u32(flat >> 32);
    V2Ready::RecordPushes(scheduler, push);
    V2ReadyCeRing::TouchActiveSegments(scheduler.CurrentTick());
    V2ReadyReads::NoteDraw(pipeline, push.vs_ud, push.ps_ud, scheduler.CurrentTick());
    BbStats::v2_ready_draws.fetch_add(1, std::memory_order_relaxed);
    V2Ready::NoteReadyDraw(true);
    ctx.gpu_prep = {};
}

void Rasterizer::UpdateReadyMipBias() {
    V2Ready::SetSceneMipBias(
        (!BbToggle::Disabled(BbToggle::SceneMipBias) && upscaler) ? upscaler->SceneMipBias() : 0.0f);
}

u32 Rasterizer::PublishReadyResources() {
    if (!V2Ready::Available()) {
        return 0;
    }
    // BB_BINDLESS_READY_TICK: the same reason as RecordReadyBindings: this is where a Ready
    // draw's images and samplers are acquired, so the retire tick of a release must not fall
    // behind the submission that will name the result.
    if (Bindless::ReadyTickWanted()) {
        Bindless::NotifyTick(scheduler.CurrentTick());
    }
    thread_local std::vector<V2Ready::PendingImageSlot> pending_images;
    thread_local std::vector<V2Ready::PendingSamplerSlot> pending_samplers;
    thread_local std::vector<V2Ready::PendingImageSlot> modified_images;
    pending_images.clear();
    pending_samplers.clear();
    modified_images.clear();

    V2Ready::TakePendingAdmissions(pending_images, pending_samplers);
    V2Ready::CollectModifiedRegisteredImages(modified_images);
    if (pending_images.empty() && pending_samplers.empty() && modified_images.empty()) {
        return 0;
    }

    const auto associate = [&](VideoCore::ImageId id) {
        if (const auto depth_id = texture_cache.GetAssociatedDepth(texture_cache.GetImage(id))) {
            return depth_id;
        }
        return id;
    };
    const bool prompts_active = prompts && prompts->Active();
    const bool force_aniso = ForceAnisoWanted();
    const auto border_base = Regs().ta_bc_base;
    u64 max_reg_seq = 0;

    const auto publish_image = [&](const V2Ready::PendingImageSlot& slot) {
        if (Shader::AbiV2::ReadyIsNullTSharp(slot.tsharp[0], slot.tsharp[1], slot.tsharp[3])) {
            V2Ready::RegisterImage(slot.tsharp, slot.spec_key, 0, {}, false, true);
            return;
        }
        Gcn::Image sharp{};
        std::memcpy(&sharp, slot.tsharp.data(), sizeof(sharp));
        const auto kind = Shader::AbiV2::BindlessImageKind(slot.spec_key & 0x1Fu);
        const bool is_depth = kind == Shader::AbiV2::BindlessImageKind::Depth2D ||
                              kind == Shader::AbiV2::BindlessImageKind::Depth2DArray;
        const bool is_array = ((slot.spec_key >> 7) & 1u) != 0;

        Shader::ImageResource descriptor{};
        descriptor.is_depth = is_depth;
        descriptor.is_written = false;
        descriptor.is_array = is_array;
        descriptor.needs_native = true;

        const bool deterministic_null_sharp =
            sharp.Address() == 0 || sharp.GetDataFmt() == Gcn::DataFormat::FormatInvalid ||
            !IsKnownFormat(sharp.GetDataFmt(), sharp.GetNumberFmt()) ||
            (descriptor.is_depth &&
             !GcnToVk::IsFormatDepthCompatible(
                 GcnToVk::SurfaceFormat(sharp.GetDataFmt(), sharp.GetNumberFmt())));
        if (deterministic_null_sharp || !memory->IsValidGpuMapping(sharp.Address(), 0)) {
            V2Ready::RegisterImage(slot.tsharp, slot.spec_key, 0, {}, false, true);
            return;
        }

        auto& desc_entry = CachedImageDescEntry(sharp, descriptor);
        const auto raw_image_id = texture_cache.FindImage(desc_entry.desc);
        const auto image_id = associate(raw_image_id);
        auto& image = texture_cache.GetImage(image_id);
        if (image.MaybePromptIcon() && prompts_active) {
            image.prompt_icon = u8(
                BbPrompts::IconOf(reinterpret_cast<const void*>(image.info.guest_address), 1024));
        }

        VideoCore::TextureCache::ViewMemo view_memo{};
        auto& view = texture_cache.FindTexture(image_id, desc_entry.desc, &view_memo, true);
        const bool written_target = image.binding.is_target != 0;
        const bool depth_or_stencil_write =
            written_target && image.info.props.is_depth &&
            (Regs().depth_control.depth_write_enable ||
             (image.info.props.has_stencil && Regs().depth_control.stencil_enable));
        bool requeue_written_target = false;
        const vk::ImageView resolved_vk_view = *view.image_view;
        const VideoCore::ImageViewInfo* resolved_view_info = &view.info;
        const auto choice = V2BindImage::ResolveImageSlot<vk::ImageView, vk::ImageLayout>(
            false, prompts_active, image.prompt_atlas, image.prompt_icon,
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
            [&]() -> std::pair<vk::ImageView, vk::ImageLayout> {
                image.usage.texture = 1u;
                if (written_target) {
                    if (!image.info.props.is_depth) {
                        requeue_written_target = true;
                        return {resolved_vk_view, vk::ImageLayout::eShaderReadOnlyOptimal};
                    }
                    if (depth_or_stencil_write) {
                        requeue_written_target = true;
                        return {resolved_vk_view, vk::ImageLayout::eDepthStencilReadOnlyOptimal};
                    }
                    const auto cur_layout = image.backing ? image.backing->state.layout
                                                          : vk::ImageLayout::eUndefined;
                    // Bindless::AcquireImage updates a VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE descriptor
                    // (VUID-VkWriteDescriptorSet-descriptorType-04149): only sampled-compatible layouts may be
                    // written to VkDescriptorImageInfo. When the depth target is still in a write-only layout
                    // (e.g. eDepthAttachmentOptimal during a flush-time PreparePass after Regs() moved on),
                    // publish the read-only target layout and re-queue the transition for after the pass.
                    const bool sampled_compatible =
                        cur_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                        cur_layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
                        cur_layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal ||
                        cur_layout == vk::ImageLayout::eShaderReadOnlyOptimal ||
                        cur_layout == vk::ImageLayout::eGeneral ||
                        cur_layout == vk::ImageLayout::eReadOnlyOptimal ||
                        cur_layout == vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT;
                    if (cur_layout != vk::ImageLayout::eDepthStencilReadOnlyOptimal) {
                        requeue_written_target = true;
                    }
                    return {resolved_vk_view,
                            sampled_compatible ? cur_layout
                                               : vk::ImageLayout::eDepthStencilReadOnlyOptimal};
                }
                TransitSampled(image, resolved_view_info->range, image.binding, false);
                return {resolved_vk_view, image.backing ? image.backing->state.layout
                                                        : vk::ImageLayout::eUndefined};
            },
            [&](vk::ImageView&, vk::ImageLayout&) {
                return false;
            },
            [&](vk::ImageView& v, vk::ImageLayout& l) {
                return upscaler && upscaler->Enabled() &&
                       upscaler->RedirectSampled(image_id, *resolved_view_info, v, l);
            });

        const bool external_view = choice.overridden;
        const VideoCore::ImageViewId bound_view_id = view_memo.view_id;
        if (!choice.view || (!external_view && !bound_view_id)) {
            V2Ready::RegisterImage(slot.tsharp, slot.spec_key, 0, image_id, written_target, true);
            if (requeue_written_target) {
                V2Ready::NoteWrittenTarget(image_id);
            }
            return;
        }
        bool created = false;
        const u32 bindless_index =
            external_view
                ? Bindless::AcquireExternalImage(kind, choice.view, choice.layout, &created)
                : Bindless::AcquireImage(kind, u64(bound_view_id.index) + 1, choice.view,
                                         choice.layout, &created);
        if (bindless_index == Bindless::InvalidIndex) {
            V2Ready::RegisterImage(slot.tsharp, slot.spec_key, 0, image_id, written_target, true);
            if (requeue_written_target) {
                V2Ready::NoteWrittenTarget(image_id);
            }
            return;
        }
        V2Ready::RegisterImage(slot.tsharp, slot.spec_key, bindless_index, image_id, written_target,
                               false);
        if (requeue_written_target) {
            V2Ready::NoteWrittenTarget(image_id);
        }
    };

    const auto publish_sampler = [&](const V2Ready::PendingSamplerSlot& slot) {
        Gcn::Sampler sharp{};
        std::memcpy(&sharp, slot.ssharp.data(), sizeof(sharp));
        const bool gather_lz = ((slot.spec_key >> 2) & 1u) != 0;
        const bool compare = ((slot.spec_key >> 3) & 1u) != 0;
        const u32 sampler_edits = (slot.spec_key >> 4) & 0xFu;
        const bool apply_scene_mip_bias = ((slot.spec_key >> 8) & 1u) != 0;
        const float extra_lod_bias =
            apply_scene_mip_bias && upscaler ? upscaler->SceneMipBias() : 0.0f;

        const auto choice = V2BindImage::PrepareSampler(
            gather_lz ? u32(GcnV2::Plan::UsageGatherLevelZero) : 0u, sampler_edits, sharp, compare,
            extra_lod_bias, apply_scene_mip_bias);
        sharp = choice.sharp;
        if (force_aniso) {
            ForceAnisotropy(sharp, compare);
        }
        const vk::Sampler sampler =
            texture_cache.GetSampler(sharp, border_base, compare, choice.extra_lod_bias);
        if (!sampler) {
            V2Ready::RegisterSampler(slot.ssharp, slot.spec_key, 0, true);
            return;
        }
        const u32 bindless_index =
            Bindless::AcquireSampler(u64(static_cast<VkSampler>(sampler)), sampler);
        if (bindless_index == Bindless::InvalidIndex) {
            V2Ready::RegisterSampler(slot.ssharp, slot.spec_key, 0, true);
            return;
        }
        V2Ready::RegisterSampler(slot.ssharp, slot.spec_key, bindless_index, false);
    };

    for (const auto& slot : pending_images) {
        max_reg_seq = std::max(max_reg_seq, slot.reg_seq);
        publish_image(slot);
    }
    for (const auto& slot : pending_samplers) {
        max_reg_seq = std::max(max_reg_seq, slot.reg_seq);
        publish_sampler(slot);
    }
    for (const auto& slot : modified_images) {
        publish_image(slot);
    }
    if (max_reg_seq != 0 && !V2Ready::ContextUnavailable()) {
        V2Ready::StagePublishedSeq(max_reg_seq);
    }
    return u32(pending_images.size() + pending_samplers.size() + modified_images.size());
}

void Rasterizer::PublishReadySubmissionInOrder() {
    if (!V2Ready::HasPendingAdmissions()) {
        return;
    }
    RunInOrder(
        [](Rasterizer& self, const u8*) {
            if (self.scheduler.IsRendering()) {
                self.scheduler.EndRendering();
            }
            self.PublishReadyResources();
            if (V2Ready::Available() && self.runtime.HasPendingWrites()) {
                self.runtime.FlushBarriers();
            }
        },
        nullptr, 0, BbToggle::PipelinedTasks, false);
}
}
