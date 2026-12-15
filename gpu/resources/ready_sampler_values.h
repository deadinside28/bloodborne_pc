// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: S# -> Ready sampler specialization by value. Same contract as the image half: the
// derivation is pure, the registration memo follows the table epoch; no entry is evicted.
#pragma once

#include <array>

#include "common/types.h"
#include "resources/ready_value_epoch.h"

namespace BbResources::ReadyValues {

struct SamplerValue {
    bool matched = false;
    u32 spec_key = 0;
    bool is_null = false;
    ValueMemo memo{};
};

struct SamplerLookup {
    SamplerLookup() = default;
    SamplerLookup(bool was_found, bool was_hit, bool memo_ok_, SamplerValue v)
        : found(was_found), hit(was_hit), memo_valid(memo_ok_), value(v) {}

    bool found = false;
    bool hit = false;
    bool memo_valid = false;
    SamplerValue value{};
};

[[nodiscard]] SamplerLookup LookupSampler(const std::array<u32, 4>& words, u32 usage,
                                          u32 sampler_edits,
                                          bool apply_scene_mip_bias = false) noexcept;

/// Records the answer of the scan's PreRegisterSamplerSlot. `fill.epoch` is captured before that
/// call, so a stamp change during the registration stales the memo instead of refreshing it.
/// Returns false when the value is not in the table (nothing recorded).
bool NoteSamplerMemo(const std::array<u32, 4>& words, u32 usage, u32 sampler_edits,
                     const MemoFill& fill, bool apply_scene_mip_bias = false) noexcept;

[[nodiscard]] u32 SamplerValueCount() noexcept;
void ResetSamplerValuesForUnitTest() noexcept;

} // namespace BbResources::ReadyValues
