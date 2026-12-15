// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: BB_V2_READY_FLAT_ROOTS - the recording CPU resolves a Ready draw's root
// SRTs and its first dense V# slots with BbLayer::GpuMemory (in place or a VRAM mirror) and hands
// the device addresses to the module as one row of a stream-ring buffer. A module then reads a
// root word or a typed element straight through PhysicalStorageBuffer; an entry the CPU could not
// resolve stays zero and that read keeps the page-table reader.
#pragma once

#include <array>
#include <span>

#include "common/types.h"
#include "shader/abi_v2/ready.h"

namespace VideoCore {
class BufferCache;
}

namespace Vulkan {

class Pipeline;

namespace V2Ready {

struct AuxStageIndex {
    std::array<u32, 4> image{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    std::array<u32, 4> sampler{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
};

struct AuxIndexBlock {
    std::array<AuxStageIndex, Shader::AbiV2::ReadyAuxStageCount> aux{};
    u32 epoch = 0;
    u64 generation = 0;
    bool valid = false;
};

struct ReservedFlatRow {
    u8* data = nullptr;
    u64 bda = 0;
    u64 offset = 0;
    u32 rows = 0;
};

/// A fingerprint of the layer state a flat-args resolve answers from (see ResolveKey in
/// v2_ready_flat.cpp): two equal values mean a fresh resolve would return the addresses the
/// earlier one returned. BB_V2_GPU_FLAT_PREP=verify compares it between a draw's recording and
/// its compute dispatch, so a row whose sources moved in between is not compared.
[[nodiscard]] u64 ResolveSnapshot(VideoCore::BufferCache& buffer_cache) noexcept;

/// Fills one ReadyFlatArgs value (roots and V# slots) in ordinary memory, with no stream-ring
/// carve. Returns false when the draw has no resolvable root and no V# slot (a row of zeros is
/// equivalent to no row). Used by BB_V2_GPU_FLAT_PREP for the CPU reference row and the host
/// fallback row; RecordFlatArgs below uses the same fill.
[[nodiscard]] bool BuildFlatArgs(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                                 std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                                 Shader::AbiV2::ReadyFlatArgs& out) noexcept;

/// The same fill plus BB_V2_READY_TYPED_HW's pulled vertex attributes: the row is one draw's
/// flat block followed by ReadyFlatPullAttr[8] at ReadyFlatPullAttrRowOffset. Returns false when
/// neither a root/V# nor an attribute resolved (a zero row means every read keeps the page-table
/// reader). `pull` empty keeps the plain fill.
[[nodiscard]] bool BuildFlatRow(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                                std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                                Shader::AbiV2::ReadyFlatArgs& out,
                                std::span<Shader::AbiV2::ReadyFlatPullAttr> pull,
                                bool allow_ce_ring = true,
                                Shader::AbiV2::ReadyFlatExtArgs* ext = nullptr) noexcept;

/// The multistage variant: fills ReadyMultiStageFlatArgs (base + HS/DS/GS aux blocks) in
/// ordinary memory, including the aux user data and T#/S# indices.
[[nodiscard]] bool BuildMultiStageFlatArgs(VideoCore::BufferCache& buffer_cache,
                                           const Pipeline& pipeline,
                                           std::span<const u32> vs_ud,
                                           std::span<const u32> ps_ud,
                                           const AuxIndexBlock& aux_index,
                                           Shader::AbiV2::ReadyMultiStageFlatArgs& out) noexcept;

/// HostPrep multistage variant: fills ReadyMultiStageFlatArgs from per-draw HS/DS/GS user data
/// and optional ReadyFlatExtArgs (for VS/PS nested SRTs and V# slots 8..15).
[[nodiscard]] bool BuildMultiStageFlatRow(VideoCore::BufferCache& buffer_cache,
                                          const Pipeline& pipeline,
                                          std::span<const u32> vs_ud,
                                          std::span<const u32> ps_ud,
                                          std::span<const u32> hs_ud,
                                          std::span<const u32> ds_ud,
                                          std::span<const u32> gs_ud,
                                          const AuxIndexBlock& aux_index,
                                          Shader::AbiV2::ReadyMultiStageFlatArgs& out,
                                          std::span<Shader::AbiV2::ReadyFlatPullAttr> pull = {},
                                          bool allow_ce_ring = true,
                                          Shader::AbiV2::ReadyFlatExtArgs* ext = nullptr) noexcept;

/// Fills and publishes this draw's ReadyFlatArgs row, returning its device address (0: the draw
/// needs no row - no root and no V# of either stage - or the device cannot push the block). Rows
/// are unique for the life of the ring section, so a later draw never rewrites bytes a queued
/// draw still reads; the row is flushed before the returns. `current_tick` is the submission the
/// draw belongs to: it extends the row slab's ring hold when the same slab serves a later submit.
[[nodiscard]] u64 RecordFlatArgs(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                                 std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                                 u64 current_tick);

/// Reserves the ReadyMultiStageFlatArgs slab row at GateReadyIndex time so a stream map failure
/// falls back to NonReadyFallback() before recording begins.
[[nodiscard]] bool ReserveMultiStageFlatRow(VideoCore::BufferCache& buffer_cache, u64 current_tick,
                                            ReservedFlatRow& out) noexcept;

/// Populates a pre-reserved ReadyMultiStageFlatArgs row and flushes it to the GPU.
[[nodiscard]] u64 CommitMultiStageFlatRow(VideoCore::BufferCache& buffer_cache,
                                          const Pipeline& pipeline, std::span<const u32> vs_ud,
                                          std::span<const u32> ps_ud,
                                          const AuxIndexBlock& aux_index,
                                          const ReservedFlatRow& reserved) noexcept;

/// BB_V2_READY_GEOM_TESS: carves and populates ReadyMultiStageFlatArgs (base 512 B + HS/DS/GS
/// aux stage arguments at +512), returning its device address (always carved for a multistage
/// Ready draw because HS/DS/GS read their user data and T#/S# indices from flat_bda + 512).
[[nodiscard]] u64 RecordMultiStageFlatArgs(VideoCore::BufferCache& buffer_cache,
                                           const Pipeline& pipeline, std::span<const u32> vs_ud,
                                           std::span<const u32> ps_ud,
                                           const AuxIndexBlock& aux_index, u64 current_tick);

} // namespace V2Ready

} // namespace Vulkan
