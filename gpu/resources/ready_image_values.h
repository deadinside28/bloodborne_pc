// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: T# -> Ready image specialization by value. The derivation is a pure function of the
// resolved T# words and the plan's usage/force-degamma bits; only the GPU registration memo goes
// stale. No entry is evicted: the table grows, and a failed growth is reported as "unavailable"
// so the caller re-derives instead of trusting a missing entry.
#pragma once

#include <array>

#include "common/types.h"
#include "resources/ready_value_epoch.h"

namespace BbResources::ReadyValues {

struct ImageValue {
    bool matched = false;
    u32 spec_key = 0;
    u8 bindless_kind = 0;
    bool is_null = false;
    ValueMemo memo{};
};

struct ImageLookup {
    ImageLookup() = default;
    ImageLookup(bool was_found, bool was_hit, bool memo_ok_, ImageValue v)
        : found(was_found), hit(was_hit), memo_valid(memo_ok_), value(v) {}

    bool found = false;      ///< the key was already in the table
    bool hit = false;        ///< same as found; kept for the shadow's hit counter
    bool memo_valid = false; ///< the registration memo is usable at this epoch
    ImageValue value{};
};

[[nodiscard]] ImageLookup LookupImage(const std::array<u32, 8>& words, u32 usage,
                                      bool force_degamma) noexcept;

/// Records the answer of the scan's PreRegisterImageSlot for this value. `fill.epoch` is
/// captured before the PreRegister call: a stamp change during it must stale the memo, not
/// refresh it. Returns false when the value is not in the table (nothing recorded).
bool NoteImageMemo(const std::array<u32, 8>& words, u32 usage, bool force_degamma,
                   const MemoFill& fill) noexcept;

[[nodiscard]] u32 ImageValueCount() noexcept;
void ResetImageValuesForUnitTest() noexcept;

} // namespace BbResources::ReadyValues
