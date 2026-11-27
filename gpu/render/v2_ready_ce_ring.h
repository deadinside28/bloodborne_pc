// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// BB_V2_READY_CE_RING: versioned host-visible snapshot ring for Constant Engine dumps
// (DumpConstRam) so Ready/D1 constant-only roots read immutable snapshots via BDA without
// waiting for in-flight GPU draws.
#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class Instance;
class Scheduler;

namespace V2ReadyCeRing {

struct CeLiveEntry {
    VAddr guest_va = 0;
    u32 bytes = 0;
    u32 seg = 0;
    u64 snapshot_bda = 0;
};

/// CPU-only table of active CE dump snapshots on the command processor thread (`bb:GpuComm`).
/// Separated from Vulkan buffers so unit tests can exercise range/segment logic directly.
class CeLiveMap {
public:
    static constexpr u32 kSegments = 16;

    void Clear() noexcept;
    void InvalidateRange(VAddr addr, u64 bytes) noexcept;
    void InvalidateSegment(u32 seg) noexcept;
    void Insert(VAddr guest_va, u32 bytes, u32 seg, u64 snapshot_bda) noexcept;
    [[nodiscard]] u64 Lookup(VAddr root_va, u32 root_bytes, u64 touch_tick) noexcept;
    void TouchActiveSegments(u64 touch_tick) noexcept;

    [[nodiscard]] u64 SegmentTick(u32 seg) const noexcept {
        return seg < kSegments ? segment_tick_[seg] : 0;
    }
    void SetSegmentTick(u32 seg, u64 tick) noexcept {
        if (seg < kSegments) {
            segment_tick_[seg] = tick;
        }
    }
    [[nodiscard]] std::size_t Size() const noexcept {
        return entries_.size();
    }

private:
    std::vector<CeLiveEntry> entries_;
    std::array<u64, kSegments> segment_tick_{};
};

struct OverrideEntry {
    u8 stage = 0;
    u8 root = 0;
    u64 bda = 0;
};

void Initialize(const Instance& instance, Scheduler& scheduler, bool use_draw_pipe);
void Shutdown() noexcept;

[[nodiscard]] bool Enabled() noexcept;

/// CP thread (`DumpConstRam`): snapshots `[addr, addr + bytes)` into `CeSnapshotRing` and records
/// it in `live_ce_map` (after `NoteReadyCeDump` / `WaitForPendingReads`).
void RecordDump(VAddr addr, const void* src, u32 bytes);

/// CP thread (non-CE writes): invalidates any live CE snapshot overlapping `[addr, addr + bytes)`.
void InvalidateRange(VAddr addr, u64 bytes) noexcept;

/// Clears all live CE snapshots (e.g., on page-table unmap).
void Clear() noexcept;

/// Looks up a constant-only root `[root_va, root_va + root_bytes)` in `live_ce_map` and raises the
/// owning segment's retire tick to `touch_tick`. Returns `0` on miss.
[[nodiscard]] u64 Lookup(VAddr root_va, u32 root_bytes, u64 touch_tick) noexcept;

/// Raises the retire tick of all segments currently referenced in `live_ce_map`.
void TouchActiveSegments(u64 touch_tick) noexcept;

/// Allocates and flushes a `ReadyGpuPrepCeOverrides` record in `CeOverrideRing`, returning its BDA
/// (or `0` if empty or unavailable).
[[nodiscard]] u64 AllocOverrides(std::span<const OverrideEntry> entries, u64 touch_tick);

void ReportStats() noexcept;
void NoteRecorderCeDraw() noexcept;
void NotePrepWrite() noexcept;
void NotePrepDispatch() noexcept;

} // namespace V2ReadyCeRing

} // namespace Vulkan
