// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: BB_VERTEX_LAYOUT_MEMO caches the pure CPU part of a draw's dynamic vertex input:
// GraphicsPipeline::GetVertexInputs and the merge of its streams into guest-memory ranges. The
// cache key is the pipeline, the two instance step rates and the packet's V#s; the resolved host
// buffers are never cached (BufferCache::ObtainBuffer must still see every draw).
#pragma once

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

#include <xxhash.h>

#include "common/types.h"
#include "gcn/sharps.h"
#include "render/pipeline.h"
#include "shim/bb_env.h"

namespace Vulkan::VertexLayoutMemo {

enum class Mode : u8 {
    Off,
    On,
    Verify,
};

/// BB_VERTEX_LAYOUT_MEMO (default on): =0 the cache is not used, =verify every hit is checked
/// against the full computation.
inline Mode GetMode() {
    static const Mode mode = [] {
        const char* value = bb_env("BB_VERTEX_LAYOUT_MEMO");
        if (value == nullptr || value[0] == '\0') {
            return Mode::On;
        }
        if (std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0) {
            return Mode::Off;
        }
        if (std::strcmp(value, "verify") == 0) {
            return Mode::Verify;
        }
        return Mode::On;
    }();
    return mode;
}

/// A stream's memory range after merging overlapping and touching streams.
struct GuestSpan {
    VAddr begin = 0;
    VAddr end = 0;
};

struct Entry {
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    u64 buffers_hash = 0; ///< XXH3 of the V#s (object motion's stream identity)
    u8 num_ranges = 0;
    u8 num_range_indices = 0; ///< streams with `base_address != 0 && GetSize() > 0`
    std::array<GuestSpan, MaxVertexBufferCount> ranges{};
    std::array<u8, MaxVertexBufferCount> range_index{};
};

struct Key {
    const GraphicsPipeline* pipeline = nullptr;
    u32 step_rate_0 = 0;
    u32 step_rate_1 = 0;
    u8 num_sharps = 0;
    std::array<Gcn::Buffer, MaxVertexBufferCount> sharps{};
};

inline u64 KeyHash(const GraphicsPipeline* pipeline, u32 step_rate_0, u32 step_rate_1,
                   std::span<const Gcn::Buffer> sharps) {
    const u64 seed = (u64(std::uintptr_t(pipeline)) * 0x9E3779B97F4A7C15ull) ^
                     (u64(step_rate_0) << 32 | step_rate_1) ^ (u64(sharps.size()) << 3);
    return XXH3_64bits_withSeed(sharps.data(), sharps.size() * sizeof(Gcn::Buffer), seed);
}

inline bool SameKey(const Key& key, const GraphicsPipeline* pipeline, u32 step_rate_0,
                    u32 step_rate_1, std::span<const Gcn::Buffer> sharps) {
    return key.pipeline == pipeline && key.step_rate_0 == step_rate_0 &&
           key.step_rate_1 == step_rate_1 && key.num_sharps == sharps.size() &&
           std::memcmp(key.sharps.data(), sharps.data(), sharps.size() * sizeof(Gcn::Buffer)) == 0;
}

/// The merged ranges and each stream's index into them, exactly as
/// Rasterizer::ResolveVertexBuffers computes them.
inline void BuildRanges(Entry& out, std::span<const Gcn::Buffer> buffers) {
    std::array<GuestSpan, MaxVertexBufferCount> streams{};
    u32 num_streams = 0;
    for (const auto& buffer : buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            streams[num_streams++] = {buffer.base_address, buffer.base_address + buffer.GetSize()};
        }
    }
    std::sort(streams.begin(), streams.begin() + num_streams,
              [](const GuestSpan& a, const GuestSpan& b) { return a.begin < b.begin; });
    u32 num_ranges = 0;
    for (u32 i = 0; i < num_streams; ++i) {
        if (num_ranges == 0 || out.ranges[num_ranges - 1].end < streams[i].begin) {
            out.ranges[num_ranges++] = streams[i];
        } else {
            out.ranges[num_ranges - 1].end = std::max(out.ranges[num_ranges - 1].end, streams[i].end);
        }
    }
    out.num_ranges = static_cast<u8>(num_ranges);
    u32 num_indices = 0;
    for (const auto& buffer : buffers) {
        if (buffer.base_address == 0 || buffer.GetSize() == 0) {
            continue;
        }
        u32 index = 0;
        while (index < num_ranges &&
               !(buffer.base_address >= out.ranges[index].begin &&
                 buffer.base_address < out.ranges[index].end)) {
            ++index;
        }
        out.range_index[num_indices++] = static_cast<u8>(std::min<u32>(index, num_ranges ? num_ranges - 1 : 0));
    }
    out.num_range_indices = static_cast<u8>(num_indices);
}

inline void BuildEntry(Entry& out, const VertexInputs<vk::VertexInputAttributeDescription2EXT>& attributes,
                       const VertexInputs<vk::VertexInputBindingDescription2EXT>& bindings,
                       std::span<const Gcn::Buffer> buffers) {
    out = {};
    out.attributes = attributes;
    out.bindings = bindings;
    out.buffers_hash =
        buffers.empty() ? 0 : XXH3_64bits(buffers.data(), buffers.size() * sizeof(Gcn::Buffer));
    BuildRanges(out, buffers);
}

/// 256 sets x 2 ways, allocated on the heap; no thread-local state (the guest thread stacks are
/// cut out of the static TLS block).
class Table {
public:
    static constexpr u32 Ways = 2;

    explicit Table(u32 bine_sets = 256)
        : num_sets{bine_sets != 0 ? bine_sets : 1},
          slots{std::make_unique<Slot[]>(std::size_t(num_sets) * Ways)} {}

    const Entry* Find(const GraphicsPipeline* pipeline, u32 step_rate_0, u32 step_rate_1,
                      std::span<const Gcn::Buffer> sharps) const {
        if (sharps.size() > MaxVertexBufferCount) {
            return nullptr;
        }
        const u64 hash = KeyHash(pipeline, step_rate_0, step_rate_1, sharps);
        const Slot* set = &slots[std::size_t(hash & (num_sets - 1)) * Ways];
        for (u32 way = 0; way < Ways; ++way) {
            if (set[way].used && set[way].hash == hash &&
                SameKey(set[way].key, pipeline, step_rate_0, step_rate_1, sharps)) {
                return &set[way].entry;
            }
        }
        return nullptr;
    }

    const Entry& Insert(const GraphicsPipeline* pipeline, u32 step_rate_0, u32 step_rate_1,
                        std::span<const Gcn::Buffer> sharps,
                        const VertexInputs<vk::VertexInputAttributeDescription2EXT>& attributes,
                        const VertexInputs<vk::VertexInputBindingDescription2EXT>& bindings) {
        const u64 hash = KeyHash(pipeline, step_rate_0, step_rate_1, sharps);
        Slot* set = &slots[std::size_t(hash & (num_sets - 1)) * Ways];
        Slot* slot = nullptr;
        for (u32 way = 0; way < Ways; ++way) {
            if (set[way].used && set[way].hash == hash &&
                SameKey(set[way].key, pipeline, step_rate_0, step_rate_1, sharps)) {
                slot = &set[way];
                break;
            }
        }
        if (slot == nullptr) {
            slot = &set[0];
            for (u32 way = 0; way < Ways; ++way) {
                if (!set[way].used || (slot->used && set[way].stamp < slot->stamp)) {
                    slot = &set[way];
                }
            }
        }
        slot->key = {};
        slot->key.pipeline = pipeline;
        slot->key.step_rate_0 = step_rate_0;
        slot->key.step_rate_1 = step_rate_1;
        slot->key.num_sharps = static_cast<u8>(sharps.size());
        std::memcpy(slot->key.sharps.data(), sharps.data(), sharps.size() * sizeof(Gcn::Buffer));
        BuildEntry(slot->entry, attributes, bindings, sharps);
        slot->hash = hash;
        slot->stamp = ++clock;
        slot->used = true;
        return slot->entry;
    }

    /// BB_VERTEX_LAYOUT_MEMO=verify: counts the hits checked against the full layout.
    void NoteVerify(bool bine_ok, const Entry& bine_cached, const Entry& bine_full) {
        ++verify_checked;
        if (bine_ok) {
            return;
        }
        ++verify_bad;
        if (verify_bad <= 8) {
            std::fprintf(stderr,
                         "BB_VERTEX_LAYOUT_MEMO=verify: mismatch (attributes %zu/%zu, bindings "
                         "%zu/%zu, ranges %u/%u, hash %llx/%llx)\n",
                         bine_cached.attributes.size(), bine_full.attributes.size(),
                         bine_cached.bindings.size(), bine_full.bindings.size(),
                         unsigned(bine_cached.num_ranges), unsigned(bine_full.num_ranges),
                         static_cast<unsigned long long>(bine_cached.buffers_hash),
                         static_cast<unsigned long long>(bine_full.buffers_hash));
        }
        if ((verify_checked & 0xFFFF) == 0) {
            PrintVerify();
        }
    }

    void PrintVerify() const {
        std::printf("Vertex layout memo verify: %llu hits checked, %llu mismatches\n",
                    static_cast<unsigned long long>(verify_checked),
                    static_cast<unsigned long long>(verify_bad));
    }

private:
    struct Slot {
        Key key;
        Entry entry;
        u64 hash = 0;
        u64 stamp = 0;
        bool used = false;
    };

    u32 num_sets;
    std::unique_ptr<Slot[]> slots;
    u64 clock = 0;
    u64 verify_checked = 0, verify_bad = 0;
};

} // namespace Vulkan::VertexLayoutMemo
