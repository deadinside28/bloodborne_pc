// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the by-value registry's per-thread front (BB_V2_READY_ADMIT_FAST). A draw asks the
// striped table the same T#/S# value every frame; that read costs a shared lock, the table's
// eight-word hash and a 60-byte copy. The derivation is a pure function of the key, so a thread
// remembers it, and only the registration memo inside it is re-checked against the current epoch
// exactly as the table's copy is. A remembered value is never more trusted than the table's: the
// caller's MemoValid answer decides, and a stale memo merely means the caller re-registers.
#pragma once

#include "common/types.h"
#include "resources/ready_image_values.h"
#include "resources/ready_sampler_values.h"
#include "resources/ready_value_key.h"

namespace BbResources::ReadyValues {

/// The flag the whole admission-only path shares (gpu/shim/gnm_state.cpp reads it too): off is
/// the table lookup byte for byte.
[[nodiscard]] bool AdmitFastPath() noexcept;

/// This thread's remembered derivation of `key`, or null when it has not seen it. `memo_valid`
/// is the registration memo checked against the current epoch.
[[nodiscard]] const ImageValue* RecallImageValue(const ImageValueKey& key,
                                                 bool& memo_valid) noexcept;
[[nodiscard]] const SamplerValue* RecallSamplerValue(const SamplerValueKey& key,
                                                     bool& memo_valid) noexcept;

/// Keeps `value` as this thread's answer for `key` (the bucket may hold another key: the whole
/// key is compared on recall).
void RememberImageValue(const ImageValueKey& key, const ImageValue& value) noexcept;
void RememberSamplerValue(const SamplerValueKey& key, const SamplerValue& value) noexcept;

/// The memo a Note*Memo call just recorded in the table. Only the entry this thread still holds
/// for the same key is touched.
void RememberImageMemo(const ImageValueKey& key, const MemoFill& fill) noexcept;
void RememberSamplerMemo(const SamplerValueKey& key, const MemoFill& fill) noexcept;

/// Unit-test hook: this thread forgets every remembered value (the table is being cleared).
void ForgetMemoizedValues() noexcept;

} // namespace BbResources::ReadyValues
