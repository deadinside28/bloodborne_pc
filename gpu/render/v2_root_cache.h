// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: BB_V2_STAGEA_TABLES' SRT root snapshots. Stage A copies a v2 root table into the
// constant ring and also keeps the packet's copy of the words for stage B's CPU-side descriptor
// resolution; this cache holds those bytes in ordinary memory so a ring-memo hit fills the packet
// from here instead of walking the guest page tables again. Keyed by the monotonic ring position
// of the copy, which the memo returns: only the bytes of that very copy can be served, so a later
// allocation reusing the same ring offset (another lap, another path) cannot hit a stale slot. A
// collision only costs the old sparse copy.
#pragma once

#include <array>
#include <cstring>
#include <memory>

#include "common/types.h"

namespace Vulkan {

class V2RootCache {
public:
    static constexpr u32 MaxBytes = 4096;
    static constexpr u32 Slots = 256;

    struct View {
        const u8* bytes = nullptr;
        u32 size = 0;
    };

    /// The bytes copied at monotonic ring position `at`, or {} when this slot holds another copy.
    [[nodiscard]] View Find(u64 at, u32 size) const {
        if (!slots_) {
            return {};
        }
        const Slot& slot = (*slots_)[Index(at)];
        if (slot.at != at || slot.size != size) {
            return {};
        }
        return {slot.bytes.data(), size};
    }

    /// Storage for a fresh copy the caller fills itself (a sparse guest read), found by Find
    /// afterwards. Null when `size` does not fit.
    u8* Scratch(u64 at, u32 size) {
        if (size > MaxBytes) {
            return nullptr;
        }
        EnsureSlots();
        Slot& slot = (*slots_)[Index(at)];
        slot.at = at;
        slot.size = size;
        return slot.bytes.data();
    }

    /// Bytes already copied elsewhere (a ring position reused for equal content).
    void Record(u64 at, const u8* bytes, u32 size) {
        if (u8* scratch = Scratch(at, size); scratch != nullptr) {
            std::memcpy(scratch, bytes, size);
        }
    }

private:
    struct Slot {
        u64 at = ~0ull;
        u32 size = 0;
        std::array<u8, MaxBytes> bytes{};
    };
    static u32 Index(u64 at) {
        return u32((at * 0x9E3779B97F4A7C15ull) >> 56);
    }
    void EnsureSlots() {
        if (!slots_) {
            slots_ = std::make_unique<std::array<Slot, Slots>>();
        }
    }
    std::unique_ptr<std::array<Slot, Slots>> slots_;
};

} // namespace Vulkan
