// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_ready_ce_ring.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>

#include "buffers/buffer.h"
#include "render/scheduler.h"
#include "render/v2_ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "vulkan/instance.h"

namespace Vulkan::V2ReadyCeRing {

void CeLiveMap::Clear() noexcept {
    entries_.clear();
}

void CeLiveMap::InvalidateRange(VAddr addr, u64 bytes) noexcept {
    if (bytes == 0 || entries_.empty()) {
        return;
    }
    const u64 end = (bytes > ~u64{0} - addr) ? ~u64{0} : (addr + bytes);
    std::erase_if(entries_, [addr, end](const CeLiveEntry& e) {
        const u64 e_end = e.guest_va + u64(e.bytes);
        return e.guest_va < end && addr < e_end;
    });
}

void CeLiveMap::InvalidateSegment(u32 seg) noexcept {
    if (entries_.empty()) {
        return;
    }
    std::erase_if(entries_, [seg](const CeLiveEntry& e) { return e.seg == seg; });
}

void CeLiveMap::Insert(VAddr guest_va, u32 bytes, u32 seg, u64 snapshot_bda) noexcept {
    if (guest_va == 0 || bytes == 0 || snapshot_bda == 0 || seg >= kSegments) {
        return;
    }
    InvalidateRange(guest_va, bytes);
    entries_.push_back(CeLiveEntry{guest_va, bytes, seg, snapshot_bda});
}

u64 CeLiveMap::Lookup(VAddr root_va, u32 root_bytes, u64 touch_tick) noexcept {
    if (root_va == 0 || root_bytes == 0 || root_bytes > ~VAddr{0} - root_va) {
        return 0;
    }
    const VAddr root_end = root_va + u64(root_bytes);
    for (const CeLiveEntry& e : entries_) {
        const VAddr e_end = e.guest_va + u64(e.bytes);
        if (e.guest_va <= root_va && root_end <= e_end) {
            segment_tick_[e.seg] = std::max(segment_tick_[e.seg], touch_tick);
            return e.snapshot_bda + (root_va - e.guest_va);
        }
    }
    return 0;
}

void CeLiveMap::TouchActiveSegments(u64 touch_tick) noexcept {
    for (const CeLiveEntry& e : entries_) {
        segment_tick_[e.seg] = std::max(segment_tick_[e.seg], touch_tick);
    }
}

namespace {

constexpr u32 kSnapshotSegments = CeLiveMap::kSegments; // 16
constexpr u32 kSnapshotSegBytes = 256u << 10;           // 256 KiB -> 4 MiB total
constexpr u32 kMaxDumpBytes = 16u << 10;                // 16 KiB max per CE dump

constexpr u32 kOverrideSegments = 16;
constexpr u32 kOverrideSlotsPerSeg = 256;
constexpr u32 kOverrideStride = sizeof(Shader::AbiV2::ReadyGpuPrepCeOverrides);
constexpr u32 kOverrideSegBytes = kOverrideSlotsPerSeg * kOverrideStride; // 16 KiB -> 256 KiB total

struct Me {
    Scheduler* scheduler = nullptr;
    bool use_draw_pipe = false;
    std::mutex mutex;

    std::unique_ptr<VideoCore::Buffer> snap_ring;
    u64 snap_base_bda = 0;
    u32 snap_seg = 0;
    u32 snap_seg_offset = 0;
    CeLiveMap live_map;

    std::unique_ptr<VideoCore::Buffer> ov_ring;
    u64 ov_base_bda = 0;
    u32 ov_seg = 0;
    u32 ov_seg_slot = 0;
    std::array<u64, kOverrideSegments> ov_segment_tick{};

    std::atomic<u64> dumps{0};
    std::atomic<u64> redirects{0};
    std::atomic<u64> ring_waits{0};
    std::atomic<u64> ce_draws{0};
    std::atomic<u64> lookups{0};
    std::atomic<u64> prep_writes{0};
    std::atomic<u64> prep_dispatches{0};
};

std::unique_ptr<Me> me;

u32 AlignUp16(u32 v) noexcept {
    return (v + 15u) & ~15u;
}

} // namespace

void Initialize(const Instance& instance, Scheduler& scheduler, bool use_draw_pipe) {
    if (me || !V2Ready::CeRingWanted() || use_draw_pipe || !V2Ready::Available() ||
        !V2Ready::FlatRootsUsable()) {
        return;
    }
    auto created = std::make_unique<Me>();
    created->scheduler = &scheduler;
    created->use_draw_pipe = use_draw_pipe;
    created->snap_ring = std::make_unique<VideoCore::Buffer>(
        instance, 0, u64(kSnapshotSegments) * kSnapshotSegBytes, VideoCore::MemoryType::Stream,
        "v2 ready ce snapshot ring");
    created->ov_ring = std::make_unique<VideoCore::Buffer>(
        instance, 0, u64(kOverrideSegments) * kOverrideSegBytes, VideoCore::MemoryType::Stream,
        "v2 ready ce override ring");
    if (!created->snap_ring->Valid() || !created->ov_ring->Valid()) {
        std::printf("V2 Ready CE ring: disabled (buffer allocation failed)\n");
        return;
    }
    created->snap_base_bda = created->snap_ring->BufferDeviceAddress();
    created->ov_base_bda = created->ov_ring->BufferDeviceAddress();
    if (created->snap_base_bda == 0 || created->ov_base_bda == 0) {
        std::printf("V2 Ready CE ring: disabled (no BDA)\n");
        return;
    }
    me = std::move(created);
}

void Shutdown() noexcept {
    me.reset();
}

bool Enabled() noexcept {
    return me != nullptr && !me->use_draw_pipe && V2Ready::Available() &&
           V2Ready::FlatRootsUsable();
}

void RecordDump(VAddr addr, const void* src, u32 bytes) {
    if (!Enabled() || src == nullptr || bytes == 0) {
        return;
    }
    std::scoped_lock lk{me->mutex};
    if (bytes > kMaxDumpBytes) {
        me->live_map.InvalidateRange(addr, bytes);
        return;
    }
    const u32 aligned = AlignUp16(bytes);
    if (me->snap_seg_offset + aligned > kSnapshotSegBytes) {
        me->snap_seg = (me->snap_seg + 1u) % kSnapshotSegments;
        me->snap_seg_offset = 0;
        const u64 wait_tick = me->live_map.SegmentTick(me->snap_seg);
        if (wait_tick != 0) {
            if (wait_tick >= me->scheduler->CurrentTick()) {
                me->scheduler->Flush();
            }
            if (!me->scheduler->IsFree(wait_tick)) {
                me->ring_waits.fetch_add(1, std::memory_order_relaxed);
                me->scheduler->Wait(wait_tick);
            }
        }
        me->live_map.InvalidateSegment(me->snap_seg);
        me->live_map.SetSegmentTick(me->snap_seg, 0);
    }
    const u64 offset = u64(me->snap_seg) * kSnapshotSegBytes + me->snap_seg_offset;
    std::memcpy(me->snap_ring->mapped_data.data() + offset, src, bytes);
    me->snap_ring->Flush(offset, bytes);
    me->snap_seg_offset += aligned;
    me->live_map.Insert(addr, bytes, me->snap_seg, me->snap_base_bda + offset);
    me->dumps.fetch_add(1, std::memory_order_relaxed);
}

void InvalidateRange(VAddr addr, u64 bytes) noexcept {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lk{me->mutex};
    me->live_map.InvalidateRange(addr, bytes);
}

void Clear() noexcept {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lk{me->mutex};
    me->live_map.Clear();
}

u64 Lookup(VAddr root_va, u32 root_bytes, u64 touch_tick) noexcept {
    if (!Enabled()) {
        return 0;
    }
    me->lookups.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lk{me->mutex};
    const u64 bda = me->live_map.Lookup(root_va, root_bytes, touch_tick);
    if (bda != 0) {
        me->redirects.fetch_add(1, std::memory_order_relaxed);
    }
    return bda;
}

void TouchActiveSegments(u64 touch_tick) noexcept {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lk{me->mutex};
    me->live_map.TouchActiveSegments(touch_tick);
}

u64 AllocOverrides(std::span<const OverrideEntry> entries, u64 touch_tick) {
    if (!Enabled() || entries.empty()) {
        return 0;
    }
    std::scoped_lock lk{me->mutex};
    if (me->ov_seg_slot >= kOverrideSlotsPerSeg) {
        me->ov_seg = (me->ov_seg + 1u) % kOverrideSegments;
        me->ov_seg_slot = 0;
        const u64 wait_tick = me->ov_segment_tick[me->ov_seg];
        if (wait_tick != 0) {
            if (wait_tick >= me->scheduler->CurrentTick()) {
                me->scheduler->Flush();
            }
            if (!me->scheduler->IsFree(wait_tick)) {
                me->ring_waits.fetch_add(1, std::memory_order_relaxed);
                me->scheduler->Wait(wait_tick);
            }
        }
        me->ov_segment_tick[me->ov_seg] = 0;
    }
    Shader::AbiV2::ReadyGpuPrepCeOverrides ov{};
    const u32 count = std::min<u32>(u32(entries.size()), 6u);
    ov.count = count;
    for (u32 k = 0; k < count; ++k) {
        const u8 key = u8(((entries[k].stage & 0xFu) << 4) | (entries[k].root & 0xFu));
        ov.keys[k >> 2] |= u32(key) << ((k & 3u) * 8u);
        ov.bda[k] = entries[k].bda;
    }
    const u64 offset =
        u64(me->ov_seg) * kOverrideSegBytes + u64(me->ov_seg_slot) * kOverrideStride;
    std::memcpy(me->ov_ring->mapped_data.data() + offset, &ov, sizeof(ov));
    me->ov_ring->Flush(offset, sizeof(ov));
    ++me->ov_seg_slot;
    me->ov_segment_tick[me->ov_seg] = std::max(me->ov_segment_tick[me->ov_seg], touch_tick);
    return me->ov_base_bda + offset;
}

void NoteRecorderCeDraw() noexcept {
    if (Enabled()) {
        me->ce_draws.fetch_add(1, std::memory_order_relaxed);
    }
}

void NotePrepWrite() noexcept {
    if (Enabled()) {
        me->prep_writes.fetch_add(1, std::memory_order_relaxed);
    }
}

void NotePrepDispatch() noexcept {
    if (Enabled()) {
        me->prep_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
}

void ReportStats() noexcept {
    if (!Enabled()) {
        return;
    }
    const u64 d = me->dumps.exchange(0, std::memory_order_relaxed);
    const u64 r = me->redirects.exchange(0, std::memory_order_relaxed);
    const u64 w = me->ring_waits.exchange(0, std::memory_order_relaxed);
    const u64 cd = me->ce_draws.exchange(0, std::memory_order_relaxed);
    const u64 lu = me->lookups.exchange(0, std::memory_order_relaxed);
    const u64 pw = me->prep_writes.exchange(0, std::memory_order_relaxed);
    const u64 pd = me->prep_dispatches.exchange(0, std::memory_order_relaxed);
    std::size_t live = 0;
    {
        std::scoped_lock lk{me->mutex};
        live = me->live_map.Size();
    }
    std::printf("V2 ready CE ring: dumps=%llu ce_draws=%llu lookups=%llu redirects=%llu "
                "prep_w=%llu prep_d=%llu ring_waits=%llu live=%zu\n",
                (unsigned long long)d, (unsigned long long)cd, (unsigned long long)lu,
                (unsigned long long)r, (unsigned long long)pw, (unsigned long long)pd,
                (unsigned long long)w, live);
}

} // namespace Vulkan::V2ReadyCeRing
