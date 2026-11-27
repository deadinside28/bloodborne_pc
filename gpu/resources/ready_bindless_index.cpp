// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "resources/ready_bindless_index.h"

#include <atomic>
#include <mutex>
#include <span>
#include <unordered_map>

namespace Vulkan::V2Ready {
namespace {

struct ImageKey {
    std::array<u32, 8> sharp{};
    u32 spec_key = 0;

    [[nodiscard]] bool operator==(const ImageKey& other) const noexcept {
        return spec_key == other.spec_key && sharp == other.sharp;
    }
};

struct SamplerKey {
    std::array<u32, 4> sharp{};
    u32 spec_key = 0;

    [[nodiscard]] bool operator==(const SamplerKey& other) const noexcept {
        return spec_key == other.spec_key && sharp == other.sharp;
    }
};

struct Entry {
    u32 index = 0;
    u32 epoch = 0;
    u32 image = VideoCore::ImageId::INVALID_INDEX;
};

template <class Key>
[[nodiscard]] u64 HashKey(const Key& key, std::span<const u32> words) noexcept {
    u64 h = 0xCBF29CE484222325ull;
    const auto mix = [&h](u32 v) {
        h ^= v;
        h *= 0x100000001B3ull;
        h ^= h >> 29;
    };
    for (u32 i = 0; i < words.size(); ++i) {
        mix(words[i]);
    }
    mix(key.spec_key);
    return h;
}

struct ImageHash {
    [[nodiscard]] size_t operator()(const ImageKey& key) const noexcept {
        return size_t(HashKey(key, key.sharp));
    }
};

struct SamplerHash {
    [[nodiscard]] size_t operator()(const SamplerKey& key) const noexcept {
        return size_t(HashKey(key, key.sharp));
    }
};

std::atomic<u64> g_generation{0};

struct Tables {
    std::mutex mutex;
    std::unordered_map<ImageKey, Entry, ImageHash> images;
    std::unordered_map<SamplerKey, Entry, SamplerHash> samplers;
};

/// Constructed on first use: the tables must not depend on static init order relative to the
/// Ready manager's own shutdown.
Tables& Get() {
    static Tables tables;
    return tables;
}

} // namespace

void DropImageIndices() noexcept {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    t.images.clear();
    t.samplers.clear();
    g_generation.fetch_add(1u, std::memory_order_release);
}

void NoteImageIndex(const std::array<u32, 8>& tsharp, u32 spec_key, u32 bindless_index,
                    u32 epoch, VideoCore::ImageId image_id) {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    const ImageKey key{.sharp = tsharp, .spec_key = spec_key};
    // The admission path re-registers an image it already knows on most draws. The answer then
    // did not change, and bumping the generation would stale every index block in flight for
    // nothing: only a write a reader could observe as a new answer counts as a mutation.
    const auto it = t.images.find(key);
    if (it != t.images.end() && it->second.index == bindless_index &&
        it->second.epoch == epoch && it->second.image == image_id.index) {
        return;
    }
    t.images[key] = Entry{.index = bindless_index, .epoch = epoch, .image = image_id.index};
    g_generation.fetch_add(1u, std::memory_order_release);
}

void NoteSamplerIndex(const std::array<u32, 4>& ssharp, u32 spec_key, u32 bindless_index,
                      u32 epoch) {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    const SamplerKey key{.sharp = ssharp, .spec_key = spec_key};
    const auto it = t.samplers.find(key);
    if (it != t.samplers.end() && it->second.index == bindless_index &&
        it->second.epoch == epoch) {
        return;
    }
    t.samplers[key] = Entry{.index = bindless_index, .epoch = epoch};
    g_generation.fetch_add(1u, std::memory_order_release);
}

bool LookupImageIndex(const std::array<u32, 8>& tsharp, u32 spec_key, u32 epoch,
                      u32& out_index) {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    const auto it = t.images.find(ImageKey{.sharp = tsharp, .spec_key = spec_key});
    if (it == t.images.end() || it->second.epoch != epoch) {
        return false;
    }
    out_index = it->second.index;
    return true;
}

bool LookupSamplerIndex(const std::array<u32, 4>& ssharp, u32 spec_key, u32 epoch,
                        u32& out_index) {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    const auto it = t.samplers.find(SamplerKey{.sharp = ssharp, .spec_key = spec_key});
    if (it == t.samplers.end() || it->second.epoch != epoch) {
        return false;
    }
    out_index = it->second.index;
    return true;
}

void NoteImageIndexDeleted(VideoCore::ImageId image_id) noexcept {
    if (!image_id) {
        return;
    }
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    bool dropped = false;
    for (auto it = t.images.begin(); it != t.images.end();) {
        if (it->second.image == image_id.index) {
            it = t.images.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    if (dropped) {
        g_generation.fetch_add(1u, std::memory_order_release);
    }
}

u64 IndexGeneration() noexcept {
    return g_generation.load(std::memory_order_acquire);
}

u64 ImageIndexEntries() noexcept {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    return t.images.size();
}

u64 SamplerIndexEntries() noexcept {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    return t.samplers.size();
}

void ResetBindlessIndexForTest() noexcept {
    Tables& t = Get();
    std::scoped_lock lock{t.mutex};
    t.images.clear();
    t.samplers.clear();
    g_generation.fetch_add(1u, std::memory_order_release);
}

} // namespace Vulkan::V2Ready
