// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bine: the remembered pipeline selection (pipeline_select_memo.h). A direct draw whose
// registers still select what the previous one did gets its pipeline without rebuilding the
// key: each stage's program is checked by its hash, its info takes the draw's user data, and its
// permutation's specialization is compared with the draw's resources, as GetProgram does.
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>

#include "cp/command_processor.h"
#include "common/hash.h"
#include "render/pipeline_cache.h"
#include "vulkan/instance.h"
#include "render/pipeline_plain_upgrade.h"
#include "render/shader_v2.h"
#include "render/v2_ready.h"
#include "render/v2_ready_gate.h"
#include "render/v2_vertex_pull.h"
#include "shader/backend/bindings.h"
#include "shader/v2/inject.h"
#include "shim/bb_env.h"
#include "shader/frontend/fetch_shader.h"
#include "shim/bbport_toggles.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::SwStage;

int PipelineCache::DrawMemoMode() {
    // BB_PIPELINE_DRAW_MEMO: 0 off, 1 on (default), 2 checking (the full selection runs too and
    // the two results are compared).
    static const int mode = [] {
        int wanted = 1;
        if (const char* env = bb_env("BB_PIPELINE_DRAW_MEMO"); env != nullptr && env[0] != '\0') {
            wanted = env[0] == '0' ? 0 : (env[0] == '2' || std::strcmp(env, "verify") == 0) ? 2 : 1;
        }
        // The register key (RegsState) is the memo's key across draws: without it every draw
        // selects in full and a "check" run would compare nothing.
        if (wanted != 0 && RegsState::Mode() == 0) {
            std::printf("Pipeline draw memo: BB_PIPELINE_DRAW_MEMO needs BB_PIPELINE_MEMO=1: off\n");
            return 0;
        }
        return wanted;
    }();
    return mode;
}

namespace {
void MixU64(u64& seed, u64 value) {
    seed = HashCombine(seed, value);
}

/// The compared fields of the specialization entries, mixed one by one (no struct padding, no
/// descriptor dwords the specialization does not read: those change per draw without changing a
/// permutation). A digest equal to a variant's is what StageSpecialization::Matches would accept
/// for that variant's state, apart from the fields the register key and the program identity
/// already cover (instance step rates, list sizes, user-data mask).
void MixVsAttrib(u64& hash, const Shader::VsAttribSpecialization& entry) {
    // The divisor is the instance step rate registers, which the selection key hashes.
    MixU64(hash, u64(entry.num_class) | (u64(entry.dst_select.array[0]) << 8) |
                      (u64(entry.dst_select.array[1]) << 16) |
                      (u64(entry.dst_select.array[2]) << 24) |
                      (u64(entry.dst_select.array[3]) << 32));
}

void MixBuffer(u64& hash, const Shader::BufferSpecialization& entry) {
    MixU64(hash, u64(entry.stride) | (u64(entry.is_formatted) << 32) |
                      (u64(entry.swizzle_enable) << 33) | (u64(entry.data_format) << 34) |
                      (u64(entry.num_format) << 40) | (u64(entry.index_stride) << 44) |
                      (u64(entry.element_size) << 46) | (u64(entry.paged) << 48));
    MixU64(hash, u64(entry.dst_select.array[0]) | (u64(entry.dst_select.array[1]) << 8) |
                      (u64(entry.dst_select.array[2]) << 16) |
                      (u64(entry.dst_select.array[3]) << 24) | (u64(entry.num_conversion) << 32));
}

void MixImage(u64& hash, const Shader::ImageSpecialization& entry, bool srgb_matters) {
    MixU64(hash, u64(entry.type) | (u64(entry.is_integer) << 8) | (u64(entry.is_storage) << 9) |
                      (u64(entry.is_cube) << 10) | (u64(entry.is_srgb && srgb_matters) << 11) |
                      (u64(entry.num_conversion) << 16));
    MixU64(hash, u64(entry.dst_select.array[0]) | (u64(entry.dst_select.array[1]) << 8) |
                      (u64(entry.dst_select.array[2]) << 16) |
                      (u64(entry.dst_select.array[3]) << 24) | (u64(entry.num_bindings) << 32));
}

void MixFmask(u64& hash, const Shader::FMaskSpecialization& entry) {
    MixU64(hash, u64(entry.width) | (u64(entry.height) << 32));
}

void MixSampler(u64& hash, const Shader::SamplerSpecialization& entry) {
    MixU64(hash, u64(entry.force_unnormalized) | (u64(entry.force_degamma) << 1));
}
} // namespace

u64 PipelineCache::StageDrawSpec(const Shader::Info& info,
                                 Shader::DrawSharps* capture) const {
    using Specialization = Shader::StageSpecialization;
    u64 hash = 0x5350454344524157ull; // "SPECDRW"
    auto* sharp_buffers = capture != nullptr ? &capture->Buffers(info) : nullptr;
    // Buffers: FillBuffer's compared fields. The V#'s base address enters only through the paged
    // test, so a mesh buffer that moved does not miss.
    for (size_t i = 0; i < info.buffers.size(); ++i) {
        const auto sharp = info.buffers[i].GetSharp(info);
        if (sharp_buffers != nullptr) {
            sharp_buffers->sharps[i] = sharp;
        }
        Shader::BufferSpecialization entry{};
        if (sharp) {
            Specialization::FillBuffer(entry, info.buffers[i], sharp, profile, info.pgm_hash);
        }
        MixBuffer(hash, entry);
    }
    if (sharp_buffers != nullptr) {
        sharp_buffers->info = &info;
        sharp_buffers->count = static_cast<u32>(info.buffers.size());
        sharp_buffers->valid = true;
    }
    // An image's sRGB number format is compared only where a sampler forces degamma
    // (StageSpecialization::NormalizeSrgb), i.e. where the draw's own samplers say so.
    bool srgb_matters = false;
    for (const auto& desc : info.samplers) {
        if (const auto sharp = desc.GetSharp(info)) {
            srgb_matters |= sharp.force_degamma;
        }
    }
    for (const auto& desc : info.images) {
        const auto sharp = desc.GetSharp(info);
        Shader::ImageSpecialization entry{};
        if (sharp) {
            Specialization::FillImage(entry, desc, sharp, info);
        }
        MixImage(hash, entry, srgb_matters);
        // The v2 module's image sample class tells UInt from SInt (is_integer does not); the
        // same T# otherwise declines the view the module declares.
        MixU64(hash, sharp ? u64(::Gcn::GetNumberClass(sharp.GetNumberFmt())) : 0);
    }
    for (const auto& desc : info.fmasks) {
        const auto sharp = desc.GetSharp(info);
        Shader::FMaskSpecialization entry{};
        if (sharp) {
            Specialization::FillFmask(entry, sharp);
        }
        MixFmask(hash, entry);
    }
    for (const auto& desc : info.samplers) {
        const auto sharp = desc.GetSharp(info);
        Shader::SamplerSpecialization entry{};
        if (sharp) {
            Specialization::FillSampler(entry, sharp);
        }
        MixSampler(hash, entry);
    }
    // The vertex stage's fetch-shader attributes: FillVsAttrib's compared fields (its divisor is
    // the instance step rate registers, which the selection key hashes).
    const auto* fetch =
        info.sw_stage == SwStage::Vertex ? Shader::Gcn::ParseFetchShaderRef(info) : nullptr;
    if (fetch != nullptr) {
        auto* sharp_attribs = capture != nullptr ? &capture->vertex_attributes : nullptr;
        const bool typed_pull = ShaderV2::ReadyTypedPullWanted();
        u32 attrib_count = 0;
        for (const auto& attr : fetch->attributes) {
            const auto sharp = attr.GetSharp(info);
            if (sharp_attribs != nullptr && attrib_count < sharp_attribs->sharps.size()) {
                sharp_attribs->sharps[attrib_count] = sharp;
            }
            Shader::VsAttribSpecialization entry{};
            if (sharp) {
                entry.num_class = ::Gcn::GetNumberClass(sharp.GetNumberFmt());
                entry.dst_select = sharp.DstSelect();
            }
            MixVsAttrib(hash, entry);
            // The v2 vertex module's typed load names the exact format and conversion (two
            // formats of one number class are one v1 specialization, two v2 modules).
            MixU64(hash, sharp ? u64(sharp.GetNumberFmt()) |
                                     (u64(sharp.GetNumberConversion()) << 32)
                               : 0);
            if (typed_pull && sharp) {
                // BB_V2_READY_TYPED_PULL folds the V#'s dfmt into a pulled decoder, so the draw
                // memo must not reuse the module of another width whose number class and
                // conversion are the same (8_8_8_8 vs 16_16_16_16). Off: the old key stays.
                MixU64(hash, u64(sharp.GetDataFmt()));
            }
            ++attrib_count;
        }
        if (sharp_attribs != nullptr) {
            sharp_attribs->info = &info;
            sharp_attribs->count = attrib_count;
            sharp_attribs->valid = true;
        }
    }
    return hash;
}

u64 PipelineCache::V2StageState(const Shader::Info& info, SwStage stage,
                                std::span<const u32> code) const {
    if (!ShaderV2::Enabled()) {
        return 0;
    }
    const auto& regs = liverpool->regs;
    u64 state = 0;
    std::string reason;
    if (!ShaderV2::ModuleStageState(info, sel.runtime_infos[u32(stage)], profile,
                                    regs.vs_output_control, regs.clip_user_data, code, state,
                                    nullptr, nullptr, nullptr, reason)) {
        return 0;
    }
    return state;
}

u64 PipelineCache::FetchDrawSpec(const Shader::Gcn::FetchShaderData* fetch) {
    u64 hash = 0x4645544348444154ull; // "FETCHDAT"
    if (fetch == nullptr) {
        MixU64(hash, 0x4E4F4E45ull); // "NONE"
        return hash;
    }
    MixU64(hash, fetch->size);
    MixU64(hash, u64(u8(fetch->vertex_offset_sgpr)) | (u64(u8(fetch->instance_offset_sgpr)) << 8));
    for (const auto& attr : fetch->attributes) {
        MixU64(hash, u64(attr.semantic) | (u64(attr.dest_vgpr) << 8) |
                          (u64(attr.num_elements) << 16) | (u64(attr.sgpr_base) << 24) |
                          (u64(attr.dword_offset) << 32) | (u64(attr.instance_data) << 40) |
                          (u64(attr.inst_offset) << 48) | (u64(attr.data_format) << 56));
        MixU64(hash, attr.num_format);
    }
    return hash;
}

void PipelineCache::RememberDrawVariant(RememberedHeader& header, u64 vs_spec, u64 ps_spec,
                                        u64 fetch, const GraphicsPipeline* pipeline, u32 vs_perm,
                                        u32 ps_perm, bool motion, u64 table_formats,
                                        bool ready_checked, bool gnm_ready_checked,
                                        u64 vs_gate_state, u64 ps_gate_state,
                                        ShaderV2::ReadyRefusal ready_refusal) {
    RememberedVariant* slot = nullptr;
    bool same_state = false;
    for (size_t way = 0; way < RememberedDrawVariants; ++way) {
        RememberedVariant& candidate = header.variants[way];
        if (candidate.pipeline != nullptr &&
            candidate.pipeline->UsesReady() == pipeline->UsesReady() &&
            // The hardware-fetch draw and its pulled catalog twin share every specialization
            // input, so without the form they would overwrite each other's slot and an inline
            // draw would keep the twin (pulled) after the twin's publication.
            candidate.pipeline->VertexPulled() == pipeline->VertexPulled() &&
            candidate.vs_spec == vs_spec && candidate.ps_spec == ps_spec &&
            candidate.fetch == fetch && candidate.motion == u8(motion) &&
            candidate.table_formats == table_formats) {
            slot = &candidate;
            same_state = true;
            break;
        }
    }
    if (slot == nullptr) {
        for (size_t i = 0; i < RememberedDrawVariants; ++i) {
            const size_t way = (header.variant_clock + i) & (RememberedDrawVariants - 1);
            if (header.variants[way].pipeline == nullptr ||
                (!pipeline->UsesReady() && !header.variants[way].pipeline->UsesReady())) {
                slot = &header.variants[way];
                header.variant_clock = u8(way + 1);
                break;
            }
        }
        if (slot == nullptr) {
            slot = &header.variants[header.variant_clock++ & (RememberedDrawVariants - 1)];
        }
    }
    // BB_V2_READY_PLAIN_UPGRADE off: the upgrade fields stay zero, so remembering a variant does
    // no hash and no atomic load the off path never reads. The flag is process-constant.
    const bool upgrade = PlainUpgradeWanted();
    // The vertex-pull upgrade re-runs a full selection once per draw state; overwriting the
    // variant after that selection must not re-arm the probe, or every draw would select in full.
    const bool pull_upgrade_tried = same_state && slot->pull_upgrade_tried;
    *slot = {.vs_spec = vs_spec,
             .ps_spec = ps_spec,
             .fetch = fetch,
             .pipeline = pipeline,
             .vs_perm = vs_perm,
             .ps_perm = ps_perm,
             .motion = u8(motion),
             .table_formats = table_formats,
             .vs_gate_state = upgrade ? vs_gate_state : 0,
             .ps_gate_state = upgrade ? ps_gate_state : 0,
             .pub_gen = upgrade ? ReadyPublishGeneration(header.vs, header.ps) : 0,
             .ready_refusal = ready_refusal,
             .ready_checked = pipeline->UsesReady() || ready_checked,
             .gnm_ready_checked = pipeline->UsesReady() || gnm_ready_checked,
             .pull_upgrade_tried = pull_upgrade_tried};
    if (pipeline->UsesReady()) {
        slot->ready_fetch = ReadyFetchSpec(header.vs->info,
            Shader::Gcn::ParseFetchShaderRef(header.vs->info), nullptr);
    }
}

size_t PipelineCache::PermEntrySet(const RegsState::Key& key, u32 vs_perm, u32 ps_perm,
                                   bool motion) {
    // Both halves of the selection key and the pair of permutations: one pipeline per tuple.
    u64 v = key.low ^ (key.high * 0x9E3779B97F4A7C15ull);
    const auto mix = [&v](u64 x) {
        v ^= x + 0x9E3779B97F4A7C15ull + (v << 6) + (v >> 2);
    };
    mix(vs_perm);
    mix(ps_perm);
    mix(motion ? 1u : 0u);
    return size_t(v & (RememberedEntrySets - 1));
}

const GraphicsPipeline* PipelineCache::TryRememberedSelection() {
    // BB_FRAME_STATS: how often the selection was remembered, every 2^18 lookups.
    if (BbStats::enabled && ((remembered_hits + remembered_misses) & 0x3FFFF) == 0x3FFFF) {
        const double all = double(remembered_hits + remembered_misses);
        std::printf("Pipeline selection: %.1f%% remembered, %llu mismatches checked; misses: empty "
                    "%llu, other key %llu, stage %llu, program %llu, fetch %llu, spec %llu, motion "
                    "%llu; not remembered: stages %llu, program %llu, permutation %llu\n",
                    100.0 * double(remembered_hits) / all,
                    (unsigned long long)remembered_mismatches,
                    (unsigned long long)remembered_why[0], (unsigned long long)remembered_why[1],
                    (unsigned long long)remembered_why[2], (unsigned long long)remembered_why[3],
                    (unsigned long long)remembered_why[4], (unsigned long long)remembered_why[5],
                    (unsigned long long)remembered_why[6], (unsigned long long)remembered_why[7],
                    (unsigned long long)remembered_why[8], (unsigned long long)remembered_why[9]);
        std::printf("Pipeline selection: %llu register resets, %.1f blocks a draw looked at, %.1f "
                    "hashed\n", (unsigned long long)select_regs->resets,
                    double(select_regs->blocks_seen) / all, double(select_regs->blocks_hashed) / all);
        std::printf("Pipeline selection draw memo: %llu draws took their state's pipeline, %llu "
                    "missed (BB_PIPELINE_DRAW_MEMO=%d); plain upgrade re-asks: %llu "
                    "(probes %llu, opens %llu; BB_V2_READY_PLAIN_UPGRADE=%d)\n",
                    (unsigned long long)draw_memo_hits, (unsigned long long)draw_memo_misses,
                    DrawMemoMode(), (unsigned long long)plain_upgrade_misses,
                    (unsigned long long)plain_upgrade_probes,
                    (unsigned long long)plain_upgrade_opens, int(PlainUpgradeWanted()));
        select_regs->resets = select_regs->blocks_seen = select_regs->blocks_hashed = 0;
        remembered_why = {};
        remembered_hits = remembered_misses = 0;
        draw_memo_hits = draw_memo_misses = 0;
        plain_upgrade_misses = 0;
        plain_upgrade_probes = plain_upgrade_opens = 0;
    }
    // A loaded injection may change under a remembered pipeline. Poll the files here too (the
    // scan keeps its own 400 ms throttle; the counter only keeps the clock and the lock off the
    // per-draw path) and drop the slots on a change: the next selection rebuilds that pipeline.
    // The generation is checked even while nothing is loaded, so removing the last file also
    // drops the slots.
    static std::atomic<u32> polls{0};
    if ((polls.fetch_add(1, std::memory_order_relaxed) & 63u) == 0) {
        GcnV2::Inject::Poll();
    }
    const u64 generation = GcnV2::Inject::Generation();
    if (generation != inject_generation) {
        inject_generation = generation;
        ForgetRemembered();
    }
    const auto& regs = liverpool->regs;
    select_key = select_regs->Update(regs, liverpool->pipe_dirty);
    // Only the plain vertex-fragment configuration is remembered (RememberSelection): a geometry
    // or tessellation pass could only miss here, so it is not probed and does not count against
    // the hit rate (its calls still show as "not remembered: stages").
    if (regs.stage_enable.raw != Gcn::ShaderStageEnable::VgtStages::Vs) {
        return nullptr;
    }
    sel.motion = false;
    // As RefreshGraphicsKey has it when the stages are looked up: the targets' formats. Only the
    // color targets are read from the key here (BuildRuntimeInfo's fragment stage); the rest of
    // the key is the full selection's. Filled when the draw memo misses: its hit has no use for
    // them.
    std::memset(sel.graphics_key.color_buffers.data(), 0, sizeof(sel.graphics_key.color_buffers));
    // The program pair is looked up once per key (2 ways); the permutation pair and motion then
    // pick the pipeline (4 ways per tuple). A stage's check is the expensive part (the program's
    // SRT walk and the fetch shader parse), so it only runs while a header and its entry are not
    // both known.
    const int draw_memo_mode = DrawMemoMode();
    Shader::Backend::Bindings binding{};
    Shader::DrawSharps* capture =
        (!suppress_ready_ && Shader::DrawSharpsEnabled()) ? &Shader::CurrentDrawSharps() : nullptr;
    // The vertex program's checks before the stage matches: its refreshed info decides the
    // motion state both stages are specialized for. Returns a match_stage reason (0: ready) and
    // the params the stage match below reuses (its program and hash are checked once).
    const auto precheck_stage = [&](Program* program, u64 expected_hash, HwStage hw,
                                    std::optional<Shader::ShaderParams>& out_params) -> u32 {
        const auto* pgm = regs.ProgramForStage(u32(hw));
        if (!pgm || !pgm->Address<u32*>() || !LooksLikeProgram(pgm->Address<u32*>(), hw, true)) {
            return 2;
        }
        out_params = Gcn::GetParams(*pgm);
        if (out_params->hash != expected_hash) {
            return 3;
        }
        return RefreshProgramInfo(*program, *out_params, false) ? 0 : 4;
    };
    const auto match_stage = [&](Program* program, u64 expected_hash, HwStage hw, SwStage sw,
                                 bool refresh, u32& out_perm, std::span<const u32>& out_code,
                                 const std::optional<Shader::ShaderParams>& checked) -> u32 {
        std::optional<Shader::ShaderParams> local;
        if (!checked) {
            const auto* pgm = regs.ProgramForStage(u32(hw));
            if (!pgm || !pgm->Address<u32*>() || !LooksLikeProgram(pgm->Address<u32*>(), hw, true)) {
                return 2;
            }
            local = Gcn::GetParams(*pgm);
            if (local->hash != expected_hash) {
                return 3; // another program at that address: try the other header way
            }
        }
        // precheck_stage looked the program up and hashed it this draw
        const Shader::ShaderParams& params = checked ? *checked : *local;
        const bool vertex = sw == SwStage::Vertex;
        const auto before = binding;
        binding = Shader::Backend::StageStart(vertex, binding);
        const auto& runtime_info = BuildRuntimeInfo(sel, hw, sw);
        if (refresh && !RefreshProgramInfo(*program, params, false)) {
            return 4;
        }
        const auto* fetch_data = Shader::Gcn::ParseFetchShaderRef(program->info);
        Program::ModuleList& modules = program->modules;
        const auto matches = [&](size_t i) {
            return modules[i].spec.Matches(program->info, runtime_info, profile, binding, fetch_data,
                                           capture);
        };
        // The previous permutation first; a failed compare may have filled the snapshot with
        // parts of its specialization, so the other modules start without it.
        size_t found = modules.size();
        if (program->last_used < modules.size() && matches(program->last_used)) {
            found = program->last_used;
        } else {
            if (capture != nullptr) {
                capture->stages[u32(sw)] = {};
                if (vertex) {
                    capture->vertex_attributes = {};
                }
            }
            for (size_t i = 0; i < modules.size(); ++i) {
                if (i != program->last_used && matches(i)) {
                    found = i;
                    break;
                }
            }
        }
        if (found >= modules.size()) {
            return 5;
        }
        out_perm = u32(found);
        out_code = params.code;
        program->info.AddBindings(binding);
        program->last_used = found;
        if (vertex) {
            binding = before;
        }
        return 0;
    };
    const size_t header_base = (select_key.low & (RememberedHeaderSets - 1)) * RememberedHeaderWays;
    bool any_header = false;
    bool matched_key = false;
    bool filled_targets = false;
    u32 reason = 2;
    for (size_t way = 0; way < RememberedHeaderWays; ++way) {
        RememberedHeader& h = remembered_headers[header_base + way];
        any_header |= h.valid;
        if (!h.valid || !(h.key == select_key)) {
            continue;
        }
        matched_key = true;
        if (const auto* ready = TryReadySelection(h, capture)) return ready;
        if (capture != nullptr) {
            // A failed way filled the snapshot with parts of its specialization; the next way
            // must compare against its own captures.
            capture->Reset();
        }
        binding = {};
        u32 ps_perm = ~0u;
        u32 vs_perm = ~0u;
        std::span<const u32> ps_code;
        std::span<const u32> vs_code;
        u32 way_reason = 2;
        // Both stages' programs and refreshed infos: motion (decided from the vertex program's
        // resources, `sel.motion` both stages are specialized for) and the draw memo's
        // fingerprints read them before any match. A stage's match below reuses them.
        std::optional<Shader::ShaderParams> ps_params;
        std::optional<Shader::ShaderParams> vs_params;
        u32 ps_status = 0;
        u32 vs_status = 0;
        if (h.ps != nullptr) {
            ps_status = precheck_stage(h.ps, h.ps_hash, HwStage::Fragment, ps_params);
        } else {
            const auto* pgm = regs.ProgramForStage(u32(HwStage::Fragment));
            if (pgm != nullptr && pgm->Address<u32*>() != nullptr) {
                reason = 3; // the key hashes the PS program: this way is another pair's
                continue;
            }
        }
        bool motion = false;
        if (h.vs != nullptr) {
            vs_status = precheck_stage(h.vs, h.vs_hash, HwStage::Vertex, vs_params);
            motion = vs_status == 0 && MotionPossible(regs) && MotionWanted(&h.vs->info);
        } else {
            const auto* pgm = regs.ProgramForStage(u32(HwStage::Vertex));
            if (pgm != nullptr && pgm->Address<u32*>() != nullptr) {
                reason = 3;
                continue;
            }
        }
        sel.motion = motion;
        // The draw memo: the programs, the registers and every dword the stage matches read
        // (the V#/T#/S# tables and the fetch shader) still name a selection this state made
        // before: take its pipeline without the matches. The fingerprint also resolves the
        // draw's V#s into the snapshot the ring copies and vertex streams read, as Matches
        // would.
        bool have_spec = false;
        u64 vs_spec = 0, ps_spec = 0, fetch_spec = 0, spec_table_formats = 0;
        if (draw_memo_mode != 0 && h.vs != nullptr && vs_status == 0 &&
            (h.ps == nullptr || ps_status == 0)) {
            vs_spec = StageDrawSpec(h.vs->info, capture);
            ps_spec = h.ps != nullptr ? StageDrawSpec(h.ps->info, capture) : 0;
            fetch_spec = FetchDrawSpec(Shader::Gcn::ParseFetchShaderRef(h.vs->info));
            // The v2 modules lower the formats of the V#s the shader reads from constant tables;
            // those come from the draw's flattened user data, which the register key ignores.
            // The entry below names them, so a memo hit must name them too.
            spec_table_formats = ShaderV2::TableFormatsState(h.vs->info, vs_params->code);
            if (h.ps != nullptr) {
                spec_table_formats =
                    HashCombine(spec_table_formats,
                                ShaderV2::TableFormatsState(h.ps->info, ps_params->code));
            }
            have_spec = true;
            // BB_V2_READY_PLAIN_UPGRADE: a Ready variant and the plain pipeline of the same
            // selection state are remembered in different ways (RememberDrawVariant keeps the
            // UsesReady kind apart), so the plain one can come first in the way order. When a
            // Ready sibling of the key exists, ask its draw-time gate here instead of probing
            // the plain copy: the gate names the admission (and every other refusal) of this
            // draw, and the full selection would not take the sibling anyway while it refuses.
            // The vertex sharp set is not part of the memo key, so the sibling's ReadyFetchSpec
            // is compared first; a mismatch means this draw is another specialization.
            bool skip_upgrade = false;
            if (PlainUpgradeWanted() && !suppress_ready_ && V2Ready::Available()) {
                RememberedVariant* plain_sibling = nullptr;
                RememberedVariant* ready_sibling = nullptr;
                for (size_t variant = 0; variant < RememberedDrawVariants; ++variant) {
                    RememberedVariant& v = h.variants[variant];
                    if (v.pipeline == nullptr || v.vs_spec != vs_spec || v.ps_spec != ps_spec ||
                        v.fetch != fetch_spec || v.motion != u8(motion) ||
                        v.table_formats != spec_table_formats) {
                        continue;
                    }
                    if (v.pipeline->UsesReady()) {
                        if (ready_sibling == nullptr) {
                            ready_sibling = &v;
                        }
                    } else if (plain_sibling == nullptr) {
                        plain_sibling = &v;
                    }
                }
                if (plain_sibling != nullptr && ready_sibling != nullptr) {
                    const auto* fetch = Shader::Gcn::ParseFetchShaderRef(h.vs->info);
                    const u64 ready_fetch = ReadyFetchSpec(h.vs->info, fetch, nullptr);
                    if (ready_sibling->ready_fetch == ready_fetch &&
                        ready_sibling->vs_perm < h.vs->modules.size() &&
                        (h.ps == nullptr || ready_sibling->ps_perm < h.ps->modules.size()) &&
                        V2Ready::PipelineAllowed(*ready_sibling->pipeline)) {
                        RememberedVariant& v = *ready_sibling;
                        sel.motion = v.motion != 0;
                        ++remembered_hits;
                        ++draw_memo_hits;
                        return v.pipeline;
                    }
                    // The sibling is another vertex-sharp specialization or its gate refuses
                    // now: a plain probe would repeat the same refused full selection on every
                    // hit. The generation check in the loop below still catches a new
                    // publication, and the gate is asked again on the next hit.
                    skip_upgrade = true;
                }
            }
            // BB_V2_READY_TYPED_PULL: a pulled Ready module folds each attribute's V# format
            // into its decoder, so the draw memo's vs_spec (StageDrawSpec mixes that dfmt under
            // the same switch) already names it. The fetched sharp set is asked here too: the
            // memo key is the cheap dword set, and a variant remembered for another dfmt must
            // not hand this draw the wrong folded decoder. Kept lazy: only a Ready pulled
            // variant asks for it.
            u64 pulled_ready_fetch = 0;
            const bool want_pull = V2VertexPull::Wanted();
            for (size_t variant = 0; variant < RememberedDrawVariants; ++variant) {
                RememberedVariant& v = h.variants[variant];
                // The variant holds one pipeline for one full stage state: the descriptors and
                // fetch shader, the permutation pair, motion and the v2 table formats.
                if (v.pipeline == nullptr || v.vs_spec != vs_spec || v.ps_spec != ps_spec ||
                    v.fetch != fetch_spec || v.motion != u8(motion) ||
                    v.table_formats != spec_table_formats) {
                    continue;
                }
                // A catalog publication wants the pulled form, an inline draw the hardware
                // fetch: a remembered variant of the other form misses once (the full
                // selection then builds the requested one, or the draw keeps this one when
                // the translator cannot build it).
                const bool other_form = v.pipeline->UsesReady() &&
                                        v.pipeline->VertexPulled() != want_pull;
                if (other_form && V2VertexPull::CatalogWanted() && !v.pull_upgrade_tried) {
                    v.pull_upgrade_tried = true;
                    ++remembered_misses;
                    return nullptr;
                }
                if (other_form) {
                    continue;
                }
                if (v.pipeline->UsesReady() && v.pipeline->VertexPulled() &&
                    ShaderV2::ReadyTypedPullWanted()) {
                    if (pulled_ready_fetch == 0) {
                        pulled_ready_fetch = ReadyFetchSpec(
                            h.vs->info, Shader::Gcn::ParseFetchShaderRef(h.vs->info), nullptr);
                    }
                    if (v.ready_fetch != pulled_ready_fetch) {
                        continue;
                    }
                }
                if (v.vs_perm >= h.vs->modules.size() ||
                    (h.ps != nullptr && v.ps_perm >= h.ps->modules.size())) {
                    continue;
                }
                if (suppress_ready_ && v.pipeline->UsesReady()) continue;
                if (!V2Ready::PipelineAllowed(*v.pipeline)) continue;
                if (!suppress_ready_ && !v.pipeline->UsesReady() &&
                    (!motion || ShaderV2::ReadyMotionWanted()) && V2Ready::Available()) {
                    // BB_V2_READY_PLAIN_UPGRADE: a Ready variant of one of the pair's stages was
                    // published after this plain pipeline was remembered, or this draw's own
                    // admission already names both v2 stages: run the full selection once, whose
                    // Ready module and draw-time gate decide (the gate re-asks the admission; the
                    // flag off adds only the cached bool). The slot memo keeps one slot from
                    // re-asking the same plain variant.
                    if (PlainUpgradeWanted()) {
                        bool due = PlainUpgradeDue(v.pub_gen, ReadyPublishGeneration(h.vs, h.ps));
                        if (!due && !skip_upgrade &&
                            PlainUpgradeAdmissionDue(v.admit_asked_seq,
                                                     0)) {
                            ++plain_upgrade_probes;
                            due = PlainUpgradeAdmissionOpen(*v.pipeline, v.vs_gate_state,
                                                            v.ps_gate_state, v.ready_refusal);
                            plain_upgrade_opens += due ? 1 : 0;
                        }
                        if (due) {
                            ++remembered_misses;
                            ++plain_upgrade_misses;
                            return nullptr;
                        }
                    }
                    if (!v.ready_checked) {
                        v.ready_checked = true;
                        ++remembered_misses;
                        return nullptr;
                    }
                    if (!v.gnm_ready_checked && false) {
                        v.gnm_ready_checked = true;
                        ++remembered_misses;
                        return nullptr;
                    }
                }
                sel.motion = v.motion != 0;
                ++remembered_hits;
                ++draw_memo_hits;
                return v.pipeline;
            }
            ++draw_memo_misses;
        }
        if (!filled_targets) {
            FillColorTargets(
                regs, sel.graphics_key,
                false && instance.IsDynamicColorWriteMaskSupported());
            filled_targets = true;
        }
        // The stage order of RememberSelection: Fragment first, then Vertex. A stage whose
        // program check above failed (another program at the address, or a fetch shader that
        // does not decode) must not run a match against the stale info: the prechecked params
        // would skip the hash check and the way could select the old program's pipeline.
        if (h.ps != nullptr) {
            if (ps_status != 0) {
                if (ps_status == 2) {
                    h.valid = false; // the memory the program was in holds something else
                }
                reason = ps_status;
                continue;
            }
            if ((way_reason = match_stage(h.ps, h.ps_hash, HwStage::Fragment, SwStage::Fragment,
                                          false, ps_perm, ps_code, ps_params)) != 0) {
                if (way_reason == 2) {
                    h.valid = false;
                }
                reason = way_reason;
                continue;
            }
        }
        if (h.vs != nullptr) {
            if (vs_status != 0) {
                if (vs_status == 2) {
                    h.valid = false;
                }
                reason = vs_status;
                continue;
            }
            if ((way_reason = match_stage(h.vs, h.vs_hash, HwStage::Vertex, SwStage::Vertex,
                                          false, vs_perm, vs_code, vs_params)) != 0) {
                if (way_reason == 2) {
                    h.valid = false;
                }
                reason = way_reason;
                continue;
            }
        }
        // The pipeline the pair selected for this permutation pair and motion state. v2 stages
        // share one GraphicsPipeline across many v1 permutations: the entry, not the programs,
        // names it.
        // The formatted V#s the stages read from constant tables are module content the
        // permutations do not name (ShaderV2::TableFormatsState); zero for most programs. The
        // memo computed the same pair from the same params above.
        u64 table_formats = spec_table_formats;
        if (!have_spec) {
            if (h.vs != nullptr) {
                table_formats = ShaderV2::TableFormatsState(h.vs->info, vs_code);
            }
            if (h.ps != nullptr) {
                table_formats = HashCombine(table_formats,
                                            ShaderV2::TableFormatsState(h.ps->info, ps_code));
            }
        }
        // The v1 permutations name what StageSpecialization::Matches compares, not the v2
        // module's own fields (a T#'s UInt/SInt class, a fetch attribute's exact number format
        // and conversion): two draws equal there can still need different v2 modules. Compare
        // the module state the full selection keys the stages with.
        const u64 vs_v2_state =
            h.vs != nullptr ? V2StageState(h.vs->info, SwStage::Vertex, vs_code) : 0;
        const u64 ps_v2_state =
            h.ps != nullptr ? V2StageState(h.ps->info, SwStage::Fragment, ps_code) : 0;
        const size_t entry_base =
            PermEntrySet(select_key, vs_perm, ps_perm, motion) * RememberedEntryWays;
        RememberedEntry* ready_entry = nullptr;
        RememberedEntry* fallback_entry = nullptr;
        // BB_V2_READY_TYPED_PULL: a pulled Ready module folds each fetched V#'s dfmt, which
        // vs_v2_state (number format and conversion only) does not name; ask the fetched sharp
        // set as the Ready variants do. Kept lazy: only a Ready pulled entry asks.
        bool pulled_fetch_known = false;
        u64 pulled_fetch = 0;
        const bool want_pull = V2VertexPull::Wanted();
        for (size_t entry_way = 0; entry_way < RememberedEntryWays; ++entry_way) {
            RememberedEntry& e = remembered_entries[entry_base + entry_way];
            if (e.pipeline == nullptr || !(e.key == select_key) || e.vs != h.vs ||
                e.ps != h.ps || e.vs_perm != vs_perm || e.ps_perm != ps_perm ||
                e.motion != u8(motion) || e.table_formats != table_formats ||
                e.vs_v2_state != vs_v2_state || e.ps_v2_state != ps_v2_state ||
                e.pipeline->VertexPulled() != want_pull) {
                continue;
            }
            // The form is part of the match, so an entry of the other form cannot answer this
            // caller: the loop misses and the full selection builds the requested one.
            if (ShaderV2::ReadyTypedPullWanted() && h.vs != nullptr &&
                e.pipeline->UsesReady() && e.pipeline->VertexPulled()) {
                if (!pulled_fetch_known) {
                    pulled_fetch = ReadyFetchSpec(
                        h.vs->info, Shader::Gcn::ParseFetchShaderRef(h.vs->info), nullptr);
                    pulled_fetch_known = true;
                }
                if (e.ready_fetch != pulled_fetch) {
                    continue;
                }
            }
            if (suppress_ready_ && e.pipeline->UsesReady()) continue;
            if (!V2Ready::PipelineAllowed(*e.pipeline)) continue;
            if (e.pipeline->UsesReady()) {
                ready_entry = &e;
                break;
            }
            if (fallback_entry == nullptr) {
                fallback_entry = &e;
            }
        }
        if (RememberedEntry* chosen = ready_entry != nullptr ? ready_entry : fallback_entry) {
            if (!suppress_ready_ && !chosen->pipeline->UsesReady() &&
                (!motion || ShaderV2::ReadyMotionWanted()) && V2Ready::Available()) {
                // The same re-ask as a remembered variant: a Ready publication of either stage
                // since this entry was built, or this draw's admission, runs the full selection
                // once (see the variant loop).
                if (PlainUpgradeWanted()) {
                    bool due =
                        PlainUpgradeDue(chosen->pub_gen, ReadyPublishGeneration(chosen->vs, chosen->ps));
                    if (!due && PlainUpgradeAdmissionDue(chosen->admit_asked_seq,
                                                         0)) {
                        ++plain_upgrade_probes;
                        due = PlainUpgradeAdmissionOpen(*chosen->pipeline, chosen->vs_gate_state,
                                                        chosen->ps_gate_state,
                                                        chosen->ready_refusal);
                        plain_upgrade_opens += due ? 1 : 0;
                    }
                    if (due) {
                        ++remembered_misses;
                        ++plain_upgrade_misses;
                        return nullptr;
                    }
                }
                if (!chosen->ready_checked) {
                    chosen->ready_checked = true;
                    ++remembered_misses;
                    return nullptr;
                }
                if (!chosen->gnm_ready_checked && false) {
                    chosen->gnm_ready_checked = true;
                    ++remembered_misses;
                    return nullptr;
                }
            }
            sel.motion = motion;
            ++remembered_hits;
            if (have_spec) {
                RememberDrawVariant(h, vs_spec, ps_spec, fetch_spec, chosen->pipeline, vs_perm,
                                    ps_perm, motion, table_formats, chosen->ready_checked,
                                    chosen->gnm_ready_checked, chosen->vs_gate_state,
                                    chosen->ps_gate_state, chosen->ready_refusal);
            }
            return chosen->pipeline;
        }
        // An unseen (permutation pair, motion) tuple: the full selection runs once and
        // RememberSelection inserts it.
        reason = 6;
    }
    ++remembered_misses;
    if (matched_key) {
        ++remembered_why[reason];
    } else {
        ++remembered_why[any_header ? 1 : 0];
    }
    return nullptr;
}

void PipelineCache::ForgetRemembered() {
    if (remembered_headers) {
        for (size_t i = 0; i < RememberedHeaderSlots; ++i) {
            remembered_headers[i] = {};
        }
        remembered_header_clock.fill(0);
    }
    if (remembered_entries) {
        for (size_t i = 0; i < RememberedEntrySlots; ++i) {
            remembered_entries[i] = {};
        }
        remembered_entry_clock.fill(0);
    }
}

void PipelineCache::RememberSelection(const GraphicsPipeline* pipeline) {
    if (suppress_ready_) {
        return;
    }
    const auto& regs = liverpool->regs;
    // The plain vertex-fragment configuration (the hardware stages of most draws); geometry and
    // tessellation stages take the full selection.
    if (regs.stage_enable.raw != Gcn::ShaderStageEnable::VgtStages::Vs) {
        ++remembered_why[7];
        return;
    }
    Program* ps_prog = nullptr;
    Program* vs_prog = nullptr;
    u64 ps_hash = 0, vs_hash = 0;
    u32 ps_perm = ~0u, vs_perm = ~0u;
    u64 ps_formats = 0, vs_formats = 0;
    u64 ps_v2_state = 0, vs_v2_state = 0;
    for (const auto [hw, sw] : {std::pair{HwStage::Fragment, SwStage::Fragment},
                                std::pair{HwStage::Vertex, SwStage::Vertex}}) {
        const auto* info = sel.infos[u32(sw)];
        if (!info) {
            continue;
        }
        const auto* pgm = regs.ProgramForStage(u32(hw));
        if (!pgm || !pgm->Address<u32*>() || !Gcn::DirectBinaryInfo(pgm->Address<u32*>())) {
            ++remembered_why[8];
            return;
        }
        const Shader::ShaderParams params = Gcn::GetParams(*pgm);
        const u64 hash = params.hash;
        const auto found = program_cache.find(hash);
        if (found == program_cache.end()) {
            ++remembered_why[8];
            return;
        }
        Program* program = found.value().get();
        // The permutation GetProgram took is the one it noted last.
        if (&program->info != info || program->last_used >= program->modules.size()) {
            ++remembered_why[9];
            return;
        }
        // A v2 stage bound another module: the pipeline key names it (its stage hash is the
        // versioned v2 module key), and the old permutation still backs the stage's Info and
        // draw-state check at replay.
        const GraphicsPipelineKey& pipeline_key = pipeline->GetGraphicsKey();
        bool module_ok;
        if ((pipeline_key.v2_stages & (1u << u32(sw))) != 0) {
            const auto* module = FindV2ModuleByKey(pipeline_key.stage_hashes[u32(sw)]);
            module_ok = module != nullptr && module->module == sel.modules[u32(sw)];
        } else {
            module_ok = program->modules[program->last_used].module == sel.modules[u32(sw)];
        }
        if (!module_ok) {
            ++remembered_why[9];
            return;
        }
        const u64 v2_state = V2StageState(program->info, sw, params.code);
        if (sw == SwStage::Fragment) {
            ps_prog = program;
            ps_formats = ShaderV2::TableFormatsState(program->info, params.code);
            ps_v2_state = v2_state;
            ps_hash = hash;
            ps_perm = u32(program->last_used);
        } else {
            vs_prog = program;
            vs_formats = ShaderV2::TableFormatsState(program->info, params.code);
            vs_v2_state = v2_state;
            vs_hash = hash;
            vs_perm = u32(program->last_used);
        }
    }
    if (vs_prog == nullptr) {
        // A Vs-mode draw without a vertex program (its memory held none): not remembered.
        ++remembered_why[8];
        return;
    }
    // As TryRememberedSelection hashes them: the vertex stage, then the fragment stage.
    const u64 table_formats =
        ps_prog != nullptr ? HashCombine(vs_formats, ps_formats) : vs_formats;
    RememberedHeader* header = nullptr;
    const size_t header_set = select_key.low & (RememberedHeaderSets - 1);
    const size_t header_base = header_set * RememberedHeaderWays;
    for (size_t way = 0; way < RememberedHeaderWays; ++way) {
        RememberedHeader& h = remembered_headers[header_base + way];
        if (h.valid && h.key == select_key && h.vs == vs_prog && h.ps == ps_prog) {
            header = &h;
            break;
        }
    }
    if (header == nullptr) {
        // A slot of another pair (or an invalid one): its learned draw variants are not this
        // pair's states.
        header = &remembered_headers[header_base +
                                     (remembered_header_clock[header_set]++ &
                                      (RememberedHeaderWays - 1))];
        *header = {};
    }
    // The same pair's header keeps the variants learned for its other draw states.
    header->key = select_key;
    header->ps = ps_prog;
    header->ps_hash = ps_hash;
    header->vs = vs_prog;
    header->vs_hash = vs_hash;
    header->valid = true;
    // The same pipeline selected again (the common case) updates its entry in place; otherwise
    // round-robin within the set keeps the pairs that share a select_key.
    const bool motion = sel.motion;
    const bool ready_eligible = !motion || ShaderV2::ReadyMotionWanted();
    const bool ready_checked = pipeline->UsesReady() || (ready_eligible && V2Ready::Available());
    const bool gnm_ready_checked =
        pipeline->UsesReady() ||
        (ready_eligible && V2Ready::Available() && false);
    // The upgrade probe asks the admission with the same state the Ready module gated: the gate
    // state is a process-constant transform of the stage state, so the entry remembers it and a
    // plain hit does not rehash per draw. With the flag off the field stays zero and remembering
    // pays neither the hash nor the publication load.
    const bool upgrade = PlainUpgradeWanted();
    const auto gate_state = [this](u64 raw, bool scene_mip_bias) {
        return raw != 0 ? V2Ready::StageState(raw, profile.sparse_page_shift,
                                              ShaderV2::ReadyImagesWanted(),
                                              ShaderV2::ReadyVerifyWanted(), scene_mip_bias,
                                              false, ShaderV2::ReadyFlatOnlyWanted())
                        : 0;
    };
    const bool ps_scene_mip_bias =
        std::popcount(pipeline->GetGraphicsKey().mrt_mask & 0xffu) >= 5 &&
        ShaderV2::ReadyMipBiasWanted() && V2Ready::SceneMipBiasActive();
    const u64 vs_gate_state =
        upgrade ? (sel.v2_ready_gate_states[u32(SwStage::Vertex)] != 0
                       ? sel.v2_ready_gate_states[u32(SwStage::Vertex)]
                       : gate_state(vs_v2_state, false))
                : 0;
    const u64 ps_gate_state =
        upgrade ? (sel.v2_ready_gate_states[u32(SwStage::Fragment)] != 0
                       ? sel.v2_ready_gate_states[u32(SwStage::Fragment)]
                       : gate_state(ps_v2_state, ps_scene_mip_bias))
                : 0;
    const ShaderV2::ReadyRefusal refusal =
        sel.ready_refusal != ShaderV2::ReadyRefusal::Unknown ? sel.ready_refusal
                                                             : pipeline->ReadyRefusal();
    if (DrawMemoMode() != 0) {
        // The draw memo's next hit takes these stage states straight to `pipeline`.
        const u64 vs_spec = StageDrawSpec(vs_prog->info, nullptr);
        const u64 ps_spec = ps_prog != nullptr ? StageDrawSpec(ps_prog->info, nullptr) : 0;
        const u64 fetch_spec = FetchDrawSpec(Shader::Gcn::ParseFetchShaderRef(vs_prog->info));
        RememberDrawVariant(*header, vs_spec, ps_spec, fetch_spec, pipeline, vs_perm, ps_perm,
                            motion, table_formats, ready_checked, gnm_ready_checked, vs_gate_state,
                            ps_gate_state, refusal);
    }
    const size_t entry_set = PermEntrySet(select_key, vs_perm, ps_perm, motion);
    const size_t entry_base = entry_set * RememberedEntryWays;
    // BB_V2_READY_TYPED_PULL: a pulled Ready module folds the draw's V# format, so an entry of
    // one names the fetched sharp set like its Ready variant does (0 for every other pipeline).
    const u64 ready_fetch =
        ShaderV2::ReadyTypedPullWanted() && pipeline->UsesReady() && pipeline->VertexPulled()
            ? ReadyFetchSpec(vs_prog->info,
                             Shader::Gcn::ParseFetchShaderRef(vs_prog->info), nullptr)
            : 0;
    for (size_t way = 0; way < RememberedEntryWays; ++way) {
        RememberedEntry& e = remembered_entries[entry_base + way];
        if (e.pipeline != nullptr && e.pipeline->UsesReady() == pipeline->UsesReady() &&
            e.pipeline->VertexPulled() == pipeline->VertexPulled() &&
            e.key == select_key && e.vs == vs_prog && e.ps == ps_prog &&
            e.vs_perm == vs_perm && e.ps_perm == ps_perm && e.motion == u8(motion) &&
            e.table_formats == table_formats && e.vs_v2_state == vs_v2_state &&
            e.ps_v2_state == ps_v2_state && e.ready_fetch == ready_fetch) {
            e.pipeline = pipeline;
            e.pub_gen = upgrade ? ReadyPublishGeneration(vs_prog, ps_prog) : 0;
            e.admit_asked_seq = 0;
            e.vs_gate_state = vs_gate_state;
            e.ps_gate_state = ps_gate_state;
            e.ready_refusal = refusal;
            e.ready_checked = ready_checked;
            e.gnm_ready_checked = gnm_ready_checked;
            return;
        }
    }
    remembered_entries[entry_base +
                       (remembered_entry_clock[entry_set]++ & (RememberedEntryWays - 1))] =
        {.key = select_key,
         .vs = vs_prog,
         .ps = ps_prog,
         .vs_perm = vs_perm,
         .ps_perm = ps_perm,
         .motion = u8(motion),
         .table_formats = table_formats,
         .vs_v2_state = vs_v2_state,
         .ps_v2_state = ps_v2_state,
         .ready_fetch = ready_fetch,
         .vs_gate_state = vs_gate_state,
         .ps_gate_state = ps_gate_state,
         .pipeline = pipeline,
         .pub_gen = upgrade ? ReadyPublishGeneration(vs_prog, ps_prog) : 0,
         .ready_refusal = refusal,
         .ready_checked = ready_checked,
         .gnm_ready_checked = gnm_ready_checked};
}

} // namespace Vulkan
