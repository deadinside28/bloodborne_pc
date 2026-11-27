// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: BB_V2_GPU_FLAT_PREP. The recording CPU writes one compact input record
// per Ready draw; a compute shader turns it into a device-local ReadyGpuDrawRow from the
// pipeline's immutable plan and the Set 2 tables. The compute dispatch must be recorded before
// the pass opens (no compute inside a render pass); a draw recorded into an already open pass
// keeps a host-visible row built the old way, and the compact module reads either row through the
// same BDA.
#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/types.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
class Buffer;
class BufferCache;
}

namespace Vulkan {

class Instance;
class Pipeline;
class Rasterizer;
class Scheduler;

namespace V2Ready {

inline constexpr u32 GpuPrepPlanCapacity = 4096;
inline constexpr u32 GpuPrepInputCapacity = 32768;
inline constexpr u32 GpuPrepDeviceSingleCapacity = 32768;
inline constexpr u32 GpuPrepDeviceMultiCapacity = 8192;
inline constexpr u32 GpuPrepHostSingleCapacity = 32768;
inline constexpr u32 GpuPrepHostMultiCapacity = 8192;

/// One draw's GPU-prep state, carried in the draw context from the gate to the record phase.
struct GpuPrepDraw {
    bool enabled = false; ///< the compact path was prepared for this draw
    bool gpu = false;     ///< the row was dispatched to compute (false: host row)
    bool verify = false;  ///< the CPU reference row is built at the record phase
    bool multistage = false; ///< ReadyGpuMultiDrawRow (BB_V2_READY_GEOM_TESS)
    u32 plan_id = 0;      ///< the pipeline's immutable plan, saved by GpuPrepPrepare
    /// The plan's graphics stage mask (Shader::SwStage bits): the stages whose rows this draw
    /// reads, i.e. the consumers the post-dispatch barrier has to cover.
    u32 stage_mask = 0;
    u32 input = 0;        ///< input ring slot
    u32 row_id = 0;       ///< row id inside the arena
    u64 rows_base = 0;    ///< BDA of the arena the row id indexes
    u32 motion_param = 0; ///< object motion parameter copied into ReadyGpuPrepInput
    /// The table epoch the dispatch that built this row read. The record phase only reuses a
    /// dispatched row while the GPU still holds that epoch: the shader's index halves are only
    /// meaningful against the tables they were resolved from.
    u32 table_epoch = 0;
    /// Verify: the CPU reference row (a host row reserved before the dispatch) and the lookup
    /// state it was built under. The dispatch publishes its BDA into the input record before the
    /// flush, so nothing writes that record after the command buffer may already read it.
    u32 reference_row_id = 0;
    u64 reference_rows_base = 0;
    u64 reference_bda = 0;
    u64 reference_snapshot = 0;
    /// Verify, normal order (Dispatch before Record): the lookup fingerprint seen by the dispatch
    /// and the scheduler tick it was recorded in. Both stay zero when the draw is not verified.
    u64 dispatch_snapshot = 0;
    u64 dispatch_tick = 0;
};

/// Creates the plan/input/row arenas and the compute pipeline. `ready_set_layout` is Set 2 (the
/// compute pipeline shares it); `zero_bda` is the Ready zero page. False disables the feature
/// for the run (the caller must then compile non-compact variants; the flags are read once).
[[nodiscard]] bool GpuPrepInitialize(const Instance& instance, Scheduler& scheduler,
                              vk::DescriptorSetLayout ready_set_layout,
                              vk::DeviceAddress zero_bda);
void GpuPrepShutdown() noexcept;
[[nodiscard]] bool GpuPrepAvailable() noexcept;
/// Whether the plan/table state may be read by a dispatch now: every deleted plan has been
/// retired and no table epoch sync is pending. The draw path refuses to dispatch otherwise; a
/// queued pre-dispatch wave is optional and waits for a later flush.
[[nodiscard]] bool SafeForGpu();
/// BB_GAME_VK_DIRECT: the shared prep compute pipeline and its layout (null while off).
[[nodiscard]] vk::Pipeline GpuPrepComputePipeline() noexcept;
[[nodiscard]] vk::PipelineLayout GpuPrepComputeLayout() noexcept;
/// The BDA of the plan buffer a dispatch's plan id indexes (0 while off).
[[nodiscard]] u64 GpuPrepPlanBufferBda() noexcept;
/// GPU thread only: the pipeline's immutable plan id, built on first use. False when the plan
/// cannot be built (the pipeline's draws then stay on the CPU path).
[[nodiscard]] bool GpuPrepEnsurePlanId(const Pipeline& pipeline, u32& out_plan_id);
/// The verify control buffer, or null while the feature is off. Set 2 binding 4 must name it
/// again whenever the descriptor set is reallocated.
[[nodiscard]] const VideoCore::Buffer* GpuPrepControlBuffer() noexcept;

/// Gate phase: builds (once) the pipeline's plan and reserves one input record. `aux_ud` is the
/// HS/DS/GS user data in ReadyAuxSlot order (ignored by a single-stage plan). False leaves the
/// draw on the CPU path; `out.enabled` is then false.
[[nodiscard]] bool GpuPrepPrepare(Rasterizer& rasterizer, const Pipeline& pipeline,
                           std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                           const std::array<std::array<u32, 16>, 3>& aux_ud, u32 table_epoch,
                           u32 table_masks, u32 page_shift, bool verify, GpuPrepDraw& out);

/// Record phase, before the pass opens: reserves a device-local row, publishes the input and
/// records the compute dispatch with its barriers. False when the row could not be reserved.
[[nodiscard]] bool GpuPrepDispatch(Rasterizer& rasterizer, Scheduler& scheduler, bool multistage,
                            GpuPrepDraw& out);

/// BB_V2_GPU_FLAT_PREP pass batch: a pass recorder prepares every draw of a pass with
/// GpuPrepPrepare while collecting copies here, then calls GpuPrepBatchDispatch once before the
/// pass opens. All rows of the batch then come from compute dispatches issued together (one per
/// run of consecutive input slots, since the input ring may wrap inside a batch, and one per row
/// arena). A single batch may mix single-stage and multi-stage draws: every entry keeps its own
/// row shape and is dispatched against the arena that shape names. The inline recording path does
/// not use this: it dispatches the pass's first draw itself.
struct GpuPrepBatch {
    bool active = false;
    u32 count = 0;
    /// Entries by value: the caller's per-pass storage (a local array, a vector that grows while
    /// the batch is collected) never leaves a dangling pointer behind, and the dispatch fills the
    /// copies the caller reads back.
    std::vector<GpuPrepDraw> draws;
};
void GpuPrepBatchBegin(GpuPrepBatch& batch) noexcept;
/// Appends a copy of `draw`; returns its index in `draws`, or ~0u when the batch is not open or
/// the draw was not prepared (the caller then keeps that draw's host-row fallback).
[[nodiscard]] u32 GpuPrepBatchAdd(GpuPrepBatch& batch, const GpuPrepDraw& draw) noexcept;
/// Dispatches every entry of the longest prefix the row arenas can take now. False (and every
/// queued draw keeps `gpu == false`, i.e. its host-row fallback) when the plan or the tables
/// cannot be used or no row at all could be reserved. A batch is consumed either way; when a row
/// ring fills mid-batch the reserved prefix is still dispatched and only the tail keeps
/// `gpu == false`. No ring tick is written for an entry whose reservation failed.
[[nodiscard]] bool GpuPrepBatchDispatch(GpuPrepBatch& batch, Rasterizer& rasterizer,
                                        Scheduler& scheduler);
void GpuPrepBatchReset(GpuPrepBatch& batch) noexcept;

/// Record phase fallback for a draw inside an open pass: reserves a host-visible row; the caller
/// fills it with HostRowPtr and pushes its base/id. Its BDA is valid for PhysicalStorageBuffer.
[[nodiscard]] bool GpuPrepReserveHostRow(Scheduler& scheduler, bool multistage, u32& row_id,
                                  u64& rows_base);
[[nodiscard]] u8* GpuPrepHostRowPtr(u32 row_id, bool multistage);
void GpuPrepFlushHostRow(u32 row_id, bool multistage);
[[nodiscard]] u64 GpuPrepRowBda(u64 rows_base, u32 row_id, bool multistage) noexcept;

/// Verify: the fingerprint of the lookup state (layer, bindless-mirror generation, epoch/masks)
/// a reference row is resolved under. The dispatch only publishes the verify flag when its own
/// fingerprint is still this one.
[[nodiscard]] u64 GpuPrepLookupSnapshot(VideoCore::BufferCache& buffer_cache, u32 epoch,
                                        u32 masks) noexcept;

/// Test hook for Alloc(): whether the slot at `cursor` may be reused in `current_tick`. False is
/// the intra-tick wrap (commands of the tick being recorded still read that slot); a non-zero
/// `wait_tick` names the previous submission that must finish before the slot is rewritten.
[[nodiscard]] bool GpuPrepRingSlotForUnitTest(u32 cursor, u32 count, const u64* ticks,
                                              u64 current_tick, u32& slot, u64& wait_tick);

/// Test hook for GpuPrepBatchDispatch's reservation loop: the longest prefix of a batch with the
/// given row shapes that two rings (cursor/count/ticks, as Alloc sees them) can take in
/// `current_tick`, with each prefix entry's slot written to `slots`. A refusal at entry i stops
/// the prefix: no slot past it is chosen, the cursors stay where the last success left them and
/// no tick is stamped for the tail. Waits are not modelled (a slot of an older tick is taken).
[[nodiscard]] u32 GpuPrepBatchReserveForUnitTest(std::span<const bool> multistage,
                                                 u32& single_cursor, u32 single_count,
                                                 u64* single_ticks, u32& multi_cursor,
                                                 u32 multi_count, u64* multi_ticks,
                                                 u64 current_tick,
                                                 std::span<u32> slots) noexcept;

/// A deleted T#/S# clears a mirror entry without moving the table epoch; the next published
/// pass restores the guarantee that a GPU lookup cannot miss an entry the CPU reference would
/// have pushed. Until then Ready draws use host rows (and the CPU index walk).
void GpuPrepNoteImageDeleted() noexcept;
/// `seen_deleted` is the deletion counter sampled before the table flush; publishing it after
/// the flush must not hide a deletion that raced the flush window.
[[nodiscard]] u64 GpuPrepDeletedSnapshot() noexcept;
void GpuPrepNoteTablesPublished(u64 seen_deleted) noexcept;

/// Prints the verify control window. Periodic callers print it once; `final` (shutdown, after
/// the GPU finished) always prints the authoritative counters even if a periodic print ran.
void GpuPrepPrintSummary(bool final = false);
/// BB_V2_GPU_FLAT_PREP=verify: reads the host-cached counters once per frame boundary and
/// prints a line when they moved (and at least every 30 s).
void GpuPrepFrameBoundaryReport();

} // namespace V2Ready
} // namespace Vulkan
