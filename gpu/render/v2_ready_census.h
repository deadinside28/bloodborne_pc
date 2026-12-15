// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// BB_V2_READY_CENSUS=1: where the draws go that the Ready path does not take. Read-only
// diagnostics: one class per selected pipeline (why it is not Ready), one per CP draw with no
// admitted candidate, and the SRT chunks whose missing write traps reject a draw. Every entry
// point returns immediately when the switch is off; the counters are printed by
// BbGnmReady::Report() in its periodic/final line.
#pragma once

#include <cstdint>
#include <string_view>

#include "render/shader_v2.h"

namespace Vulkan {
class Pipeline;
}

namespace Vulkan::V2ReadyCensus {

bool Enabled();
[[nodiscard]] const char* ReadyRefusalName(ShaderV2::ReadyRefusal reason) noexcept;

/// The program registry behind a guest program address: what the Ready translation and the
/// pipeline gate decided for this stage. Filled once per (program, stage) by ReadyModule.
enum class ProgramStatus : std::uint32_t {
    Unknown = 0,
    Refused,          ///< the Ready module was refused (reason)
    NotAllowed,       ///< the program is outside the v2 allowlist
    Unavailable,      ///< BB_V2_READY cannot run (device/feature)
    KnownBad,         ///< the hard-coded always-refused program
    GateRefused,      ///< module published, but PipelineAllowed refused this draw state
    PublishedImageless,
    PublishedWithImages,
};

void NoteProgram(std::uint64_t pgm_addr, std::uint64_t pgm_hash, std::uint32_t sw_stage,
                 ProgramStatus status, std::string_view reason);

/// One newly built graphics pipeline, with the reason its gate/Ready attempt left it non-Ready.
/// Called at construction only, never per draw.
void NotePipelineBuilt(std::uint32_t v2_stages, ShaderV2::ReadyRefusal refusal,
                       std::uint32_t refusal_stage, std::uint64_t vs_hash, std::uint64_t ps_hash);

/// A Ready pipeline that the draw-time gate (V2Ready::PipelineAllowed) refused for the draw being
/// selected. Thread-local: the next NoteNonReadyDraw counts each class once for that draw.
void NoteGateReject(std::string_view reason);

/// The record-time gate (V2Ready::RecordAllowed) replaced the Ready pipeline with its non-Ready
/// fallback for the draw being recorded. Thread-local, consumed by the same NoteNonReadyDraw.
void NoteRecordFallback(std::string_view reason);

/// A draw whose pipeline is not Ready (the call site is RecordDrawBindings). `cp_admitted` is
/// BbGnmReady::HasAdmittedDraw() for the same draw: no slot vs a gate refusal on an admitted one.
void NoteNonReadyDraw(const Pipeline& pipeline, bool cp_admitted);

/// BB_V2_READY_TRACE_UNADMITTED: the draw-level reason `gate_gnm_unadmitted` and `slots` missing.
void NoteGateGnmSlotRefusal(const Pipeline& pipeline, std::uint8_t refusal);

/// The CP scan could not read either stage header (the draw has no program words).
void NoteNoStageHeader(std::uint64_t vs_addr, std::uint64_t ps_addr);

struct StageLookup {
    std::uint32_t with_images = 0;
    std::uint32_t imageless = 0;
    std::uint64_t pgm_hash = 0;
};

/// The CP scan found no published Ready variant with images for either stage.
void NoteNoCandidate(std::uint64_t vs_addr, std::uint64_t ps_addr, const StageLookup& vs,
                     const StageLookup& ps);

struct UntrappedEntry {
    std::uint64_t table_addr = 0; ///< the exact SRT word the draw reads
    std::uint64_t chunk_addr = 0; ///< the 64 KiB chunk of that word that is not fully trapped
    std::uint64_t pgm_hash = 0;
    std::uint32_t pgm_addr = 0;
    std::uint32_t sw_stage = 0;
    std::uint32_t ud_source = 0; ///< the UD dword pair that holds the table pointer
    bool from_lib = false;       ///< that UD word was written by an intercepted libGnm call
    bool in_buffer = false;      ///< the table lies inside the scanned command buffer
};

/// The SRT words whose 64 KiB chunks are not all write-trapped, for one rejected draw.
void NoteUntrapped(const UntrappedEntry* entries, std::uint32_t count);

void Report();

} // namespace Vulkan::V2ReadyCensus
