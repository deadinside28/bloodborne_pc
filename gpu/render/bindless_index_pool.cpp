// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/bindless_index_pool.h"

#include <cassert>

namespace Vulkan::Bindless {

IndexPool::IndexPool(u32 capacity) {
    assert(capacity > 1 && "bindless index pool needs a null slot and room");
    slots_.resize(capacity);
    // Slot 0: the null descriptor, live for the lifetime of the pool.
    slots_[0] = Slot{0, 0, true};
    by_key_.emplace(0, 0);
    live_ = 1;
    free_.reserve(capacity - 1);
    for (u32 index = capacity; index-- > 1;) {
        free_.push_back(index);
    }
}

void IndexPool::Retire(u32 index, u64 key, u64 tick) {
    Slot& slot = slots_[index];
    if (!slot.live || index == 0 || slot.key != key) {
        return;
    }
    by_key_.erase(key);
    slot.live = false;
    slot.retire_tick = tick;
    --live_;
    retired_.emplace_back(tick, index);
}

u32 IndexPool::Acquire(u64 key, bool* created) {
    if (const auto it = by_key_.find(key); it != by_key_.end()) {
        if (created != nullptr) {
            *created = false;
        }
        return it->second;
    }
    if (free_.empty()) {
        return InvalidIndex;
    }
    const u32 index = free_.back();
    free_.pop_back();
    slots_[index] = Slot{key, 0, true};
    by_key_.emplace(key, index);
    ++live_;
    if (created != nullptr) {
        *created = true;
    }
    return index;
}

u32 IndexPool::ReleaseKey(u64 key, u64 tick) {
    const auto it = by_key_.find(key);
    if (it == by_key_.end() || key == 0) {
        return InvalidIndex;
    }
    const u32 index = it->second;
    Retire(index, key, tick);
    return index;
}

void IndexPool::Collect(u64 known_gpu_tick, std::vector<u32>* freed) {
    while (!retired_.empty() && retired_.front().first <= known_gpu_tick) {
        const u32 index = retired_.front().second;
        retired_.pop_front();
        if (slots_[index].live) {
            continue; // handed out again after a retire that did not collect yet
        }
        slots_[index].key = 0;
        slots_[index].retire_tick = 0;
        free_.push_back(index);
        if (freed != nullptr) {
            freed->push_back(index);
        }
    }
}

u32 IndexPool::Find(u64 key) const {
    const auto it = by_key_.find(key);
    return it != by_key_.end() ? it->second : InvalidIndex;
}

} // namespace Vulkan::Bindless
