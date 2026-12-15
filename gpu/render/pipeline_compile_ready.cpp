// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/pipeline_cache.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <string_view>
#include "cp/command_processor.h"
#include "gcn/regs.h"
#include "render/pipeline_store.h"
#include "render/v2_ready.h"
#include "render/v2_ready_census.h"
#include "render/v2_ready_gate.h"
#include "render/v2_vertex_pull.h"
#include "render/shader_v2.h"
#include "common/hash.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shader/runtime_info.h"
#include "shader/v2/spirv/spirv.h"

namespace Vulkan {
namespace {
ShaderV2::ReadyRefusal RefusalFromText(std::string_view text) noexcept {
    if (text.starts_with("ready_mode")) return ShaderV2::ReadyRefusal::ReadyMode;
    if (text.starts_with("ready_resource")) return ShaderV2::ReadyRefusal::ReadyResource;
    if (text.starts_with("ready_memory")) return ShaderV2::ReadyRefusal::ReadyMemory;
    if (text.starts_with("ready_dynamic")) return ShaderV2::ReadyRefusal::ReadyDynamic;
    if (text.starts_with("ready_sharp_source")) return ShaderV2::ReadyRefusal::ReadySharpSource;
    if (text == "invalid" || text.starts_with("invalid:")) return ShaderV2::ReadyRefusal::Invalid;
    if (text.empty()) return ShaderV2::ReadyRefusal::NoModule;
    return ShaderV2::ReadyRefusal::ModuleOther;
}
} // namespace

void PipelineCache::PublishPairReady(bool) {}

const V2ProgramModule* PipelineCache::ReadyModule(const Shader::Info& info,
    std::span<const u32> code, u64 state, const GcnV2::Spirv::VertexStageInfo* vertex,
    const GcnV2::Spirv::FragmentStageInfo* fragment,
    const GcnV2::Spirv::FloatModes& modes, bool worker, u64& key,
    ShaderV2::ReadyRefusal* out_reason, bool pulled,
    const GcnV2::Spirv::TessellationInfo* tess,
    const GcnV2::Spirv::GeometryInfo* geometry, bool multistage) {
    if (out_reason != nullptr) {
        *out_reason = ShaderV2::ReadyRefusal::None;
    }
    const bool multistage_unavailable =
        multistage && (!ShaderV2::ReadyGeomTessWanted() || !V2Ready::FlatRootsUsable());
    if (suppress_ready_ || !V2Ready::Available() || multistage_unavailable ||
        !ShaderV2::Allowed(info.pgm_hash) || info.pgm_hash == 0x38d65b32ull) {
        if (out_reason != nullptr) {
            *out_reason = (!V2Ready::Available() || multistage_unavailable)
                            ? ShaderV2::ReadyRefusal::ReadyUnavailable
                        : !ShaderV2::Allowed(info.pgm_hash) ? ShaderV2::ReadyRefusal::NotAllowed
                                                            : ShaderV2::ReadyRefusal::KnownBad;
        }
        if (!worker && !suppress_ready_) {
            V2ReadyCensus::NoteProgram(info.pgm_base, info.pgm_hash, u32(info.sw_stage),
                (!V2Ready::Available() || multistage_unavailable)
                    ? V2ReadyCensus::ProgramStatus::Unavailable
                : !ShaderV2::Allowed(info.pgm_hash) ? V2ReadyCensus::ProgramStatus::NotAllowed
                                                    : V2ReadyCensus::ProgramStatus::KnownBad,
                {});
        }
        return nullptr;
    }
    const u32 eff_mrt =
        u32(info.mrt_mask) |
        (fragment != nullptr && fragment->motion_vectors ? (1u << Shader::MotionVectors::Output)
                                                         : 0u);
    const bool stage_scene_mip_bias = info.sw_stage == Shader::SwStage::Fragment &&
                                      std::popcount(eff_mrt & 0xffu) >= 5 &&
                                      ShaderV2::ReadyMipBiasWanted() &&
                                      V2Ready::SceneMipBiasActive();
    // BB_V2_READY_PULL_FLAT_ONLY: the pulled module (the recorder's draws) gets the flat-read
    // form without forcing it on the inline hardware-fetch modules. The bit is module content,
    // so the stage state and the compiled module always agree.
    const bool flat_only =
        ShaderV2::ReadyFlatOnlyWanted() || (pulled && ShaderV2::ReadyPullFlatOnlyWanted());
    state = V2Ready::StageState(state, profile.sparse_page_shift, ShaderV2::ReadyImagesWanted(),
                                ShaderV2::ReadyVerifyWanted(), stage_scene_mip_bias, multistage,
                                flat_only);
    key = PipelineStore::ShaderV2ModuleKey(
        ShaderV2::StageHash(info.pgm_hash, u32(info.sw_stage), state));
    if (!worker) CompileV2Module(info, code, state, vertex, fragment, modes,
        nullptr, false, false, tess, geometry, multistage, true, pulled);
    const auto* module = FindV2ModuleByKey(key);
    if (!module || !module->ready) {
        if (out_reason != nullptr) {
            *out_reason = RefusalFromText(ShaderV2::ModuleRefusal(key));
        }
        if (!worker) {
            V2ReadyCensus::NoteProgram(info.pgm_base, info.pgm_hash, u32(info.sw_stage),
                                       V2ReadyCensus::ProgramStatus::Refused,
                                       ShaderV2::ModuleRefusal(key));
        }
        return nullptr;
    }
    // BB_GNM_READY_CAPTURE_KEY / BB_V2_READY_DRAW_POOL: the admission looks published stages up
    // by the program address of the draw's registers (ReadStageHeader). The pipeline's
    // Shader::Info base can lag the register (the same program reused at another address), so the
    // publication names the register address whenever the program there is this stage's.
    VAddr publish_addr = info.pgm_base;
    if (!worker && liverpool != nullptr) {
        const auto* pgm = liverpool->regs.ProgramForStage(u32(info.hw_stage));
        const u32* code = pgm != nullptr ? pgm->Address<const u32*>() : nullptr;
        if (code != nullptr) {
            const Gcn::BinaryInfo* header = Gcn::DirectBinaryInfo(code);
            if (header != nullptr && header->shader_hash == info.pgm_hash) {
                publish_addr = reinterpret_cast<VAddr>(code);
            }
        }
    }
    const auto gate = [&](ShaderV2::ReadyRefusal reason, std::string_view text) {
        if (out_reason != nullptr) {
            *out_reason = reason;
        }
        if (!worker) {
            V2ReadyCensus::NoteProgram(info.pgm_base, info.pgm_hash, u32(info.sw_stage),
                                       V2ReadyCensus::ProgramStatus::GateRefused, text);
        }
        return nullptr;
    };
    const u16 ce_mask =
        V2Ready::NonReadyAdmitWanted() ? module->ready_cpu_root_mask : module->ready_root_mask;
    if (V2Ready::StageTouchesCe(ce_mask, info.UserData(), module->ready_root_bytes)) {
        if (!worker) V2Ready::NoteReadySelection(false, "ce");
        return gate(ShaderV2::ReadyRefusal::GateCe, "ce_touches");
    }
    if (!V2Ready::StageRootsBacked(module->ready_root_mask, info.UserData(),
                                   module->ready_root_bytes) ||
        !V2Ready::StageInlineBuffersBacked(module->descriptors, info.UserData())) {
        if (!worker) V2Ready::NoteReadySelection(false, "unbacked");
        return gate(ShaderV2::ReadyRefusal::GateUnbacked, "unbacked");
    }
    if (!worker) {
        sel.v2_ready_gate_states[u32(info.sw_stage)] = state;
        V2ReadyCensus::NoteProgram(info.pgm_base, info.pgm_hash, u32(info.sw_stage),
            module->ready_resources.empty()
                ? V2ReadyCensus::ProgramStatus::PublishedImageless
                : V2ReadyCensus::ProgramStatus::PublishedWithImages,
            {});
    }
    return module;
}

const V2ProgramModule* PipelineCache::ReadyVertexModule(const Shader::Info& info,
    std::span<const u32> code, u64 state, const GcnV2::Spirv::VertexStageInfo& vertex,
    const GcnV2::Spirv::FloatModes& modes, bool worker, u64& key, bool& pulled,
    ShaderV2::ReadyRefusal* out_reason) {
    pulled = false;
    GcnV2::Spirv::VertexStageInfo pulled_state;
    if (V2VertexPull::MakePulled(info, vertex, pulled_state)) {
        // Keyed under the plain state too: the plain state names the current V# formats, which
        // the pulled module does not depend on, so this only adds variants, never aliases.
        const u64 pulled_hash = HashCombine(state, ShaderV2::VertexStageHash(pulled_state));
        ShaderV2::ReadyRefusal pulled_refusal = ShaderV2::ReadyRefusal::Unknown;
        if (const auto* module = ReadyModule(info, code, pulled_hash, &pulled_state, nullptr,
                                             modes, worker, key, &pulled_refusal, true)) {
            if (out_reason != nullptr) {
                *out_reason = pulled_refusal;
            }
            pulled = true;
            static std::atomic<u32> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
                std::printf("V2 vertex pull: program %#llx, %zu attributes pulled\n",
                            (unsigned long long)info.pgm_hash, pulled_state.pulled.size());
            }
            return module;
        }
        // The pulled variant passed every module/memory gate and published itself under
        // pulled_hash, only waiting for a submission admission: keep its published gate state for
        // PlainUpgradeAdmissionOpen instead of double-publishing an unpulled variant too.
        if (pulled_refusal == ShaderV2::ReadyRefusal::GateGnm) {
            if (out_reason != nullptr) {
                *out_reason = pulled_refusal;
            }
            return nullptr;
        }
    }
    return ReadyModule(info, code, state, &vertex, nullptr, modes, worker, key, out_reason);
}
} // namespace Vulkan
