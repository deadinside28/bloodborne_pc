// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport renderer, bindless step 1 (BB_V2_BINDLESS=1): the slot allocation of the global set-1
// arrays, without Vulkan so the tests can exercise it. A slot belongs to one view or sampler
// (its key) until the owner goes away; a released slot is retired at the tick of the submission
// that may still name it and reused only once the GPU passed that tick.
#pragma once

#include <deque>
#include <utility>
#include <vector>

#include <tsl/robin_map.h>

#include "common/types.h"

namespace Vulkan::Bindless {

inline constexpr u32 InvalidIndex = 0xFFFFFFFFu;

/// Slot 0 is the null descriptor: a shader index that resolved to nothing still has to name a
/// valid element of the array.
class IndexPool {
public:
    explicit IndexPool(u32 capacity);

    /// The live slot of `key` or a free slot. `created` says the caller must write the
    /// descriptor. InvalidIndex when the array is full.
    [[nodiscard]] u32 Acquire(u64 key, bool* created);
    /// The key is going away: its slot is retired at `tick`. Returns the index (InvalidIndex
    /// when the key is not live) so the caller can clear the descriptor at once: a slot that
    /// names a destroyed view or sampler must not stay in the set even before the GPU passed.
    u32 ReleaseKey(u64 key, u64 tick);
    /// Retired slots whose tick the GPU passed become free; the indices are appended to `freed`
    /// so the caller can clear their descriptors before they are handed out again.
    void Collect(u64 known_gpu_tick, std::vector<u32>* freed = nullptr);

    [[nodiscard]] u32 Capacity() const {
        return u32(slots_.size());
    }
    [[nodiscard]] u32 LiveCount() const {
        return live_;
    }
    [[nodiscard]] bool IsLive(u32 index) const {
        return index < slots_.size() && slots_[index].live;
    }
    [[nodiscard]] u64 RetireTick(u32 index) const {
        return index < slots_.size() ? slots_[index].retire_tick : 0;
    }
    [[nodiscard]] u32 Find(u64 key) const;

private:
    struct Slot {
        u64 key = 0;
        u64 retire_tick = 0;
        bool live = false;
    };

    void Retire(u32 index, u64 key, u64 tick);

    std::vector<Slot> slots_;
    std::deque<std::pair<u64, u32>> retired_; ///< (tick, slot), retirement order
    std::vector<u32> free_;
    tsl::robin_map<u64, u32> by_key_;
    u32 live_ = 0;
};

} // namespace Vulkan::Bindless
