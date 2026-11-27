// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "render/v2_frontend_cache.h"

#include <algorithm>

#include "common/hash.h"
#include "shader/v2/ir/mem.h"
#include "shader/v2/plan/wave32.h"

namespace Vulkan::ShaderV2 {

namespace {

u64 HashCodeFallback(std::span<const u32> code) noexcept {
    u64 h = 0xcbf29ce484222325ull ^ u64(code.size());
    for (const u32 w : code) {
        h ^= u64(w);
        h *= 0x100000001b3ull;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h;
}

size_t EstimateFrontEndBytes(const GcnV2::FrontEnd& fe) noexcept {
    size_t bytes = sizeof(CachedFrontEnd) + sizeof(GcnV2::FrontEnd);
    bytes += fe.code.capacity() * sizeof(u32);
    bytes += fe.ir.values.capacity() * sizeof(GcnV2::Ir::ValueInfo);
    bytes += fe.ir.arg_pool.capacity() * sizeof(u32);
    bytes += fe.ir.mem.capacity() * sizeof(GcnV2::Ir::MemInfo);
    bytes += fe.ir.blocks.capacity() * sizeof(GcnV2::Ir::Block);
    for (const auto& b : fe.ir.blocks) {
        bytes += b.insts.capacity() * sizeof(GcnV2::Ir::Inst);
        bytes += b.phis.capacity() * sizeof(GcnV2::Ir::Phi);
    }
    bytes += fe.cfg.blocks.capacity() * sizeof(GcnV2::Cfg::Block);
    bytes += fe.plan.resources.capacity() * sizeof(GcnV2::Plan::Resource);
    bytes += fe.plan.node_slots.capacity() * sizeof(u32);
    return bytes;
}

std::shared_ptr<const CachedFrontEnd> BuildCachedEntry(u64 code_hash, GcnV2::Spirv::Stage stage,
                                                       u32 subgroup_size,
                                                       std::span<const u32> code) {
    auto entry = std::make_shared<CachedFrontEnd>();
    entry->code_hash = code_hash;
    entry->stage = stage;
    entry->subgroup_size = subgroup_size;
    entry->front = GcnV2::AcquireFrontEnd(code);
    const GcnV2::FrontEnd& fe = *entry->front;
    if (!fe.ok) {
        entry->approx_bytes = EstimateFrontEndBytes(fe);
        return entry;
    }

    entry->has_fetch_shader = fe.has_fetch_shader;
    entry->fetch_sgpr_base = fe.fetch_sgpr_base;
    entry->requires_wave64 = GcnV2::Plan::RequiresWave64(fe.ir, fe.plan, stage);

    // Collect user-data SGPR mask from entry SGPR values (slots 0..15).
    for (const auto& val : fe.ir.values) {
        if (val.kind != GcnV2::Ir::ValueKind::Entry || val.var == GcnV2::Ir::NoVar) {
            continue;
        }
        const auto vr = GcnV2::Ir::VariableOf(val.var);
        if (vr.kind == GcnV2::Ir::VarKind::Sgpr && vr.index < 16u) {
            entry->ud_mask |= 1u << vr.index;
        }
    }
    if (entry->has_fetch_shader && entry->fetch_sgpr_base < 15u) {
        entry->ud_mask |= 3u << entry->fetch_sgpr_base;
    }

    // Collect MRT exports and discard flag.
    for (const auto& mem : fe.ir.mem) {
        if (mem.kind != GcnV2::Ir::MemKind::Export) {
            continue;
        }
        if (mem.exp_target < 8u && mem.exp_en != 0u) {
            entry->mrt_mask |= 1u << mem.exp_target;
        }
        if (stage == GcnV2::Spirv::Stage::Fragment && (mem.flags & GcnV2::Ir::MemFlags::MemVm) != 0) {
            entry->has_discard = true;
        }
    }

    entry->ready_roots_ok = true;
    entry->approx_bytes = EstimateFrontEndBytes(fe);
    return entry;
}

} // namespace

size_t V2FrontEndCache::KeyHash::operator()(const Key& k) const noexcept {
    const u64 h1 = HashCombine(k.code_hash, u64(k.subgroup_size) | (u64(k.stage) << 32));
    return size_t(h1);
}

V2FrontEndCache::V2FrontEndCache(size_t max_entries, size_t max_bytes)
    : max_entries_(std::max<size_t>(max_entries, 1)),
      max_bytes_(std::max<size_t>(max_bytes, 1)) {}

V2FrontEndCache& V2FrontEndCache::Global() {
    static V2FrontEndCache* instance = new V2FrontEndCache();
    return *instance;
}

size_t V2FrontEndCache::ShardIndex(const Key& key) const noexcept {
    return KeyHash{}(key) & (NumShards - 1);
}

void V2FrontEndCache::SetLimits(size_t max_entries, size_t max_bytes) {
    max_entries = std::max<size_t>(max_entries, 1);
    max_bytes = std::max<size_t>(max_bytes, 1);
    max_entries_.store(max_entries, std::memory_order_relaxed);
    max_bytes_.store(max_bytes, std::memory_order_relaxed);

    const size_t per_shard_entries = std::max<size_t>(1, max_entries / NumShards);
    const size_t per_shard_bytes = std::max<size_t>(1, max_bytes / NumShards);
    std::vector<std::shared_ptr<const CachedFrontEnd>> evicted;
    for (auto& shard : shards_) {
        std::scoped_lock lock{shard.mutex};
        EvictShardLocked(shard, per_shard_entries, per_shard_bytes, evicted);
    }
}

void V2FrontEndCache::EvictShardLocked(
    Shard& shard, size_t max_shard_entries, size_t max_shard_bytes,
    std::vector<std::shared_ptr<const CachedFrontEnd>>& evicted_out) {
    while (!shard.lru.empty() &&
           (shard.lru.size() > max_shard_entries ||
            (shard.lru.size() > 1 && shard.bytes > max_shard_bytes))) {
        const auto victim_it = std::prev(shard.lru.end());
        const auto& victim = *victim_it;
        const Key victim_key{victim->code_hash, victim->subgroup_size, u8(victim->stage)};
        shard.index.erase(victim_key);
        shard.bytes = shard.bytes >= victim->approx_bytes ? (shard.bytes - victim->approx_bytes) : 0;
        evicted_out.push_back(std::move(shard.lru.back()));
        shard.lru.pop_back();
        evictions_.fetch_add(1, std::memory_order_relaxed);
    }
}

std::shared_ptr<const CachedFrontEnd> V2FrontEndCache::Find(u64 code_hash,
                                                            GcnV2::Spirv::Stage stage,
                                                            u32 subgroup_size) {
    const Key key{code_hash, subgroup_size, u8(stage)};
    Shard& shard = shards_[ShardIndex(key)];
    std::scoped_lock lock{shard.mutex};
    const auto it = shard.index.find(key);
    if (it == shard.index.end()) {
        return nullptr;
    }
    shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
    hits_.fetch_add(1, std::memory_order_relaxed);
    return *it->second;
}

std::shared_ptr<const CachedFrontEnd> V2FrontEndCache::GetOrBuild(u64 code_hash,
                                                                  GcnV2::Spirv::Stage stage,
                                                                  u32 subgroup_size,
                                                                  std::span<const u32> code) {
    const u64 effective_hash = code_hash != 0 ? code_hash : HashCodeFallback(code);
    const Key key{effective_hash, subgroup_size, u8(stage)};
    Shard& shard = shards_[ShardIndex(key)];

    {
        std::scoped_lock lock{shard.mutex};
        const auto it = shard.index.find(key);
        if (it != shard.index.end()) {
            const auto& existing = *it->second;
            if (existing->front != nullptr && existing->front->code.size() == code.size() &&
                std::equal(code.begin(), code.end(), existing->front->code.begin())) {
                shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
                hits_.fetch_add(1, std::memory_order_relaxed);
                return existing;
            }
        }
    }

    misses_.fetch_add(1, std::memory_order_relaxed);
    auto built = BuildCachedEntry(effective_hash, stage, subgroup_size, code);
    std::vector<std::shared_ptr<const CachedFrontEnd>> evicted;
    const size_t per_shard_entries =
        std::max<size_t>(1, max_entries_.load(std::memory_order_relaxed) / NumShards);
    const size_t per_shard_bytes =
        std::max<size_t>(1, max_bytes_.load(std::memory_order_relaxed) / NumShards);

    {
        std::scoped_lock lock{shard.mutex};
        const auto it = shard.index.find(key);
        if (it != shard.index.end()) {
            const auto& existing = *it->second;
            if (existing->front != nullptr && existing->front->code.size() == code.size() &&
                std::equal(code.begin(), code.end(), existing->front->code.begin())) {
                shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
                return existing;
            }
            shard.bytes =
                shard.bytes >= existing->approx_bytes ? (shard.bytes - existing->approx_bytes) : 0;
            evicted.push_back(std::move(*it->second));
            shard.lru.erase(it->second);
            shard.index.erase(it);
        }
        shard.lru.push_front(built);
        shard.index.emplace(key, shard.lru.begin());
        shard.bytes += built->approx_bytes;
        EvictShardLocked(shard, per_shard_entries, per_shard_bytes, evicted);
    }
    return built;
}

V2FrontEndCacheStats V2FrontEndCache::Stats() const {
    V2FrontEndCacheStats stats;
    stats.hits = hits_.load(std::memory_order_relaxed);
    stats.misses = misses_.load(std::memory_order_relaxed);
    stats.evictions = evictions_.load(std::memory_order_relaxed);
    for (auto& shard : const_cast<std::array<Shard, NumShards>&>(shards_)) {
        std::scoped_lock lock{shard.mutex};
        stats.entries += shard.lru.size();
        stats.total_bytes += shard.bytes;
    }
    return stats;
}

void V2FrontEndCache::Clear() {
    for (auto& shard : shards_) {
        std::scoped_lock lock{shard.mutex};
        shard.index.clear();
        shard.lru.clear();
        shard.bytes = 0;
    }
    hits_.store(0, std::memory_order_relaxed);
    misses_.store(0, std::memory_order_relaxed);
    evictions_.store(0, std::memory_order_relaxed);
}

} // namespace Vulkan::ShaderV2
