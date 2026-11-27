// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_V2_VSHARP_VERIFY_WATCH — opt-in diagnostic for BB_V2_VSHARP_INPLACE=verify:
// captures the V# bytes and shader metadata at stage-A bind, prints the changed dword/byte offsets
// and queued GPU writes (BbWriteLog) when EOP verify detects a mismatch, and arms a store-only
// hardware watchpoint on the modified bytes so subsequent frames catch the writer in one run.
#pragma once

#include <cstdint>

#include "common/types.h"

namespace Core {
class MemoryManager;
}

namespace Vulkan::VsharpInPlace::Diag {

enum class Mode : std::uint8_t {
    Off = 0,
    All = 1,
    ChunkCrossing = 2,
};

struct BindMeta {
    u64 pgm_hash = 0;
    u32 sw_stage = 0;
    u32 desc_index = 0;
    u32 stride = 0;
    u32 num_records = 0;
    u64 sharp_size = 0;
};

[[nodiscard]] Mode GetMode();
[[nodiscard]] bool Enabled();

/// Captures a stage-A byte snapshot and shader/V# metadata when enabled and the range matches Mode.
/// Returns a non-zero id on capture, or 0 otherwise.
[[nodiscard]] u32 CaptureSnapshot(Core::MemoryManager& memory, VAddr address, u64 bytes, u64 tick,
                                  const BindMeta& meta);

/// Reports exact byte differences against the stage-A snapshot (when still in the ring), dumps
/// queued GPU writes from BbWriteLog, and arms a store-only hardware watchpoint on the changed
/// bytes.
void OnChanged(Core::MemoryManager& memory, VAddr address, u64 bytes, u64 tick, u32 diag_id);

/// Prints diagnostic counters when active and flushes watchpoint samples on forced exit.
void ReportSummary(bool force);

} // namespace Vulkan::VsharpInPlace::Diag
