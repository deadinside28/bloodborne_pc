// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/shader_v2.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gcn/formats.h"
#include "gcn/regs_raster.h"
#include "common/hash.h"
#include "render/bindless.h"
#include "render/v2_frontend_cache.h"
#include "render/v2_vsharp_bind.h"
#include "shader/v2/inject.h"
#include "shim/bb_env.h"
#include "shim/bbport_toggles.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "shader/v2/ir/dump.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/slice.h"
#include "shader/v2/spirv/spirv.h"
#include "shader/v2/validate.h"
#include "render/v2_bind_tables.h"
#include "render/v2_table.h"
#include "render/v2_ready_gate.h"

namespace Vulkan::ShaderV2 {

namespace {

constexpr u32 PrintEvery = 16;

struct HashList {
    bool all = false;
    bool none = false; ///< an explicit "none": the list is empty by request
    std::vector<u64> hashes;
};

HashList ParseHashList(const char* name) {
    HashList list;
    const char* text = bb_env(name);
    if (text == nullptr) {
        return list;
    }
    const std::string_view input{text};
    std::string token;
    const auto flush = [&] {
        if (token.empty()) {
            return;
        }
        std::string lower;
        lower.reserve(token.size());
        for (const char c : token) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower == "all") {
            list.all = true;
        } else if (lower == "none") {
            list.none = true;
        } else {
            if (lower.starts_with("0x")) {
                lower.erase(0, 2);
            }
            char* end = nullptr;
            const unsigned long long value = std::strtoull(lower.c_str(), &end, 16);
            if (end != lower.c_str() && *end == '\0') {
                list.hashes.push_back(value);
            }
        }
        token.clear();
    };
    for (const char c : input) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            token.push_back(c);
        } else {
            flush();
        }
    }
    flush();
    return list;
}

const HashList& AllowedHashes() {
    static const HashList list = [] {
        HashList parsed = ParseHashList("BB_SHADER_V2_ALLOW");
        // BB_SHADER_V2=on with no list: every program, which is what a release path needs. The
        // old default (unset = an empty list = nothing) made every draw take the selection's
        // refusal path and cost ~24 % FPS; an explicitly empty value still selects it for the
        // A/B of that path.
        if (bb_env("BB_SHADER_V2_ALLOW") == nullptr) {
            parsed.all = true;
        }
        return parsed;
    }();
    return list;
}

/// Bloodborne programs whose v2 modules corrupt the frame. The fragment programs of the
/// 2026-11-04 bisection (1616-1794 draws of the Hunter's Dream) are fixed by the merged
/// VM-export discard and EXEC-masked writeback: with every one of the scene's 48 fragment
/// programs on v2 the frame matches the old path. The copy compute program (fefebf9f) needed
/// BB_SHADER_V2_COMPUTE=1 to corrupt it; its paged bindings now refuse it per dispatch (the
/// module cache key includes the paged state, v2_bind_compute.cpp), so nothing is denied here.
/// An explicit BB_SHADER_V2_DENY list still lets one program be held back for a bisection.
constexpr std::array<u64, 0> BuiltinDenyHashes = {};

const HashList& DeniedHashes() {
    static const HashList list = [] {
        HashList parsed = ParseHashList("BB_SHADER_V2_DENY");
        if (parsed.none) {
            return HashList{};
        }
        if (bb_env("BB_SHADER_V2_DENY") != nullptr) {
            // An explicit list replaces the built-in one: retesting a single program must not
            // keep the other built-in hashes denied.
            return parsed;
        }
        HashList builtin;
        builtin.hashes.assign(BuiltinDenyHashes.begin(), BuiltinDenyHashes.end());
        return builtin;
    }();
    return list;
}

bool Denied(u64 pgm_hash) {
    const HashList& list = DeniedHashes();
    return std::ranges::find(list.hashes, pgm_hash) != list.hashes.end();
}

struct Stats {
    std::atomic<u64> considered{0};
    std::atomic<u64> generated{0};
    std::atomic<u64> refused{0};
    std::atomic<u64> pairs_used{0};
    std::atomic<u64> pairs_refused{0};
    std::mutex mutex;
    std::map<std::string, u64> refused_reasons;
    std::map<std::string, u64> pair_reasons;
    std::set<u64> noted_generated;
    u64 last_print = 0;
    // Per-pair refusal accounting: a refused draw's program pair is the unit the next slice is
    // chosen from, and the aggregate reason counters alone do not say which pair carries them.
    struct PairDraws {
        u64 vs_hash = 0;
        u64 ps_hash = 0;
        u64 draws = 0;
        std::map<std::string, u64> reasons;
    };
    std::map<std::pair<u64, u64>, PairDraws> pair_draws;
    /// Draws the translator never takes by design (see ByDesignFallback): reported apart from
    /// the refused pairs, which are the translator's work list.
    std::map<std::string, u64> fallback_reasons;
    std::atomic<u64> draws_fallback{0};
    std::map<u64, std::string> module_refusals;
    std::atomic<u64> draws_bound{0};
    std::atomic<u64> draws_refused{0};
    std::atomic<u32> rate_calls{0}; ///< the cheap print gate: one clock read in 64 calls
    std::chrono::steady_clock::time_point rate_time = std::chrono::steady_clock::now();
    u64 rate_bound = 0; ///< the counters as of the last periodic print (deltas are comparable)
    u64 rate_refused = 0;
    std::atomic<u64> w32_modules{0};
    std::atomic<u64> w64_modules{0};
    std::atomic<u64> w32_pipelines{0};
    std::atomic<u64> w64_pipelines{0};
};

Stats& State() {
    static Stats stats;
    return stats;
}

/// A draw that stays on the old pipeline because v2 replaces only the plain vertex and fragment
/// stages (tessellation, geometry and export-shader configurations): not a refused pair.
bool ByDesignFallback(std::string_view reason) {
    return reason.starts_with("stage_mode_");
}

void Note(bool ok, std::string_view reason) {
    Stats& s = State();
    if (ok) {
        s.generated.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    s.refused.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{s.mutex};
    ++s.refused_reasons[std::string(reason)];
}

void PrintFrontEndCacheSummary(const char* when) {
    const GcnV2::FrontEndCacheStats fe = GcnV2::GetFrontEndCacheStats();
    std::printf("V2 frontend cache (%s): enabled=%d hits=%llu misses=%llu entries=%zu\n",
                when != nullptr ? when : "exit", GcnV2::FrontEndCacheEnabled() ? 1 : 0,
                static_cast<unsigned long long>(fe.hits),
                static_cast<unsigned long long>(fe.misses), fe.entries);
}

void PrintLocked(const char* when) {
    Stats& s = State();
    const u64 considered = s.considered.load(std::memory_order_relaxed);
    const u64 generated = s.generated.load(std::memory_order_relaxed);
    const u64 refused = s.refused.load(std::memory_order_relaxed);
    std::printf("V2 on (%s): %llu programs, %llu generated, %llu refused; pairs v2 %llu, "
                "pairs refused %llu\n",
                when, static_cast<unsigned long long>(considered),
                static_cast<unsigned long long>(generated),
                static_cast<unsigned long long>(refused),
                static_cast<unsigned long long>(s.pairs_used.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s.pairs_refused.load(std::memory_order_relaxed)));
    if (!s.refused_reasons.empty()) {
        std::printf("V2 on refusals:");
        for (const auto& [reason, count] : s.refused_reasons) {
            std::printf(" %s %llu;", reason.c_str(), static_cast<unsigned long long>(count));
        }
        std::printf("\n");
    }
    if (!s.pair_reasons.empty()) {
        std::printf("V2 on pair refusals:");
        for (const auto& [reason, count] : s.pair_reasons) {
            std::printf(" %s %llu;", reason.c_str(), static_cast<unsigned long long>(count));
        }
        std::printf("\n");
    }
    PrintFrontEndCacheSummary(when);
    PrintAutoWave32Summary(when);
}

const char* DominantReason(const Stats::PairDraws& row) {
    const auto it = std::ranges::max_element(
        row.reasons, {}, [](const auto& entry) { return entry.second; });
    return it == row.reasons.end() ? "?" : it->first.c_str();
}

/// The top refused pairs, by draws: the exit summary is the only complete one (a stopped run
/// prints the same rows every 10 s from MaybePrintRates).
void PrintPairDrawsLocked() {
    Stats& s = State();
    if (!s.fallback_reasons.empty()) {
        std::printf("V2 old path by design (not refused): %llu draws;",
                    static_cast<unsigned long long>(s.draws_fallback.load(std::memory_order_relaxed)));
        for (const auto& [reason, draws] : s.fallback_reasons) {
            std::printf(" %s %llu;", reason.c_str(), static_cast<unsigned long long>(draws));
        }
        std::printf("\n");
    }
    if (s.pair_draws.empty()) {
        return;
    }
    std::vector<const Stats::PairDraws*> top;
    top.reserve(s.pair_draws.size());
    for (const auto& [key, row] : s.pair_draws) {
        (void)key;
        top.push_back(&row);
    }
    std::ranges::sort(top, std::greater{}, [](const Stats::PairDraws* row) { return row->draws; });
    std::printf("V2 refused pairs:");
    for (size_t i = 0; i < std::min<size_t>(12, top.size()); ++i) {
        const auto& row = *top[i];
        std::printf(" vs %016llx ps %016llx %s %llu;",
                    static_cast<unsigned long long>(row.vs_hash),
                    static_cast<unsigned long long>(row.ps_hash), DominantReason(row),
                    static_cast<unsigned long long>(row.draws));
    }
    std::printf("\n");
    // The same draws grouped by reason: the slice is picked by the reason, the pair says which
    // program it comes from.
    std::map<std::string, u64> reasons;
    for (const auto& [key, row] : s.pair_draws) {
        (void)key;
        for (const auto& [reason, draws] : row.reasons) {
            reasons[reason] += draws;
        }
    }
    std::vector<std::pair<std::string, u64>> by_reason(reasons.begin(), reasons.end());
    std::ranges::sort(by_reason, std::greater{}, &std::pair<std::string, u64>::second);
    std::printf("V2 refused reasons:");
    for (size_t i = 0; i < std::min<size_t>(8, by_reason.size()); ++i) {
        std::printf(" %s %llu;", by_reason[i].first.c_str(),
                    static_cast<unsigned long long>(by_reason[i].second));
    }
    std::printf("\n");
}

/// The draw-rate and top-refused-pair snapshot. Called from the per-draw selection, so the
/// clock read and the lock happen once in 64 calls: they would otherwise show up in the very
/// cost this experiment measures. (The coarse second counter is not the gate: the texture
/// collector stops ticking during a level load and the summary would be missing exactly there.)
void MaybePrintRates() {
    Stats& s = State();
    if ((s.rate_calls.fetch_add(1, std::memory_order_relaxed) & 63u) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock{s.mutex};
    if (now - s.rate_time < std::chrono::seconds(10)) {
        return;
    }
    s.rate_time = now;
    const u64 bound = s.draws_bound.load(std::memory_order_relaxed);
    const u64 refused = s.draws_refused.load(std::memory_order_relaxed);
    std::printf("V2 gated draws (10 s): bound %llu, refused %llu of %llu gated (cumulative "
                "%llu, %llu), frame %u\n",
                static_cast<unsigned long long>(bound - s.rate_bound),
                static_cast<unsigned long long>(refused - s.rate_refused),
                static_cast<unsigned long long>((bound - s.rate_bound) + (refused - s.rate_refused)),
                static_cast<unsigned long long>(bound), static_cast<unsigned long long>(refused),
                BbStats::frame_number.load(std::memory_order_relaxed));
    s.rate_bound = bound;
    s.rate_refused = refused;
    PrintPairDrawsLocked();
    PrintFrontEndCacheSummary("10 s");
    PrintAutoWave32Summary("10 s");
}

void PrintAtExit() {
    std::scoped_lock lock{State().mutex};
    PrintLocked("exit");
    PrintPairDrawsLocked();
}

void Bootstrap() {
    static const bool registered = [] {
        // The exit handler prints the refusal maps; the stats object must be constructed first,
        // so its destructor (registered after PrintAtExit) runs last. Otherwise a noted refusal
        // makes the handler walk freed map nodes.
        State();
        std::atexit(PrintAtExit);
        // Proves from the log that BB_SHADER_V2 reached this process, and which programs the
        // translator may take (the exit summary is lost when a test run is killed).
        const HashList& allow = AllowedHashes();
        const HashList& deny = DeniedHashes();
        std::printf("V2 on: allowlist %s (%zu hashes), denylist %zu hashes\n",
                    allow.all ? "all" : "list", allow.hashes.size(), deny.hashes.size());
        return true;
    }();
    (void)registered;
}

bool BindablePlan(const GcnV2::Plan::Plan& plan, bool needs_buffer_offsets,
                  GcnV2::Spirv::Stage stage, bool writable_on, std::string& reason) {
    // The draw-time binder rebuilds a sharp from the flattened user data and binds a Vulkan
    // sampled image, sampler or storage buffer (a read V#: the module addresses it from the
    // sharp's base address). A written V# needs the old path's write tracking, a formatted V#
    // its draw-time format, a constant table a guest range, shared/GDS memory a backing buffer:
    // those stay on the old path until each has its own binder.
    if (!plan.dynamic.empty()) {
        reason = "plan_dynamic";
        return false;
    }
    // The tessellation stages' LDS accesses are the patch the emitter maps onto the stage
    // interface (LS stores become outputs, HS/DS reads the arrayed patch), not Workgroup
    // memory: nothing is bound for them. Without this every LsHs pipeline was refused.
    const bool tess_lds = stage == GcnV2::Spirv::Stage::Local ||
                          stage == GcnV2::Spirv::Stage::Hull ||
                          stage == GcnV2::Spirv::Stage::Domain;
    if ((plan.shared_uses != 0 && !tess_lds) || plan.gds_uses != 0) {
        reason = "plan_shared";
        return false;
    }
    // Table descriptors bind like the other ones: the binder reads the same guest words the old
    // SRT walker copied into the flattened user data (v2_bind_image.cpp).
    // On by default: the heavy-scene frame is clean with the read V# binder, which follows the
    // old path's ring/ObtainBuffer choice; BB_SHADER_V2_BUFFER=0 keeps buffers on the old path.
    static const bool buffer_binder = !bb_env_off("BB_SHADER_V2_BUFFER");
    // The image-modifier binder and the table binder were verified apart. The combined case was
    // once refused on no evidence but a divergence that Wave 6's material table span has since
    // cut: the modifiers now lower (BB_V2_IMAGE_MODS) and the default takes the combination;
    // BB_V2_REFUSE_TABLE_IMAGE_MODS=1 restores the refusal for an A/B or a rollback.
    bool uses_table_word = false;
    bool has_image_mods = false;
    u32 num_buffers = 0;
    for (const auto& resource : plan.resources) {
        using ResourceKind = GcnV2::Plan::ResourceKind;
        if (resource.kind == ResourceKind::Buffer) {
            ++num_buffers;
        }
        if (resource.kind == ResourceKind::Constant) {
            // S_LOAD through a pointer in the user data (a constant table): the binder turns
            // the pointer into a guest buffer and the module reads at the SMRD offset. Only a
            // plain user-data pointer is supported; an immediate address has no guest range.
            if (resource.ref != GcnV2::Plan::RefKind::UserData || resource.source_count != 1 ||
                resource.sources[0].kind != GcnV2::Plan::RefKind::UserData) {
                reason = "plan_constant_ref";
                return false;
            }
            continue;
        }
        if (resource.kind == ResourceKind::Shared && tess_lds) {
            continue; // the patch interface, nothing to bind (see above)
        }
        if (resource.kind != ResourceKind::Image && resource.kind != ResourceKind::Sampler &&
            !(resource.kind == ResourceKind::Buffer && buffer_binder)) {
            reason = "plan_buffer";
            return false;
        }
        if (resource.dwords != (resource.kind == ResourceKind::Image ? 8u : 4u)) {
            reason = "plan_dwords";
            return false;
        }
        for (u32 i = 0; i < resource.dwords; ++i) {
            const auto& source = resource.sources[i];
            if (source.kind == GcnV2::Plan::RefKind::Dynamic) {
                reason = "plan_ref";
                return false;
            }
            if (source.kind != GcnV2::Plan::RefKind::UserData &&
                source.kind != GcnV2::Plan::RefKind::Immediate) {
                reason = "plan_ref";
                return false;
            }
            if (source.modified != 0) {
                // The tracer recognizes the game's S# dword 0 rewrites as pure sampler edits
                // (SamplerEdit*), and the binder replays them on the raw S#. Any other and/or
                // rewrite of a descriptor dword has no binder rule.
                if (resource.kind == ResourceKind::Sampler &&
                    source.modified == source.benign_ops) {
                    continue;
                }
                reason = "plan_modified";
                return false;
            }
            uses_table_word |= source.table;
            if (source.table && source.kind != GcnV2::Plan::RefKind::UserData) {
                // A table dword is read through the pointer in the user data; an immediate
                // table address has no guest range the binder can follow.
                reason = "plan_table";
                return false;
            }
        }
        if (resource.kind == ResourceKind::Image &&
            (resource.usage & (GcnV2::Plan::UsageStore | GcnV2::Plan::UsageAtomic)) != 0) {
            reason = "plan_storage_image";
            return false;
        }
        has_image_mods |= resource.kind == ResourceKind::Image && resource.image_mods != 0;
        // A hull program's tess-factor V# is store-only and unformatted, and the emitter turns
        // those stores into the tessellation level outputs (it refuses any other hull buffer
        // store), so nothing is written to guest memory.
        const bool hull_factors = VsharpBind::IsElidedHullFactorResource(resource, stage);
        if (resource.kind == ResourceKind::Buffer && !hull_factors && !writable_on &&
            (resource.usage & (GcnV2::Plan::UsageStore | GcnV2::Plan::UsageAtomic |
                               GcnV2::Plan::UsageWrite)) != 0) {
            // A V# the shader writes needs the old path's write tracking and barrier bookkeeping;
            // the v2 binder only reads guest ranges yet.
            reason = "plan_buffer_store";
            return false;
        }
        if (resource.kind == ResourceKind::Sampler &&
            (resource.sampler_edits & GcnV2::Plan::SamplerEditAnisoOffAtLod0) != 0) {
            // The old path applies this mask only when the T# names a single mip
            // (DisableAnisoIfSingleLod reads T# dword 3); the S# alone cannot tell, and the
            // binder has no T# at bind time.
            reason = "plan_sampler_tlod";
            return false;
        }
        // The sampling modifiers (LOD, bias, derivatives, offsets, compare, LZ, LOD clamp)
        // select the value the module computes, not the descriptor; the one binding variant they
        // need is the gather-LZ sampler clone (render/v2_bind_image.cpp). Coarse derivatives and
        // the LOD clamp lower only with BB_V2_IMAGE_MODS (default on); with =0 the translator
        // refuses them before the plan.
    }
    static const bool refuse_table_image_mods = bb_env_on("BB_V2_REFUSE_TABLE_IMAGE_MODS");
    if (refuse_table_image_mods && uses_table_word && has_image_mods) {
        reason = "plan_table_image_mods";
        return false;
    }
    if (needs_buffer_offsets && num_buffers > Shader::NUM_BUFFERS) {
        // The binder reports the bytes below the storage alignment in
        // Shader::PushData::buf_offsets, one byte per buffer of the stage (the dense ordinal,
        // not the plan slot: images and samplers advance a slot too). A host whose storage
        // alignment is 4 bytes needs no offsets at all, so its plans are not capped here.
        reason = "plan_buffer_offset";
        return false;
    }
    reason.clear();
    return true;
}

u32 FlatIndex(const GcnV2::Plan::DwordSource& source) {
    // The tracer's root/offset address the flattened user data the same way the old path's
    // SharpFetch does: root is the SGPR of dword 0, offset is the byte distance to it.
    return source.root + source.offset / 4;
}

} // namespace

DescriptorBinding MakeDescriptor(const GcnV2::Plan::Resource& resource, u32 stage_slot,
                                 u32 buffer_ordinal) {
    using ResourceKind = GcnV2::Plan::ResourceKind;
    DescriptorBinding descriptor{};
    descriptor.binding = Shader::AbiV2::ResourceBindingForSlot(stage_slot, resource.slot);
    descriptor.offset_index = Shader::AbiV2::BufferOffsetIndex(stage_slot, buffer_ordinal);
    descriptor.dwords = u8(resource.dwords);
    descriptor.usage = u16(resource.usage);
    descriptor.sampler_edits = resource.sampler_edits;
    if (resource.kind == ResourceKind::Constant) {
        // S_LOAD through a table pointer in the user data: the module reads the guest range at
        // the SMRD offsets, so the binder needs the pointer's flat index and the extent the
        // traced accesses cover (offset of the first dword, then the loaded words).
        descriptor.kind = DescriptorKind::Constants;
        descriptor.source[0] = resource.root;
        descriptor.immediate[0] = resource.offset;
        return descriptor;
    }
    descriptor.kind = resource.kind == ResourceKind::Buffer ? DescriptorKind::StorageBuffer
                      : resource.kind == ResourceKind::Image ? DescriptorKind::SampledImage
                                                             : DescriptorKind::Sampler;
    for (u32 i = 0; i < resource.dwords && i < 8; ++i) {
        const auto& source = resource.sources[i];
        if (source.table) {
            // A V#/T#/S# in a constant table: source.root is the user-data SGPR holding the
            // 64-bit table pointer, source.offset the byte offset of this dword in it. The
            // binder reads the word from guest memory (the old SRT walker's read).
            descriptor.source[i] = source.root;
            descriptor.table_offset[i] = source.offset;
            descriptor.table_mask |= u8(1u << i);
            if (source.nested_table) {
                descriptor.ptr_offset[i] = source.ptr_offset;
                descriptor.nested_mask |= u8(1u << i);
            }
        } else if (source.kind == GcnV2::Plan::RefKind::UserData) {
            descriptor.source[i] = FlatIndex(source);
        } else {
            descriptor.source[i] = DescriptorBinding::FlatNone;
            descriptor.immediate[i] = u32(source.value);
        }
    }
    return descriptor;
}

u32 UserDataBinding(u32 sw_stage) {
    switch (Shader::SwStage(sw_stage)) {
    case Shader::SwStage::Vertex:
        return UserDataBindingVertex;
    case Shader::SwStage::TessellationControl:
        return UserDataBindingTessellationControl;
    case Shader::SwStage::TessellationEval:
        return UserDataBindingTessellationEval;
    case Shader::SwStage::Geometry:
        return UserDataBindingGeometry;
    default:
        return UserDataBindingFragment;
    }
}

u32 StageSlot(u32 sw_stage) {
    switch (Shader::SwStage(sw_stage)) {
    case Shader::SwStage::Vertex:
        return Shader::AbiV2::StageSlotVertex;
    case Shader::SwStage::TessellationControl:
        return Shader::AbiV2::StageSlotTessellationControl;
    case Shader::SwStage::TessellationEval:
        return Shader::AbiV2::StageSlotTessellationEval;
    case Shader::SwStage::Geometry:
        return Shader::AbiV2::StageSlotGeometry;
    case Shader::SwStage::Compute:
        return Shader::AbiV2::StageSlotCompute;
    default:
        return Shader::AbiV2::StageSlotFragment;
    }
}

u64 StageHash(u64 pgm_hash, u32 sw_stage, u64 stage_state) {
    // The old cache's stage hash is HashCombine(pgm_hash, permutation); the high salt keeps a
    // v2 module from ever matching an old permutation by accident. `stage_state` covers what a
    // vertex module's draw state adds (the fetch attributes and the epilogue flags).
    return HashCombine(HashCombine(pgm_hash, 0x5632000000000000ull | u64(sw_stage)), stage_state);
}

void NoteRefusal(std::string reason) {
    Note(false, reason);
}

bool Enabled() {
    static const bool enabled = [] {
        return std::strcmp(bb_shader_v2_mode(), "on") == 0;
    }();
    if (enabled) {
        Bootstrap();
    }
    return enabled;
}

bool Allowed(u64 pgm_hash) {
    const HashList& list = AllowedHashes();
    return !Denied(pgm_hash) &&
           (list.all || std::ranges::find(list.hashes, pgm_hash) != list.hashes.end());
}

namespace {
const HashList& BindlessAllowedHashes() {
    static const HashList list = [] {
        HashList parsed = ParseHashList("BB_V2_BINDLESS_ALLOW");
        if (bb_env("BB_V2_BINDLESS_ALLOW") == nullptr) {
            parsed.all = true;
        }
        return parsed;
    }();
    return list;
}
} // namespace

bool BindlessWanted(const Shader::Info& info) {
    if (!Bindless::Requested() || !Bindless::Available()) {
        return false;
    }
    if (info.hw_stage != Shader::HwStage::Fragment) {
        return false;
    }
    // The bindless indices and the mod's parameters both start at push offset 128: a pipeline
    // carrying both would clobber one of them, so the injection wins and bindless stays off.
    if (!GcnV2::Inject::Empty()) {
        return false;
    }
    const HashList& list = BindlessAllowedHashes();
    return list.all || std::ranges::find(list.hashes, info.pgm_hash) != list.hashes.end();
}

bool BindlessAll() {
    static const bool on = !bb_env_off("BB_V2_BINDLESS_ALL");
    return on;
}

BindlessRefusal BindlessRefusalFor(const Shader::Info& info) {
    if (!Bindless::Requested()) {
        return BindlessRefusal::Disabled;
    }
    if (!Bindless::Available()) {
        return BindlessRefusal::Unavailable;
    }
    if (info.hw_stage != Shader::HwStage::Fragment) {
        return BindlessRefusal::FragmentNotV2;
    }
    if (!GcnV2::Inject::Empty()) {
        return BindlessRefusal::Injection;
    }
    const HashList& list = BindlessAllowedHashes();
    if (!list.all && std::ranges::find(list.hashes, info.pgm_hash) == list.hashes.end()) {
        return BindlessRefusal::NotAllowed;
    }
    return BindlessRefusal::None;
}

u64 BindlessStageStateForFragment(u64 pgm_hash, u64 stage_state) {
    if (!Bindless::Requested() || !Bindless::Available() || !GcnV2::Inject::Empty()) {
        return stage_state;
    }
    const HashList& list = BindlessAllowedHashes();
    if (!list.all && std::ranges::find(list.hashes, pgm_hash) == list.hashes.end()) {
        return stage_state;
    }
    return HashCombine(stage_state,
                       0x424E444C45535331ull | (BindlessAll() ? (1ull << 63) : 0ull));
}

u64 BindlessStageState(const Shader::Info& info, u64 stage_state) {
    if (!BindlessWanted(info)) {
        return stage_state;
    }
    // The flag picks the set-1 arrays a module declares: the same program translated under the
    // other setting must not reuse this module from the disk cache.
    return HashCombine(stage_state,
                       0x424E444C45535331ull | (BindlessAll() ? (1ull << 63) : 0ull));
}

namespace {

/// A buffer format as one key word: the module's unpack and conversion code depend on all of it.
u64 FormatWords(const GcnV2::Plan::BufferFormat& format) {
    u64 words = u64(u32(format.data_format)) | (u64(u32(format.num_format)) << 8) |
                (u64(u32(format.num_conversion)) << 16);
    for (u32 i = 0; i < 4; ++i) {
        words |= u64(u32(format.swizzle.array[i])) << (24 + i * 8);
    }
    return words;
}

} // namespace

u64 BufferFormatsState(const Shader::Info& info) {
    // A formatted buffer's module contains its unpack and conversion code, so the key must name
    // the draw's V# format. The old path's BufferSpecs do the same for the v1 permutation.
    const std::span<const u32> flat = info.FlatUserData();
    u64 hash = 0;
    u64 formatted_count = 0;
    for (const auto& buffer : info.buffers) {
        if (!buffer.is_formatted) {
            continue;
        }
        ++formatted_count;
        Gcn::Buffer sharp;
        if (flat.empty() || !buffer.sharp_fetch.Fetch(flat.data(), &sharp)) {
            hash = HashCombine(hash, 0x464F524D41544E41ull); // "FORMATNA": no readable V#
            continue;
        }
        hash = HashCombine(hash, FormatWords(GcnV2::Plan::FormatOfSharp(sharp)));
    }
    return formatted_count == 0 ? 0 : HashCombine(formatted_count, hash);
}

namespace {

/// The formatted buffers of one program whose V# words come from a constant table, as binder
/// descriptors (only the word sources are used). Built once per program from its plan.
struct TableFormatSources {
    u64 pgm_hash = 0;
    std::vector<DescriptorBinding> buffers;
};

const TableFormatSources& TableFormatSourcesOf(u64 pgm_hash, std::span<const u32> code) {
    // A small per-thread direct-mapped front: the shared map's lock is off the per-draw path.
    struct Front {
        u64 pgm_hash = 0;
        const TableFormatSources* sources = nullptr;
    };
    static thread_local std::array<Front, 64> front{};
    Front& slot = front[(pgm_hash ^ (pgm_hash >> 17)) & 63u];
    if (slot.sources != nullptr && slot.pgm_hash == pgm_hash) {
        return *slot.sources;
    }
    static std::shared_mutex mutex;
    static std::unordered_map<u64, std::unique_ptr<TableFormatSources>> programs;
    const TableFormatSources* found = nullptr;
    {
        std::shared_lock lock{mutex};
        if (const auto it = programs.find(pgm_hash); it != programs.end()) {
            found = it->second.get();
        }
    }
    if (found == nullptr) {
        auto sources = std::make_unique<TableFormatSources>();
        sources->pgm_hash = pgm_hash;
        GcnV2::Plan::Plan plan;
        std::string reason;
        std::string detail;
        // A program the plan refuses never gets a module, so it has no format to key.
        if (!code.empty() && GcnV2::BuildProgramPlan(code, plan, reason, detail)) {
            for (const auto& resource : plan.resources) {
                if (resource.kind != GcnV2::Plan::ResourceKind::Buffer ||
                    (resource.usage & GcnV2::Plan::UsageFormatted) == 0) {
                    continue;
                }
                bool table = false;
                for (u32 i = 0; i < resource.source_count && i < resource.dwords; ++i) {
                    table |= resource.sources[i].table;
                }
                if (table) {
                    sources->buffers.push_back(MakeDescriptor(resource, 0));
                }
            }
        }
        std::unique_lock lock{mutex};
        found = programs.try_emplace(pgm_hash, std::move(sources)).first->second.get();
    }
    slot = {pgm_hash, found};
    return *found;
}

} // namespace

u64 TableFormatsState(const Shader::Info& info, std::span<const u32> code) {
    const TableFormatSources& sources = TableFormatSourcesOf(info.pgm_hash, code);
    if (sources.buffers.empty()) {
        return 0;
    }
    const std::span<const u32> flat = info.FlatUserData();
    u64 hash = 0x5442464D54535431ull; // "TBFMTST1"
    for (const DescriptorBinding& descriptor : sources.buffers) {
        std::array<u32, 8> dwords{};
        if (flat.empty() || !V2BindTables::Resolve(descriptor, flat, dwords)) {
            hash = HashCombine(hash, 0x464F524D41544E41ull); // "FORMATNA": no readable V#
            continue;
        }
        Gcn::Buffer sharp;
        std::memcpy(&sharp, dwords.data(), sizeof(sharp));
        hash = HashCombine(hash, FormatWords(GcnV2::Plan::FormatOfSharp(sharp)));
    }
    return hash;
}

bool TableWanted() {
    // Not cached: the rasterizer initializes the mode after this file's statics may first run.
    return V2Table::Requested() && V2Table::Available();
}

bool VsharpWritableOn() {
    static const bool enabled = bb_env_on("BB_V2_VSHARP_WRITABLE") != 0;
    return enabled;
}

bool VsharpFmtNullOn() {
    static const bool enabled = bb_env_on("BB_V2_VSHARP_FMT_NULL") != 0;
    return enabled;
}

u64 TableStageState(u64 stage_state, bool table, bool draw_id) {
    if (!table) {
        return stage_state;
    }
    u64 state = HashCombine(stage_state, 0x5441424C45343130ull);
    // The row-addressing mode is module content: a module built from the push row alone and one
    // that adds gl_DrawID read different words and must not share a cache entry.
    return draw_id ? HashCombine(state, 0x4452415749443031ull) : state;
}

bool ReadyWanted() {
    static const bool on = [] {
        const BbEnvReadyMode mode = bb_env_ready_mode();
        if (mode == BB_ENV_READY_FULL) {
            std::printf("V2 ready: BB_V2_READY=full preset\n");
        }
        return mode != BB_ENV_READY_OFF;
    }();
    return on;
}

bool ReadyImagesWanted() {
    static const bool on = [] {
        if (!ReadyWanted()) {
            return false;
        }
        const char* value = bb_env("BB_V2_READY_IMAGES");
        return !bb_env_off("BB_V2_READY_IMAGES") &&
            (!value || (std::strcmp(value, "off") != 0 && std::strcmp(value, "false") != 0));
    }();
    return on;
}

bool ReadyVerifyWanted() {
    static const bool on = [] { return bb_env_ready_mode() == BB_ENV_READY_VERIFY; }();
    return on;
}

bool ReadyPageCacheWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_PAGE_CACHE"); }();
    return on;
}

bool ReadyOneWalkWanted() {
    // The one-walk read reuses the cached page base, so without the cache it has nothing to reuse.
    static const bool on = [] {
        return ReadyWanted() && ReadyPageCacheWanted() && bb_env_on("BB_V2_READY_ONE_WALK");
    }();
    return on;
}

bool ReadySrtDirectWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_SRT_DIRECT"); }();
    return on;
}

bool ReadyFormattedWanted() {
    // A Ready formatted read decodes the draw's V# format at run time, so the switch changes
    // the emitted decoder and belongs to the stage state. ModuleStageState still hashes
    // BufferFormatsState as well: the Ready selection keeps the non-Ready path's per-format
    // key, so the descriptor format and the module admission stay in step.
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_FORMATTED");
    }();
    return on;
}

bool ReadyTypedFastWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_TYPED_FAST"); }();
    return on;
}

bool ReadyTypedSpecWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_TYPED_SPEC"); }();
    return on;
}

bool ReadyTypedPullWanted() {
    static const bool on = [] {
        return ReadyTypedSpecWanted() && bb_env_on("BB_V2_READY_TYPED_PULL");
    }();
    return on;
}

bool ReadyTypedHwWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_TYPED_HW") && ReadyFlatRootsWanted();
    }();
    return on;
}

bool ReadyUniformReadsWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_UNIFORM_READS");
    }();
    return on;
}

bool ReadyUniformFlatWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_UNIFORM_FLAT") && ReadyFlatRootsWanted();
    }();
    return on;
}

bool DirectRequested() noexcept;

bool ReadyFlatOnlyWanted() {
    static const bool on = [] {
        if (!ReadyWanted() || !ReadyFlatRootsWanted()) {
            return false;
        }
        if (bb_env_on("BB_V2_READY_FLAT_ONLY")) {
            return true;
        }
        // D1 (BB_GAME_VK_DIRECT) is GPU-bound and already enables flat roots; drop the
        // page-table fallback arm unless BB_V2_READY=verify needs both arms or =0 is set.
        return DirectRequested() && !ReadyVerifyWanted() && !bb_env_off("BB_V2_READY_FLAT_ONLY");
    }();
    return on;
}

bool ReadyPullFlatOnlyWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_PULL_FLAT_ONLY") && ReadyFlatRootsWanted();
    }();
    return on;
}

bool ReadyPullDstSelWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_PULL_DST_SEL") && ReadyTypedSpecWanted();
    }();
    return on;
}

bool ReadyBdaConstWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_BDA_CONST");
    }();
    return on;
}

bool ReadyNestedSrtWanted() {
    static const bool on = [] {
        return ReadyWanted() && !bb_env_off("BB_V2_READY_NESTED_SRT") && ReadyFlatRootsWanted();
    }();
    return on;
}

bool ReadyTypedLazyWindowWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_TYPED_LAZY_WINDOW");
    }();
    return on;
}

bool ReadyUniformIndexWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_UNIFORM_INDEX");
    }();
    return on;
}

bool ReadyLazySharpWanted() {
    static const bool on = [] {
        return ReadyWanted() && bb_env_on("BB_V2_READY_LAZY_SHARP");
    }();
    return on;
}

bool ReadyIndexPrologueWanted() {
    static const bool on = [] {
        if (!ReadyWanted()) {
            return false;
        }
        if (bb_env_on("BB_V2_READY_INDEX_PROLOGUE")) {
            return true;
        }
        return DirectRequested() && !ReadyVerifyWanted() &&
               !bb_env_off("BB_V2_READY_INDEX_PROLOGUE");
    }();
    return on;
}

bool ReadyIndexOnlyWanted() {
    static const bool on = [] {
        if (!ReadyWanted() || ReadyVerifyWanted()) {
            return false;
        }
        if (bb_env_on("BB_V2_READY_INDEX_ONLY")) {
            return true;
        }
        return DirectRequested() && !bb_env_off("BB_V2_READY_INDEX_ONLY");
    }();
    return on;
}

bool ReadyFlatCacheWanted() {
    static const bool on = [] {
        if (!ReadyWanted()) {
            return false;
        }
        if (bb_env_on("BB_V2_READY_FLAT_CACHE")) {
            return true;
        }
        return DirectRequested() && !ReadyVerifyWanted() && !bb_env_off("BB_V2_READY_FLAT_CACHE");
    }();
    return on;
}

bool ReadySlim6MrtWanted() {
    static const bool on = [] {
        if (!ReadyWanted() || ReadyVerifyWanted()) {
            return false;
        }
        if (bb_env_on("BB_V2_READY_SLIM_6MRT")) {
            return true;
        }
        return DirectRequested() && !bb_env_off("BB_V2_READY_SLIM_6MRT");
    }();
    return on;
}

bool ReadyFlatRootsWanted() {
    static const bool on = [] {
        if (!ReadyWanted()) {
            return false;
        }
        if (bb_env_on("BB_V2_READY_FLAT_ROOTS")) {
            return true;
        }
        // The GPU flat prep (and so BB_GAME_VK_DIRECT) needs the flat-root module; an explicit
        // BB_V2_READY_FLAT_ROOTS=0 still wins.
        return ReadyGpuFlatPrepWanted() && !bb_env_off("BB_V2_READY_FLAT_ROOTS");
    }();
    return on;
}

bool ReadyLaneOpsWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_LANE_OPS"); }();
    return on;
}

bool ReadyMipBiasWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_MIP_BIAS"); }();
    return on;
}

bool ReadyMotionWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_MOTION"); }();
    return on;
}

bool DirectRequested() noexcept {
    static const bool on = [] {
        const char* direct = bb_env("BB_GAME_VK_DIRECT");
        return direct != nullptr &&
               (std::strcmp(direct, "1") == 0 || std::strcmp(direct, "on") == 0 ||
                std::strcmp(direct, "true") == 0 || std::strcmp(direct, "verify") == 0);
    }();
    return on;
}

bool ReadyMotionParamFromRowWanted() {
    static const bool on = [] {
        return ReadyWanted() &&
               (bb_env_on("BB_GAME_VK_DIRECT_MOTION_DYNAMIC") ||
                (DirectRequested() && !bb_env_off("BB_GAME_VK_DIRECT_MOTION_DYNAMIC")));
    }();
    return on;
}

bool ReadyRectQuadWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_RECT_QUAD"); }();
    return on;
}

bool ReadyGeomTessWanted() {
    static const bool on = [] { return ReadyWanted() && bb_env_on("BB_V2_READY_GEOM_TESS"); }();
    return on;
}

bool ReadyGpuFlatPrepWanted() {
    static const bool on = [] {
        if (!ReadyWanted()) {
            return false;
        }
        const char* value = bb_env("BB_V2_GPU_FLAT_PREP");
        if (value != nullptr && (std::strcmp(value, "1") == 0 ||
                                 std::strcmp(value, "verify") == 0)) {
            return true;
        }
        // BB_GAME_VK_DIRECT publishes plan ids from this prep: without it every span would be
        // rejected as a pipeline miss. An explicit BB_V2_GPU_FLAT_PREP=0 still wins.
        const char* direct = bb_env("BB_GAME_VK_DIRECT");
        const bool direct_on = direct != nullptr &&
                               (std::strcmp(direct, "1") == 0 ||
                                std::strcmp(direct, "on") == 0 ||
                                std::strcmp(direct, "true") == 0 ||
                                std::strcmp(direct, "verify") == 0);
        return direct_on && !bb_env_off("BB_V2_GPU_FLAT_PREP");
    }();
    return on;
}

bool ReadyGpuFlatPrepVerify() {
    static const bool on = [] {
        if (!ReadyGpuFlatPrepWanted()) {
            return false;
        }
        const char* value = bb_env("BB_V2_GPU_FLAT_PREP");
        return value != nullptr && std::strcmp(value, "verify") == 0;
    }();
    return on;
}

bool ReadyGpuFlatPrepSingleWanted() {
    static const bool on = [] {
        return ReadyGpuFlatPrepWanted() && !bb_env_off("BB_V2_GPU_FLAT_PREP_SINGLE");
    }();
    return on;
}

bool ReadyGpuFlatPrepNarrowWanted() {
    static const bool on = [] {
        return ReadyGpuFlatPrepWanted() && bb_env_on("BB_V2_GPU_FLAT_PREP_NARROW");
    }();
    return on;
}

u32 ReadyCostMode() {
    static const u32 mode = [] {
        if (!ReadyWanted()) {
            return 0u;
        }
        const char* value = bb_env("BB_V2_READY_COST");
        if (value == nullptr) {
            return 0u;
        }
        if (std::strcmp(value, "nopage") == 0) return 1u;
        if (std::strcmp(value, "nophys") == 0) return 2u;
        if (std::strcmp(value, "nohash") == 0) return 3u;
        return 0u;
    }();
    return mode;
}

bool ReadyLog() {
    static const bool on = bb_env_on("BB_V2_READY_LOG");
    return on;
}

bool ComputeEnabled() {
    static const bool enabled = [] {
        // =on routes compute by default; BB_SHADER_V2_COMPUTE=0 keeps a dispatch on the old
        // pipeline.
        const char* value = bb_shader_v2_mode();
        return std::strcmp(value, "on") == 0 && !bb_env_off("BB_SHADER_V2_COMPUTE");
    }();
    return enabled;
}

Generated Generate(const Shader::Info& info, std::span<const u32> code, u32 user_data_binding,
                   const GcnV2::Spirv::VertexStageInfo* vertex_info,
                   const GcnV2::Spirv::FragmentStageInfo* fragment_info, bool buffer_offsets,
                   const GcnV2::Spirv::FloatModes* float_modes,
                   const GcnV2::Inject::Program* injection, bool table, bool table_draw_id,
                   std::optional<bool> bindless_override, u32 subgroup_size,
                   const GcnV2::Spirv::TessellationInfo* tess,
                   const GcnV2::Spirv::GeometryInfo* geometry, bool multistage,
                   const GcnV2::Spirv::ReadyInfo* ready,
                   std::optional<bool> vsharp_writable_override) {
    const bool writable_on = vsharp_writable_override.value_or(VsharpWritableOn());
    Generated result;
    result.user_data_binding = user_data_binding;
    if (!Enabled() || !Allowed(info.pgm_hash)) {
        result.reason = "not_allowed";
        return result;
    }
    State().considered.fetch_add(1, std::memory_order_relaxed);
    const bool vertex_class = info.hw_stage == Shader::HwStage::Vertex ||
                              info.hw_stage == Shader::HwStage::Export ||
                              info.hw_stage == Shader::HwStage::Local;
    const bool fragment_class = info.hw_stage == Shader::HwStage::Fragment;
    GcnV2::Spirv::Stage stage = GcnV2::Spirv::Stage::Fragment;
    switch (info.sw_stage) {
    case Shader::SwStage::TessellationControl:
        stage = GcnV2::Spirv::Stage::Hull;
        break;
    case Shader::SwStage::TessellationEval:
        stage = GcnV2::Spirv::Stage::Domain;
        break;
    case Shader::SwStage::Geometry:
        stage = GcnV2::Spirv::Stage::Geometry;
        break;
    default:
        if (info.hw_stage == Shader::HwStage::Vertex) {
            stage = GcnV2::Spirv::Stage::Vertex;
        } else if (info.hw_stage == Shader::HwStage::Export) {
            stage = GcnV2::Spirv::Stage::Export;
        } else if (info.hw_stage == Shader::HwStage::Local) {
            stage = GcnV2::Spirv::Stage::Local;
        }
        break;
    }
    if (!vertex_class && !fragment_class && stage != GcnV2::Spirv::Stage::Hull &&
        stage != GcnV2::Spirv::Stage::Domain && stage != GcnV2::Spirv::Stage::Geometry) {
        result.reason = "stage";
        Note(false, result.reason);
        return result;
    }
    if (stage == GcnV2::Spirv::Stage::Hull || stage == GcnV2::Spirv::Stage::Domain) {
        if (tess == nullptr) {
            result.reason = "tess_state";
            Note(false, result.reason);
            return result;
        }
    }
    if (stage == GcnV2::Spirv::Stage::Geometry && geometry == nullptr) {
        result.reason = "geometry_state";
        Note(false, result.reason);
        return result;
    }
    // The push block carries 32 user-data slots. A plain VS+PS pair gives the vertex stage the
    // top and the fragment stage the bottom; a multi-stage draw's tessellation and geometry
    // stages read their record through their own Set-0 descriptor instead, so a hull, domain
    // or geometry module never shares a push slot with the fragment stage.
    // The packed record's slot direction follows the push block's stage split, which the binder
    // keys on the software stage: a vertex slot (the plain vertex, local or export program)
    // counts down from the top, the hull, domain, geometry and fragment slots count up from 0.
    const bool vertex_push = vertex_class && info.sw_stage == Shader::SwStage::Vertex;
    // The domain program runs on the hardware VS stage but is not the vertex slot: like the
    // hull and geometry stages it reads its record through Set 0 (the binder pushes no slots
    // for it, PacksUserData), so its slots never overlap the fragment stage's.
    const bool packed_user_data = vertex_push || fragment_class;
    const u32 stage_slot = GcnV2::Spirv::BindingSlot(stage);
    const bool bindless = bindless_override.value_or(BindlessWanted(info));
    // BUFFER_*_FORMAT_* takes its dfmt/nfmt from the V# the draw binds, and the module lowers
    // the format to unpack/conversion code. The old resource discovery already read those V#s
    // for this draw; find the one whose dwords the plan traced (the flat user-data locations
    // agree) and hand its sharp to the translator.
    const GcnV2::Plan::BufferFormatFetcher format_fetcher =
        [&info, stage_slot](const GcnV2::Plan::Resource& resource, Gcn::Buffer& sharp) {
            // A V# copied into the flattened user data (or held there in the first place): the
            // old resource discovery named its flat dwords. A table V# has no flat location to
            // match here: the walker copies its words to appended slots whose index this
            // translation does not know, so it is resolved through its descriptor below.
            for (const auto& buffer : info.buffers) {
                if (!buffer.is_formatted) {
                    continue;
                }
                for (u32 i = 0; i < resource.source_count && i < buffer.sharp_fetch.N; ++i) {
                    const auto& source = resource.sources[i];
                    if (source.table || source.kind != GcnV2::Plan::RefKind::UserData) {
                        continue;
                    }
                    if ((buffer.sharp_fetch.load_mask & (1u << i)) == 0 ||
                        buffer.sharp_fetch.offsets[i] != FlatIndex(source)) {
                        continue;
                    }
                    if (VsharpFmtNullOn()) {
                        const std::span<const u32> flat = info.FlatUserData();
                        return !flat.empty() && buffer.sharp_fetch.Fetch(flat.data(), &sharp);
                    }
                    sharp = buffer.GetSharp(info);
                    return sharp.Valid();
                }
            }
            // A V# in an SRT table: read its dwords through the table pointer exactly as the
            // binder will (V2BindTables::Resolve), so a table-formatted buffer lowers from the
            // same sharp the draw binds.
            const DescriptorBinding descriptor = MakeDescriptor(resource, stage_slot);
            std::array<u32, 8> dwords{};
            if (!V2BindTables::Resolve(descriptor, info.FlatUserData(), dwords)) {
                return false;
            }
            std::memcpy(&sharp, dwords.data(),
                        std::min(sizeof(sharp), size_t(descriptor.dwords) * sizeof(u32)));
            return VsharpFmtNullOn() || sharp.Valid();
        };
    GcnV2::TranslateOptions options{};
    options.exports = vertex_info != nullptr ? &vertex_info->exports : nullptr;
    options.subgroup_size = subgroup_size;
    options.user_data_binding = user_data_binding;
    options.formats = &format_fetcher;
    options.geometry = geometry;
    options.vertex = vertex_info;
    options.fragment = fragment_class ? fragment_info : nullptr;
    options.user_data_mask = packed_user_data ? info.ud_mask.mask : 0u;
    options.user_data_vertex = vertex_push;
    options.buffer_offsets = buffer_offsets;
    options.float_modes = float_modes;
    options.injection = injection;
    options.bindless = bindless;
    options.table = table;
    options.table_draw_id = table_draw_id;
    options.tess = tess;
    options.program_hash = info.pgm_hash;
    options.table_writable = writable_on;
    options.table_fmt_null = VsharpFmtNullOn();
    options.ready = ready;
    const auto cached_fe =
        V2FrontEndCache::Global().GetOrBuild(info.pgm_hash, stage, subgroup_size, code);
    GcnV2::Translation translation =
        (cached_fe != nullptr && cached_fe->front != nullptr)
            ? GcnV2::Translate(*cached_fe->front, stage, options)
            : GcnV2::Translate(code, stage, options);
    result.table = translation.table;
    result.table_draw_id = translation.table_draw_id;
    result.uses_flat_ud = translation.uses_flat_ud;
    result.motion = translation.motion;
    result.upscale = translation.upscale;
    if (!translation.ok) {
        result.reason = translation.reason;
        result.detail = translation.detail;
        Note(false, result.reason);
        return result;
    }
    if (ready != nullptr && !V2Ready::RootSpans(translation.ir, result.ready_root_mask,
                                              result.ready_root_bytes, result.reason,
                                              &result.ready_nested_srts, ready->nested_srt)) {
        return result;
    }
    if (ready != nullptr && ready->nested_srt) {
        for (const auto& ns : result.ready_nested_srts) {
            if (ns.root < 15) {
                result.ready_cpu_root_mask |= u16(1u << ns.root);
            }
        }
    }
    if (ready != nullptr && vertex_info != nullptr && !vertex_info->pulled.empty()) {
        // BB_V2_READY_VERTEX_PULL: the module reads each attribute's V# from the fetch
        // shader's table at draw time, like an S_LOAD from that root: the same CE, backing,
        // provenance and CPU-write checks must cover it.
        for (const auto& a : vertex_info->pulled) {
            if (a.sgpr_base >= 15) {
                result.reason = "ready_pull_root";
                return result;
            }
            result.ready_root_mask |= u16(1u << a.sgpr_base);
            result.ready_cpu_root_mask |= u16(1u << a.sgpr_base);
            result.ready_root_bytes[a.sgpr_base] =
                std::max(result.ready_root_bytes[a.sgpr_base], u32(a.dword_offset) * 4u + 16u);
        }
    }
    if (!GcnV2::Slice::ProgramCompatible(translation.ir, translation.plan, stage, result.reason)) {
        Note(false, result.reason);
        return result;
    }
    for (const auto& mem : translation.ir.mem) {
        if (mem.kind == GcnV2::Ir::MemKind::Interp && mem.attr < 32) {
            result.interp.inputs |= 1u << mem.attr;
            if (fragment_info != nullptr) {
                result.interp.locations[mem.attr] = fragment_info->inputs[mem.attr].location;
            }
        }
    }
    if (!BindablePlan(translation.plan, buffer_offsets, stage, writable_on, result.reason)) {
        Note(false, result.reason);
        return result;
    }
    if (multistage) {
        // The stages of one LsHs/EsGs pipeline share PushData::buf_offsets: each has its own
        // eight-entry slice, so a plan with more buffers than that is refused, not aliased.
        const u32 num_buffers = u32(std::ranges::count_if(
            translation.plan.resources, [](const GcnV2::Plan::Resource& resource) {
                return resource.kind == GcnV2::Plan::ResourceKind::Buffer;
            }));
        if (!Shader::AbiV2::MultistageBufferOffsetsFit(stage_slot, num_buffers)) {
            result.reason = "plan_buffer_offsets";
            Note(false, result.reason);
            return result;
        }
    }
    // The descriptor layout of the module, exactly as the SPIR-V generator decorated it: one
    // descriptor per Plan resource at its stage's binding range, plus the stage's own index
    // into PushData::buf_offsets for a buffer bound below its base address. The vertex range
    // sits above the old backend's, so a mixed pair's old stage cannot alias it.
    u32 buffer_ordinal = 0;
    // The module bindless arrays count every plan Image (a storage image keeps its entry) and then
    // every plan Sampler: the same dense ordinal GcnV2::Spirv::OrdinalOf gives a slot, carried so
    // the admission can name the push-block entry of each T#/S# it resolves.
    u32 plan_image_ordinal = 0;
    u32 plan_sampler_ordinal = 0;
    const auto* stage_images = fragment_class && fragment_info != nullptr
                                   ? &fragment_info->images
                                   : (vertex_info != nullptr ? &vertex_info->images : nullptr);
    const auto* stage_samplers = fragment_class && fragment_info != nullptr
                                     ? &fragment_info->samplers
                                     : (vertex_info != nullptr ? &vertex_info->samplers : nullptr);
    if (ready != nullptr) {
        result.ready_scene_mip_bias = ready->scene_mip_bias;
        if (stage_samplers != nullptr) {
            result.ready_force_degamma =
                std::ranges::any_of(*stage_samplers, [](const auto& s) { return s.force_degamma; });
        }
    }
    for (const auto& resource : translation.plan.resources) {
        using ResourceKind = GcnV2::Plan::ResourceKind;
        // A plan slot is a global resource index (images and samplers advance it too); the
        // push block's 40 offset bytes and the table row's entries count buffers instead.
        const u32 ordinal = resource.kind == ResourceKind::Buffer ? buffer_ordinal++ : 0;
        const u32 kind_ordinal =
            resource.kind == ResourceKind::Image       ? plan_image_ordinal++
            : resource.kind == ResourceKind::Sampler ? plan_sampler_ordinal++
                                                     : 0;
        if (resource.kind == ResourceKind::Constant) {
            // S_LOAD through a table pointer in the user data: the module reads the guest range
            // at the SMRD offsets, so the binder needs the pointer's flat index and the extent
            // the traced accesses cover (offset of the first dword, then the loaded words).
            result.descriptors.push_back(MakeDescriptor(resource, stage_slot));
            continue;
        }
        if (resource.kind != ResourceKind::Buffer && resource.kind != ResourceKind::Image &&
            resource.kind != ResourceKind::Sampler) {
            continue; // refused by BindablePlan
        }
        // Hull factor stores lower directly to gl_TessLevelOuter/Inner with no BufferVar or
        // V2Table access, so the store-only buffer needs no Vulkan StorageBuffer descriptor.
        if (writable_on && !translation.table &&
            VsharpBind::IsElidedHullFactorResource(resource, stage)) {
            ++result.elided_tcs_factors;
            continue;
        }
        // BB_V2_READY_GEOM_TESS: ES/GS ring loads & stores (and Hull factor stores) lower
        // directly to stage I/O and never read or write guest memory through ReadyLoad.
        if (ready != nullptr && ready->multistage &&
            GcnV2::Spirv::IsLoweredStageBufferResource(translation.ir, translation.plan, stage,
                                                       resource.slot)) {
            if (stage == GcnV2::Spirv::Stage::Hull) {
                ++result.elided_tcs_factors;
            }
            continue;
        }
        DescriptorBinding descriptor = MakeDescriptor(resource, stage_slot, ordinal);
        if (descriptor.kind == DescriptorKind::Sampler) {
            if (fragment_class) {
                descriptor.surface_uv = translation.upscale.SurfaceSampler(resource.slot);
            }
            if (ready != nullptr) {
                descriptor.apply_scene_mip_bias = GcnV2::Spirv::ResourceAppliesSceneMipBias(
                    resource, ready->scene_mip_bias, fragment_class, &translation.upscale,
                    ready->smart_mip_bias);
            }
        }
        if (descriptor.kind == DescriptorKind::StorageBuffer) {
            // BB_V2_TABLE: the shader's dense buffer ordinal, the order of the row's entries
            // (TableBufferIndex counts the same Buffer resources, elided ones included).
            descriptor.table_index = u8(ordinal);
        }
        // The translator's own bindless decision: the module of an image or sampler reads the
        // set-1 array, so the layout must not declare its slot and the binder pushes an index.
        // A stage may keep a 1-D/3-D/cube/integer image on its set-0 descriptor while the rest
        // of its images use the arrays (ImageBindlessEligible is the generator's same test).
        const GcnV2::Spirv::ImageSpecialization* image_spec =
            descriptor.kind == DescriptorKind::SampledImage && stage_images != nullptr
                ? GcnV2::Spirv::FindImageSpecialization(stage_images, resource.slot)
                : nullptr;
        const bool bindless_all =
            fragment_class && fragment_info != nullptr && fragment_info->bindless_all;
        descriptor.bindless =
            translation.bindless &&
            (descriptor.kind == DescriptorKind::Sampler ||
             (descriptor.kind == DescriptorKind::SampledImage &&
              GcnV2::Spirv::ImageBindlessEligible(resource, image_spec, bindless_all)));
        if (descriptor.bindless && descriptor.kind == DescriptorKind::SampledImage) {
            descriptor.bindless_kind = u8(GcnV2::Spirv::BindlessImageKindOf(resource, image_spec));
        } else if (descriptor.kind == DescriptorKind::SampledImage &&
                   (resource.usage & (GcnV2::Plan::UsageSample | GcnV2::Plan::UsageGather |
                                      GcnV2::Plan::UsageLoad)) != 0) {
            // The image-only census: this draw's stage reads the arrays, this image does not.
            if ((resource.usage & GcnV2::Plan::UsageStore) != 0) {
                descriptor.bindless_miss = u8(BindlessMiss::Storage);
            } else if (image_spec != nullptr && image_spec->cube) {
                descriptor.bindless_miss = u8(BindlessMiss::Cube);
            } else if (image_spec != nullptr && image_spec->dim != GcnV2::Spirv::ImageDim::Dim2D) {
                descriptor.bindless_miss = u8(BindlessMiss::Dim);
            } else if (image_spec != nullptr &&
                       image_spec->sample != GcnV2::Spirv::ImageSampleClass::Float) {
                descriptor.bindless_miss = u8(BindlessMiss::Integer);
            } else {
                descriptor.bindless_miss = u8(BindlessMiss::Other);
            }
        }
        if (ready != nullptr && (descriptor.kind == DescriptorKind::SampledImage ||
                                 descriptor.kind == DescriptorKind::Sampler)) {
            if (resource.source_count != descriptor.dwords || descriptor.dwords > 8) {
                result.reason = "ready_sharp_source";
                Note(false, result.reason);
                return result;
            }
            for (u32 i = 0; i < descriptor.dwords; ++i) {
                const auto& src = resource.sources[i];
                const bool mod_ok =
                    src.modified == 0 || (descriptor.kind == DescriptorKind::Sampler && i == 0 &&
                                          src.modified == src.benign_ops);
                const bool src_ok =
                    mod_ok &&
                    (src.table ? (src.kind == GcnV2::Plan::RefKind::UserData && src.root < 15)
                               : (src.kind == GcnV2::Plan::RefKind::UserData
                                      ? (src.offset == 0 && src.root < 16)
                                      : src.kind == GcnV2::Plan::RefKind::Immediate));
                if (!src_ok) {
                    result.reason = "ready_sharp_source";
                    Note(false, result.reason);
                    return result;
                }
            }
            for (u32 i = 0; i < descriptor.dwords && i < 8; ++i) {
                if (descriptor.source[i] < 16) {
                    result.ready_sharp_ud_mask |= u16(1u << descriptor.source[i]);
                    if (((descriptor.table_mask >> i) & 1u) != 0 && descriptor.source[i] + 1 < 16) {
                        result.ready_sharp_ud_mask |= u16(1u << (descriptor.source[i] + 1));
                    }
                }
            }
            ReadyResourceSlot slot{};
            slot.binding = descriptor;
            slot.plan_slot = resource.slot;
            slot.ordinal = kind_ordinal;
            if (descriptor.kind == DescriptorKind::SampledImage) {
                slot.expected_spec_key = GcnV2::Spirv::ReadyImageSpecKey(resource, image_spec);
                slot.bindless_kind = u8(GcnV2::Spirv::BindlessImageKindOf(resource, image_spec));
                // BB_GAME_VK_DIRECT_WITNESS_KEY only: the D1 program witness reads these; D0 keeps the old
                // (Plain2D) descriptor kind so its bindings and module cache stay unchanged.
                if (false) {
                    descriptor.bindless_kind = slot.bindless_kind;
                    slot.binding.bindless_kind = slot.bindless_kind;
                }
            } else {
                const GcnV2::Spirv::SamplerSpecialization* sampler_spec =
                    stage_samplers != nullptr
                        ? GcnV2::Spirv::FindSamplerSpecialization(stage_samplers, resource.slot)
                        : nullptr;
                slot.expected_spec_key = GcnV2::Spirv::ReadySamplerSpecKey(
                    resource, sampler_spec, descriptor.apply_scene_mip_bias);
                slot.is_depth = (descriptor.usage & u16(GcnV2::Plan::UsageCompare)) != 0;
            }
            // BB_V2_GPU_FLAT_PREP: the plan key is module content, not a property of the first
            // draw that happens to build the plan; the compute shader hashes with it.
            descriptor.ready_spec_key = slot.expected_spec_key;
            descriptor.has_ready_spec_key = true;
            slot.binding.ready_spec_key = slot.expected_spec_key;
            slot.binding.has_ready_spec_key = true;
            result.ready_resources.push_back(std::move(slot));
        }
        if (descriptor.kind == DescriptorKind::SampledImage ||
            descriptor.kind == DescriptorKind::Sampler ||
            descriptor.kind == DescriptorKind::StorageBuffer) {
            const bool cpu_read =
                descriptor.kind != DescriptorKind::StorageBuffer ||
                (descriptor.usage & u16(GcnV2::Plan::UsageFormatted)) != 0 ||
                (vertex_info != nullptr && vertex_info->motion_vectors);
            for (u32 i = 0; i < descriptor.dwords && i < 8; ++i) {
                if (((descriptor.table_mask >> i) & 1u) != 0 && descriptor.source[i] < 15) {
                    const u16 bit = u16(1u << descriptor.source[i]);
                    if (cpu_read) {
                        result.ready_cpu_root_mask |= bit;
                    }
                }
            }
        }
        result.descriptors.push_back(descriptor);
    }
    result.ready_cpu_root_mask &= result.ready_root_mask;
    result.ready_const_only_root_mask = result.ready_root_mask & ~result.ready_cpu_root_mask;
    std::string validation;
    if (!GcnV2::ValidateModule(translation.spirv, validation)) {
        result.reason = "invalid";
        std::printf("V2 on: program %016llx: invalid module: %s\n",
                    static_cast<unsigned long long>(info.pgm_hash), validation.c_str());
        // BB_SHADER_V2_SPIRV_DUMP=<dir>: the rejected module too, for spirv-val/spirv-dis. The
        // stage and a hash of the module body are in the name: one program has several modules
        // (one per draw state), and a name without them let the last rejected variant overwrite
        // the others, so two runs could disagree on the "same" program's module.
        if (const char* dir = bb_env("BB_SHADER_V2_SPIRV_DUMP")) {
            u64 body = 0xcbf29ce484222325ull;
            for (const u32 word : translation.spirv) {
                body = (body ^ word) * 0x100000001b3ull;
            }
            char path[512];
            std::snprintf(path, sizeof(path), "%s/invalid_%016llx_%s_%016llx.spv", dir,
                          static_cast<unsigned long long>(info.pgm_hash),
                          GcnV2::Spirv::StageName(stage), static_cast<unsigned long long>(body));
            if (FILE* file = std::fopen(path, "wb")) {
                std::fwrite(translation.spirv.data(), sizeof(u32), translation.spirv.size(), file);
                std::fclose(file);
            }
            std::snprintf(path, sizeof(path), "%s/invalid_%016llx_%s_%016llx.ir", dir,
                          static_cast<unsigned long long>(info.pgm_hash),
                          GcnV2::Spirv::StageName(stage), static_cast<unsigned long long>(body));
            if (FILE* file = std::fopen(path, "w")) {
                const std::string text = GcnV2::Ir::Dump(translation.ir);
                std::fwrite(text.data(), 1, text.size(), file);
                std::fclose(file);
            }
        }
        Note(false, result.reason);
        return result;
    }
    result.spirv = std::move(translation.spirv);
    result.bindless = translation.bindless;
    result.ok = true;
    Note(true, {});
    {
        // The allowlist is chosen from these lines: which programs the v2 gate accepts.
        std::scoped_lock lock{State().mutex};
        if (State().noted_generated.size() < 64 &&
            State().noted_generated.insert(HashCombine(info.pgm_hash, u64(info.hw_stage))).second) {
            std::printf("V2 on: program %016llx stage %u translated (%zu words, %zu descriptors)\n",
                        static_cast<unsigned long long>(info.pgm_hash),
                        static_cast<unsigned>(info.hw_stage), result.spirv.size(),
                        result.descriptors.size());
        }
    }
    const u64 considered = State().considered.load(std::memory_order_relaxed);
    if (considered % PrintEvery == 0) {
        std::scoped_lock lock{State().mutex};
        PrintLocked("progress");
    }
    return result;
}

void NotePair(bool used, std::string reason) {
    if (!Enabled()) {
        return;
    }
    Stats& s = State();
    if (used) {
        s.pairs_used.fetch_add(1, std::memory_order_relaxed);
        s.draws_bound.fetch_add(1, std::memory_order_relaxed);
        MaybePrintRates();
        return;
    }
    if (ByDesignFallback(reason)) {
        return; // counted by NotePairDraw, not as a refused pair
    }
    s.pairs_refused.fetch_add(1, std::memory_order_relaxed);
    s.draws_refused.fetch_add(1, std::memory_order_relaxed);
    if (reason.empty()) {
        MaybePrintRates();
        return;
    }
    {
        std::scoped_lock lock{s.mutex};
        ++s.pair_reasons[reason];
    }
    // The exit summary is lost when the run is stopped: show each class once as it appears.
    static std::mutex seen_mutex;
    static std::set<std::string> seen;
    {
        std::scoped_lock lock{seen_mutex};
        if (seen.size() < 32 && seen.insert(reason).second) {
            std::printf("V2 off: pair: %s\n", reason.c_str());
        }
    }
    MaybePrintRates();
}

void NotePairDraw(u64 vs_hash, u64 ps_hash, std::string reason) {
    if (!Enabled()) {
        return;
    }
    Stats& s = State();
    if (ByDesignFallback(reason)) {
        s.draws_fallback.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{s.mutex};
        ++s.fallback_reasons[std::move(reason)];
        return;
    }
    {
        std::scoped_lock lock{s.mutex};
        Stats::PairDraws& row = s.pair_draws[{vs_hash, ps_hash}];
        row.vs_hash = vs_hash;
        row.ps_hash = ps_hash;
        ++row.draws;
        ++row.reasons[reason];
    }
    MaybePrintRates();
}

void NoteModuleRefusal(u64 stage_hash, std::string reason) {
    Stats& s = State();
    std::scoped_lock lock{s.mutex};
    if (s.module_refusals.size() < 4096) {
        s.module_refusals.emplace(stage_hash, std::move(reason));
    }
}

ReadyResourceDetail ReadyResourceDetailOf(std::string_view refusal) noexcept {
    const auto has = [refusal](std::string_view token) {
        return refusal.find(token) != std::string_view::npos;
    };
    if (has("v#-words")) return ReadyResourceDetail::BufferWords;
    if (has("v#-write")) return ReadyResourceDetail::BufferWrite;
    if (has("v#-store")) return ReadyResourceDetail::BufferStore;
    if (has("v#-atomic")) return ReadyResourceDetail::BufferAtomic;
    if (has("v#-formatted")) return ReadyResourceDetail::BufferFormatted;
    if (has("v#-typed")) return ReadyResourceDetail::BufferTyped;
    if (has("kind=shared")) return ReadyResourceDetail::ResourceShared;
    if (has("kind=gds")) return ReadyResourceDetail::ResourceGds;
    if (has("kind=image")) return ReadyResourceDetail::ResourceImageOff;
    if (has("kind=sampler")) return ReadyResourceDetail::ResourceSamplerOff;
    if (has("kind=")) return ReadyResourceDetail::ResourceOther;
    if (has("s#-words")) return ReadyResourceDetail::SamplerWords;
    if (has("t#-words")) return ReadyResourceDetail::ImageWords;
    if (has("t#-write")) return ReadyResourceDetail::ImageWrite;
    if (has("t#-store")) return ReadyResourceDetail::ImageStore;
    if (has("t#-atomic")) return ReadyResourceDetail::ImageAtomic;
    if (has("t#-storage")) return ReadyResourceDetail::ImageStorage;
    if (has("t#-bindless")) return ReadyResourceDetail::ImageBindless;
    return ReadyResourceDetail::None;
}

const char* ReadyResourceDetailName(ReadyResourceDetail detail) noexcept {
    switch (detail) {
    case ReadyResourceDetail::None: return "none";
    case ReadyResourceDetail::BufferWords: return "v#-words";
    case ReadyResourceDetail::BufferWrite: return "v#-write";
    case ReadyResourceDetail::BufferStore: return "v#-store";
    case ReadyResourceDetail::BufferAtomic: return "v#-atomic";
    case ReadyResourceDetail::BufferFormatted: return "v#-formatted";
    case ReadyResourceDetail::BufferTyped: return "v#-typed";
    case ReadyResourceDetail::ResourceShared: return "kind=shared";
    case ReadyResourceDetail::ResourceGds: return "kind=gds";
    case ReadyResourceDetail::ResourceImageOff: return "kind=image";
    case ReadyResourceDetail::ResourceSamplerOff: return "kind=sampler";
    case ReadyResourceDetail::ResourceOther: return "kind=other";
    case ReadyResourceDetail::SamplerWords: return "s#-words";
    case ReadyResourceDetail::ImageWords: return "t#-words";
    case ReadyResourceDetail::ImageWrite: return "t#-write";
    case ReadyResourceDetail::ImageStore: return "t#-store";
    case ReadyResourceDetail::ImageAtomic: return "t#-atomic";
    case ReadyResourceDetail::ImageStorage: return "t#-storage";
    case ReadyResourceDetail::ImageBindless: return "t#-bindless";
    default: return "?";
    }
}

std::string ModuleRefusal(u64 stage_hash) {
    Stats& s = State();
    std::scoped_lock lock{s.mutex};
    const auto it = s.module_refusals.find(stage_hash);
    return it == s.module_refusals.end() ? std::string{} : it->second;
}

void PrintSummary() {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{State().mutex};
    PrintLocked("summary");
}

namespace {

std::atomic<u32> g_auto_wave32_stage_mask{0};
std::shared_mutex g_auto_wave32_mutex;
std::unordered_map<u64, u32> g_module_subgroup_sizes;
std::unordered_map<u64, u32> g_compute_program_subgroup_sizes;

} // namespace

bool AutoWave32Enabled() {
    static const bool on = bb_env_on("BB_V2_AUTO_WAVE32") != 0;
    return on;
}

void SetAutoWave32Stages(u32 sw_stage_mask) {
    g_auto_wave32_stage_mask.store(sw_stage_mask, std::memory_order_relaxed);
}

bool AutoWave32StageSupported(u32 sw_stage) {
    return sw_stage < 32 &&
           ((g_auto_wave32_stage_mask.load(std::memory_order_relaxed) >> sw_stage) & 1u) != 0;
}

void NoteModuleSubgroupSize(u64 module_key, u32 subgroup_size, bool auto_wave32) {
    if (module_key == 0 || (subgroup_size != 32 && subgroup_size != 64) || !AutoWave32Enabled()) {
        return;
    }
    const u32 recorded = (auto_wave32 && subgroup_size == 32) ? 32u : 64u;
    bool inserted = false;
    {
        std::unique_lock lock{g_auto_wave32_mutex};
        inserted = g_module_subgroup_sizes.try_emplace(module_key, recorded).second;
    }
    if (inserted) {
        Stats& s = State();
        if (recorded == 32u) {
            s.w32_modules.fetch_add(1, std::memory_order_relaxed);
        } else {
            s.w64_modules.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

bool IsWave32ModuleKey(u64 module_key) {
    if (module_key == 0 || !AutoWave32Enabled()) {
        return false;
    }
    std::shared_lock lock{g_auto_wave32_mutex};
    const auto it = g_module_subgroup_sizes.find(module_key);
    return it != g_module_subgroup_sizes.end() && it->second == 32;
}

void NoteComputeModuleSubgroupSize(u64 module_key, u64 pgm_hash, u32 subgroup_size,
                                   bool auto_wave32) {
    NoteModuleSubgroupSize(module_key, subgroup_size, auto_wave32);
    if (pgm_hash == 0 || (subgroup_size != 32 && subgroup_size != 64) || !AutoWave32Enabled()) {
        return;
    }
    const u32 recorded = (auto_wave32 && subgroup_size == 32) ? 32u : 64u;
    std::unique_lock lock{g_auto_wave32_mutex};
    g_compute_program_subgroup_sizes[pgm_hash] = recorded;
}

bool IsAutoWave32ComputeProgram(u64 pgm_hash) {
    if (pgm_hash == 0 || !AutoWave32Enabled()) {
        return false;
    }
    std::shared_lock lock{g_auto_wave32_mutex};
    const auto it = g_compute_program_subgroup_sizes.find(pgm_hash);
    return it != g_compute_program_subgroup_sizes.end() && it->second == 32;
}

void NotePipelineSubgroupSize(bool any_wave32) {
    if (!AutoWave32Enabled()) {
        return;
    }
    Stats& s = State();
    if (any_wave32) {
        s.w32_pipelines.fetch_add(1, std::memory_order_relaxed);
    } else {
        s.w64_pipelines.fetch_add(1, std::memory_order_relaxed);
    }
}

void PrintAutoWave32Summary(const char* when) {
    if (!AutoWave32Enabled()) {
        return;
    }
    Stats& s = State();
    const u64 mod_w32 = s.w32_modules.load(std::memory_order_relaxed);
    const u64 mod_w64 = s.w64_modules.load(std::memory_order_relaxed);
    const u64 pipe_w32 = s.w32_pipelines.load(std::memory_order_relaxed);
    const u64 pipe_w64 = s.w64_pipelines.load(std::memory_order_relaxed);
    std::printf("auto_wave32 (%s): modules W32=%llu W64=%llu; pipelines W32=%llu W64=%llu\n",
                when != nullptr ? when : "exit",
                static_cast<unsigned long long>(mod_w32),
                static_cast<unsigned long long>(mod_w64),
                static_cast<unsigned long long>(pipe_w32),
                static_cast<unsigned long long>(pipe_w64));
}

GcnV2::Spirv::VertexExportMap ExportMapFromRuntimeInfo(const Shader::RuntimeInfo& runtime_info) {
    using Shader::Output;
    using GcnV2::Spirv::ExportOutput;
    GcnV2::Spirv::VertexExportMap map;
    const auto& outputs = runtime_info.hw.vs.outputs;
    const u32 vectors = std::min<u32>(runtime_info.hw.vs.num_outputs, outputs.size());
    for (u32 vector = 0; vector < vectors; ++vector) {
        for (u32 component = 0; component < outputs[vector].size(); ++component) {
            const Output output = outputs[vector][component];
            GcnV2::Spirv::ExportSlot slot;
            switch (output) {
            case Output::None:
            case Output::EdgeFlag:
            case Output::KillFlag:
            case Output::GsCutFlag:
                // GCN-only flags: no Vulkan output carries them.
                break;
            case Output::PointSize:
                slot = {ExportOutput::PointSize, 0};
                break;
            case Output::RenderTargetIndex:
                slot = {ExportOutput::Layer, 0};
                break;
            case Output::ViewportIndex:
                slot = {ExportOutput::ViewportIndex, 0};
                break;
            case Output::CullDist0:
            case Output::CullDist1:
            case Output::CullDist2:
            case Output::CullDist3:
            case Output::CullDist4:
            case Output::CullDist5:
            case Output::CullDist6:
            case Output::CullDist7:
                slot = {ExportOutput::CullDistance,
                        u8(u32(output) - u32(Output::CullDist0))};
                break;
            case Output::ClipDist0:
            case Output::ClipDist1:
            case Output::ClipDist2:
            case Output::ClipDist3:
            case Output::ClipDist4:
            case Output::ClipDist5:
            case Output::ClipDist6:
            case Output::ClipDist7:
                slot = {ExportOutput::ClipDistance,
                        u8(u32(output) - u32(Output::ClipDist0))};
                break;
            default:
                break;
            }
            map.position[vector][component] = slot;
        }
    }
    return map;
}

} // namespace Vulkan::ShaderV2
