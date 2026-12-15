// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the S# half of the Ready by-value registry.
#include "resources/ready_sampler_values.h"

#include <span>

#include "render/shader_v2.h"
#include "resources/ready_value_cache.h"
#include "resources/ready_value_key.h"
#include "resources/ready_value_table.h"

namespace BbResources::ReadyValues {

namespace {
using SamplerTable = StripedValueTable<SamplerValueKey, SamplerValue, SamplerValueHash>;

SamplerTable& Table() {
    static SamplerTable table;
    return table;
}

SamplerValueKey MakeKey(const std::array<u32, 4>& words, u32 usage, u32 sampler_edits,
                        bool apply_scene_mip_bias) noexcept {
    SamplerValueKey key{};
    key.words = words;
    key.usage = usage;
    key.sampler_edits = sampler_edits;
    key.flags = apply_scene_mip_bias ? SamplerValueKey::ApplySceneMipBias : 0u;
    return key;
}

SamplerValue Derive(const std::array<u32, 4>& words, u32 usage, u32 sampler_edits,
                    bool apply_scene_mip_bias) noexcept {
    SamplerValue value{};
    value.matched = Vulkan::ShaderV2::MatchReadySamplerSlot(
        std::span<const u32, 4>{words}, u16(usage), sampler_edits, value.spec_key, value.is_null,
        apply_scene_mip_bias);
    return value;
}
} // namespace

SamplerLookup LookupSampler(const std::array<u32, 4>& words, u32 usage, u32 sampler_edits,
                            bool apply_scene_mip_bias) noexcept {
    const SamplerValueKey key = MakeKey(words, usage, sampler_edits, apply_scene_mip_bias);
    const bool memoize = AdmitFastPath();
    if (memoize) {
        bool memo_valid = false;
        if (const SamplerValue* remembered = RecallSamplerValue(key, memo_valid)) {
            return SamplerLookup{true, true, memo_valid, *remembered};
        }
    }
    SamplerValue value{};
    const bool found = Table().Find(key, value);
    if (!found) {
        value = Derive(words, usage, sampler_edits, apply_scene_mip_bias);
        Table().Upsert(key, value);
    }
    const bool memo_valid = found && MemoValid(value.memo);
    if (memoize) {
        RememberSamplerValue(key, value);
    }
    return SamplerLookup{found, found, memo_valid, value};
}

bool NoteSamplerMemo(const std::array<u32, 4>& words, u32 usage, u32 sampler_edits,
                     const MemoFill& fill, bool apply_scene_mip_bias) noexcept {
    const SamplerValueKey key = MakeKey(words, usage, sampler_edits, apply_scene_mip_bias);
    const bool noted = Table().Update(key, [&](SamplerValue& value) {
        value.memo.status = fill.status;
        value.memo.table_slot = fill.table_slot;
        value.memo.required_seq = fill.required_seq;
        value.memo.image_tag = 0;
        value.memo.image_gen = 0;
        value.memo.epoch = fill.epoch;
    });
    if (noted && AdmitFastPath()) {
        RememberSamplerMemo(key, fill);
    }
    return noted;
}

u32 SamplerValueCount() noexcept {
    return Table().Size();
}

void ResetSamplerValuesForUnitTest() noexcept {
    Table().Clear();
    ForgetMemoizedValues();
}

} // namespace BbResources::ReadyValues
