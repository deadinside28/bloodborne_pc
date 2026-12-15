// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// BB_V2_READY_TSHARP_INDEX: the host mirror of the Ready Set 2 image/sampler table's
// (sharp, spec) -> bindless index mapping. The GPU table is the authority; this copy answers the
// draw's own Resolve at record time, when its published sequence is already covered. Entries are
// tied to the table epoch they were inserted under, so an epoch change (a bindless release or a
// context reset) makes them stale instead of wrong, and a deleted image drops exactly the keys
// that were registered for it.
#pragma once

#include <array>

#include "common/types.h"
#include "textures/types.h"

namespace Vulkan::V2Ready {

void NoteImageIndex(const std::array<u32, 8>& tsharp, u32 spec_key, u32 bindless_index,
                    u32 epoch, VideoCore::ImageId image_id);
void NoteSamplerIndex(const std::array<u32, 4>& ssharp, u32 spec_key, u32 bindless_index,
                      u32 epoch);
/// False when the key was not registered under `epoch`: the shader then runs the hash lookup.
[[nodiscard]] bool LookupImageIndex(const std::array<u32, 8>& tsharp, u32 spec_key, u32 epoch,
                                    u32& out_index);
[[nodiscard]] bool LookupSamplerIndex(const std::array<u32, 4>& ssharp, u32 spec_key, u32 epoch,
                                      u32& out_index);
/// NoteImageDeleted: the image table entries of the image are cleared without an epoch change,
/// so the host mirror must drop them too.
void NoteImageIndexDeleted(VideoCore::ImageId image_id) noexcept;
/// Telemetry: entries the host mirror holds.
[[nodiscard]] u64 ImageIndexEntries() noexcept;
[[nodiscard]] u64 SamplerIndexEntries() noexcept;
/// Counts the mirror's writes: an insert, a delete, a drop. A remembered index is valid while
/// this value is unchanged, so every mutation bumps it; a reader that sees the same value it
/// saw before its own lookup knows the entry it copied is still the mirror's answer.
[[nodiscard]] u64 IndexGeneration() noexcept;
/// DropImageIndices: a new table epoch makes every entry stale (the GPU table was cleared too),
/// so the mirror's image and sampler keys are both emptied instead of growing for the process'
/// lifetime.
void DropImageIndices() noexcept;
void ResetBindlessIndexForTest() noexcept;

} // namespace Vulkan::V2Ready
