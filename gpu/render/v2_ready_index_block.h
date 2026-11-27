// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// BB_V2_READY_INDEX_ON_WORKERS: the two halves of ReadyPushData's T#/S# index block, computed by
// the admission worker for one draw (the same Resolve + spec key + host-mirror lookup the
// recording thread runs in FillReadyIndexPush), plus the stamps that say whether they are still
// the mirror's answer: the table epoch the lookups ran under and the mirror generation read
// before them. The recording draw copies the words only while both still match its own push epoch
// and the mirror's generation, and walks every descriptor exactly as before otherwise.
#pragma once

#include <array>

#include "common/types.h"
#include "shader/abi_v2/ready.h"

namespace Vulkan::V2Ready {

inline constexpr u32 IndexWords = Shader::AbiV2::ReadyIndexWords;   ///< 8 u32 = 16 u16 entries
inline constexpr u32 IndexPerStage = Shader::AbiV2::ReadyIndexPerStage;
inline constexpr u32 IndexNoEntry = Shader::AbiV2::ReadyNoIndex;

/// One draw's staged index block: what the worker's lookups answered, ready to become members
/// 12..27 of the ready push block. Both halves start as ReadyNoIndex in every u16 and keep it for
/// every entry the worker could not answer: the shader then runs its own hash lookup for that
/// slot, so a partial block is still correct, only not as cheap.
struct IndexBlock {
    /// Members 12..19: fragment entries 0..7 in the low half of each word, vertex 8..15.
    std::array<u32, IndexWords> image{};
    /// Members 20..27: the same split for samplers.
    std::array<u32, IndexWords> sampler{};
    u32 epoch = 0;      ///< V2Ready::PublishedEpoch() the lookups ran under (push member 10)
    u64 generation = 0; ///< V2Ready::IndexGeneration() read before the lookups
    bool valid = false; ///< the worker built it with the switch on
    /// The prepare-phase walk built this block (not the admission worker): the record phase may
    /// still copy it, but the counters keep the worker's share apart.
    bool gate_built = false;

    /// Every entry ReadyNoIndex: what the recording walk's own setup fills before it starts.
    void ClearEntries() noexcept {
        constexpr u32 kNoPair = IndexNoEntry | (IndexNoEntry << 16);
        image.fill(kNoPair);
        sampler.fill(kNoPair);
    }
};

/// Packs `index` into `words` at the entry the module reads it from: the same word and shift the
/// recorded walk uses (`entry / 2`, `(entry % 2) * 16`), so a block copied into the push block is
/// indistinguishable from one the walk filled. `entry` is the stage-prefixed ordinal (0..7
/// fragment, 8..15 vertex); an entry past the block is ignored.
inline void PutIndex(std::array<u32, IndexWords>& words, u32 entry, u32 index) noexcept {
    if (entry >= 2u * IndexWords) {
        return;
    }
    const u32 shift = (entry % 2u) * 16u;
    words[entry / 2u] = (words[entry / 2u] & ~(0xFFFFu << shift)) |
                        ((index & 0xFFFFu) << shift);
}

/// Whether the block is still the mirror's answer for a draw whose push block carries `epoch`:
/// the lookups ran under the same table epoch, and no mirror write (an insert, a delete, a drop,
/// an epoch reset) happened since the generation was read before them.
[[nodiscard]] inline bool IndexBlockUsable(const IndexBlock& block, u32 epoch,
                                           u64 generation) noexcept {
    return block.valid && block.epoch == epoch && block.generation == generation;
}

/// BB_V2_READY_INDEX_ON_WORKERS=1 (read once) and the device can carry the 232-byte push block:
/// the switch the worker's admission and the recording draw both ask. Off leaves every path as it
/// was before the switch existed.
[[nodiscard]] bool IndexOnWorkersWanted() noexcept;

} // namespace Vulkan::V2Ready
