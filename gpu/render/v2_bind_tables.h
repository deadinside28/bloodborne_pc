// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, render slice: descriptor words that live in constant tables in guest
// memory. The plan calls a V#/T#/S# reached through an S_LOAD from a user-data pointer a "table"
// descriptor; the old path's SRT walker copied those words into the flattened user data at draw
// time. This binder reads them from guest memory at bind time, so a v2 module can use the same
// Plan slot it uses for a descriptor held directly in the user data.
#pragma once

#include <array>
#include <span>

#include "common/types.h"
#include "render/shader_v2.h"

namespace Vulkan::V2BindTables {

/// A v2 SRT root table stage A copied before the constant engine could replace it: `root` is the
/// user-data register pair that pointed at it, `data` the bytes in ordinary memory (the packet's
/// own copy), `size` how many of them stage A captured. Stage B reads these words instead of the
/// live guest memory the game has rewritten by then.
struct StagedTable {
    u32 root;
    const u8* data;
    u32 size;
};

/// The dwords of one v2 descriptor: immediate bits and flattened-user-data words as usual, and
/// table words read through the 64-bit pointer in the user data (the SRT walker's read). A table
/// word covered by `staged` is read from that snapshot (BB_V2_STAGEA_TABLES). False when a word
/// cannot be read (the caller binds an empty descriptor then, as a faulting walker load supplies
/// zero in the old path).
[[nodiscard]] bool Resolve(const ShaderV2::DescriptorBinding& binding, std::span<const u32> flat,
                           std::array<u32, 8>& dwords,
                           std::span<const StagedTable> staged = {});

/// Copies a guest table range into `out` (bytes/4 words) at bind time, supplying zero for a word
/// whose address is not mapped. The old path's SRT walker copies the same values into the flat
/// buffer at draw time; binding the live range instead would let the GPU read words the game
/// rewrites for later draws.
void Snapshot(VAddr address, u32 bytes, std::span<u32> out);

} // namespace Vulkan::V2BindTables
