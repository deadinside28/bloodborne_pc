// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bine BB_VB_IB_RANGE_MEMO: what ObtainBuffer returned for a draw's vertex or index range, keyed
// by the guest range itself. A draw binds a handful of streams and one index range per frame
// draw after draw: the same (address, size) resolves to the same Buffer/offset while the range's
// chunk epoch, the residency/layer mapping (BindingGeneration) and the draw pass are unchanged.
// The memo only skips the lookup; the caller still notes the in-place read, the access barrier
// and the bound range, so the sync semantics are those of the full path.
#pragma once

#include <array>
#include <memory>

#include "common/types.h"
#include "memory/chunk_epoch.h"
#include "shim/bb_env.h"

namespace VideoCore {
class Buffer;
}

namespace Vulkan::VbIbMemo {

/// BB_VB_IB_RANGE_MEMO=0: no memo, every range takes ObtainBuffer.
[[nodiscard]] inline bool Enabled() {
    static const bool on = !bb_env_off("BB_VB_IB_RANGE_MEMO");
    return on;
}

/// One resolved range. `chunk_stamp` is BbMem::ChunkEpoch::StampNow of the range before the
/// lookup; `cache_epoch` is BufferCache::BindingGeneration (residency and layer mappings);
/// `pass_gen` is Rasterizer::PassGeneration (layer sources, queued unmaps). A coarse (global)
/// stamp is only reused within the tick and second it was taken, as in the v2 buffer memo. The
/// entry is a hint: the caller rechecks the range's own epoch and that the GPU has not written
/// it since.
struct Entry {
    VAddr begin = 0;
    u64 size = 0;
    const VideoCore::Buffer* buffer = nullptr;
    u64 offset = 0;
    u64 pass_gen = 0;
    u64 cache_epoch = 0;
    u64 chunk_stamp = 0;
    u64 tick = 0;
    u64 second = 0;
    bool valid = false;

    [[nodiscard]] bool Holds(VAddr bine_begin, u64 bine_size, u64 bine_passGen,
                             u64 bine_cacheEpoch, u64 bine_tick, u64 bine_second) const {
        return valid && begin == bine_begin && size == bine_size && pass_gen == bine_passGen &&
               cache_epoch == bine_cacheEpoch &&
               (!(chunk_stamp & BbMem::ChunkEpoch::GlobalFlag) ||
                (tick == bine_tick && second == bine_second)) &&
               BbMem::ChunkEpoch::StampHolds(chunk_stamp, bine_begin, bine_size);
    }
};

/// Fixed 1024-slot direct-mapped table. On the heap: the static TLS block is carved out of the
/// guest thread's stack, so a large thread_local array is not an option (PT_TLS).
inline constexpr u32 Slots = 1024;

struct Table {
    std::array<Entry, Slots> slots{};
};

/// The slot of a range in this thread's table (a collision only replaces the entry).
[[nodiscard]] inline Entry* Slot(VAddr bine_begin, u64 bine_size) {
    static thread_local std::unique_ptr<Table> table;
    if (!table) {
        table = std::make_unique<Table>();
    }
    u64 hash = bine_begin ^ (bine_size * 0x9E3779B97F4A7C15ull);
    hash ^= hash >> 33;
    hash *= 0xFF51AFD7ED558CCDull;
    hash ^= hash >> 33;
    return &table->slots[hash & (Slots - 1)];
}

} // namespace Vulkan::VbIbMemo
