// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: what a draw's pipeline is made of: the runtime info of its stages, the graphics
// and compute pipeline keys from the registers, and the stages bound. Split out of
// pipeline_cache.cpp (2026-10-26).

#include <algorithm>
#include "shim/bb_env.h"
#include <atomic>
#include <bit>
#include <chrono>
#include <xxhash.h>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <fstream>
#include <thread>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "bbport_sections.h"
#include "bbport_toggles.h"
#include "buffers/buffer_cache.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "render/compile_log.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "cp/command_processor.h"
#include "game_profile.h"
#include "gcn/decoder.h"
#include "bbport_free_check.h"
#include "render/gcn_to_vk.h"
#include "render/blob_store.h"
#include "render/pipeline_cache.h"
#include "render/pipeline_motion.h"
#include "bbport_settings.h"
#include "render/pipeline_store.h"
#include "render/scheduler.h"
#include "render/shader_capture.h"
#include "render/v2_bind_compute.h"
#include "render/vk_draw_prep.h"
#include "shader/info.h"
#include "shader/runtime_info.h"
#include "upscale/motion_history.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"
#include "render/pipeline_cache_internal.h"

namespace Vulkan {

namespace {
/// The vertex outputs as the hardware lays them out (VS_OUT_CNTL): the misc vector, then the
/// clip/cull distance vectors that are enabled.
u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const Gcn::VsOutputControl& ctl) {
    u32 num_outputs = 0;
    if (ctl.vs_out_misc_enable) {
        auto& misc = outputs[num_outputs++];
        misc[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc[1] = ctl.use_vtx_edge_flag
                      ? Output::EdgeFlag
                      : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc[2] = ctl.use_vtx_kill_flag
                      ? Output::KillFlag
                      : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }
    const auto distance = [&](u32 index) {
        if (ctl.IsClipDistEnabled(index)) {
            return Output(u32(Output::ClipDist0) + index);
        }
        return ctl.IsCullDistEnabled(index) ? Output(u32(Output::CullDist0) + index)
                                            : Output::None;
    };
    const std::array<bool, 2> distance_vectors = {bool(ctl.vs_out_ccdist0_enable),
                                                  bool(ctl.vs_out_ccdist1_enable)};
    for (u32 vector = 0; vector < distance_vectors.size(); ++vector) {
        if (distance_vectors[vector]) {
            auto& map = outputs[num_outputs++];
            for (u32 component = 0; component < map.size(); ++component) {
                map[component] = distance(vector * 4 + component);
            }
        }
    }
    return num_outputs;
}

/// Clip distances (guest-exported, or user clip planes the vertex stage lowers) need the
/// fragment stage to discard where the host has no clip distances (NVIDIA): it then reads them
/// at input locations after the vertex outputs.
bool NeedsClipDistanceEmulation(const Gcn::Regs& regs, const Shader::Profile& profile) {
    if (!profile.needs_clip_distance_emulation) {
        return false;
    }
    const bool gs_enabled = regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
    const bool has_user_planes = regs.clipper_control.user_clip_plane_enable && !gs_enabled;
    const bool ls_enabled = regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local));
    const bool exports_distances = regs.vs_output_control.clip_distance_enable && !ls_enabled;
    return exports_distances || has_user_planes;
}

bool IsDualSourceBlend(const Gcn::BlendControl& blend) {
    if (!blend.enable) {
        return false;
    }
    bool dual = GcnToVk::IsDualSourceBlendFactor(blend.color_dst_factor) ||
                GcnToVk::IsDualSourceBlendFactor(blend.color_src_factor);
    if (blend.separate_alpha_blend) {
        dual |= GcnToVk::IsDualSourceBlendFactor(blend.alpha_dst_factor) ||
                GcnToVk::IsDualSourceBlendFactor(blend.alpha_src_factor);
    }
    return dual;
}

Gcn::PrimitiveType GsInputPrimitive(const Gcn::Regs& regs) {
    if (regs.stage_enable.raw != Gcn::ShaderStageEnable::LsHsEsGs) {
        return regs.primitive_type;
    }
    switch (regs.tess_config.topology) {
    case Gcn::TessellationTopology::Point:
        return Gcn::PrimitiveType::PointList;
    case Gcn::TessellationTopology::Line:
        return Gcn::PrimitiveType::LineList;
    case Gcn::TessellationTopology::TriangleCw:
    case Gcn::TessellationTopology::TriangleCcw:
        return Gcn::PrimitiveType::TriangleList;
    default:
        UNREACHABLE();
    }
}
} // namespace

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                           SwStage sw_stage) {
    auto& stage_info = sel.runtime_infos[u32(sw_stage)];
    const auto& regs = *sel.regs;
    const auto apply_program = [&](const auto& pgm) {
        auto& properties = stage_info.props;
        properties.num_allocated_vgprs = pgm.NumVgprs();
        properties.num_user_data = pgm.settings.num_user_regs;
        properties.num_input_vgprs = pgm.settings.vgpr_comp_cnt;
        properties.fp_round_mode32 = pgm.settings.fp_round_mode32;
        properties.fp_round_mode16_64 = pgm.settings.fp_round_mode64;
        properties.fp_denorm_mode32 = pgm.settings.fp_denorm_mode32;
        properties.fp_denorm_mode16_64 = pgm.settings.fp_denorm_mode64;
    };
    stage_info.Initialize(stage, sw_stage);
    switch (stage) {
    case HwStage::Local: {
        apply_program(regs.ls_program);
        // The hull stage is selected first: its constant buffer has the LS output stride.
        Shader::TessellationDataConstantBuffer tess_constants{};
        sel.infos[u32(SwStage::TessellationControl)]->ReadTessConstantBuffer(tess_constants);
        stage_info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        apply_program(regs.hs_program);
        break;
    case HwStage::Export:
        apply_program(regs.es_program);
        stage_info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        apply_program(regs.gs_program);
        auto& gs = stage_info.hw.gs;
        gs.num_outputs = MapOutputs(gs.outputs, regs.vs_output_control);
        gs.output_vertices = regs.vgt_gs_max_vert_out;
        gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        gs.in_primitive = GsInputPrimitive(regs);
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            gs.out_primitive[stream_id] = regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        gs.mode = regs.vgt_gs_mode.mode;
        // The copy shader (the VS program) moves the GS ring's vertices to the outputs.
        const auto copy = Gcn::GetParams(regs.vs_program);
        gs.vs_copy = copy.code;
        gs.vs_copy_hash = copy.hash;
        DumpShader(gs.vs_copy, gs.vs_copy_hash, HwStage::Vertex, 0, "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        apply_program(regs.vs_program);
        auto& vs = stage_info.hw.vs;
        vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        vs.num_outputs = MapOutputs(vs.outputs, regs.vs_output_control);
        vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == Gcn::ClipSpace::MinusWToW;
        vs.clip_disable = regs.IsClipDisabled();
        vs.motion_vectors = sel.motion;
        break;
    }
    case HwStage::Fragment: {
        apply_program(regs.ps_program);
        auto& fs = stage_info.hw.fs;
        fs.en_flags = regs.ps_input_ena;
        fs.addr_flags = regs.ps_input_addr;
        fs.num_inputs = regs.num_interp;
        fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        fs.z_export_format = regs.z_export_format;
        fs.motion_vectors = sel.motion;
        const auto& depth = regs.depth_shader_control;
        const u8 stencil_export =
            depth.stencil_op_val_export_enable | depth.stencil_test_val_export_enable;
        fs.mrtz_mask = depth.z_export_enable | (stencil_export << 1) |
                       (depth.mask_export_enable << 2) | (depth.coverage_to_mask_enable << 3);
        fs.dual_source_blending = IsDualSourceBlend(regs.blend_control[0]);
        for (u32 slot = 0; slot < regs.num_interp; ++slot) {
            const auto& input = regs.ps_inputs[slot];
            auto& target = fs.inputs[slot];
            target.param_index = u8(input.input_offset);
            target.is_flat = bool(input.flat_shade);
            target.is_default = bool(input.use_default);
            target.default_value = u8(input.default_value);
        }
        for (size_t cb = 0; cb < Shader::MaxColorBuffers; ++cb) {
            fs.color_buffers[cb] = sel.graphics_key.color_buffers[cb];
        }
        stage_info.NormalizeColorBuffers(profile.needs_unorm_fixup); // the key keeps the formats
        fs.clip_distance_emulation = NeedsClipDistanceEmulation(regs, profile);
        break;
    }
    case HwStage::Compute: {
        const auto& cs = liverpool->GetCsRegs();
        stage_info.props.num_user_data = cs.settings.num_user_regs;
        stage_info.props.num_allocated_vgprs = cs.settings.num_vgprs * 4;
        stage_info.props.fp_denorm_mode32 = cs.settings.fp_denorm_mode32;
        stage_info.props.fp_denorm_mode16_64 = cs.settings.fp_denorm_mode64;
        stage_info.props.fp_round_mode32 = cs.settings.fp_round_mode32;
        stage_info.props.fp_round_mode16_64 = cs.settings.fp_round_mode64;
        stage_info.hw.cs.workgroup_size = {cs.num_thread_x.full, cs.num_thread_y.full,
                                     cs.num_thread_z.full};
        stage_info.hw.cs.tgid_enable = {cs.IsTgidEnabled(0), cs.IsTgidEnabled(1), cs.IsTgidEnabled(2)};
        stage_info.hw.cs.shared_memory_size = cs.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (sw_stage) {
    case SwStage::Vertex:
        stage_info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        stage_info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        stage_info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        stage_info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        stage_info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == Gcn::PrimitiveType::RectList ||
            regs.primitive_type == Gcn::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl:
        stage_info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        stage_info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        stage_info.sw.tcs.tess_type = regs.tess_config.type;
        stage_info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    case SwStage::TessellationEval:
        stage_info.sw.tes.tess_type = regs.tess_config.type;
        stage_info.sw.tes.tess_topology = regs.tess_config.topology;
        stage_info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    default:
        break;
    }
    return stage_info;
}

u32 PipelineCache::FillColorTargets(const Gcn::Regs& regs, GraphicsPipelineKey& key,
                                    const bool keep_tmask_zero) {
    if (false &&
        (regs.ps_program.Address<u64>() == 0 || regs.color_shader_mask.raw == 0)) {
        return 0;
    }
    const bool color_disabled =
        regs.color_control.mode == Gcn::ColorControl::OperationMode::Disable;
    u32 num_bound = 0;
    for (u32 cb = 0; cb < Gcn::NUM_COLOR_BUFFERS; ++cb) {
        if (color_disabled || !regs.color_buffers[cb] ||
            (!keep_tmask_zero && !regs.color_target_mask.GetMask(cb))) {
            continue;
        }
        ++num_bound;
        const auto& cbuf = regs.color_buffers[cb];
        auto& target = key.color_buffers[cb];
        target.data_format = cbuf.GetDataFmt();
        target.num_format = cbuf.GetNumberFmt();
        target.num_conversion = cbuf.GetNumberConversion();
        target.export_format = regs.color_export_format.GetFormat(cb);
        target.swizzle = cbuf.Swizzle();
        const auto& blend = regs.blend_control[cb];
        const bool pick_extreme = blend.color_func == Gcn::BlendControl::BlendFunc::Min ||
                                  blend.color_func == Gcn::BlendControl::BlendFunc::Max;
        target.blend_self_scale =
            blend.enable && !cbuf.info.blend_bypass && pick_extreme &&
            blend.color_src_factor == Gcn::BlendControl::BlendFactor::SrcColor &&
            blend.color_dst_factor == Gcn::BlendControl::BlendFactor::DstColor;
    }
    return num_bound;
}

bool PipelineCache::MotionPossible(const Gcn::Regs& regs) const {
    return PipelineStore::MotionPossibleFromRegs(regs);
}

bool PipelineCache::MotionWanted(const Shader::Info* vs) const {
    // BB_OBJECT_MOTION_ALL=1: the old broad selection, for visual A/B tests.
    static const bool all_motion = bb_env_on("BB_OBJECT_MOTION_ALL");
    if (all_motion) {
        return true;
    }
    if (!vs) {
        return false;
    }
    // Shaders with a bone palette (motion_history.h). Small skeletons (weapons, props) also
    // include static world pieces: the rasterizer gives those history only while their
    // constants change.
    for (const auto& resource : vs->buffers) {
        if (resource.IsSpecial()) {
            continue;
        }
        const auto buffer = resource.GetSharp(*vs);
        if (buffer.Valid() && buffer.GetStride() == 16 &&
            Motion::ClassifyBuffer(buffer.GetSize()) != Motion::BufferRole::Other) {
            return true;
        }
    }
    return false;
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = *sel.regs;
    auto& graphics_key = sel.graphics_key;
    const auto& db = regs.depth_buffer;
    const bool db_enabled = db.DepthValid() || db.StencilValid();

    graphics_key.stencil_format =
        db.StencilValid() ? db.stencil_info.format : Gcn::DepthBuffer::StencilFormat::Invalid;
    if (db.DepthValid()) {
        graphics_key.z_format = db.z_info.format;
    } else {
        graphics_key.z_format = Gcn::DepthBuffer::ZFormat::Invalid;
    }
    constexpr bool ext = false;
    graphics_key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    graphics_key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    graphics_key.clip_space = regs.clipper_control.clip_space;
    graphics_key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    graphics_key.prim_type = regs.primitive_type;
    graphics_key.polygon_mode = regs.polygon_control.PolyMode();
    graphics_key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    graphics_key.logic_op = regs.color_control.rop3;
    graphics_key.depth_samples = db_enabled ? db.NumSamples() : 1;
    graphics_key.num_samples = graphics_key.depth_samples;
    graphics_key.cb_shader_mask =
        (ext && regs.ps_program.Address<u64>() == 0) ? Gcn::ColorBufferMask{0}
                                                     : regs.color_shader_mask;

    const bool color_disabled =
        regs.color_control.mode == Gcn::ColorControl::OperationMode::Disable;
    const bool keep_tmask_zero =
        false && instance.IsDynamicColorWriteMaskSupported();
    const auto bound = [&](u32 cb) {
        return !color_disabled && regs.color_buffers[cb] &&
               (keep_tmask_zero || regs.color_target_mask.GetMask(cb));
    };

    // The color targets the fragment stage is translated for.
    const u32 num_bound = FillColorTargets(regs, graphics_key, keep_tmask_zero);

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    (void)num_bound; // counted again by MotionPossible
    const bool motion_possible = MotionPossible(regs);
    sel.motion = false;

    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(SwStage::Vertex)];
        sel.motion = MotionWanted(vs);
        // BB_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes and
        // the selection, to find animated models that the size rule leaves out.
        static const bool select_log = bb_env_on("BB_MOTION_SELECT_LOG");
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) {
                    continue;
                }
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Targets the fragment stage does not write are left out; the others get their blending,
    // write mask and sample count.
    u8 color_samples = 0;
    bool uniform_color_samples = true;
    for (u32 cb = 0; cb < graphics_key.num_color_attachments; ++cb) {
        if (!bound(cb)) {
            continue;
        }
        if ((graphics_key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&graphics_key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }
        const auto& col_buf = regs.color_buffers[cb];
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            graphics_key.blend_controls[cb] = regs.blend_control[cb];
        }
        graphics_key.write_masks[cb] = vk::ColorComponentFlags{
            graphics_key.color_buffers[cb].swizzle.ApplyMask(regs.color_target_mask.GetMask(cb))};
        const u8 previous = std::exchange(color_samples, col_buf.NumSamples());
        if (previous != 0 && previous != color_samples) {
            uniform_color_samples = false;
        }
        graphics_key.color_samples[cb] = color_samples;
        graphics_key.num_samples = std::max(graphics_key.num_samples, color_samples);
    }

    if (sel.motion) {
        PipelineStore::FillMotionTarget(graphics_key);
    }

    // Color sample counts the host cannot mix with each other or with the depth buffer's all
    // take the depth buffer's.
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != graphics_key.depth_samples;
        if ((!uniform_color_samples && !instance.IsMixedAnySamplesSupported()) ||
            (uniform_color_samples && depth_mismatch &&
             !instance.IsMixedDepthSamplesSupported())) {
            graphics_key.color_samples.fill(graphics_key.depth_samples);
            graphics_key.num_samples = graphics_key.depth_samples;
        }
    }
    // Every stage the v2 front end filled needs the module the v2 gate bound for it: there is no
    // old translator to make one later. A draw with no module for a present stage is skipped
    // (the pipeline is not built and the failure is counted); a depth-only draw has no fragment
    // stage at all, and the aux discard module runtime_data may still attach one.
    for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
        if (sel.infos[stage] == nullptr || sel.modules[stage]) {
            continue;
        }
        if (sel.worker == nullptr) {
            static std::atomic<u32> reported{0};
            if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_WARNING(Render_Vulkan,
                            "stage {} program {:#x}: no v2 module for the stage: draw skipped",
                            stage, sel.infos[stage]->pgm_hash);
            }
        }
        return false;
    }
    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    bool bad_program = false;
    const auto& regs = *sel.regs;
    auto& graphics_key = sel.graphics_key;
    graphics_key.v2_stages = 0;
    sel.fetch_shader = std::nullopt;
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    Shader::Backend::Bindings bindings{};
    const auto select_stage = [&](HwStage hw_stage, SwStage sw_stage_out) -> bool {
        const auto in = static_cast<u32>(hw_stage);
        const auto out = static_cast<u32>(sw_stage_out);
        const auto* pgm = regs.stage_enable.IsStageEnabled(in) ? regs.ProgramForStage(in) : nullptr;
        // A geometry stage also runs the copy shader (the VS program).
        const auto* copy = hw_stage == HwStage::Geometry && pgm ? &regs.vs_program : nullptr;
        if (!pgm || !pgm->Address<u32*>() ||
            !LooksLikeProgram(pgm->Address<u32*>(), hw_stage, !sel.worker) ||
            (copy && (!copy->Address<u32*>() ||
                      !LooksLikeProgram(copy->Address<u32*>(), HwStage::Vertex, !sel.worker)))) {
            if (!pgm || !pgm->Address<u32*>()) {
            }
            bad_program |= pgm && pgm->Address<u32*>();
            graphics_key.stage_hashes[out] = 0;
            sel.infos[out] = nullptr;
            return false;
        }
        const auto params = Gcn::GetParams(*pgm);
        if (!sel.worker && !program_cache.contains(params.hash) && !ProgramDecodes(params, hw_stage)) {
            bad_program = true;
            graphics_key.stage_hashes[out] = 0;
            sel.infos[out] = nullptr;
            return false;
        }
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader;
        // The vertex stage at its fixed start (Shader::Backend::VertexStart); the next stage
        // continues after the ones before it.
        const bool vertex = sw_stage_out == SwStage::Vertex;
        const auto before = bindings;
        bindings = Shader::Backend::StageStart(vertex, bindings);
        std::tie(sel.infos[out], sel.modules[out], fetch_shader, graphics_key.stage_hashes[out]) =
            GetProgram(sel, hw_stage, sw_stage_out, params, bindings);
        if (vertex) {
            bindings = before;
        }
        if (!sel.infos[out]) {
            bad_program |= !sel.worker; // its fetch shader does not decode (GetProgram)
            graphics_key.stage_hashes[out] = 0;
            return false;
        }
        if (fetch_shader) {
            sel.fetch_shader = fetch_shader;
        }
        return true;
    };

    if (!select_stage(HwStage::Fragment, SwStage::Fragment)) {
        // No pixel shader: the clip distance discard shader may still be needed, decided from
        // this draw's registers (not a previous draw's fragment stage).
        auto& fs = sel.runtime_infos[u32(SwStage::Fragment)];
        fs.Initialize(HwStage::Fragment, SwStage::Fragment);
        fs.hw.fs.clip_distance_emulation = NeedsClipDistanceEmulation(regs, profile);
    }
    const auto* fragment_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    graphics_key.mrt_mask = fragment_info ? fragment_info->mrt_mask : 0u;
    graphics_key.num_color_attachments = std::bit_width(graphics_key.mrt_mask);

    // The geometry stages of each hardware configuration, in selection order (the hull stage
    // before the local one: the LS output stride is in the hull stage's constants).
    // Static arrays: an initializer_list assigned here would point at a temporary array that ends
    // with its statement (clang reuses that stack: stages read as garbage).
    using Stage = std::pair<HwStage, SwStage>;
    static constexpr Stage EsGsStages[] = {{HwStage::Export, SwStage::Vertex},
                                           {HwStage::Geometry, SwStage::Geometry}};
    static constexpr Stage LsHsStages[] = {{HwStage::Hull, SwStage::TessellationControl},
                                           {HwStage::Vertex, SwStage::TessellationEval},
                                           {HwStage::Local, SwStage::Vertex}};
    static constexpr Stage LsHsEsGsStages[] = {{HwStage::Hull, SwStage::TessellationControl},
                                               {HwStage::Export, SwStage::TessellationEval},
                                               {HwStage::Local, SwStage::Vertex},
                                               {HwStage::Geometry, SwStage::Geometry}};
    using Vgt = Gcn::ShaderStageEnable::VgtStages;
    const auto mode = regs.stage_enable.raw;
    bool uses_tessellation = false, uses_geometry = false;
    std::span<const Stage> stages;
    switch (mode) {
    case Vgt::Vs:
        // A missing vertex program is drawn without one.
        select_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    case Vgt::EsGs:
        uses_geometry = true;
        stages = EsGsStages;
        break;
    case Vgt::LsHs:
        uses_tessellation = true;
        stages = LsHsStages;
        break;
    case Vgt::LsHsEsGs:
        uses_tessellation = uses_geometry = true;
        stages = LsHsEsGsStages;
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", u32(mode));
        return false;
    }
    if (uses_tessellation && !instance.IsTessellationSupported()) {
        return false;
    }
    if (uses_geometry) {
        const bool stage_ok = instance.IsGeometryStageSupported();
        if (!stage_ok) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        const bool features_ok = !regs.vgt_gs_mode.onchip && !regs.vgt_strmout_config.raw;
        if (!features_ok) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
    }
    for (const auto& [hw, sw] : stages) {
        if (!select_stage(hw, sw)) {
            return false;
        }
    }
    if (bad_program) {
        return false;
    }

    // Without dynamic vertex input the pipeline is specialized on the attribute formats
    // (strides stay dynamic state).
    const auto* vertex_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vertex_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        u32 binding_index = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vertex_info);
            ASSERT_MSG(binding_index < MaxVertexBufferCount,
                       "Vertex attribute bindings count exceeded limit: {} >= {}", binding_index,
                       MaxVertexBufferCount);
            graphics_key.vertex_buffer_formats[binding_index++] =
                GcnToVk::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }
    // BB_SHADER_V2=on: replace the pair with v2 modules when the whole draw-state gate agrees.
    // A refusal leaves the placeholder modules GetProgram bound: there is no old translator to
    // make one later, so the draw is skipped (pipeline_key.cpp:493-512 counts it).
    TryV2Stages(sel);
    return true;
}

bool PipelineCache::RefreshComputeKey() {
    sel.infos[0] = nullptr;
    sel.modules[0] = vk::ShaderModule{};
    sel.v2_descriptors[u32(SwStage::Compute)] = nullptr;
    Shader::Backend::Bindings bindings{};
    const auto& cs = liverpool->GetCsRegs();
    if (!cs.Address<u32*>()) {
        return false;
    }
    if (!LooksLikeProgram(cs.Address<u32*>(), HwStage::Compute, true)) {
        return false;
    }
    const auto cs_params = Gcn::GetParams(cs);
    if (!program_cache.contains(cs_params.hash) && !ProgramDecodes(cs_params, HwStage::Compute)) {
        return false;
    }
    std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, cs_params, bindings);
    if (!sel.infos[0]) {
        return false;
    }
    // The dispatch's program through the v2 translator, when the plan's resources are the ones the
    // compute binder rebuilds from the dispatch's user data.
    ShaderV2Compute::TryStage(sel, cs, cs_params.code, instance, GetProfile(),
                              compute_key.value);
    if (!sel.modules[0]) {
        // The v2 translator refused the dispatch: there is no old module to fall back to.
        static std::atomic<u32> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan,
                        "compute program {:#x}: no v2 module for the dispatch: dispatch skipped",
                        cs_params.hash);
        }
        return false;
    }
    return true;
}

} // namespace Vulkan
