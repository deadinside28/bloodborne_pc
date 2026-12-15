// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/pipeline_cache.h"
#include <cstring>
#include <tuple>
#include "common/hash.h"
#include "cp/command_processor.h"
#include "render/shader_v2.h"
#include "render/v2_bind_tables.h"
#include "render/v2_ready.h"
#include "render/v2_vertex_pull.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shader/draw_sharps.h"
#include "shim/bb_env.h"
#include "upscale/motion_history.h"

namespace Vulkan {
u64 PipelineCache::ReadyFetchSpec(const Shader::Info& info,
    const Shader::Gcn::FetchShaderData* fetch, Shader::DrawSharps* capture) const {
    u64 hash = FetchDrawSpec(fetch);
    u32 count = 0;
    if (fetch) for (const auto& attr : fetch->attributes) {
        const auto sharp = attr.GetSharp(info);
        u32 word3 = 0;
        std::memcpy(&word3, reinterpret_cast<const u8*>(&sharp) + 12, 4);
        hash = HashCombine(hash, u64(word3));
        hash = HashCombine(hash, u64(sharp.GetNumberFmt()) | (u64(sharp.GetNumberConversion()) << 32));
        if (capture && count < capture->vertex_attributes.sharps.size()) {
            capture->vertex_attributes.sharps[count] = sharp;
        }
        ++count;
    }
    if (capture) {
        capture->vertex_attributes.info = &info;
        capture->vertex_attributes.count = count;
        capture->vertex_attributes.valid = true;
    }
    return hash;
}

const GraphicsPipeline* PipelineCache::TryReadySelection(RememberedHeader& h,
    Shader::DrawSharps* capture) {
    if (suppress_ready_ || !V2Ready::Available() || sel.indirect || !h.vs) return nullptr;
    const GraphicsPipeline* first_ready = nullptr;
    for (const auto& v : h.variants) {
        if (v.pipeline && v.pipeline->UsesReady()) {
            first_ready = v.pipeline;
            break;
        }
    }
    if (!first_ready) return nullptr;
    const auto& regs = liverpool->regs;
    for (auto [program, hash, hw] : {
        std::tuple{h.vs, h.vs_hash, Shader::HwStage::Vertex},
        std::tuple{h.ps, h.ps_hash, Shader::HwStage::Fragment}}) {
        const auto* pgm = regs.ProgramForStage(u32(hw));
        if (!program) {
            if (pgm && pgm->Address<u32*>()) return nullptr;
            continue;
        }
        if (!pgm || !pgm->Address<u32*>() || !LooksLikeProgram(pgm->Address<u32*>(), hw, true)) return nullptr;
        const auto params = Gcn::GetParams(*pgm);
        if (params.hash != hash) return nullptr;
        program->info.pgm_base = params.Base();
        program->info.user_data = params.user_data;
    }
    bool motion = false;
    if (MotionPossible(regs)) {
        static const bool all_motion = bb_env_on("BB_OBJECT_MOTION_ALL");
        if (all_motion) {
            motion = true;
        } else {
            const auto ud = h.vs->info.UserData();
            for (const auto& desc : first_ready->V2Descriptors(u32(Shader::SwStage::Vertex))) {
                if (desc.kind != ShaderV2::DescriptorKind::StorageBuffer) {
                    continue;
                }
                std::array<u32, 8> words{};
                if (!V2BindTables::Resolve(desc, ud, words)) {
                    continue;
                }
                Gcn::Buffer sharp{};
                std::memcpy(&sharp, words.data(), sizeof(sharp));
                if (sharp.Valid() && sharp.GetStride() == 16 &&
                    Motion::ClassifyBuffer(sharp.GetSize()) != Motion::BufferRole::Other) {
                    motion = true;
                    break;
                }
            }
        }
    }
    if (motion && !ShaderV2::ReadyMotionWanted()) return nullptr;
    if (h.vs->info.has_fetch_shader && program_write_sync) {
        const auto* code = Shader::Gcn::GetFetchShaderCode(h.vs->info, h.vs->info.fetch_shader_sgpr_base);
        if (!code) return nullptr;
        program_write_sync(reinterpret_cast<VAddr>(code), 256);
    }
    const auto* fetch = Shader::Gcn::ParseFetchShaderRef(h.vs->info);
    if (h.vs->info.has_fetch_shader && !fetch) return nullptr;
    const auto spec = ReadyFetchSpec(h.vs->info, fetch, capture);
    const auto matches = [&](const RememberedVariant& v) {
        return v.pipeline && v.pipeline->UsesReady() && v.motion == u8(motion) &&
               v.ready_fetch == spec && V2Ready::PipelineAllowed(*v.pipeline);
    };
    const auto take = [&](RememberedVariant& v) {
        sel.motion = motion;
        ++remembered_hits;
        ++draw_memo_hits;
        V2Ready::NoteReadySelection(true);
        return v.pipeline;
    };
    // The kind of vertex module the caller asked for: a catalog publication needs the pulled
    // form (only it lets the recorder's secondaries bind the pipeline), an inline draw keeps
    // the hardware fetch. A remembered variant of the other form runs the full selection once
    // so it can build the requested one.
    const bool want_pull = V2VertexPull::Wanted();
    const auto other_form = [&](const RememberedVariant& v) {
        return v.pipeline->UsesReady() && v.pipeline->VertexPulled() != want_pull;
    };
    for (auto& v : h.variants) {
        if (matches(v) && !other_form(v)) {
            return take(v);
        }
    }
    for (auto& v : h.variants) {
        if (!matches(v) || !other_form(v)) {
            continue;
        }
        // The form the caller wants may not be buildable (the translator refuses the module):
        // try the full selection once, then draw with what the memo has.
        if (V2VertexPull::CatalogWanted() && !v.pull_upgrade_tried) {
            v.pull_upgrade_tried = true;
            ++remembered_misses;
            return nullptr;
        }
        return take(v);
    }
    return nullptr;
}
}
