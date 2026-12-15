// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the by-value keys of the Ready T#/S# registry. A key is the resolved descriptor's raw
// words plus every plan-side input the Ready specialization reads (usage, sampler edits,
// force-degamma). The expected spec key is not a key input: the derivation does not depend on it.
#pragma once

#include <array>
#include <cstddef>

#include "common/types.h"

namespace BbResources::ReadyValues {

struct ImageValueKey {
    std::array<u32, 8> words{};
    u32 usage = 0;
    u32 flags = 0; ///< bit 0: force_degamma

    static constexpr u32 ForceDegamma = 1u << 0;

    [[nodiscard]] bool operator==(const ImageValueKey&) const = default;
};

struct SamplerValueKey {
    std::array<u32, 4> words{};
    u32 usage = 0;
    u32 sampler_edits = 0;
    u32 flags = 0; ///< bit 0: apply_scene_mip_bias

    static constexpr u32 ApplySceneMipBias = 1u << 0;

    [[nodiscard]] bool operator==(const SamplerValueKey&) const = default;
};

inline u64 MixHash(u64 x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

inline u64 HashWords(const u32* words, u32 count, u64 seed) noexcept {
    u64 h = seed;
    for (u32 i = 0; i < count; ++i) {
        h ^= u64(words[i]) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h = MixHash(h);
    }
    return h;
}

struct ImageValueHash {
    [[nodiscard]] size_t operator()(const ImageValueKey& key) const noexcept {
        const u64 h = HashWords(key.words.data(), u32(key.words.size()),
                                u64(key.usage) | (u64(key.flags) << 32));
        return size_t(h);
    }
};

struct SamplerValueHash {
    [[nodiscard]] size_t operator()(const SamplerValueKey& key) const noexcept {
        const u64 seed = (u64(key.usage) | (u64(key.sampler_edits) << 32)) ^
                         (u64(key.flags) * 0x9E3779B97F4A7C15ull);
        const u64 h = HashWords(key.words.data(), u32(key.words.size()), seed);
        return size_t(h);
    }
};

} // namespace BbResources::ReadyValues
