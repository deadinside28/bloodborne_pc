// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// BB_V2_READY: which guest bytes the Ready draws still queued on the GPU will read, for the CPU
// fallbacks of ordered command writes (DMA fill/copy, WRITE_DATA, the GPU clock copy). A Ready
// shader reads its SRT roots and raw V# buffers through the GPU page table when it runs, so a CPU
// store made in stream order must not land before those reads. Instead of finishing the GPU on
// every such store, the recording thread logs each Ready draw (tick, pipeline, user data) and the
// writer resolves the logged draws' read ranges lazily, only for draws the GPU has not run yet,
// and waits for the newest tick whose ranges overlap the store.
#pragma once

#include <array>
#include <span>

#include "common/types.h"

namespace Vulkan {
class Pipeline;
class Scheduler;
}

namespace Vulkan::V2ReadyReads {

/// BB_V2_READY_WRITE_WAIT: true (default) waits only for overlapping Ready draws; =0 finishes the
/// GPU before every CPU command write while Ready is active (the coarse rule of eb04e8c).
[[nodiscard]] bool RangesWanted();

/// BB_READY_WAIT_PIPE (on by default, =0 disables): a trap write that finds the draw pipe busy
/// (a draw committed but not recorded yet, so the read table cannot show whether it reads the
/// range) asks for an ordered flush task, waits for it, and looks again, instead of lifting the
/// trap and letting the store land under that draw.
[[nodiscard]] bool PipeWaitWanted();

/// BB_V2_READY_TRAP_TABLES diagnostic: a trap write found the draw pipe busy while it looked for
/// queued reads (`tick_zero`: none at all; otherwise the newest read over the range had already
/// finished, so a later unrecorded draw may still read it); `flushed` says BB_READY_WAIT_PIPE
/// asked for the ordered flush task first.
void NotePipeBusy(bool tick_zero, bool flushed);

/// Recording thread, after a Ready draw's pushes: `tick` is the submission that carries it.
/// `include_vertex_inputs` tracks fetch-shader vertex buffers even when the pipeline is not
/// vertex-pulled (D1 hardware vertex fetch binds guest memory in-place without BufferCache).
void NoteDraw(const Pipeline& pipeline, const std::array<u32, 16>& vs_ud,
              const std::array<u32, 16>& ps_ud, u64 tick, bool include_vertex_inputs = false,
              const std::array<u16, 5>& ce_redirected_mask = {});

/// Writer side (stage B, or stage A with the draw pipe drained): the newest tick of a Ready draw
/// the GPU has not run yet whose reads may overlap [address, address + size); 0 when none. A
/// draw whose ranges cannot be resolved counts as overlapping everything.
[[nodiscard]] u64 NewestOver(Scheduler& scheduler, VAddr address, u64 size);

/// BB_V2_READY_WRITE_WAIT_TEST=<addr>|<size> (diagnostic, 0 when unset): the same lookup over
/// that extra guest range, so a scene whose command writes miss every Ready read can still run
/// the wait branch; `0|0` takes the newest queued Ready draw whatever it reads.
[[nodiscard]] u64 TestTick(Scheduler& scheduler);

/// A CPU store that reached WaitForReadyReadsOf on a pass worker (it must be deferred instead,
/// as the command tasks do): counted, never waited, the worker's segment stays open.
void NoteWorkerStore(VAddr address, u64 size);

/// Statistics for the frame line.
void NoteWait(u64 cycles);
void PrintSummary();

} // namespace Vulkan::V2ReadyReads
