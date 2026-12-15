// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bine BB_V2_MATERIAL_MEMO: a v2 fragment stage's whole bindless image/sampler bundle, keyed by
// the material descriptor table's identity instead of the resolved T#/S# words. With stage A's
// snapshot of every table root (BB_V2_STAGEA_TABLES) the identity is the descriptor bytes
// themselves (the constant engine moves a table to a new ring page every frame, so its address
// must not be part of the key); without a snapshot it is the SRT pointer pair and its ChunkEpoch.
// A material table loaded once is read on every draw that names it;
// the cache lets a hit copy the bindless indices and skip every table read and texture-cache
// lookup of the stage. The entry is only a hint: the binder rechecks the images' own state and
// the key, so a stale entry falls back to the normal path.
#pragma once

#include <array>
#include <span>

#include "common/types.h"
#include "render/v2_bind_tables.h"
#include "shader/abi_v2/bindless.h"
#include "textures/types.h"

namespace Vulkan {

/// One contiguous run of user-data table words that the stage's sampled-image and sampler
/// descriptors read. Bloodborne's SRT tables hold S# at the start, per-draw V# pointer tables in
/// the middle (rewritten every object and every frame) and T# at the end. Hashing one interval
/// from the first word to the last would therefore hash the dynamic V#s and produce a new
/// material key on almost every draw; this list keeps only the ranges the bind actually reads.
struct MaterialTableSpan {
    u8 root;   ///< user-data register pair that points at the table
    u8 pad;
    u16 size;  ///< bytes, never more than 0xFFFF (a longer merge is left split)
    u32 offset; ///< bytes from the table's start

    [[nodiscard]] constexpr u32 End() const noexcept {
        return offset + u32(size);
    }
};

/// One sampled image of a cached bundle: the raw image the T# resolved to and the image bound
/// after the depth association of a stencil view (both ids as the binder uses them). The guest
/// range and its RangeGeneration let a hit revalidate the image after a wide-range invalidation
/// without throwing the whole bundle away (the same rule the image memo uses: a generation that
/// stayed the same over the range means the bytes did not move).
struct V2MaterialImage {
    VideoCore::ImageId raw_id{};
    VideoCore::ImageId image_id{};
    VAddr guest_address = 0;
    u64 guest_size = 0;
    u64 range_generation = 0;
};

/// The bundle of one stage at one material table state: the complete set-1 push block and the
/// images whose side effects (LRU touch, bound flag, bound-image list) a replay reproduces.
struct V2MaterialBundleEntry {
    u64 pgm_hash = 0;
    u64 flat_hash = 0;  ///< the masked user-data words the image/sampler descriptors read
    u64 chunk_hash = 0; ///< the ChunkEpoch digests of their guest tables (table descriptors)
    u64 state_sig = 0;  ///< per-draw sampler/image state: bias, anisotropy, upscaler, border
    /// The TextureCache wide-range generation the entries below were validated against. Not a
    /// key: a hit whose generation moved rechecks each image's own range and refreshes this.
    u64 wide_generation = 0;
    u64 release_epoch = 0;
    u64 border_base = 0; ///< Regs().ta_bc_base: the cached samplers' border-colour table
    u64 last_use = 0;
    /// BB_V2_PASS_IMAGE_FAST: the render pass serial and the image-state epoch under which every
    /// image below was validated above (its layout checked, marked found, its guest range
    /// checked). The wide generation at the same moment is `wide_generation`; a hit needs all
    /// three unchanged since that validation.
    u64 validated_pass = 0;
    u64 validated_img_epoch = 0;
    u16 num_images = 0;
    u16 num_samplers = 0;
    bool valid = false;
    Shader::AbiV2::BindlessPushData push{};
    std::array<V2MaterialImage, Shader::AbiV2::BindlessMaxStageImages> images{};
};

/// Fixed-size, 4-way set-associative per-stage cache (1024 sets, 4096 entries: a scene's material
/// tables, not only the previous frame's). It belongs to one DrawBindingContext (heap-allocated
/// there), never to a thread: two preparation workers must not share entries without a lock.
class V2MaterialBundleCache {
public:
    static constexpr u32 Sets = 1024;
    static constexpr u32 Ways = 4;

    /// The entry matching the key exactly, or null. A hit takes a new use serial. The wide target
    /// generation is not part of the key: it changes when anything anywhere invalidated, and the
    /// caller revalidates the bundle's own image ranges instead and refreshes the entry.
    [[nodiscard]] V2MaterialBundleEntry* Find(u64 bucket, u64 pgm_hash, u64 flat_hash,
                                              u64 chunk_hash, u64 state_sig, u64 release_epoch,
                                              u64 border_base);
    /// A fresh entry in the bucket: an invalid way first, else the least recently used one.
    [[nodiscard]] V2MaterialBundleEntry& Insert(u64 bucket);

private:
    std::array<std::array<V2MaterialBundleEntry, Ways>, Sets> sets{};
    u64 serial = 0;
};

/// The material identity a bucket is chosen from: program, the user-data words its image and
/// sampler descriptors read, and the table half. A stage whose descriptors all live in an SRT
/// table has the same flat words for every material, so the table half (snapshot bytes, or the
/// ChunkEpoch digest on the fallback) must choose the set: without it all of a scene's materials
/// land in one set. The per-draw state stays out, so a state change replaces the entry instead of
/// leaving it in another bucket.
[[nodiscard]] inline u64 MaterialBucket(u64 pgm_hash, u64 flat_hash, u64 chunk_hash) {
    return pgm_hash ^ ((flat_hash ^ chunk_hash) * 0x9E3779B97F4A7C15ull);
}

/// The flat-word half of the key. False when a masked word is past the stage's user data (the
/// descriptor would not be readable, so the bundle must not be cached).
[[nodiscard]] bool MaterialFlatHash(u64 pgm_hash, u16 mask, std::span<const u32> flat, u64& out);

/// The guest-table half: one ChunkEpoch digest per MaterialTableSpan. False when chunk tracking
/// is off, the range is not covered or trapped (a CPU store there would be invisible), or a
/// pointer/offset is unusable; the caller then leaves the draw to the normal resolver.
[[nodiscard]] bool MaterialChunkHash(u16 table_mask, std::span<const MaterialTableSpan> spans,
                                     std::span<const u32> flat, u64& out);

/// The staged-table half: the bytes stage A captured for every MaterialTableSpan
/// (BB_V2_STAGEA_TABLES). The ring address is not part of the hash: the constant engine moves a
/// table to a new ring page every frame, and two draws that read the same descriptor bytes name
/// the same material wherever those bytes live. False when a span's root has no snapshot
/// covering it or a root of `table_mask` has no span; the caller then uses MaterialChunkHash and
/// the full flat mask.
[[nodiscard]] bool MaterialStagedHash(u16 table_mask, std::span<const MaterialTableSpan> spans,
                                      std::span<const V2BindTables::StagedTable> staged, u64& out);

/// The whole material identity of one stage: `flat_hash` over the user-data words and
/// `chunk_hash` over the table contents. When stage A's snapshot covers every table root, the
/// table pointer pair stays out of the flat half (it is the ring address, rewritten every frame)
/// and the table half hashes the snapshot bytes; otherwise the old key is used (pointer pair in
/// the flat half, ChunkEpoch digest in the table half). False: do not cache this draw.
[[nodiscard]] bool MaterialMemoKey(u64 pgm_hash, u16 inline_flat_mask, u16 full_flat_mask,
                                   u16 table_mask, std::span<const MaterialTableSpan> spans,
                                   std::span<const u32> flat,
                                   std::span<const V2BindTables::StagedTable> staged,
                                   u64& flat_hash, u64& chunk_hash);

} // namespace Vulkan
