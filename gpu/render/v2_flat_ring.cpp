// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: stage A's flat user-data record of a v2 stage (Rasterizer::CollectV2FlatRecord).

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <vector>

#include <xxhash.h>

#include "render/raster_internal.h"
#include "render/rasterizer.h"
#include "render/v2_flat_stats.h"
#include "render/vk_constant_ring.h"
#include "shader/info.h"
#include "shim/bbport_sections.h"

namespace Vulkan {

namespace {

/// Recent flat user-data records placed into the ring, indexed by content hash so alternating
/// shaders within a pass still reuse earlier ring slices without PCIe writes (and keep identical
/// set-0 offsets across draws). Heap-backed to consume zero static TLS.
struct FlatRingMemo {
    const ConstantRing* ring = nullptr;
    XXH128_hash_t hash{};
    u64 at = 0; ///< monotonic ring position of the copy
    u32 size = 0;
    u32 byte_len = 0;
};

constexpr u32 FlatRingMemoSlots = 1024;

FlatRingMemo& MemoSlot(const XXH128_hash_t& hash) {
    static thread_local std::unique_ptr<std::array<FlatRingMemo, FlatRingMemoSlots>> slots;
    if (!slots) {
        slots = std::make_unique<std::array<FlatRingMemo, FlatRingMemoSlots>>();
    }
    return (*slots)[hash.low64 & (FlatRingMemoSlots - 1)];
}

} // namespace

void Rasterizer::CollectV2FlatRecord(
    const Shader::Info& stage, u64 alignment,
    boost::container::static_vector<RingBinding, MaxRingBindings>& out) {
    if (out.size() >= out.capacity()) {
        return;
    }
    const auto flat = stage.FlatUserData();
    // At least the SGPR word the module may index, zero-filled: a descriptor range of zero bytes
    // is not a valid storage buffer.
    const size_t words = std::max<size_t>(flat.size(), Shader::NUM_USER_DATA_REGS);
    const u32 size = u32(words * sizeof(u32));
    const size_t bytes = flat.size() * sizeof(u32);
    // BB_V2_FLAT_RESOLVER: a resolve worker copies the record from the packet's own words while
    // stage A goes on decoding; stage B waits for it like any other pending binding. No hash or
    // ring copy here (the words are already in ordinary memory next to the binding).
    if (draw_pipe && draw_pipe->ResolverCount() != 0 && BbToggle::V2FlatResolver()) {
        out.push_back({FlatRingIndex, size, RingPending, 0, 0, 0});
        if (V2FlatStats::Enabled()) {
            V2FlatStats::stage_pending.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    const XXH128_hash_t hash = XXH3_128bits(flat.data(), bytes);
    FlatRingMemo& memo = MemoSlot(hash);
    std::optional<u64> offset;
    if (memo.ring == constant_ring.get() && memo.size == size && memo.byte_len == u32(bytes) &&
        XXH128_isEqual(memo.hash, hash)) {
        offset = constant_ring->Reuse(memo.at, size);
        if (offset && V2FlatStats::Enabled()) {
            V2FlatStats::reused.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!offset) {
        offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            memo.ring = nullptr;
            if (V2FlatStats::Enabled()) {
                V2FlatStats::stage_full.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        BB_SECTION(ARingCopy);
        if (BbSections::Enabled()) {
            BbSections::ring_copies.fetch_add(1, std::memory_order_relaxed);
            BbSections::ring_bytes.fetch_add(size, std::memory_order_relaxed);
        }
        u8* dst = constant_ring->Data(*offset);
        if (bytes != 0) {
            std::memcpy(dst, flat.data(), bytes);
        }
        std::memset(dst + bytes, 0, size - bytes);
        constant_ring->Flush(*offset, size);
        memo.ring = constant_ring.get();
        memo.hash = hash;
        memo.at = constant_ring->LastAllocated();
        memo.size = size;
        memo.byte_len = u32(bytes);
        if (V2FlatStats::Enabled()) {
            V2FlatStats::staged.fetch_add(1, std::memory_order_relaxed);
        }
    }
    out.push_back({FlatRingIndex, size, *offset, 0, 0, 0});
}

} // namespace Vulkan
