// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: BB_V2_MULTISTAGE, the whole LsHs (local+hull+domain) or EsGs
// (export+geometry) pipeline through the v2 translator. One module per software stage, each keyed
// by its program, its stage and the draw state it was built from (the tessellation constants or
// the copy shader's ring map are part of it). A configuration is taken as a whole: if any stage
// has no equivalent module, the selection stays on the old modules.

#include <algorithm>
#include <array>
#include <bit>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/hash.h"
#include "render/pipeline_cache.h"
#include "render/pipeline_compile_v2_common.h"
#include "render/pipeline_store.h"
#include "render/shader_v2.h"
#include "render/v2_float_modes.h"
#include "render/v2_ready.h"
#include "shader/abi_v2/ready.h"
#include "shader/ir/attribute.h"
#include "shader/v2/inject.h"
#include "shader/v2/spirv/spirv.h"

namespace Vulkan {

namespace {

using GcnV2::Spirv::GeometryInfo;
using GcnV2::Spirv::GeometryInputPrimitive;
using GcnV2::Spirv::GeometryOutput;
using GcnV2::Spirv::GeometryOutputPrimitive;
using GcnV2::Spirv::TessellationInfo;

/// VGT_PRIMITIVE_TYPE as the Vulkan input topology a geometry program's input arrays hold. The
/// tessellated configurations draw through generated stages and never reach a geometry module.
bool ToGeometryInput(Gcn::PrimitiveType primitive, GeometryInputPrimitive& out) {
    switch (primitive) {
    case Gcn::PrimitiveType::PointList:
        out = GeometryInputPrimitive::Points;
        return true;
    case Gcn::PrimitiveType::LineList:
    case Gcn::PrimitiveType::LineStrip:
        out = GeometryInputPrimitive::Lines;
        return true;
    case Gcn::PrimitiveType::TriangleList:
    case Gcn::PrimitiveType::TriangleStrip:
    case Gcn::PrimitiveType::TriangleFan:
        out = GeometryInputPrimitive::Triangles;
        return true;
    case Gcn::PrimitiveType::AdjLineList:
    case Gcn::PrimitiveType::AdjLineStrip:
        out = GeometryInputPrimitive::LinesAdjacency;
        return true;
    case Gcn::PrimitiveType::AdjTriangleList:
    case Gcn::PrimitiveType::AdjTriangleStrip:
        out = GeometryInputPrimitive::TrianglesAdjacency;
        return true;
    default:
        return false;
    }
}

/// VGT_GS_OUT_TYPE as the topology the geometry program emits.
bool ToGeometryOutput(Gcn::GsOutputPrimitiveType primitive, GeometryOutputPrimitive& out) {
    switch (primitive) {
    case Gcn::GsOutputPrimitiveType::PointList:
        out = GeometryOutputPrimitive::Points;
        return true;
    case Gcn::GsOutputPrimitiveType::LineStrip:
        out = GeometryOutputPrimitive::LineStrip;
        return true;
    case Gcn::GsOutputPrimitiveType::TriangleStrip:
        out = GeometryOutputPrimitive::TriangleStrip;
        return true;
    }
    return false;
}

/// Every field of the tessellation state is module content (the LDS addressing, the execution
/// modes and the factor-buffer register), so the whole struct is hashed field by field.
u64 TessellationStateHash(const TessellationInfo& tess) {
    u64 hash = 0;
    const auto add = [&hash](u64 value) { hash = HashCombine(hash, value); };
    add(tess.constants.ls_stride);
    add(tess.constants.hs_cp_stride);
    add(tess.constants.num_patches);
    add(tess.constants.hs_output_base);
    add(tess.constants.patch_const_size);
    add(tess.constants.patch_const_base);
    add(tess.constants.patch_output_size);
    add(std::bit_cast<u32>(tess.constants.off_chip_tessellation_factor_threshold));
    add(tess.constants.first_edge_tess_factor_index);
    add(u32(tess.primitive));
    add(u32(tess.partitioning));
    add(u32(tess.topology));
    add(tess.input_control_points);
    add(tess.output_control_points);
    add(tess.factor_buffer_sgpr);
    return hash;
}

/// The geometry module's topologies, counts and ring map: the ring offsets are where the copy
/// shader reads each output, so a draw with another copy shader is another module.
u64 GeometryStateHash(const GeometryInfo& geometry) {
    u64 hash = 0;
    const auto add = [&hash](u64 value) { hash = HashCombine(hash, value); };
    add(u32(geometry.in_primitive));
    add(u32(geometry.out_primitive));
    add(geometry.input_vertices);
    add(geometry.output_vertices);
    add(geometry.ring_vertices);
    add(geometry.dwords_per_vertex);
    add(geometry.invocations);
    add(geometry.outputs.size());
    for (const auto& output : geometry.outputs) {
        add(output.ring_offset);
        add(output.location);
        add(output.component);
        add(output.position ? 1u : 0u);
    }
    return hash;
}

const char* StageLabel(Shader::SwStage stage) {
    switch (stage) {
    case Shader::SwStage::Fragment:
        return "ps";
    case Shader::SwStage::TessellationControl:
        return "hs";
    case Shader::SwStage::TessellationEval:
        return "ds";
    case Shader::SwStage::Vertex:
        return "vs";
    case Shader::SwStage::Geometry:
        return "gs";
    case Shader::SwStage::Compute:
        return "cs";
    }
    return "?";
}

/// Vertices per input primitive: the size of the program's gl_in arrays.
u8 InputVertices(GeometryInputPrimitive primitive) {
    switch (primitive) {
    case GeometryInputPrimitive::Points:
        return 1;
    case GeometryInputPrimitive::Lines:
        return 2;
    case GeometryInputPrimitive::LinesAdjacency:
        return 4;
    case GeometryInputPrimitive::Triangles:
        return 3;
    case GeometryInputPrimitive::TrianglesAdjacency:
        return 6;
    }
    return 3;
}

GcnV2::Spirv::FloatModes MultiStageFloatModes(const PipelineSelection& selection,
                                              const Shader::Profile& profile, Shader::SwStage sw) {
    const auto& runtime = selection.runtime_infos[u32(sw)];
    const auto* info = selection.infos[u32(sw)];
    return ShaderV2::MakeFloatModes(
        runtime.props.fp_denorm_mode32, runtime.props.fp_denorm_mode16_64,
        runtime.props.fp_round_mode32, runtime.props.fp_round_mode16_64, profile,
        info != nullptr && info->uses_fp16, info != nullptr && info->uses_fp64);
}

u64 MultiStageStateHash(const PipelineSelection& selection, const Shader::Profile& profile,
                        const Shader::Info& info, std::span<const u32> code, u64 base,
                        u64 pipeline_state) {
    u64 hash = HashCombine(base, pipeline_state);
    hash = HashCombine(
        hash, ShaderV2::FloatModesHash(MultiStageFloatModes(selection, profile, info.sw_stage)));
    hash = HashCombine(hash, ShaderV2::BufferFormatsState(info));
    hash = HashCombine(hash, ShaderV2::TableFormatsState(info, code));
    return hash;
}

template <typename Regs>
u64 MultiStageAddrOf(const Regs& regs, bool tess_mode, Shader::SwStage sw) {
    switch (sw) {
    case Shader::SwStage::Vertex:
        return reinterpret_cast<u64>(tess_mode ? regs.ls_program.Address()
                                               : regs.es_program.Address());
    case Shader::SwStage::TessellationControl:
        return reinterpret_cast<u64>(regs.hs_program.Address());
    case Shader::SwStage::TessellationEval:
        return reinterpret_cast<u64>(regs.vs_program.Address());
    case Shader::SwStage::Geometry:
        return reinterpret_cast<u64>(regs.gs_program.Address());
    case Shader::SwStage::Fragment:
        return reinterpret_cast<u64>(regs.ps_program.Address());
    default:
        return 0;
    }
}

bool BuildTessellationConfig(const PipelineSelection& selection, TessellationInfo& tess,
                             std::string& refuse_reason) {
    const auto* hs = selection.infos[u32(Shader::SwStage::TessellationControl)];
    const auto* ds = selection.infos[u32(Shader::SwStage::TessellationEval)];
    if (hs == nullptr || ds == nullptr) {
        refuse_reason = hs == nullptr ? "multistage_missing_hull" : "multistage_missing_domain";
        return false;
    }
    if (hs->tess_consts_dword_offset < 0) {
        refuse_reason = "tess_constants";
        return false;
    }
    hs->ReadTessConstantBuffer(tess.constants);
    if (tess.constants.ls_stride == 0 || tess.constants.hs_cp_stride == 0 ||
        (tess.constants.patch_const_size % 16) != 0) {
        refuse_reason = "tess_constants";
        return false;
    }
    const auto& hs_runtime = selection.runtime_infos[u32(Shader::SwStage::TessellationControl)];
    const auto& ds_runtime = selection.runtime_infos[u32(Shader::SwStage::TessellationEval)];
    tess.factor_buffer_sgpr =
        hs_runtime.props.num_user_data + (hs_runtime.sw.tcs.offchip_lds_enable ? 1u : 0u);
    tess.primitive = hs_runtime.sw.tcs.tess_type;
    tess.partitioning = ds_runtime.sw.tes.tess_partitioning;
    tess.topology = ds_runtime.sw.tes.tess_topology;
    tess.input_control_points = hs_runtime.sw.tcs.num_input_control_points;
    const bool hull_passthrough = tess.constants.hs_output_base == 0 &&
                                  tess.constants.ls_stride == tess.constants.hs_cp_stride &&
                                  hs_runtime.sw.tcs.num_threads == 1;
    tess.output_control_points =
        hull_passthrough ? tess.input_control_points : hs_runtime.sw.tcs.num_threads;
    if (tess.input_control_points == 0 || tess.output_control_points == 0) {
        refuse_reason = "tess_state";
        return false;
    }
    return true;
}

bool BuildGeometryConfig(const PipelineSelection& selection, GeometryInfo& geometry,
                         std::vector<GeometryOutput>& geometry_outputs,
                         std::string& refuse_reason) {
    const auto& regs = *selection.regs;
    const auto* gs = selection.infos[u32(Shader::SwStage::Geometry)];
    if (gs == nullptr) {
        refuse_reason = "multistage_missing_geometry";
        return false;
    }
    const auto& gs_runtime = selection.runtime_infos[u32(Shader::SwStage::Geometry)];
    const auto& copy = gs->gs_copy_data;
    if (!ToGeometryInput(regs.primitive_type, geometry.in_primitive)) {
        refuse_reason = "geometry_primitive";
        return false;
    }
    if (!ToGeometryOutput(gs_runtime.hw.gs.out_primitive[0], geometry.out_primitive)) {
        refuse_reason = "geometry_out_primitive";
        return false;
    }
    geometry.input_vertices = InputVertices(geometry.in_primitive);
    geometry.output_vertices = gs_runtime.hw.gs.output_vertices;
    geometry.invocations = gs_runtime.hw.gs.num_invocations;
    geometry.ring_vertices = copy.output_vertices;
    geometry.dwords_per_vertex = std::max<u32>(regs.vgt_gs_vert_itemsize[0], copy.num_comps);
    if (geometry.output_vertices == 0 || geometry.ring_vertices == 0 ||
        geometry.dwords_per_vertex == 0) {
        refuse_reason = "geometry_state";
        return false;
    }
    const u32 ring_component = geometry.ring_vertices * 4;
    const u64 ring_bytes = u64(geometry.output_vertices) * geometry.dwords_per_vertex * 4;
    geometry_outputs.reserve(copy.attr_map.size());
    for (const auto& [offset, entry] : copy.attr_map) {
        GeometryOutput output{};
        const u64 folded = (u64(offset / ring_component) * ring_component) % ring_bytes;
        output.ring_offset = u32(folded * 16);
        output.position = Shader::IR::IsPosition(entry.first);
        if (!output.position) {
            if (entry.first < Shader::IR::Attribute::Param0) {
                refuse_reason = "geometry_attribute";
                return false;
            }
            output.location = u16(u32(entry.first) - u32(Shader::IR::Attribute::Param0));
        }
        output.component = u8(entry.second);
        geometry_outputs.push_back(output);
    }
    geometry.outputs = geometry_outputs;
    return true;
}

struct MultiStageInfos {
    GcnV2::Spirv::VertexStageInfo vs_state{};
    GcnV2::Spirv::VertexStageInfo hs_carrier{};
    GcnV2::Spirv::VertexStageInfo ds_state{};
    GcnV2::Spirv::VertexStageInfo gs_carrier{};
    GcnV2::Spirv::FragmentStageInfo fs_state{};
    u64 vs_state_hash = 0;
    u64 hs_state_hash = 0;
    u64 ds_state_hash = 0;
    u64 gs_state_hash = 0;
    u64 fs_state_hash = 0;
};

bool BuildMultiStageInfos(const PipelineSelection& selection, const Shader::Profile& profile,
                          bool tess_mode, bool geometry_mode, std::span<const u32> vs_code,
                          MultiStageInfos& out, std::string& refuse_reason) {
    const auto& regs = *selection.regs;
    const auto* vs = selection.infos[u32(Shader::SwStage::Vertex)];
    const auto* hs = selection.infos[u32(Shader::SwStage::TessellationControl)];
    const auto* ds = selection.infos[u32(Shader::SwStage::TessellationEval)];
    const auto* gs = selection.infos[u32(Shader::SwStage::Geometry)];
    const auto* fs = selection.infos[u32(Shader::SwStage::Fragment)];
    std::string state_reason;
    if (!ShaderV2::BuildVertexStageInfo(*vs, selection.runtime_infos[u32(Shader::SwStage::Vertex)],
                                        profile, regs.vs_output_control, regs.clip_user_data,
                                        vs_code, out.vs_state, state_reason)) {
        refuse_reason = "multistage_stage_state: " + state_reason;
        return false;
    }
    const u64 offset_bit = profile.needs_buffer_offsets ? (1ull << 63) : 0;
    out.vs_state_hash = ShaderV2::VertexStageHash(out.vs_state) ^ offset_bit;
    if (tess_mode) {
        if (!ShaderV2::BuildAuxStageImageSpecs(*hs, Gcn::GetParams(regs.hs_program).code,
                                               out.hs_carrier, state_reason)) {
            refuse_reason = "multistage_stage_state: " + state_reason;
            return false;
        }
        out.hs_state_hash = ShaderV2::VertexStageHash(out.hs_carrier) ^ offset_bit;
        if (!ShaderV2::BuildVertexStageInfo(
                *ds, selection.runtime_infos[u32(Shader::SwStage::TessellationEval)], profile,
                regs.vs_output_control, regs.clip_user_data, Gcn::GetParams(regs.vs_program).code,
                out.ds_state, state_reason)) {
            refuse_reason = "multistage_stage_state: " + state_reason;
            return false;
        }
        out.ds_state_hash = ShaderV2::VertexStageHash(out.ds_state) ^ offset_bit;
    }
    if (geometry_mode) {
        if (!ShaderV2::BuildAuxStageImageSpecs(*gs, Gcn::GetParams(regs.gs_program).code,
                                               out.gs_carrier, state_reason)) {
            refuse_reason = "multistage_stage_state: " + state_reason;
            return false;
        }
        out.gs_state_hash = ShaderV2::VertexStageHash(out.gs_carrier) ^ offset_bit;
    }
    if (fs != nullptr) {
        if (!ShaderV2::BuildFragmentStageInfo(
                *fs, selection.runtime_infos[u32(Shader::SwStage::Fragment)], profile,
                Gcn::GetParams(regs.ps_program).code, out.fs_state, state_reason)) {
            refuse_reason = "multistage_stage_state: " + state_reason;
            return false;
        }
        out.fs_state_hash = ShaderV2::FragmentStageHash(out.fs_state) ^ offset_bit;
    }
    return true;
}

} // namespace

bool PipelineCache::TryV2MultiStageReady(
    PipelineSelection& selection, const std::array<u64, 6>& old_hashes, bool tess_mode,
    u64 pipeline_state, const GcnV2::Spirv::TessellationInfo* tess_ptr,
    const GcnV2::Spirv::GeometryInfo* geometry_ptr, const GcnV2::Spirv::VertexStageInfo& vs_state,
    u64 vs_state_hash, const GcnV2::Spirv::VertexStageInfo& hs_carrier, u64 hs_state_hash,
    const GcnV2::Spirv::VertexStageInfo& ds_state, u64 ds_state_hash,
    const GcnV2::Spirv::VertexStageInfo& gs_carrier, u64 gs_state_hash,
    const GcnV2::Spirv::FragmentStageInfo& fs_state, u64 fs_state_hash) {
    if (!ShaderV2::ReadyGeomTessWanted() || !V2Ready::FlatRootsUsable() || suppress_ready_) {
        return false;
    }
    if (selection.motion) {
        selection.ready_refusal = ShaderV2::ReadyRefusal::Motion;
        selection.ready_refusal_stage = u32(Shader::SwStage::Vertex);
        return false;
    }
    if (selection.indirect) {
        selection.ready_refusal = ShaderV2::ReadyRefusal::Indirect;
        selection.ready_refusal_stage = u32(Shader::SwStage::Vertex);
        return false;
    }
    const auto& regs = *selection.regs;
    const auto* fs = selection.infos[u32(Shader::SwStage::Fragment)];
    const bool worker = selection.worker != nullptr;
    struct ReadyPlanned {
        Shader::SwStage sw;
        const V2ProgramModule* module{};
        u64 key{};
        ShaderV2::ReadyRefusal refusal = ShaderV2::ReadyRefusal::None;
    };
    std::array<ReadyPlanned, 4> ready_planned{};
    u32 ready_count = 0;
    const auto plan_ready = [&](Shader::SwStage sw, std::span<const u32> code, u64 state,
                                const GcnV2::Spirv::VertexStageInfo* vertex,
                                const GcnV2::Spirv::FragmentStageInfo* fragment) {
        const Shader::Info& info = *selection.infos[u32(sw)];
        u64 hash = MultiStageStateHash(selection, profile, info, code, state, pipeline_state);
        hash = HashCombine(hash, u64(ShaderV2::EffectiveSubgroupSize(info, code, profile)));
        u64 ready_key = 0;
        ShaderV2::ReadyRefusal refusal = ShaderV2::ReadyRefusal::Unknown;
        const V2ProgramModule* mod = ReadyModule(
            info, code, hash, vertex, fragment, MultiStageFloatModes(selection, profile, sw),
            worker, ready_key, &refusal, /*pulled=*/false, tess_ptr, geometry_ptr,
            /*multistage=*/true);
        ready_planned[ready_count++] = {sw, mod, ready_key, refusal};
    };
    const auto vs_code =
        tess_mode ? Gcn::GetParams(regs.ls_program).code : Gcn::GetParams(regs.es_program).code;
    plan_ready(Shader::SwStage::Vertex, vs_code, vs_state_hash, &vs_state, nullptr);
    if (tess_mode) {
        plan_ready(Shader::SwStage::TessellationControl, Gcn::GetParams(regs.hs_program).code,
                   hs_state_hash, &hs_carrier, nullptr);
        plan_ready(Shader::SwStage::TessellationEval, Gcn::GetParams(regs.vs_program).code,
                   ds_state_hash, &ds_state, nullptr);
    } else {
        plan_ready(Shader::SwStage::Geometry, Gcn::GetParams(regs.gs_program).code, gs_state_hash,
                   &gs_carrier, nullptr);
    }
    if (fs != nullptr) {
        plan_ready(Shader::SwStage::Fragment, Gcn::GetParams(regs.ps_program).code, fs_state_hash,
                   nullptr, &fs_state);
    }
    for (u32 i = 0; i < ready_count; ++i) {
        if (ready_planned[i].module == nullptr) {
            RecordReadyModuleRefusal(selection, ready_planned[i].sw, ready_planned[i].refusal,
                                     ready_planned[i].key);
            return false;
        }
    }
    u32 stages = Shader::AbiV2::ReadyStageBit;
    std::array<ChosenStagePublishItem, 4> publish_items{};
    for (u32 i = 0; i < ready_count; ++i) {
        const auto& st = ready_planned[i];
        const u32 slot = u32(st.sw);
        BindV2StageModule(selection, slot, *st.module, st.key, old_hashes[slot], true, false);
        if (st.sw == Shader::SwStage::TessellationControl) {
            selection.v2_elided_tcs_factors = st.module->elided_tcs_factors;
        }
        stages |= 1u << slot;
        publish_items[i] = ChosenStagePublishItem{
            slot, st.module, st.module->stage_state, MultiStageAddrOf(regs, tess_mode, st.sw), false};
    }
    selection.graphics_key.v2_stages = stages;
    selection.ready_refusal = ShaderV2::ReadyRefusal::None;
    selection.ready_refusal_stage = 0xFF;
    const u32 extra = 0;
    PublishChosenV2Stages(selection, fs != nullptr, extra,
                          std::span{publish_items.data(), ready_count}, true, false, false);
    if (!worker) {
        ShaderV2::NotePair(true, {});
    }
    return true;
}

void PipelineCache::TryV2MultiStage(PipelineSelection& selection) {
    auto& key = selection.graphics_key;
    const auto& regs = *selection.regs;
    using Vgt = Gcn::ShaderStageEnable::VgtStages;
    const auto mode = regs.stage_enable.raw;
    const bool tess_mode = mode == Vgt::LsHs;
    const bool geometry_mode = mode == Vgt::EsGs;
    if (!tess_mode && !geometry_mode) {
        return;
    }
    const bool worker = selection.worker != nullptr;
    const auto old_hashes = key.stage_hashes;
    const auto* fs = selection.infos[u32(Shader::SwStage::Fragment)];
    const u64 fs_pgm_hash = fs != nullptr ? fs->pgm_hash : 0;
    const auto* vs = selection.infos[u32(Shader::SwStage::Vertex)];
    const auto refuse = [&](std::string reason) {
        if (worker) {
            return;
        }
        ShaderV2::NotePair(false, reason);
        ShaderV2::NotePairDraw(vs != nullptr ? vs->pgm_hash : 0, fs_pgm_hash, std::move(reason));
    };
    if (key.motion_vectors != 0) {
        if (ShaderV2::ReadyGeomTessWanted()) {
            selection.ready_refusal = ShaderV2::ReadyRefusal::Motion;
        }
        refuse("multistage_motion");
        return;
    }
    GcnV2::Inject::Poll();
    if (!GcnV2::Inject::Empty()) {
        if (ShaderV2::ReadyGeomTessWanted()) {
            selection.ready_refusal = ShaderV2::ReadyRefusal::Injection;
        }
        refuse("multistage_mod");
        return;
    }
    const auto* hs = selection.infos[u32(Shader::SwStage::TessellationControl)];
    const auto* ds = selection.infos[u32(Shader::SwStage::TessellationEval)];
    const auto* gs = selection.infos[u32(Shader::SwStage::Geometry)];
    if (vs == nullptr) {
        refuse("multistage_missing_local_or_export");
        return;
    }
    std::string image_reason;
    for (const Shader::Info* info : {vs, hs, ds, gs, fs}) {
        if (info != nullptr && !ShaderV2::StageImagesCompatible(*info, image_reason)) {
            refuse("multistage_images: " + image_reason);
            return;
        }
    }

    TessellationInfo tess{};
    GeometryInfo geometry{};
    std::vector<GeometryOutput> geometry_outputs;
    std::string cfg_reason;
    if (tess_mode && !BuildTessellationConfig(selection, tess, cfg_reason)) {
        refuse(std::move(cfg_reason));
        return;
    }
    if (geometry_mode && !BuildGeometryConfig(selection, geometry, geometry_outputs, cfg_reason)) {
        refuse(std::move(cfg_reason));
        return;
    }
    const TessellationInfo* tess_ptr = tess_mode ? &tess : nullptr;
    const GeometryInfo* geometry_ptr = geometry_mode ? &geometry : nullptr;
    const u64 pipeline_state =
        tess_mode ? TessellationStateHash(tess) : GeometryStateHash(geometry);

    const std::span<const u32> vs_code =
        tess_mode ? Gcn::GetParams(regs.ls_program).code : Gcn::GetParams(regs.es_program).code;
    MultiStageInfos infos{};
    if (!BuildMultiStageInfos(selection, profile, tess_mode, geometry_mode, vs_code, infos,
                              cfg_reason)) {
        refuse(std::move(cfg_reason));
        return;
    }

    struct PlannedStage {
        Shader::SwStage sw;
        const V2ProgramModule* module{};
        u64 key{};
        u64 state{};
    };
    std::array<PlannedStage, 4> planned{};
    u32 planned_count = 0;
    const auto plan = [&](Shader::SwStage sw, std::span<const u32> code, u64 state,
                          const GcnV2::Spirv::VertexStageInfo* vertex,
                          const GcnV2::Spirv::FragmentStageInfo* fragment, bool bindless) {
        const Shader::Info& info = *selection.infos[u32(sw)];
        u64 hash = MultiStageStateHash(selection, profile, info, code, state, pipeline_state);
        hash = HashCombine(hash, u64(ShaderV2::EffectiveSubgroupSize(info, code, profile)));
        if (bindless) {
            hash = ShaderV2::BindlessStageState(info, hash);
        }
        const u64 stage_key = PipelineStore::ShaderV2ModuleKey(
            ShaderV2::StageHash(info.pgm_hash, u32(info.sw_stage), hash));
        if (!worker && ShaderV2::Allowed(info.pgm_hash)) {
            CompileV2Module(info, code, hash, vertex, fragment,
                            MultiStageFloatModes(selection, profile, sw), nullptr, /*table=*/false,
                            /*tableDrawId=*/false, tess_ptr, geometry_ptr, /*multistage=*/true);
        }
        planned[planned_count++] = {
            sw, ShaderV2::Allowed(info.pgm_hash) ? FindV2ModuleByKey(stage_key) : nullptr,
            stage_key, hash};
    };

    plan(Shader::SwStage::Vertex, vs_code, infos.vs_state_hash, &infos.vs_state, nullptr,
         /*bindless=*/true);
    if (tess_mode) {
        plan(Shader::SwStage::TessellationControl, Gcn::GetParams(regs.hs_program).code,
             infos.hs_state_hash, &infos.hs_carrier, nullptr, /*bindless=*/false);
        plan(Shader::SwStage::TessellationEval, Gcn::GetParams(regs.vs_program).code,
             infos.ds_state_hash, &infos.ds_state, nullptr, /*bindless=*/false);
    } else {
        plan(Shader::SwStage::Geometry, Gcn::GetParams(regs.gs_program).code, infos.gs_state_hash,
             &infos.gs_carrier, nullptr, /*bindless=*/false);
    }
    if (fs != nullptr) {
        plan(Shader::SwStage::Fragment, Gcn::GetParams(regs.ps_program).code, infos.fs_state_hash,
             nullptr, &infos.fs_state, /*bindless=*/true);
    }

    for (u32 index = 0; index < planned_count; ++index) {
        if (planned[index].module == nullptr) {
            refuse(fmt::format("multistage_not_generated:{} {}", StageLabel(planned[index].sw),
                               ShaderV2::ModuleRefusal(planned[index].key)));
            return;
        }
    }
    if (fs != nullptr) {
        std::string reason;
        for (u32 index = 0; index < planned_count; ++index) {
            const auto& stage = planned[index];
            if (stage.sw != Shader::SwStage::Fragment) {
                continue;
            }
            if (!ShaderV2::FragmentStageCompatible(
                    *fs, selection.runtime_infos[u32(Shader::SwStage::Fragment)],
                    /*vs_motion_vectors=*/false, /*vs_clip_emulation=*/false, key.color_buffers,
                    profile, stage.module->interp, reason)) {
                refuse(std::move(reason));
                return;
            }
        }
    }

    if (TryV2MultiStageReady(selection, old_hashes, tess_mode, pipeline_state, tess_ptr,
                             geometry_ptr, infos.vs_state, infos.vs_state_hash, infos.hs_carrier,
                             infos.hs_state_hash, infos.ds_state, infos.ds_state_hash,
                             infos.gs_carrier, infos.gs_state_hash, infos.fs_state,
                             infos.fs_state_hash)) {
        return;
    }

    // All stages or none: the selection and the pipeline key are only touched here.
    u32 stages = 0;
    std::array<ChosenStagePublishItem, 4> publish_items{};
    for (u32 index = 0; index < planned_count; ++index) {
        const auto& stage = planned[index];
        const u32 slot = u32(stage.sw);
        BindV2StageModule(selection, slot, *stage.module, stage.key, old_hashes[slot], false,
                          false);
        if (stage.sw == Shader::SwStage::TessellationControl) {
            selection.v2_elided_tcs_factors = stage.module->elided_tcs_factors;
        }
        stages |= 1u << slot;
        if (stage.module->uses_flat_ud) {
            stages |= Shader::AbiV2::FlatStageBit(slot);
        }
        publish_items[index] = ChosenStagePublishItem{
            slot, stage.module, stage.state, MultiStageAddrOf(regs, tess_mode, stage.sw), false};
    }
    key.v2_stages = stages;
    const u32 extra = 0;
    PublishChosenV2Stages(selection, fs != nullptr, extra,
                          std::span{publish_items.data(), planned_count}, false, false, false);
    if (!worker) {
        ShaderV2::NotePair(true, {});
    }
}

} // namespace Vulkan
