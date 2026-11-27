// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include "common/types.h"
#include "bbport_sections.h"

#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

namespace Vulkan::V2Ready {
/// The three CPU parts of a Ready draw: stage A (Rasterizer::Draw), the packing of its packet
/// (PostDrawOn, stage A or the post thread), and stage B (Rasterizer::DrawRecord).
enum CpuPart { CpuA, CpuPost, CpuB, CpuCount };

/// Phases inside those parts, contiguous per part (see PhaseBegin/PhaseEnd).
enum CpuPhase : u32 {
    // A: everything before the draw is handed over.
    PhA_Slots,       ///< BbGameAsync/BbGnmReady ScopedDraw lookups
    PhA_Pipeline,    ///< PipelineCache::GetGraphicsPipeline (selection, gate, prepared check)
    // Post: the packet build in PostDrawOn.
    PhPost_State,    ///< jitter, display pass, dynamic-state epoch, dirty blocks
    PhPost_Rings,    ///< per-stage constant ring and v2 SRT root collection
    PhPost_Packet,   ///< Begin and the memcpy of the packet, blocks, stages, V#s
    PhPost_Tail,     ///< NoteRegsSent, Commit, per-window stats
    // B: the blocks of DrawRecord.
    PhB_Flush,       ///< FlushForIdleGpu, NewPacket, Poll, PopPendingOperations
    PhB_Frame,       ///< display pass and frame boundary, upscaler, prompts, skips
    PhB_Prepare,     ///< PrepareRenderState and the empty-draw check
    PhB_Gate,        ///< V2Ready PreparePass/RecordAllowed and the NonReady fallback
    PhB_Bind,        ///< BindResources (descriptors, textures, constant ring)
    PhB_Begin,       ///< BeginRendering, CutPendingPassBefore, the debug/TAA checks before them
    PhB_Vertex,      ///< vertex/index resolve and emit, vertex-pull input
    PhB_Dynamic,     ///< barriers, ScaleToTarget, motion, BeginDraw (dynamic state, push data)
    PhB_Census,      ///< DrawCensus and the v2 series census
    PhB_Draw,        ///< the vkCmdDraw (or the multi-draw merge) and its record call
    PhB_Post,        ///< VBAO, frame capture, BB_DRAW_WATCH after the draw
    PhB_Kick,        ///< ResetBindings and KickRecording
    // Inside PhB_Dynamic (BeginDraw): shown as its own line, not part of B's flat sum.
    PhB_DynPrepare,  ///< V2Ready::PreparePass at the pass start
    PhB_DynState,    ///< dynamic state update (viewports, scissors, pipeline bind)
    PhB_DynPass,     ///< scheduler.BeginRendering of the pass
    PhB_DynPush,     ///< RecordDrawBindings: V2Ready push data and descriptor writes
    // Inside PhB_Vertex (BB_V2_READY_B_COUNTERS): the parts a pulled draw still runs.
    PhB_VertexIndex, ///< ResolveIndexBuffer of an indexed pulled draw
    PhB_VertexInput, ///< V2VertexPull::EnsureVertexInput (once per command buffer)
    PhB_VertexEmit,  ///< EmitIndexBuffer
    // Inside PhA_Pipeline (GetGraphicsPipeline): its own line, not part of A's flat sum.
    PhA_Select,      ///< GetGraphicsPipelineImpl: the key and the pipeline lookup
    PhA_Fallback,    ///< EnsureNonReadyFallback: building the draw's non-Ready pipeline
    PhCount,
};

inline constexpr u32 PhaseBegin[CpuCount] = {PhA_Slots, PhPost_State, PhB_Flush};
inline constexpr u32 PhaseEnd[CpuCount] = {PhA_Pipeline + 1, PhPost_Tail + 1, PhB_Kick + 1};

inline constexpr const char* CpuPartNames[CpuCount] = {"A", "post", "B"};
inline constexpr const char* CpuPhaseNames[PhCount] = {
    "slots",   "pipeline",
    "state",   "rings",   "packet",  "tail",
    "flush",   "frame",   "prepare", "gate",  "bind",    "begin",  "vertex",
    "dynamic", "census",  "draw",    "post",  "kick",
    "dyn prepare", "dyn state", "dyn pass", "dyn push", "vtx index", "vtx input", "vtx emit",
    "select", "fallback",
};
inline constexpr u32 PhB_DynFirst = PhB_DynPrepare;
inline constexpr u32 PhB_DynEnd = PhB_DynPush + 1;
inline constexpr u32 PhB_VertexSubFirst = PhB_VertexIndex;
inline constexpr u32 PhB_VertexSubEnd = PhB_VertexEmit + 1;
inline constexpr u32 PhA_SubFirst = PhA_Select;
inline constexpr u32 PhA_SubEnd = PhA_Fallback + 1;

/// Raw TSC ticks, published per window by PrintCpuSummary. Only Ready draws of a part are
/// published: a draw that falls back off the Ready path before it is recorded drops its local
/// accumulator instead.
inline std::array<std::atomic<u64>, CpuCount> part_ticks{}, part_samples{}, clock_ticks{},
    clock_samples{};
inline std::array<std::atomic<u64>, PhCount> phase_ticks{}, phase_samples{};
/// Post time spent inside stage A's scope (PostDrawOn ran on the command thread, not on the
/// post thread), so the A phase table can separate it from the rest.
inline std::atomic<u64> post_nested_ticks{0};
/// BB_V2_READY_TSHARP_INDEX with BB_SECTIONS=1: the ticks Rasterizer::RecordReadyBindings spends
/// in FillReadyIndexPush (Resolve + spec match + mirror lookup per image/sampler), per window.
inline std::atomic<u64> index_push_ticks{0}, index_push_samples{0};
/// BB_V2_READY_INDEX_ON_WORKERS with BB_SECTIONS=1: the ticks one Ready draw spends copying the
/// admission worker's index block into its push block (and on the epoch/generation check), per
/// window. The walk's own cost is not in here: the copy replaces FillReadyIndexPush.
inline std::atomic<u64> index_copy_ticks{0}, index_copy_samples{0};

/// The disjoint regions of FillReadyIndexPush, timed when the same switch is on: the SRT resolve,
/// the spec-key match, the host mirror's lookup (its lock and hash) and the telemetry adds. The
/// rdtsc pair itself is inside each region's number, so the parts overstate the work evenly.
enum IndexPart : u32 { IndexResolve, IndexMatch, IndexLookup, IndexStats, IndexPartCount };
inline constexpr const char* IndexPartNames[IndexPartCount] = {"resolve", "match", "lookup",
                                                               "stats"};
inline std::array<std::atomic<u64>, IndexPartCount> index_part_ticks{};
/// Image/sampler descriptors the walk visited (the parts' cost is per entry).
inline std::atomic<u64> index_part_entries{0};
/// BB_V2_READY_INDEX_MEMO: entries answered by this thread's memo, and entries whose remembered
/// index was stale (another mirror write or epoch) and had to ask the mirror again.
inline std::atomic<u64> index_memo_hits{0}, index_memo_stale{0};

/// The parts of FillReadyIndexPush outside the per-descriptor regions: the call's setup (the two
/// index-array fills before the stage loop), the per-stage descriptor walk (which includes the
/// parts above), and the publishing tail after it. "other" is the call's total
/// (index_push_ticks) minus these three: the per-stage prologue the walk does not cover. Every
/// counter is exchange(0)'d on its own, so a call that lands between two of them is in one part
/// and not yet in the other: "other" is a bounded estimate (the subtraction saturates), not an
/// exact residual.
inline std::atomic<u64> index_setup_ticks{0}, index_walk_ticks{0}, index_finish_ticks{0};
/// Plan descriptors the walk looked at per draw, image/sampler and skipped alike.
inline std::atomic<u64> index_scan_entries{0};

/// True with BB_SECTIONS=1: the diagnostic costs nothing otherwise. Call sites also check that
/// the draw uses the Ready path, so an ordinary draw only pays the outer read.
inline bool CpuEnabled() {
    return BbSections::Enabled();
}
inline u64 CpuNow() {
    return __rdtsc();
}
/// Time stamp counter frequency in Hz, calibrated once (~20 ms of the steady clock).
u64 TscHz();

/// The CPU cost of one Ready draw on one thread. Phases are added locally (ticks[]) and the
/// total is published by the destructor; `publish` lets a call site drop a draw that turned out
/// not to be Ready (stage A) or fell back before it was recorded (stage B).
struct DrawPhases {
    struct Phase {
        DrawPhases* owner = nullptr;
        u32 id = 0;
        u64 start = 0;
        Phase(DrawPhases& owner_, u32 id_) : owner{&owner_}, id{id_} {
            if (owner->enabled) {
                start = CpuNow();
            }
        }
        /// A phase of the Ready draw being recorded on this thread, if there is one.
        Phase(DrawPhases* owner_, u32 id_) : owner{owner_}, id{id_} {
            if (owner != nullptr && owner->enabled) {
                start = CpuNow();
            }
        }
        Phase(const Phase&) = delete;
        Phase& operator=(const Phase&) = delete;
        void End() {
            if (start) {
                owner->ticks[id] += CpuNow() - start;
                start = 0;
            }
        }
        ~Phase() {
            End();
        }
    };

    CpuPart part;
    bool enabled;
    bool publish = true;
    bool nested = false; ///< Post inside stage A: its ticks are part of A's total too
    u64 start = 0;
    std::array<u64, PhCount> ticks; ///< zeroed only when enabled: no per-draw memset otherwise

    DrawPhases(CpuPart part_, bool wanted, bool publish_ = true)
        : part{part_}, enabled{wanted && CpuEnabled()}, publish{publish_} {
        if (enabled) {
            ticks.fill(0);
            start = CpuNow();
        }
    }
    DrawPhases(const DrawPhases&) = delete;
    DrawPhases& operator=(const DrawPhases&) = delete;
    void Note(u32 phase, u64 ticks_) {
        if (enabled && ticks_ != 0) {
            ticks[phase] += ticks_;
        }
    }
    ~DrawPhases() {
        if (!enabled) {
            return;
        }
        const u64 total = CpuNow() - start;
        if (!publish) {
            return;
        }
        part_ticks[part].fetch_add(total, std::memory_order_relaxed);
        part_samples[part].fetch_add(1, std::memory_order_relaxed);
        if (nested) {
            post_nested_ticks.fetch_add(total, std::memory_order_relaxed);
        }
        for (u32 phase = PhaseBegin[part]; phase < PhaseEnd[part]; ++phase) {
            if (ticks[phase] != 0) {
                phase_ticks[phase].fetch_add(ticks[phase], std::memory_order_relaxed);
                phase_samples[phase].fetch_add(1, std::memory_order_relaxed);
            }
        }
        // BeginDraw's blocks are inside PhB_Dynamic: published too, printed on their own line.
        if (part == CpuB) {
            for (u32 phase = PhB_DynFirst; phase < PhB_DynEnd; ++phase) {
                if (ticks[phase] != 0) {
                    phase_ticks[phase].fetch_add(ticks[phase], std::memory_order_relaxed);
                    phase_samples[phase].fetch_add(1, std::memory_order_relaxed);
                }
            }
            // The pulled draw's vertex sub-phases sit inside PhB_Vertex, outside the flat B
            // range (the fix for the review's 4.3: they were never published and printed 0 ns).
            for (u32 phase = PhB_VertexSubFirst; phase < PhB_VertexSubEnd; ++phase) {
                if (ticks[phase] != 0) {
                    phase_ticks[phase].fetch_add(ticks[phase], std::memory_order_relaxed);
                    phase_samples[phase].fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // GetGraphicsPipeline's two halves are inside PhA_Pipeline.
        if (part == CpuA) {
            for (u32 phase = PhA_SubFirst; phase < PhA_SubEnd; ++phase) {
                if (ticks[phase] != 0) {
                    phase_ticks[phase].fetch_add(ticks[phase], std::memory_order_relaxed);
                    phase_samples[phase].fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // What a pair of reads costs by itself, printed with the samples it is taken from.
        const u64 first = CpuNow();
        const u64 second = CpuNow();
        clock_ticks[part].fetch_add(second - first, std::memory_order_relaxed);
        clock_samples[part].fetch_add(1, std::memory_order_relaxed);
    }
};

/// The Ready draw being recorded on this thread. Set by DrawRecord so code it calls (BeginDraw,
/// RecordDrawBindings) can time its blocks inside that draw's accumulator.
inline thread_local DrawPhases* active_phases = nullptr;

struct ActivePhases {
    DrawPhases* previous = nullptr;
    explicit ActivePhases(DrawPhases& phases) : previous{active_phases} {
        if (phases.enabled) {
            active_phases = &phases;
        }
    }
    ActivePhases(const ActivePhases&) = delete;
    ActivePhases& operator=(const ActivePhases&) = delete;
    ~ActivePhases() {
        if (active_phases != previous) {
            active_phases = previous;
        }
    }
};
inline DrawPhases* Active() {
    return active_phases;
}

/// ns/Ready draw of each part and phase, with the share of its part and the clock's own cost.
void PrintCpuSummary();
} // namespace Vulkan::V2Ready
