// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the per-thread memo in front of the Ready index derivation (see the header).
#include "resources/ready_index_memo.h"

#include <memory>

#include "resources/ready_bindless_index.h"
#include "shim/bb_env.h"

namespace Vulkan::V2Ready {
namespace {

constexpr u32 kImageEntries = 512;
constexpr u32 kSamplerEntries = 128;

struct ImageKey {
    std::array<u32, 8> words{};
    u32 usage = 0;
    u32 flags = 0; ///< bit 0: the stage's force-degamma

    [[nodiscard]] bool operator==(const ImageKey&) const = default;
};

struct SamplerKey {
    std::array<u32, 4> words{};
    u32 usage = 0;
    u32 sampler_edits = 0;
    u32 flags = 0; ///< bit 0: apply_scene_mip_bias

    [[nodiscard]] bool operator==(const SamplerKey&) const = default;
};

struct ImageEntry {
    ImageKey key{};
    u32 spec_key = 0;
    u32 index = 0;
    u32 epoch = 0;
    u64 generation = 0;
    u8 matched = 0;
    u8 used = 0;
};

struct SamplerEntry {
    SamplerKey key{};
    u32 spec_key = 0;
    u32 index = 0;
    u32 epoch = 0;
    u64 generation = 0;
    u8 matched = 0;
    u8 used = 0;
};

// Heap-allocated on first use: a static array would be cut from the guest thread's stack area
// (see PITFALLS, PT_TLS), the pointer is the only static TLS the memo costs.
thread_local std::unique_ptr<ImageEntry[]> tls_images;
thread_local std::unique_ptr<SamplerEntry[]> tls_samplers;

/// The bucket only has to spread the values out: every candidate compares the whole key, so a
/// collision costs a miss, never a wrong hit. Address words and the format word separate the
/// scene's textures; the plan bits keep two specializations of one T# in different buckets.
[[nodiscard]] u32 Bucket(const ImageKey& key) noexcept {
    u64 h = u64(key.words[0]) | (u64(key.words[1]) << 32);
    h ^= u64(key.words[3]) * 0x9E3779B97F4A7C15ull;
    h ^= u64(key.words[4]) << 17;
    h ^= (u64(key.usage) | (u64(key.flags) << 32)) * 0xC2B2AE3D27D4EB4Full;
    return u32(h ^ (h >> 29) ^ (h >> 47)) & (kImageEntries - 1u);
}

[[nodiscard]] u32 Bucket(const SamplerKey& key) noexcept {
    u64 h = u64(key.words[0]) | (u64(key.words[1]) << 32);
    h ^= u64(key.words[2]) * 0x9E3779B97F4A7C15ull;
    h ^= u64(key.words[3]) << 21;
    h ^= (u64(key.usage) | (u64(key.sampler_edits) << 32)) * 0xC2B2AE3D27D4EB4Full;
    h ^= u64(key.flags) * 0xBF58476D1CE4E5B9ull;
    return u32(h ^ (h >> 29) ^ (h >> 47)) & (kSamplerEntries - 1u);
}

/// The generation is read before the mirror's lookup, never after: a write that lands between
/// the two then leaves the entry's stamp behind the mirror's, so the next recall re-reads it
/// instead of trusting the older answer (an over-invalidation, never a stale index).
/// The answer a remembered entry gives: the match is pure, the index only while the mirror's
/// stamp (epoch and generation) is the one the lookup saw.
template <typename Entry>
[[nodiscard]] IndexMemoResult Recall(const Entry& entry, u32 epoch, IndexAnswer& out) noexcept {
    out.matched = entry.matched != 0;
    out.spec_key = entry.spec_key;
    if (entry.matched == 0) {
        out.index = Shader::AbiV2::ReadyNoIndex;
        return IndexMemoResult::Hit; // the derivation is pure: the mirror never had an entry
    }
    if (entry.epoch != epoch || entry.generation != IndexGeneration()) {
        return IndexMemoResult::IndexStale;
    }
    out.index = entry.index;
    return IndexMemoResult::Hit;
}

} // namespace

bool IndexMemoWanted() noexcept {
    static const bool wanted = bb_env_on("BB_V2_READY_INDEX_MEMO") != 0;
    return wanted;
}

IndexMemoResult RecallImageIndex(const std::array<u32, 8>& tsharp, u32 usage,
                                 bool force_degamma, u32 epoch, IndexAnswer& out) noexcept {
    const ImageEntry* const entries = tls_images.get();
    if (entries == nullptr) {
        return IndexMemoResult::Miss;
    }
    const ImageKey key{.words = tsharp, .usage = usage,
                       .flags = force_degamma ? 1u : 0u};
    const ImageEntry& entry = entries[Bucket(key)];
    if (entry.used == 0 || !(entry.key == key)) {
        return IndexMemoResult::Miss;
    }
    return Recall(entry, epoch, out);
}

void RememberImageIndex(const std::array<u32, 8>& tsharp, u32 usage, bool force_degamma,
                        u32 epoch, u64 generation, const IndexAnswer& answer) noexcept {
    if (!tls_images) {
        tls_images = std::make_unique<ImageEntry[]>(kImageEntries);
    }
    const ImageKey key{.words = tsharp, .usage = usage,
                       .flags = force_degamma ? 1u : 0u};
    ImageEntry& entry = tls_images[Bucket(key)];
    entry.key = key;
    entry.spec_key = answer.spec_key;
    entry.index = answer.index;
    entry.epoch = epoch;
    entry.generation = generation;
    entry.matched = answer.matched ? 1u : 0u;
    entry.used = 1;
}

IndexMemoResult RecallSamplerIndex(const std::array<u32, 4>& ssharp, u32 usage, u32 sampler_edits,
                                   u32 epoch, IndexAnswer& out,
                                   bool apply_scene_mip_bias) noexcept {
    const SamplerEntry* const entries = tls_samplers.get();
    if (entries == nullptr) {
        return IndexMemoResult::Miss;
    }
    const SamplerKey key{.words = ssharp,
                         .usage = usage,
                         .sampler_edits = sampler_edits,
                         .flags = apply_scene_mip_bias ? 1u : 0u};
    const SamplerEntry& entry = entries[Bucket(key)];
    if (entry.used == 0 || !(entry.key == key)) {
        return IndexMemoResult::Miss;
    }
    return Recall(entry, epoch, out);
}

void RememberSamplerIndex(const std::array<u32, 4>& ssharp, u32 usage, u32 sampler_edits,
                          u32 epoch, u64 generation, const IndexAnswer& answer,
                          bool apply_scene_mip_bias) noexcept {
    if (!tls_samplers) {
        tls_samplers = std::make_unique<SamplerEntry[]>(kSamplerEntries);
    }
    const SamplerKey key{.words = ssharp,
                         .usage = usage,
                         .sampler_edits = sampler_edits,
                         .flags = apply_scene_mip_bias ? 1u : 0u};
    SamplerEntry& entry = tls_samplers[Bucket(key)];
    entry.key = key;
    entry.spec_key = answer.spec_key;
    entry.index = answer.index;
    entry.epoch = epoch;
    entry.generation = generation;
    entry.matched = answer.matched ? 1u : 0u;
    entry.used = 1;
}

void ForgetIndexMemoForTest() noexcept {
    if (tls_images) {
        for (u32 i = 0; i < kImageEntries; ++i) {
            tls_images[i].used = 0;
        }
    }
    if (tls_samplers) {
        for (u32 i = 0; i < kSamplerEntries; ++i) {
            tls_samplers[i].used = 0;
        }
    }
}

} // namespace Vulkan::V2Ready
