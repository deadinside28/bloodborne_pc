// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/v2_ready_census.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "render/pipeline.h"
#include "shader/info.h"

namespace BbGnmReady {
enum class SlotRefusal : std::uint8_t { None = 0, Count = 1 };
inline const char* SlotRefusalName(SlotRefusal) noexcept {
    return "none";
}
} // namespace BbGnmReady
#include "shim/bb_env.h"
#include "shim/bbport_toggles.h"

extern "C" int runtime_memory_region(std::uintptr_t address, std::uintptr_t* start,
                                     std::uintptr_t* end, int* mapped);
extern "C" int runtime_memory_vma_info(std::uintptr_t address, int* prot, int* type,
                                       std::uintptr_t* end);
extern "C" unsigned runtime_memory_trap_reasons(std::uintptr_t address);

namespace Vulkan::V2ReadyCensus {
namespace {

using ShaderV2::ReadyRefusal;

constexpr u32 kReasonCount = u32(ReadyRefusal::Count);
constexpr u32 kProgramSets = 2048;
constexpr u32 kProgramWays = 4;
constexpr u32 kRegistrySets = 1024;
constexpr u32 kRegistryWays = 4;
constexpr u32 kChunkSets = 1024;
constexpr u32 kChunkWays = 4;
constexpr u32 kRegionSets = 64;

[[nodiscard]] u64 Mix64(u64 a, u64 b) noexcept {
    a ^= b + 0x9E3779B97F4A7C15ull + (a << 6) + (a >> 2);
    return a;
}

[[nodiscard]] u64 ProgramKey(u64 hash, u64 addr, u32 stage, ReadyRefusal reason) noexcept {
    const u64 id = hash != 0 ? Mix64(hash, u64(stage) + 1) : Mix64(addr | 1, u64(stage) + 0x101);
    return Mix64(id, u64(reason) * 0x9E3779B1u + 0x51u);
}

const char* ReasonName(ReadyRefusal reason) noexcept {
    switch (reason) {
    case ReadyRefusal::None: return "none";
    case ReadyRefusal::Unknown: return "unknown";
    case ReadyRefusal::NotV2: return "not_v2";
    case ReadyRefusal::StageMode: return "stage_mode";
    case ReadyRefusal::MissingStage: return "missing_stage";
    case ReadyRefusal::VsState: return "vs_state";
    case ReadyRefusal::FsState: return "fs_state";
    case ReadyRefusal::Motion: return "motion";
    case ReadyRefusal::Indirect: return "indirect";
    case ReadyRefusal::Injection: return "injection";
    case ReadyRefusal::Table: return "table";
    case ReadyRefusal::RowTessellation: return "rect_quad_tess";
    case ReadyRefusal::ReadyUnavailable: return "ready_unavailable";
    case ReadyRefusal::NotAllowed: return "not_allowed";
    case ReadyRefusal::KnownBad: return "known_bad";
    case ReadyRefusal::NoModule: return "no_module";
    case ReadyRefusal::ReadyMode: return "ready_mode";
    case ReadyRefusal::ReadyResource: return "ready_resource";
    case ReadyRefusal::ReadyMemory: return "ready_memory";
    case ReadyRefusal::ReadyDynamic: return "ready_dynamic";
    case ReadyRefusal::ReadySharpSource: return "ready_sharp_source";
    case ReadyRefusal::Invalid: return "invalid";
    case ReadyRefusal::ModuleOther: return "module_other";
    case ReadyRefusal::GateCe: return "gate_ce";
    case ReadyRefusal::GateUnbacked: return "gate_unbacked";
    case ReadyRefusal::GateGnm: return "gate_gnm_unadmitted";
    case ReadyRefusal::GateImages: return "gate_images";
    case ReadyRefusal::GateSceneMipBias: return "gate_scene_mip_bias";
    case ReadyRefusal::GatePending: return "gate_pending";
    case ReadyRefusal::GateRecordUnready: return "gate_record_unready";
    case ReadyRefusal::GateContext: return "gate_context";
    case ReadyRefusal::GateIndex: return "gate_index";
    case ReadyRefusal::PublishedImageless: return "published_imageless";
    case ReadyRefusal::NotAttempted: return "not_attempted";
    default: return "?";
    }
}

ReadyRefusal RefusalFromText(std::string_view text) noexcept {
    if (text.starts_with("ready_mode")) return ReadyRefusal::ReadyMode;
    if (text.starts_with("ready_resource")) return ReadyRefusal::ReadyResource;
    if (text.starts_with("ready_memory")) return ReadyRefusal::ReadyMemory;
    if (text.starts_with("ready_dynamic")) return ReadyRefusal::ReadyDynamic;
    if (text.starts_with("ready_sharp_source")) return ReadyRefusal::ReadySharpSource;
    if (text == "invalid" || text.starts_with("invalid:")) return ReadyRefusal::Invalid;
    return ReadyRefusal::ModuleOther;
}

/// The draw-time refusals (V2Ready::PipelineAllowed / RecordAllowed) as census classes. The
/// strings are the ones those gates pass to their refusal callback.
ReadyRefusal GateReasonFromText(std::string_view text) noexcept {
    if (text == "ready_images_disabled" || text == "bindless_unavailable") {
        return ReadyRefusal::GateImages;
    }
    if (text == "scene_mip_bias") return ReadyRefusal::GateSceneMipBias;
    if (text == "ce_touches") return ReadyRefusal::GateCe;
    if (text == "unbacked") return ReadyRefusal::GateUnbacked;
    if (text == "gnm_unadmitted") return ReadyRefusal::GateGnm;
    if (text == "program_unready") return ReadyRefusal::GateRecordUnready;
    if (text == "ready_unavailable" || text == "context_unavailable") {
        return ReadyRefusal::GateContext;
    }
    if (text == "index_missing") return ReadyRefusal::GateIndex;
    if (text == "epoch" || text == "sequence") return ReadyRefusal::GatePending;
    return ReadyRefusal::GateContext;
}

/// Set by V2Ready::PipelineAllowed and the record-phase fallback on the draw thread; consumed by
/// NoteNonReadyDraw for the same draw.
thread_local u64 tls_gate_mask = 0;
thread_local ReadyRefusal tls_record_fallback = ReadyRefusal::Unknown;

std::atomic<u64> g_draws_total{0};
std::atomic<u64> g_draws_ready{0};
std::atomic<u64> g_draws_by_reason[kReasonCount];
std::atomic<u64> g_draws_slot[kReasonCount];
std::atomic<u64> g_draws_noslot[kReasonCount];
std::atomic<u64> g_draws_gate[kReasonCount]; ///< draw-level gate refusals, once per draw
std::atomic<u64> g_pipelines_by_reason[kReasonCount];
/// The ready_resource sub-class per counted draw (record phase and CP no-candidate).
std::atomic<u64> g_ready_detail_draws[u32(ShaderV2::ReadyResourceDetail::Count)];
std::atomic<u64> g_first_frame{~u64{0}};

std::atomic<u64> g_cp_no_stage{0};
std::atomic<u64> g_cp_no_candidate{0};
std::atomic<u64> g_cp_nocand_by_reason[kReasonCount];

std::mutex g_sets_mutex;
std::unordered_set<u64> g_pairs_by_reason[kReasonCount];
std::unordered_set<u64> g_programs_by_reason[kReasonCount];
std::unordered_set<u64> g_gate_programs[kReasonCount];

struct RegistryEntry {
    std::atomic<u64> addr{0};
    std::atomic<u64> hash{0};
    std::atomic<u32> stage{~0u};
    std::atomic<u32> pub_images{0};
    std::atomic<u32> pub_imageless{0};
    std::atomic<u32> refused{0};
    std::atomic<u32> gate{0};
    std::atomic<u32> status{0};
    std::atomic<u32> reason_class{0};
    std::atomic<u32> reason_detail{0}; ///< ReadyResourceDetail parsed from the refusal string
    char reason[64]{};
};

RegistryEntry g_registry[kRegistrySets * kRegistryWays];
std::mutex g_registry_mutex;
std::atomic<u64> g_registry_dropped{0};

struct ProgramDraw {
    std::atomic<u64> key{0};
    std::atomic<u64> hash{0};
    std::atomic<u64> addr{0};
    std::atomic<u32> stage{0};
    std::atomic<u32> reason{0};
    std::atomic<u64> draws{0};
    std::atomic<u64> no_slot{0};
    std::atomic<u64> with_slot{0};
    /// BB_V2_READY_CENSUS: the ready_resource sub-class of each counted draw (only this reason
    /// fills these; the shares answer which resource property blocks the Ready subset).
    std::atomic<u64> detail_draws[u32(ShaderV2::ReadyResourceDetail::Count)];
    /// BB_V2_READY_TRACE_UNADMITTED: for a gate_gnm_unadmitted draw, why BeginDraw found no slot.
    std::atomic<u32> slot_misses[u32(BbGnmReady::SlotRefusal::Count)];
};

ProgramDraw g_program_draws[kProgramSets * kProgramWays];
std::atomic<u64> g_program_dropped{0};
/// Every gate_gnm_unadmitted draw by slot refusal (the programs' rows sum here).
std::atomic<u32> g_slot_misses[u32(BbGnmReady::SlotRefusal::Count)];

struct ChunkEntry {
    std::atomic<u64> key{0}; ///< chunk address + 1
    std::atomic<u64> count{0};
    std::atomic<u64> table_addr{0};
    std::atomic<u64> region_start{0};
    std::atomic<u64> region_end{0};
    std::atomic<u64> pgm_hash{0};
    std::atomic<u32> trap_reasons{0};
    std::atomic<u32> pages_trapped{0};
    std::atomic<u32> ud_source{0};
    std::atomic<u32> stage{0};
    std::atomic<u32> prot{0};
    std::atomic<u32> mem_type{~0u};
    std::atomic<u32> flags{0}; ///< 1 in_buffer, 2 from_lib
};

ChunkEntry g_chunks[kChunkSets * kChunkWays];
std::atomic<u64> g_chunk_dropped{0};
std::atomic<u64> g_untrap_draws{0};
std::atomic<u64> g_untrap_entries{0};
std::atomic<u64> g_untrap_lib_entries{0};
std::atomic<u64> g_untrap_in_buffer_entries{0};

struct RegionEntry {
    std::atomic<u64> start{0};
    std::atomic<u64> count{0};
};

RegionEntry g_regions[kRegionSets];

void NoteFirstFrame() noexcept {
    u64 expected = ~u64{0};
    g_first_frame.compare_exchange_strong(expected,
        u64(BbStats::frame_number.load(std::memory_order_relaxed)));
}

RegistryEntry* RegistryForInsert(u64 addr, u32 stage) noexcept {
    const u32 first = u32(Mix64(addr >> 4, stage) & (kRegistrySets - 1)) * kRegistryWays;
    for (u32 way = 0; way < kRegistryWays; ++way) {
        RegistryEntry& e = g_registry[first + way];
        if (e.addr.load(std::memory_order_acquire) == addr &&
            e.stage.load(std::memory_order_relaxed) == stage) {
            return &e;
        }
    }
    for (u32 way = 0; way < kRegistryWays; ++way) {
        RegistryEntry& e = g_registry[first + way];
        if (e.addr.load(std::memory_order_relaxed) == 0) {
            return &e;
        }
    }
    return nullptr;
}

const RegistryEntry* RegistryFind(u64 addr, u32 stage) noexcept {
    if (addr == 0) {
        return nullptr;
    }
    const u32 first = u32(Mix64(addr >> 4, stage) & (kRegistrySets - 1)) * kRegistryWays;
    for (u32 way = 0; way < kRegistryWays; ++way) {
        const RegistryEntry& e = g_registry[first + way];
        if (e.addr.load(std::memory_order_acquire) == addr &&
            e.stage.load(std::memory_order_relaxed) == stage) {
            return &e;
        }
    }
    return nullptr;
}

void CountProgramDraw(u64 hash, u64 addr, u32 stage, ReadyRefusal reason, bool no_slot,
                      u32 detail = 0, BbGnmReady::SlotRefusal slot = BbGnmReady::SlotRefusal::None,
                      bool count_draw = true) noexcept {
    const u64 key = ProgramKey(hash, addr, stage, reason);
    const u32 first = u32(Mix64(key, 0x50524F47u) & (kProgramSets - 1)) * kProgramWays;
    const auto count = [&](ProgramDraw& p) {
        if (count_draw) {
            p.draws.fetch_add(1, std::memory_order_relaxed);
            (no_slot ? p.no_slot : p.with_slot).fetch_add(1, std::memory_order_relaxed);
            p.reason.store(u32(reason), std::memory_order_relaxed);
            if (reason == ReadyRefusal::ReadyResource &&
                detail < u32(ShaderV2::ReadyResourceDetail::Count)) {
                p.detail_draws[detail].fetch_add(1, std::memory_order_relaxed);
                g_ready_detail_draws[detail].fetch_add(1, std::memory_order_relaxed);
            }
        }
        // A slot miss names why the draw had no admitted slot; None is either the stage mismatch
        // (the draw took a slot, the pipeline's stage state did not match one in it) or a plain
        // pipeline cached with GateGnm before this draw's admission (the cached-pipeline hole the
        // ready-path trace above names separately).
        if (reason == ReadyRefusal::GateGnm && slot < BbGnmReady::SlotRefusal::Count &&
            (count_draw ? slot != BbGnmReady::SlotRefusal::None : true)) {
            p.slot_misses[u32(slot)].fetch_add(1, std::memory_order_relaxed);
            g_slot_misses[u32(slot)].fetch_add(1, std::memory_order_relaxed);
        }
    };
    for (u32 way = 0; way < kProgramWays; ++way) {
        ProgramDraw& p = g_program_draws[first + way];
        u64 seen = p.key.load(std::memory_order_acquire);
        if (seen == key) {
            count(p);
            return;
        }
        if (seen == 0) {
            u64 expected = 0;
            if (!p.key.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) {
                if (expected == key) {
                    count(p);
                    return;
                }
                continue;
            }
            p.hash.store(hash, std::memory_order_relaxed);
            p.addr.store(addr, std::memory_order_relaxed);
            p.stage.store(stage, std::memory_order_relaxed);
            count(p);
            return;
        }
    }
    g_program_dropped.fetch_add(1, std::memory_order_relaxed);
}

ReadyRefusal StageMissReason(const StageLookup& lookup, bool* available) noexcept {
    *available = false;
    if (lookup.with_images != 0) {
        *available = true;
        return ReadyRefusal::None;
    }
    if (lookup.imageless != 0) {
        return ReadyRefusal::PublishedImageless;
    }
    // The address registry is the exact record for a program; this is the fallback when its
    // hash has no entry (never attempted, or the pipeline cache preloaded the program).
    return ReadyRefusal::NotAttempted;
}

void AddRegion(u64 start, u64 count) noexcept {
    const u32 first = u32(Mix64(start >> 16, 0x52454749u) & (kRegionSets - 1));
    for (u32 way = 0; way < 4; ++way) {
        RegionEntry& r = g_regions[(first + way) & (kRegionSets - 1)];
        u64 seen = r.start.load(std::memory_order_acquire);
        if (seen == start) {
            r.count.fetch_add(count, std::memory_order_relaxed);
            return;
        }
        if (seen == 0) {
            u64 expected = 0;
            if (r.start.compare_exchange_strong(expected, start, std::memory_order_acq_rel)) {
                r.count.fetch_add(count, std::memory_order_relaxed);
                return;
            }
            if (expected == start) {
                r.count.fetch_add(count, std::memory_order_relaxed);
                return;
            }
        }
    }
}

} // namespace

bool Enabled() {
    static const bool enabled = bb_env_on("BB_V2_READY_CENSUS");
    return enabled;
}

const char* ReadyRefusalName(ShaderV2::ReadyRefusal reason) noexcept {
    return ReasonName(reason);
}

void NoteProgram(u64 pgm_addr, u64 pgm_hash, u32 sw_stage, ProgramStatus status,
                 std::string_view reason) {
    if (!Enabled() || pgm_addr == 0) {
        return;
    }
    NoteFirstFrame();
    std::scoped_lock lock{g_registry_mutex};
    RegistryEntry* const e = RegistryForInsert(pgm_addr, sw_stage);
    if (e == nullptr) {
        g_registry_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (e->addr.load(std::memory_order_relaxed) != pgm_addr ||
        e->stage.load(std::memory_order_relaxed) != sw_stage) {
        e->hash.store(0, std::memory_order_relaxed);
        e->pub_images.store(0, std::memory_order_relaxed);
        e->pub_imageless.store(0, std::memory_order_relaxed);
        e->refused.store(0, std::memory_order_relaxed);
        e->gate.store(0, std::memory_order_relaxed);
        e->reason[0] = '\0';
        e->stage.store(sw_stage, std::memory_order_relaxed);
        e->addr.store(pgm_addr, std::memory_order_release);
    }
    e->hash.store(pgm_hash, std::memory_order_relaxed);
    e->status.store(u32(status), std::memory_order_relaxed);
    switch (status) {
    case ProgramStatus::PublishedWithImages:
        e->pub_images.fetch_add(1, std::memory_order_relaxed);
        break;
    case ProgramStatus::PublishedImageless:
        e->pub_imageless.fetch_add(1, std::memory_order_relaxed);
        break;
    case ProgramStatus::Refused:
        e->refused.fetch_add(1, std::memory_order_relaxed);
        e->reason_class.store(u32(RefusalFromText(reason)), std::memory_order_relaxed);
        e->reason_detail.store(u32(ShaderV2::ReadyResourceDetailOf(reason)),
                               std::memory_order_relaxed);
        break;
    case ProgramStatus::GateRefused:
        e->gate.fetch_add(1, std::memory_order_relaxed);
        e->reason_class.store(u32(RefusalFromText(reason)), std::memory_order_relaxed);
        e->reason_detail.store(u32(ShaderV2::ReadyResourceDetailOf(reason)),
                               std::memory_order_relaxed);
        break;
    case ProgramStatus::NotAllowed:
        e->reason_class.store(u32(ReadyRefusal::NotAllowed), std::memory_order_relaxed);
        break;
    case ProgramStatus::Unavailable:
        e->reason_class.store(u32(ReadyRefusal::ReadyUnavailable), std::memory_order_relaxed);
        break;
    case ProgramStatus::KnownBad:
        e->reason_class.store(u32(ReadyRefusal::KnownBad), std::memory_order_relaxed);
        break;
    default:
        break;
    }
    if (!reason.empty()) {
        const std::size_t n = std::min(reason.size(), sizeof(e->reason) - 1);
        std::memcpy(e->reason, reason.data(), n);
        e->reason[n] = '\0';
    }
}

void NotePipelineBuilt(u32 v2_stages, ReadyRefusal refusal, u32 refusal_stage, u64 vs_hash,
                       u64 ps_hash) {
    if (!Enabled()) {
        return;
    }
    (void)refusal_stage;
    NoteFirstFrame();
    const u32 r = u32(refusal);
    if (r >= kReasonCount) {
        return;
    }
    if (refusal != ReadyRefusal::None) {
        g_pipelines_by_reason[r].fetch_add(1, std::memory_order_relaxed);
    }
    std::scoped_lock lock{g_sets_mutex};
    if (g_pairs_by_reason[r].size() < 65536) {
        g_pairs_by_reason[r].insert(Mix64(vs_hash, ps_hash));
    }
    if (g_programs_by_reason[r].size() < 65536) {
        if (vs_hash != 0) g_programs_by_reason[r].insert(Mix64(vs_hash, 0x5653u));
        if (ps_hash != 0) g_programs_by_reason[r].insert(Mix64(ps_hash, 0x5053u));
    }
    (void)v2_stages;
}

void NoteGateReject(std::string_view reason) {
    if (!Enabled()) {
        return;
    }
    tls_gate_mask |= u64{1} << u32(GateReasonFromText(reason));
}

void NoteRecordFallback(std::string_view reason) {
    if (!Enabled()) {
        return;
    }
    tls_record_fallback = GateReasonFromText(reason);
}

void NoteNonReadyDraw(const Pipeline& pipeline, bool cp_admitted) {
    if (!Enabled()) {
        return;
    }
    NoteFirstFrame();
    ReadyRefusal reason = pipeline.ReadyRefusal();
    if (pipeline.UsesReady()) {
        g_draws_ready.fetch_add(1, std::memory_order_relaxed);
        tls_gate_mask = 0;
        tls_record_fallback = ReadyRefusal::Unknown;
        return;
    }
    if (reason == ReadyRefusal::None || reason >= ReadyRefusal::Count) {
        reason = pipeline.V2Stages() != 0 ? ReadyRefusal::Unknown : ReadyRefusal::NotV2;
    }
    g_draws_total.fetch_add(1, std::memory_order_relaxed);
    g_draws_by_reason[u32(reason)].fetch_add(1, std::memory_order_relaxed);
    (cp_admitted ? g_draws_slot : g_draws_noslot)[u32(reason)]
        .fetch_add(1, std::memory_order_relaxed);

    const u32 stage_idx = pipeline.ReadyRefusalStage();
    const auto stages = pipeline.GetStages();
    const Shader::Info* info = nullptr;
    if (stage_idx < stages.size() && stages[stage_idx] != nullptr) {
        info = stages[stage_idx];
    } else if (!stages.empty()) {
        for (const Shader::Info* candidate : stages) {
            if (candidate != nullptr) {
                info = candidate;
                break;
            }
        }
    }
    if (info != nullptr) {
        CountProgramDraw(info->pgm_hash, info->pgm_base, u32(info->sw_stage), reason, !cp_admitted,
                         reason == ReadyRefusal::ReadyResource
                             ? u32(pipeline.ReadyRefusalDetail())
                             : 0u);
    }

    // The gates are per draw, not per pipeline: a Ready pipeline can exist and still be refused
    // for this draw's resources. Count each class once for this draw, and attribute the draw to
    // the record-phase fallback when that is what happened.
    u64 gates = tls_gate_mask;
    tls_gate_mask = 0;
    if (tls_record_fallback != ReadyRefusal::Unknown) {
        gates |= u64{1} << u32(tls_record_fallback);
        tls_record_fallback = ReadyRefusal::Unknown;
    }
    if (gates == 0) {
        return;
    }
    std::scoped_lock lock{g_sets_mutex};
    for (u32 i = 0; i < kReasonCount; ++i) {
        if ((gates & (u64{1} << i)) == 0) {
            continue;
        }
        g_draws_gate[i].fetch_add(1, std::memory_order_relaxed);
        if (info != nullptr && g_gate_programs[i].size() < 4096) {
            g_gate_programs[i].insert(Mix64(info->pgm_hash != 0 ? info->pgm_hash : info->pgm_base,
                                             u64(info->sw_stage) + 0x9E37u));
        }
    }
}

void NoteGateGnmSlotRefusal(const Pipeline& pipeline, std::uint8_t refusal_raw) {
    const auto refusal = static_cast<BbGnmReady::SlotRefusal>(refusal_raw);
    if (!Enabled()) {
        return;
    }
    const u32 stage_idx = pipeline.ReadyRefusalStage();
    const auto stages = pipeline.GetStages();
    const Shader::Info* info = nullptr;
    if (stage_idx < stages.size() && stages[stage_idx] != nullptr) {
        info = stages[stage_idx];
    } else if (!stages.empty()) {
        for (const Shader::Info* candidate : stages) {
            if (candidate != nullptr) {
                info = candidate;
                break;
            }
        }
    }
    if (info == nullptr) {
        return;
    }
    // count_draw=false: NoteNonReadyDraw owns the per-program draw counter (it runs on the draw
    // pipe's post thread with the same program); this call only carries the stage-A refusal.
    CountProgramDraw(info->pgm_hash, info->pgm_base, u32(info->sw_stage),
                     ReadyRefusal::GateGnm, true, 0u, refusal, false);
}

void NoteNoStageHeader(u64 vs_addr, u64 ps_addr) {
    if (!Enabled()) {
        return;
    }
    NoteFirstFrame();
    g_cp_no_stage.fetch_add(1, std::memory_order_relaxed);
    (void)vs_addr;
    (void)ps_addr;
}

void NoteNoCandidate(u64 vs_addr, u64 ps_addr, const StageLookup& vs, const StageLookup& ps) {
    if (!Enabled()) {
        return;
    }
    NoteFirstFrame();
    g_cp_no_candidate.fetch_add(1, std::memory_order_relaxed);

    bool vs_available = false;
    bool ps_available = false;
    ReadyRefusal vs_reason = StageMissReason(vs, &vs_available);
    ReadyRefusal ps_reason = StageMissReason(ps, &ps_available);
    // The address lookup is the exact record for the stage: a program may have published one
    // draw state and refused another, and the CP lookup names the guest address.
    const RegistryEntry* const vs_entry = RegistryFind(vs_addr, u32(Shader::SwStage::Vertex));
    const RegistryEntry* const ps_entry = RegistryFind(ps_addr, u32(Shader::SwStage::Fragment));
    const auto refine = [](const RegistryEntry* e, ReadyRefusal& reason) {
        if (e == nullptr) {
            return;
        }
        if (e->pub_images.load(std::memory_order_relaxed) != 0) {
            reason = ReadyRefusal::Unknown; // published, but this draw's lookup saw none
            return;
        }
        if (e->pub_imageless.load(std::memory_order_relaxed) != 0) {
            reason = ReadyRefusal::PublishedImageless;
            return;
        }
        if (e->gate.load(std::memory_order_relaxed) != 0) {
            reason = ReadyRefusal::GateGnm;
            return;
        }
        if (e->refused.load(std::memory_order_relaxed) != 0) {
            reason = ReadyRefusal(e->reason_class.load(std::memory_order_relaxed));
            return;
        }
        const u32 status = e->status.load(std::memory_order_relaxed);
        if (status == u32(ProgramStatus::NotAllowed)) reason = ReadyRefusal::NotAllowed;
        else if (status == u32(ProgramStatus::Unavailable)) reason = ReadyRefusal::ReadyUnavailable;
        else if (status == u32(ProgramStatus::KnownBad)) reason = ReadyRefusal::KnownBad;
    };
    if (!vs_available) refine(vs_entry, vs_reason);
    if (!ps_available) refine(ps_entry, ps_reason);

    // The draw has no image-carrying candidate: name the stage whose record is the more specific
    // refusal (a translator/gate reason beats "never attempted"), so the table says why the
    // Ready path did not produce a variant for the programs this draw runs.
    const auto specificity = [](ReadyRefusal reason) {
        switch (reason) {
        case ReadyRefusal::NotAttempted: return 1;
        case ReadyRefusal::Unknown: return 0;
        default: return 2;
        }
    };
    ReadyRefusal chosen = vs_reason;
    const ReadyRefusal vs_pick = vs_reason;
    const ReadyRefusal ps_pick = ps_reason;
    if (vs_addr == 0) {
        chosen = ps_pick;
    } else if (ps_addr != 0 && specificity(ps_pick) > specificity(vs_pick)) {
        chosen = ps_pick;
    }
    if (chosen >= ReadyRefusal::Count) chosen = ReadyRefusal::Unknown;
    g_cp_nocand_by_reason[u32(chosen)].fetch_add(1, std::memory_order_relaxed);

    const auto hash_of = [](const RegistryEntry* e, const StageLookup& lookup) {
        return e != nullptr ? e->hash.load(std::memory_order_relaxed) : lookup.pgm_hash;
    };
    if (vs_addr != 0) {
        CountProgramDraw(hash_of(vs_entry, vs), vs_addr, u32(Shader::SwStage::Vertex), vs_pick,
                         true, vs_entry != nullptr ? vs_entry->reason_detail.load(
                                                         std::memory_order_relaxed)
                                                   : 0u);
    }
    if (ps_addr != 0) {
        CountProgramDraw(hash_of(ps_entry, ps), ps_addr, u32(Shader::SwStage::Fragment), ps_pick,
                         true, ps_entry != nullptr ? ps_entry->reason_detail.load(
                                                         std::memory_order_relaxed)
                                                   : 0u);
    }
}

void NoteUntrapped(const UntrappedEntry* entries, u32 count) {
    if (!Enabled() || entries == nullptr || count == 0) {
        return;
    }
    NoteFirstFrame();
    g_untrap_draws.fetch_add(1, std::memory_order_relaxed);
    constexpr u32 kChunkPages = 16; // 64 KiB / 4 KiB
    for (u32 i = 0; i < count; ++i) {
        const UntrappedEntry& in = entries[i];
        const u64 chunk_addr = in.chunk_addr != 0 ? in.chunk_addr : (in.table_addr & ~u64{0xFFFF});
        if (in.table_addr == 0 || chunk_addr == 0) {
            continue;
        }
        g_untrap_entries.fetch_add(1, std::memory_order_relaxed);
        g_untrap_lib_entries.fetch_add(in.from_lib ? 1 : 0, std::memory_order_relaxed);
        g_untrap_in_buffer_entries.fetch_add(in.in_buffer ? 1 : 0, std::memory_order_relaxed);
        const u64 chunk = chunk_addr >> 16;
        const u32 first = u32(Mix64(chunk, 0x4348554Eu) & (kChunkSets - 1)) * kChunkWays;
        ChunkEntry* slot = nullptr;
        for (u32 way = 0; way < kChunkWays; ++way) {
            ChunkEntry& c = g_chunks[first + way];
            u64 seen = c.key.load(std::memory_order_acquire);
            if (seen == chunk + 1) {
                slot = &c;
                break;
            }
            if (seen == 0) {
                u64 expected = 0;
                if (c.key.compare_exchange_strong(expected, chunk + 1,
                                                  std::memory_order_acq_rel)) {
                    slot = &c;
                    break;
                }
                if (expected == chunk + 1) {
                    slot = &c;
                    break;
                }
            }
        }
        if (slot == nullptr) {
            g_chunk_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const u64 seen = slot->count.fetch_add(1, std::memory_order_relaxed);
        slot->table_addr.store(in.table_addr, std::memory_order_relaxed);
        slot->pgm_hash.store(in.pgm_hash, std::memory_order_relaxed);
        slot->stage.store(in.sw_stage, std::memory_order_relaxed);
        slot->ud_source.store(in.ud_source, std::memory_order_relaxed);
        u32 flags = in.in_buffer ? 1u : 0u;
        if (in.from_lib) flags |= 2u;
        slot->flags.fetch_or(flags, std::memory_order_relaxed);
        if (seen != 0) {
            // The region and trap map of a chunk do not change per draw; look them up once.
            continue;
        }
        std::uintptr_t start = 0;
        std::uintptr_t end = 0;
        int mapped = 0;
        u64 region_start = 0;
        u64 region_end = 0;
        if (runtime_memory_region(chunk_addr, &start, &end, &mapped) && mapped) {
            region_start = start;
            region_end = end;
        }
        int prot = 0;
        int type = -1;
        std::uintptr_t vma_end = 0;
        if (runtime_memory_vma_info(chunk_addr, &prot, &type, &vma_end)) {
            if (region_end == 0) {
                region_end = vma_end;
            }
            slot->prot.store(u32(prot), std::memory_order_relaxed);
            slot->mem_type.store(u32(type), std::memory_order_relaxed);
        }
        AddRegion(region_start, 1);
        slot->region_start.store(region_start, std::memory_order_relaxed);
        slot->region_end.store(region_end, std::memory_order_relaxed);
        u32 trapped_pages = 0;
        u32 trap_bits = 0;
        for (u32 page = 0; page < kChunkPages; ++page) {
            const u32 reasons =
                runtime_memory_trap_reasons(chunk_addr + u64(page) * 0x1000u);
            if (reasons != 0) {
                ++trapped_pages;
                trap_bits |= reasons;
            }
        }
        slot->pages_trapped.store(trapped_pages, std::memory_order_relaxed);
        slot->trap_reasons.store(trap_bits, std::memory_order_relaxed);
    }
}

void Report() {
    if (!Enabled()) {
        return;
    }
    // The frame stats call this every window; the census is monotonically accumulated, so a few
    // prints per run are enough (and the sort below is not cheap).
    static std::atomic<u64> last_print_ms{0};
    const u64 now_ms = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const u64 last_ms = last_print_ms.load(std::memory_order_relaxed);
    if (last_ms != 0 && now_ms - last_ms < 5000) {
        return;
    }
    last_print_ms.store(now_ms, std::memory_order_relaxed);
    const u64 first = g_first_frame.load(std::memory_order_relaxed);
    const u64 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 frames = first == ~u64{0} || frame < first ? 1 : (frame - first + 1);
    const u64 draws = g_draws_total.load(std::memory_order_relaxed);
    const u64 ready = g_draws_ready.load(std::memory_order_relaxed);
    const u64 no_stage = g_cp_no_stage.load(std::memory_order_relaxed);
    const u64 no_cand = g_cp_no_candidate.load(std::memory_order_relaxed);
    const auto pct = [](u64 n, u64 total) {
        return total == 0 ? 0.0 : 100.0 * double(n) / double(total);
    };

    std::printf("BbGnmReadyCensus: nonready=%llu ready=%llu total=%llu frames=%llu "
                "(%.1f/frame); cp_no_stage=%llu cp_no_candidate=%llu (%.1f/frame)\n",
                (unsigned long long)draws, (unsigned long long)ready,
                (unsigned long long)(draws + ready), (unsigned long long)frames,
                double(draws) / double(frames), (unsigned long long)no_stage,
                (unsigned long long)no_cand, double(no_cand) / double(frames));

    std::array<u32, kReasonCount> order{};
    for (u32 i = 0; i < kReasonCount; ++i) order[i] = i;
    std::ranges::sort(order, [](u32 a, u32 b) {
        return g_draws_by_reason[a].load(std::memory_order_relaxed) >
               g_draws_by_reason[b].load(std::memory_order_relaxed);
    });
    std::printf("BbGnmReadyCensus draw reasons:");
    u32 shown = 0;
    std::size_t program_counts[kReasonCount]{};
    {
        std::scoped_lock lock{g_sets_mutex};
        for (u32 i = 0; i < kReasonCount; ++i) {
            program_counts[i] = g_programs_by_reason[i].size();
        }
    }
    for (u32 i : order) {
        const u64 n = g_draws_by_reason[i].load(std::memory_order_relaxed);
        if (n == 0) break;
        const u64 ns = g_draws_noslot[i].load(std::memory_order_relaxed);
        std::printf(" %s %llu (%.1f%%, noslot %.0f%%, programs %zu);",
                    ReasonName(ReadyRefusal(i)), (unsigned long long)n, pct(n, draws),
                    pct(ns, n), program_counts[i]);
        if (++shown >= 9) break;
    }
    std::printf("\n");

    // BB_V2_READY_CENSUS: what inside `ready_resource` refused the Ready subset, per counted
    // draw. The per-program split below says which hot programs carry each class.
    u64 detail_total = 0;
    for (u32 i = 0; i < u32(ShaderV2::ReadyResourceDetail::Count); ++i) {
        detail_total += g_ready_detail_draws[i].load(std::memory_order_relaxed);
    }
    if (detail_total != 0) {
        std::array<u32, u32(ShaderV2::ReadyResourceDetail::Count)> detail_order{};
        for (u32 i = 0; i < detail_order.size(); ++i) detail_order[i] = i;
        std::ranges::sort(detail_order, [](u32 a, u32 b) {
            return g_ready_detail_draws[a].load(std::memory_order_relaxed) >
                   g_ready_detail_draws[b].load(std::memory_order_relaxed);
        });
        std::printf("BbGnmReadyCensus ready_resource details:");
        u32 shown_details = 0;
        for (u32 i : detail_order) {
            const u64 n = g_ready_detail_draws[i].load(std::memory_order_relaxed);
            if (n == 0) break;
            std::printf(" %s %llu (%.1f%%);",
                        ShaderV2::ReadyResourceDetailName(ShaderV2::ReadyResourceDetail(i)),
                        (unsigned long long)n, pct(n, detail_total));
            if (++shown_details >= 10) break;
        }
        std::printf("\n");
    }

    std::size_t gate_program_counts[kReasonCount]{};
    {
        std::scoped_lock lock{g_sets_mutex};
        for (u32 i = 0; i < kReasonCount; ++i) {
            gate_program_counts[i] = g_gate_programs[i].size();
        }
    }
    u64 gate_total = 0;
    for (u32 i = 0; i < kReasonCount; ++i) {
        gate_total += g_draws_gate[i].load(std::memory_order_relaxed);
    }
    std::printf("BbGnmReadyCensus draw gates (ready pipeline refused for this draw):");
    shown = 0;
    for (u32 i = 0; i < kReasonCount; ++i) order[i] = i;
    std::ranges::sort(order, [](u32 a, u32 b) {
        return g_draws_gate[a].load(std::memory_order_relaxed) >
               g_draws_gate[b].load(std::memory_order_relaxed);
    });
    for (u32 i : order) {
        const u64 n = g_draws_gate[i].load(std::memory_order_relaxed);
        if (n == 0) break;
        std::printf(" %s %llu (%.1f%%, programs %zu);", ReasonName(ReadyRefusal(i)),
                    (unsigned long long)n, pct(n, gate_total), gate_program_counts[i]);
        if (++shown >= 8) break;
    }
    std::printf("\n");

    // BB_V2_READY_TRACE_UNADMITTED: for the gate_gnm_unadmitted draws, why BeginDraw had no slot
    // (the fold's own refusal class, or which check of the published slot moved).
    u32 slot_total = 0;
    for (u32 i = 0; i < u32(BbGnmReady::SlotRefusal::Count); ++i) {
        slot_total += g_slot_misses[i].load(std::memory_order_relaxed);
    }
    if (slot_total != 0) {
        std::array<u32, u32(BbGnmReady::SlotRefusal::Count)> slot_order{};
        for (u32 i = 0; i < slot_order.size(); ++i) slot_order[i] = i;
        std::ranges::sort(slot_order, [](u32 a, u32 b) {
            return g_slot_misses[a].load(std::memory_order_relaxed) >
                   g_slot_misses[b].load(std::memory_order_relaxed);
        });
        std::printf("BbGnmReadyCensus gate_gnm slots (BB_V2_READY_TRACE_UNADMITTED):");
        u32 shown_slots = 0;
        for (u32 i : slot_order) {
            const u32 n = g_slot_misses[i].load(std::memory_order_relaxed);
            if (n == 0) break;
            std::printf(" %s %u (%.1f%%);", BbGnmReady::SlotRefusalName(BbGnmReady::SlotRefusal(i)),
                        n, pct(n, slot_total));
            if (++shown_slots >= 10) break;
        }
        std::printf("\n");
    }

    std::ranges::sort(order, [](u32 a, u32 b) {
        return g_cp_nocand_by_reason[a].load(std::memory_order_relaxed) >
               g_cp_nocand_by_reason[b].load(std::memory_order_relaxed);
    });
    std::printf("BbGnmReadyCensus cp no-candidate:");
    shown = 0;
    for (u32 i : order) {
        const u64 n = g_cp_nocand_by_reason[i].load(std::memory_order_relaxed);
        if (n == 0) break;
        std::printf(" %s %llu (%.1f%%);", ReasonName(ReadyRefusal(i)),
                    (unsigned long long)n, pct(n, no_cand));
        if (++shown >= 8) break;
    }
    std::printf("\n");

    std::vector<const ProgramDraw*> top;
    top.reserve(kProgramSets * kProgramWays);
    for (const ProgramDraw& p : g_program_draws) {
        if (p.key.load(std::memory_order_relaxed) != 0 &&
            p.draws.load(std::memory_order_relaxed) != 0) {
            top.push_back(&p);
        }
    }
    std::ranges::sort(top, [](const ProgramDraw* a, const ProgramDraw* b) {
        return a->draws.load(std::memory_order_relaxed) >
               b->draws.load(std::memory_order_relaxed);
    });
    std::printf("BbGnmReadyCensus top programs:");
    for (std::size_t i = 0; i < std::min<std::size_t>(10, top.size()); ++i) {
        const ProgramDraw& p = *top[i];
        const u64 hash = p.hash.load(std::memory_order_relaxed);
        const u64 addr = p.addr.load(std::memory_order_relaxed);
        const ReadyRefusal reason = ReadyRefusal(p.reason.load(std::memory_order_relaxed));
        const RegistryEntry* const e = RegistryFind(addr, p.stage.load(std::memory_order_relaxed));
        std::printf(" %016llx@%llx/%u %llu [%s%s%s];", (unsigned long long)hash,
                    (unsigned long long)addr, p.stage.load(std::memory_order_relaxed),
                    (unsigned long long)p.draws.load(std::memory_order_relaxed),
                    ReasonName(reason),
                    e != nullptr && e->reason[0] != '\0' ? ": " : "",
                    e != nullptr ? e->reason : "");
        if (reason == ReadyRefusal::GateGnm) {
            std::printf("{");
            bool any_slot = false;
            for (u32 s = 0; s < u32(BbGnmReady::SlotRefusal::Count); ++s) {
                const u32 n = p.slot_misses[s].load(std::memory_order_relaxed);
                if (n == 0) continue;
                std::printf("%s%s %u", any_slot ? ", " : "",
                            BbGnmReady::SlotRefusalName(BbGnmReady::SlotRefusal(s)), n);
                any_slot = true;
            }
            std::printf("%s};", any_slot ? "" : "no diagnostic (TRACE off)");
        }
    }
    std::printf("\n");

    // BB_V2_READY_CENSUS: the top programs' ready_resource sub-classes, to decide which
    // relaxation would move the hot draws. Shares are of the program's counted draws.
    std::printf("BbGnmReadyCensus top ready_resource details:");
    bool any_detail = false;
    for (std::size_t i = 0; i < std::min<std::size_t>(10, top.size()); ++i) {
        const ProgramDraw& p = *top[i];
        if (ReadyRefusal(p.reason.load(std::memory_order_relaxed)) != ReadyRefusal::ReadyResource) {
            continue;
        }
        u64 total = 0;
        for (u32 d = 0; d < u32(ShaderV2::ReadyResourceDetail::Count); ++d) {
            total += p.detail_draws[d].load(std::memory_order_relaxed);
        }
        if (total == 0) {
            continue;
        }
        any_detail = true;
        std::printf(" %016llx@%llx/%u %llu:",
                    (unsigned long long)p.hash.load(std::memory_order_relaxed),
                    (unsigned long long)p.addr.load(std::memory_order_relaxed),
                    p.stage.load(std::memory_order_relaxed), (unsigned long long)total);
        for (u32 d = 0; d < u32(ShaderV2::ReadyResourceDetail::Count); ++d) {
            const u64 n = p.detail_draws[d].load(std::memory_order_relaxed);
            if (n == 0) continue;
            std::printf(" %s %llu (%.1f%%);",
                        ShaderV2::ReadyResourceDetailName(ShaderV2::ReadyResourceDetail(d)),
                        (unsigned long long)n, pct(n, total));
        }
    }
    if (any_detail) {
        std::printf("\n");
    }

    const u64 untrap = g_untrap_draws.load(std::memory_order_relaxed);
    const u64 entries = g_untrap_entries.load(std::memory_order_relaxed);
    const u64 lib = g_untrap_lib_entries.load(std::memory_order_relaxed);
    const u64 in_buffer = g_untrap_in_buffer_entries.load(std::memory_order_relaxed);
    std::printf("BbGnmReadyCensus untrap: draws=%llu entries=%llu (%.1f/draw) lib_ptr=%.1f%% "
                "in_buffer=%.1f%%\n",
                (unsigned long long)untrap, (unsigned long long)entries,
                untrap == 0 ? 0.0 : double(entries) / double(untrap), pct(lib, entries),
                pct(in_buffer, entries));

    std::vector<const ChunkEntry*> chunks;
    chunks.reserve(kChunkSets * kChunkWays);
    for (const ChunkEntry& c : g_chunks) {
        if (c.key.load(std::memory_order_relaxed) != 0) chunks.push_back(&c);
    }
    std::ranges::sort(chunks, [](const ChunkEntry* a, const ChunkEntry* b) {
        return a->count.load(std::memory_order_relaxed) >
               b->count.load(std::memory_order_relaxed);
    });
    if (!chunks.empty()) {
        std::printf("BbGnmReadyCensus untrap chunks:");
        for (std::size_t i = 0; i < std::min<std::size_t>(6, chunks.size()); ++i) {
            const ChunkEntry& c = *chunks[i];
            const u32 flags = c.flags.load(std::memory_order_relaxed);
            std::printf(" 0x%llx n=%llu pages=%u/16 trap=0x%x region=[0x%llx,0x%llx) "
                        "prot=0x%x type=%d %s%s table=0x%llx;",
                        (unsigned long long)((c.key.load(std::memory_order_relaxed) - 1) << 16),
                        (unsigned long long)c.count.load(std::memory_order_relaxed),
                        c.pages_trapped.load(std::memory_order_relaxed),
                        c.trap_reasons.load(std::memory_order_relaxed),
                        (unsigned long long)c.region_start.load(std::memory_order_relaxed),
                        (unsigned long long)c.region_end.load(std::memory_order_relaxed),
                        c.prot.load(std::memory_order_relaxed),
                        int(c.mem_type.load(std::memory_order_relaxed)),
                        (flags & 1u) != 0 ? "in_buffer " : "",
                        (flags & 2u) != 0 ? "lib_ptr " : "",
                        (unsigned long long)c.table_addr.load(std::memory_order_relaxed));
        }
        std::printf("\n");
    }
    if (g_registry_dropped.load(std::memory_order_relaxed) != 0 ||
        g_program_dropped.load(std::memory_order_relaxed) != 0 ||
        g_chunk_dropped.load(std::memory_order_relaxed) != 0) {
        std::printf("BbGnmReadyCensus dropped: registry=%llu programs=%llu chunks=%llu\n",
                    (unsigned long long)g_registry_dropped.load(std::memory_order_relaxed),
                    (unsigned long long)g_program_dropped.load(std::memory_order_relaxed),
                    (unsigned long long)g_chunk_dropped.load(std::memory_order_relaxed));
    }
    std::fflush(stdout);
}

} // namespace Vulkan::V2ReadyCensus
