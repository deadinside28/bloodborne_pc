// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// BB_V2_READY_INDEX_MEMO: the draw's own T#/S# index derivation, remembered per thread. The
// draw asks the same question every frame for the same values: whether the slot's T# matches the
// module's specialization (a pure function of the words and the plan bits) and which bindless
// index publication registered for it (the host mirror's answer). The first half can be
// remembered for the process' lifetime, the second only while the mirror has not been written:
// ReadyBindlessIndex::IndexGeneration tells whether it has, and a remembered index from another
// generation is re-read instead of trusted. Off the flag the draw calls the match and the mirror
// exactly as before.
#pragma once

#include <array>

#include "common/types.h"
#include "shader/abi_v2/ready.h"

namespace Vulkan::V2Ready {

/// The env switch (BB_V2_READY_INDEX_MEMO=1, read once): the memo is off by default.
[[nodiscard]] bool IndexMemoWanted() noexcept;

/// One descriptor's answer as the draw's index block needs it: the spec match's verdict, the key
/// it derivates, and the bindless index (ReadyNoIndex when the mirror holds none).
struct IndexAnswer {
    bool matched = false;
    u32 spec_key = 0;
    u32 index = Shader::AbiV2::ReadyNoIndex;
};

enum class IndexMemoResult : u8 {
    Miss,       ///< this thread has not seen the value: derive both halves
    Hit,        ///< the whole answer is usable
    IndexStale, ///< the match is usable; the mirror's answer was taken at another generation or
                ///< epoch and must be re-read (never reused)
};

/// The recall and remember calls work either way, so the call site decides (and the unit test
/// does not depend on the environment).
[[nodiscard]] IndexMemoResult RecallImageIndex(const std::array<u32, 8>& tsharp, u32 usage,
                                               bool force_degamma, u32 epoch,
                                               IndexAnswer& out) noexcept;
void RememberImageIndex(const std::array<u32, 8>& tsharp, u32 usage, bool force_degamma,
                        u32 epoch, u64 generation, const IndexAnswer& answer) noexcept;
[[nodiscard]] IndexMemoResult RecallSamplerIndex(const std::array<u32, 4>& ssharp, u32 usage,
                                                 u32 sampler_edits, u32 epoch, IndexAnswer& out,
                                                 bool apply_scene_mip_bias = false) noexcept;
void RememberSamplerIndex(const std::array<u32, 4>& ssharp, u32 usage, u32 sampler_edits,
                          u32 epoch, u64 generation, const IndexAnswer& answer,
                          bool apply_scene_mip_bias = false) noexcept;

/// Unit-test hook: this thread forgets every remembered answer.
void ForgetIndexMemoForTest() noexcept;

} // namespace Vulkan::V2Ready
