// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: a striped open-addressing table for the Ready by-value registry. Readers take a stripe's
// shared lock and copy a value; a writer (the fold thread or an admission worker) takes it
// uniquely. The table grows by doubling and never evicts: a live entry is only lost when the
// caller explicitly resets the registry. A failed growth marks the stripe unavailable instead of
// silently dropping an entry.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "common/types.h"

namespace BbResources::ReadyValues {

template <typename Key, typename Value, typename Hash, u32 kStripes = 64>
class StripedValueTable {
public:
    struct Entry {
        Key key{};
        Value value{};
        u8 used = 0;
    };

    struct Stripe {
        mutable std::shared_mutex mutex;
        std::vector<Entry> slots;
        u32 count = 0;
        std::atomic<bool> grow_failed{false};
    };

    /// The value of `key`, if present. A concurrent writer excludes the copy for its duration.
    [[nodiscard]] bool Find(const Key& key, Value& out) const noexcept {
        const size_t h = Hash{}(key);
        const Stripe& stripe = stripes[h & (kStripes - 1u)];
        std::shared_lock lock{stripe.mutex};
        const u32 slot = FindSlot(stripe, key, h);
        if (slot == kNotFound) {
            return false;
        }
        out = stripe.slots[slot].value;
        return true;
    }

    /// Inserts `key` or replaces its value. Returns true when the key was new.
    bool Upsert(const Key& key, const Value& value) noexcept {
        const size_t h = Hash{}(key);
        Stripe& stripe = stripes[h & (kStripes - 1u)];
        std::unique_lock lock{stripe.mutex};
        if (!EnsureCapacity(stripe)) {
            return false;
        }
        const u32 found = FindSlot(stripe, key, h);
        if (found != kNotFound) {
            stripe.slots[found].value = value;
            return false;
        }
        if ((u64(stripe.count) + 1) * 2 > stripe.slots.size()) {
            if (!Grow(stripe)) {
                stripe.grow_failed.store(true, std::memory_order_relaxed);
                return false;
            }
        }
        const u32 slot = InsertSlot(stripe, key, h);
        if (slot == kNotFound) {
            stripe.grow_failed.store(true, std::memory_order_relaxed);
            return false;
        }
        stripe.slots[slot].key = key;
        stripe.slots[slot].value = value;
        stripe.slots[slot].used = 1;
        ++stripe.count;
        total.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    /// Calls `fn(Value&)` on a present entry under the stripe's unique lock.
    template <typename Fn>
    bool Update(const Key& key, Fn&& fn) noexcept {
        const size_t h = Hash{}(key);
        Stripe& stripe = stripes[h & (kStripes - 1u)];
        std::unique_lock lock{stripe.mutex};
        const u32 slot = FindSlot(stripe, key, h);
        if (slot == kNotFound) {
            return false;
        }
        fn(stripe.slots[slot].value);
        return true;
    }

    [[nodiscard]] u32 Size() const noexcept {
        return total.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool GrowFailed() const noexcept {
        for (const Stripe& stripe : stripes) {
            if (stripe.grow_failed.load(std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    void Clear() noexcept {
        for (Stripe& stripe : stripes) {
            std::unique_lock lock{stripe.mutex};
            stripe.slots.clear();
            if (stripe.count != 0) {
                total.fetch_sub(stripe.count, std::memory_order_relaxed);
            }
            stripe.count = 0;
            stripe.grow_failed.store(false, std::memory_order_relaxed);
        }
    }

private:
    static constexpr u32 kNotFound = ~0u;

    static bool EnsureCapacity(Stripe& stripe) {
        if (!stripe.slots.empty()) {
            return true;
        }
        try {
            stripe.slots.resize(64);
        } catch (...) {
            stripe.grow_failed.store(true, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    static bool Grow(Stripe& stripe) noexcept {
        try {
            std::vector<Entry> grown(stripe.slots.size() * 2);
            for (const Entry& entry : stripe.slots) {
                if (!entry.used) {
                    continue;
                }
                const size_t h = Hash{}(entry.key);
                u32 slot = u32(h / kStripes) & u32(grown.size() - 1u);
                while (grown[slot].used) {
                    slot = (slot + 1u) & u32(grown.size() - 1u);
                }
                grown[slot] = entry;
            }
            stripe.slots = std::move(grown);
            return true;
        } catch (...) {
            return false;
        }
    }

    static u32 FindSlot(const Stripe& stripe, const Key& key, size_t h) noexcept {
        if (stripe.slots.empty()) {
            return kNotFound;
        }
        u32 slot = u32(h / kStripes) & u32(stripe.slots.size() - 1u);
        const u32 capacity = u32(stripe.slots.size());
        for (u32 probes = 0; probes < capacity; ++probes) {
            const Entry& entry = stripe.slots[slot];
            if (!entry.used) {
                return kNotFound;
            }
            if (entry.key == key) {
                return slot;
            }
            slot = (slot + 1u) & (capacity - 1u);
        }
        return kNotFound;
    }

    static u32 InsertSlot(Stripe& stripe, const Key& key, size_t h) noexcept {
        u32 slot = u32(h / kStripes) & u32(stripe.slots.size() - 1u);
        const u32 capacity = u32(stripe.slots.size());
        for (u32 probes = 0; probes < capacity; ++probes) {
            if (!stripe.slots[slot].used) {
                return slot;
            }
            if (stripe.slots[slot].key == key) {
                return slot;
            }
            slot = (slot + 1u) & (capacity - 1u);
        }
        return kNotFound;
    }

    mutable std::array<Stripe, kStripes> stripes{};
    std::atomic<u32> total{0};
};

} // namespace BbResources::ReadyValues
