// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the flat per-thread memo in front of the Ready by-value registry (see the header).
#include "resources/ready_value_cache.h"

#include <array>
#include <memory>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

#include "shim/bb_env.h"

namespace BbResources::ReadyValues {
namespace {

constexpr u32 kImageEntries = 256;
constexpr u32 kSamplerEntries = 128;

struct ImageMemoEntry {
    ImageValueKey key{};
    ImageValue value{};
    u32 used = 0;
};

struct SamplerMemoEntry {
    SamplerValueKey key{};
    SamplerValue value{};
    u32 used = 0;
};

// Heap-allocated on first use: a static array would be cut from the guest thread's stack area
// (see PITFALLS, PT_TLS), the pointer is the only static TLS the memo costs.
thread_local std::unique_ptr<ImageMemoEntry[]> tls_images;
thread_local std::unique_ptr<SamplerMemoEntry[]> tls_samplers;

/// The table's hash mixes every word, which is a good part of what this memo exists to save: the
/// bucket only has to spread the keys out, the entry compares all of them anyway.
[[nodiscard]] u32 Bucket(const ImageValueKey& key) noexcept {
    u64 h = u64(key.words[0]) ^ (u64(key.words[1]) << 32) ^
            u64(key.words[2]) * 0x9E3779B97F4A7C15ull;
    h ^= (u64(key.words[3]) << 21) ^ u64(key.usage) * 0xC2B2AE3D27D4EB4Full;
    h ^= u64(key.flags) << 40;
    return u32(h ^ (h >> 29)) & (kImageEntries - 1u);
}

[[nodiscard]] u32 Bucket(const SamplerValueKey& key) noexcept {
    u64 h = u64(key.words[0]) ^ (u64(key.words[1]) << 32) ^
            u64(key.words[2]) * 0x9E3779B97F4A7C15ull;
    h ^= (u64(key.words[3]) << 21) ^ u64(key.usage) * 0xC2B2AE3D27D4EB4Full;
    h ^= (u64(key.sampler_edits) << 40) ^ (u64(key.flags) * 0xBF58476D1CE4E5B9ull);
    return u32(h ^ (h >> 29)) & (kSamplerEntries - 1u);
}

/// The epoch check both registries share; a memo that was never filled is not a memo.
[[nodiscard]] bool RememberedMemoValid(const ValueMemo& memo) noexcept {
    return MemoValid(memo);
}

} // namespace

bool AdmitFastPath() noexcept {
    static const bool fast = bb_env_on("BB_V2_READY_ADMIT_FAST") != 0;
    return fast;
}

const ImageValue* RecallImageValue(const ImageValueKey& key, bool& memo_valid) noexcept {
    const ImageMemoEntry* const entries = tls_images.get();
    memo_valid = false;
    if (entries == nullptr) {
        return nullptr;
    }
    const ImageMemoEntry& entry = entries[Bucket(key)];
    const ImageValue* out = nullptr;
    if (entry.used != 0 && entry.key == key) {
        memo_valid = RememberedMemoValid(entry.value.memo);
        out = &entry.value;
    }
    return out;
}

const SamplerValue* RecallSamplerValue(const SamplerValueKey& key, bool& memo_valid) noexcept {
    const SamplerMemoEntry* const entries = tls_samplers.get();
    memo_valid = false;
    if (entries == nullptr) {
        return nullptr;
    }
    const SamplerMemoEntry& entry = entries[Bucket(key)];
    const SamplerValue* out = nullptr;
    if (entry.used != 0 && entry.key == key) {
        memo_valid = RememberedMemoValid(entry.value.memo);
        out = &entry.value;
    }
    return out;
}

void RememberImageValue(const ImageValueKey& key, const ImageValue& value) noexcept {
    if (!tls_images) {
        tls_images = std::make_unique<ImageMemoEntry[]>(kImageEntries);
    }
    ImageMemoEntry& entry = tls_images[Bucket(key)];
    entry.key = key;
    entry.value = value;
    entry.used = 1;
}

void RememberSamplerValue(const SamplerValueKey& key, const SamplerValue& value) noexcept {
    if (!tls_samplers) {
        tls_samplers = std::make_unique<SamplerMemoEntry[]>(kSamplerEntries);
    }
    SamplerMemoEntry& entry = tls_samplers[Bucket(key)];
    entry.key = key;
    entry.value = value;
    entry.used = 1;
}

void RememberImageMemo(const ImageValueKey& key, const MemoFill& fill) noexcept {
    if (!tls_images) {
        return;
    }
    ImageMemoEntry& entry = tls_images[Bucket(key)];
    if (entry.used == 0 || !(entry.key == key)) {
        return;
    }
    entry.value.memo.status = fill.status;
    entry.value.memo.table_slot = fill.table_slot;
    entry.value.memo.required_seq = fill.required_seq;
    entry.value.memo.image_tag = fill.image_tag;
    entry.value.memo.image_gen = fill.image_gen;
    entry.value.memo.epoch = fill.epoch;
}

void RememberSamplerMemo(const SamplerValueKey& key, const MemoFill& fill) noexcept {
    if (!tls_samplers) {
        return;
    }
    SamplerMemoEntry& entry = tls_samplers[Bucket(key)];
    if (entry.used == 0 || !(entry.key == key)) {
        return;
    }
    entry.value.memo.status = fill.status;
    entry.value.memo.table_slot = fill.table_slot;
    entry.value.memo.required_seq = fill.required_seq;
    entry.value.memo.image_tag = 0;
    entry.value.memo.image_gen = 0;
    entry.value.memo.epoch = fill.epoch;
}

void ForgetMemoizedValues() noexcept {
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

} // namespace BbResources::ReadyValues
