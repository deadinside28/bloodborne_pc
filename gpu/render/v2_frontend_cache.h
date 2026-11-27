// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "render/shader_v2.h"
#include "shader/v2/pipeline.h"

namespace Vulkan::ShaderV2 {

/// Stage-keyed cached output of the v2 front-end phase (decode, CFG, dominators, structured tree,
/// SSA IR, resource plan, RootSpans, and Wave32 eligibility). Shared between startup precompilation
/// and runtime recompilation so a runtime StageInfo miss skips ~70% of translation cost.
struct CachedFrontEnd {
    u64 code_hash = 0;
    GcnV2::Spirv::Stage stage = GcnV2::Spirv::Stage::Fragment;
    u32 subgroup_size = 0;
    std::shared_ptr<const GcnV2::FrontEnd> front;

    u32 ud_mask = 0;
    u32 mrt_mask = 0;
    bool has_discard = false;
    bool has_fetch_shader = false;
    u32 fetch_sgpr_base = 0;
    bool requires_wave64 = true;

    bool ready_roots_ok = false;
    u16 ready_root_mask = 0;
    std::array<u32, 16> ready_root_bytes{};
    std::string ready_refusal_reason;

    size_t approx_bytes = 0;
};

struct V2FrontEndCacheStats {
    u64 hits = 0;
    u64 misses = 0;
    u64 evictions = 0;
    size_t entries = 0;
    size_t total_bytes = 0;
};

/// Sharded, thread-safe, memory-bounded LRU cache of `CachedFrontEnd` keyed by
/// `(code_hash, stage, subgroup_size)`.
class V2FrontEndCache {
public:
    static constexpr size_t NumShards = 16;
    static constexpr size_t DefaultMaxEntries = 16384;
    static constexpr size_t DefaultMaxBytes = 512ull * 1024ull * 1024ull;

    explicit V2FrontEndCache(size_t max_entries = DefaultMaxEntries,
                             size_t max_bytes = DefaultMaxBytes);

    /// Global process-wide cache shared by ShaderScanner and runtime ShaderV2.
    [[nodiscard]] static V2FrontEndCache& Global();

    /// Updates the total entry and byte limits (divided evenly across shards) and evicts excess.
    void SetLimits(size_t max_entries, size_t max_bytes);

    /// Looks up an existing entry without building one on miss.
    [[nodiscard]] std::shared_ptr<const CachedFrontEnd> Find(u64 code_hash,
                                                             GcnV2::Spirv::Stage stage,
                                                             u32 subgroup_size);

    /// Returns the cached entry for `(code_hash, stage, subgroup_size)` or builds and caches it
    /// from `code`. Safe to call concurrently from all worker threads.
    [[nodiscard]] std::shared_ptr<const CachedFrontEnd> GetOrBuild(u64 code_hash,
                                                                   GcnV2::Spirv::Stage stage,
                                                                   u32 subgroup_size,
                                                                   std::span<const u32> code);

    [[nodiscard]] V2FrontEndCacheStats Stats() const;
    void Clear();

private:
    struct Key {
        u64 code_hash = 0;
        u32 subgroup_size = 0;
        u8 stage = 0;

        bool operator==(const Key&) const noexcept = default;
    };

    struct KeyHash {
        size_t operator()(const Key& k) const noexcept;
    };

    using LruList = std::list<std::shared_ptr<const CachedFrontEnd>>;

    struct Shard {
        std::mutex mutex;
        LruList lru;
        std::unordered_map<Key, LruList::iterator, KeyHash> index;
        size_t bytes = 0;
    };

    [[nodiscard]] size_t ShardIndex(const Key& key) const noexcept;
    void EvictShardLocked(Shard& shard, size_t max_shard_entries, size_t max_shard_bytes,
                          std::vector<std::shared_ptr<const CachedFrontEnd>>& evicted_out);

    std::array<Shard, NumShards> shards_;
    std::atomic<size_t> max_entries_{DefaultMaxEntries};
    std::atomic<size_t> max_bytes_{DefaultMaxBytes};
    std::atomic<u64> hits_{0};
    std::atomic<u64> misses_{0};
    std::atomic<u64> evictions_{0};
};

} // namespace Vulkan::ShaderV2
