// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the stage info a module is built from (fetch attributes, prologue and
// epilogue state; the fragment entry VGPRs and interpolation slots) and the draw-state gate a
// vertex/fragment pair must pass before its modules are bound. The statistics, allow/deny lists,
// plan check and SPIR-V generation the stage info feeds are in shader_v2.cpp.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>

#include "common/hash.h"
#include "gcn/formats.h"
#include "gcn/regs_raster.h"
#include "gcn/sharps.h"
#include "render/shader_v2.h"
#include "render/v2_bind_tables.h"
#include "render/v2_float_modes.h"
#include "render/v2_jitter_shader.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "shader/specialization.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/spirv/spirv.h"
#include "shim/bb_env.h"
#include "shim/bbport_contributors.h"

// The v2 SPIR-V header magic is derived from the contributor table (spirv_generate.cpp and
// pipeline_store_v2.cpp). Keep the compile-time digests in step with the table.
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedA) ==
                  BbContributors::kExpectedDigestA,
              "contributor table digest A changed: recompute all four digests");
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedB) ==
                  BbContributors::kExpectedDigestB,
              "contributor table digest B changed: recompute all four digests");
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedC) ==
                  BbContributors::kExpectedDigestC,
              "contributor table digest C changed: recompute all four digests");
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedD) ==
                  BbContributors::kExpectedDigestD,
              "contributor table digest D changed: recompute all four digests");

namespace Vulkan::ShaderV2 {

namespace {

bool NeedsUnormFixup(const Shader::Profile& profile, const Shader::PsColorBuffer& color) {
    using ::Gcn::DataFormat;
    using ::Gcn::NumberFormat;
    const auto format = color.num_format;
    return profile.needs_unorm_fixup &&
           (format == NumberFormat::Unorm || format == NumberFormat::Snorm ||
            format == NumberFormat::Srgb) &&
           (color.data_format == DataFormat::Format8 || color.data_format == DataFormat::Format8_8 ||
            color.data_format == DataFormat::Format8_8_8_8);
}

/// Defined with the image gate below (stage_v2_stage.cpp's plan cache); declared here because
/// both stage-info builders fill the image specializations the module is generated from. The
/// samplers come first: an S# that forces a software degamma tells the image specializations
/// their T#'s sRGB bit (the module decodes only a non-sRGB view).
bool FillImageSpecs(const Shader::Info& info, std::span<const u32> code, bool force_degamma,
                    std::vector<GcnV2::Spirv::ImageSpecialization>& images, std::string& reason);
bool FillSamplerSpecs(const Shader::Info& info, std::span<const u32> code,
                      std::vector<GcnV2::Spirv::SamplerSpecialization>& samplers,
                      bool& force_degamma);

/// Whether the vertex module writes the emulated clip-distance varying: the user clip planes it
/// lowers and the ClipDistance slots of the draw's export map, the same two sources
/// BuildVertexStageInfo fills it from. The pair gate uses this one predicate, so the fragment
/// stage cannot refuse a producer that does write the varying (or read one that does not).
bool VertexEmulatesClipDistances(const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                                 const Gcn::VsOutputControl& output_control) {
    if (info.hw_stage != Shader::HwStage::Vertex ||
        info.sw_stage != Shader::SwStage::Vertex) {
        return false;
    }
    if ((runtime.hw.vs.user_clip_plane_mask & 0x3Fu) != 0) {
        return true;
    }
    const GcnV2::Spirv::VertexExportMap exports =
        GcnV2::Spirv::VertexExportMapFromControl(output_control);
    for (const auto& position : exports.position) {
        for (const auto& slot : position) {
            if (slot.output == GcnV2::Spirv::ExportOutput::ClipDistance) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

bool BuildVertexStageInfo(const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                          const Shader::Profile& profile,
                          const Gcn::VsOutputControl& output_control,
                          std::span<const Gcn::ClipUserData> clip_planes,
                          std::span<const u32> code,
                          GcnV2::Spirv::VertexStageInfo& out, std::string& reason) {
    if (info.sw_stage == Shader::SwStage::TessellationEval &&
        info.hw_stage == Shader::HwStage::Vertex) {
        // The domain stage is a Vulkan tessellation evaluation program: it has no vertex
        // prologue or fetch shader, but it writes the same vertex output block as a vertex
        // shader (the domain program runs in the VS slot), so it needs the draw's position
        // epilogue registers, POS1..3 export map and its image/sampler specializations.
        const auto& vs = runtime.hw.vs;
        out.depth_negative_one_to_one = vs.emulate_depth_negative_one_to_one;
        out.clip_disabled = vs.clip_disable;
        out.max_viewport_width = profile.max_viewport_width;
        out.max_viewport_height = profile.max_viewport_height;
        out.motion_vectors = vs.motion_vectors;
        if (out.motion_vectors) {
            out.motion_params_address = Shader::MotionVectors::params_address;
            out.motion_positions_address = Shader::MotionVectors::positions_address;
            if (out.motion_params_address == 0 || out.motion_positions_address == 0) {
                reason = "vs_motion_address";
                return false;
            }
        }
        out.exports = GcnV2::Spirv::VertexExportMapFromControl(output_control);
        bool force_degamma = false;
        if (!FillSamplerSpecs(info, code, out.samplers, force_degamma)) {
            return false;
        }
        if (!FillImageSpecs(info, code, force_degamma, out.images, reason)) {
            return false;
        }
        reason.clear();
        return true;
    }
    const bool vertex_class = info.hw_stage == Shader::HwStage::Vertex ||
                              info.hw_stage == Shader::HwStage::Export ||
                              info.hw_stage == Shader::HwStage::Local;
    if (!vertex_class || info.sw_stage != Shader::SwStage::Vertex ||
        runtime.sw_stage != Shader::SwStage::Vertex) {
        reason = "vs_stage";
        return false;
    }
    const auto& vs = runtime.hw.vs;
    out.depth_negative_one_to_one = vs.emulate_depth_negative_one_to_one;
    out.clip_disabled = vs.clip_disable;
    out.max_viewport_width = profile.max_viewport_width;
    out.max_viewport_height = profile.max_viewport_height;
    out.motion_vectors = vs.motion_vectors;
    out.scene_jitter =
        V2JitterShader::Enabled() && !vs.clip_disable && V2JitterShader::BufferAddress() != 0;
    out.scene_jitter_address = out.scene_jitter ? V2JitterShader::BufferAddress() : 0;
    if (out.motion_vectors) {
        // The module bakes the session's motion buffers into its buffer device addresses (the
        // old backend's EmitVertexMotion does the same), so a draw with motion selected must
        // have them. A missing address would otherwise produce a module that cannot store.
        out.motion_params_address = Shader::MotionVectors::params_address;
        out.motion_positions_address = Shader::MotionVectors::positions_address;
        if (out.motion_params_address == 0 || out.motion_positions_address == 0) {
            reason = "vs_motion_address";
            return false;
        }
        // The two motion varyings occupy every component of locations CurrentLocation and
        // PreviousLocation. A program that also exports a parameter there would write the same
        // output twice; the draw keeps the old module instead.
        for (u32 i = 0; i < 2; ++i) {
            if (info.stores.GetAny(
                    Shader::IR::Attribute(u32(Shader::IR::Attribute::Param0) +
                                          Shader::MotionVectors::CurrentLocation + i))) {
                reason = "vs_motion_param";
                return false;
            }
        }
    }
    // PA_CL_CLIP_CNTL.UCP_ENA: the user clip planes the old frontend lowers into the program
    // (ir/passes/lower_user_clip_planes.cpp). The equations are draw registers, so the module
    // bakes the raw dwords and the key must carry them; the four words are copied as they are
    // (the emitter reads them back as floats). A plane the draw does not enable stays zero.
    out.user_clip_plane_mask = u8(vs.user_clip_plane_mask & 0x3Fu);
    // A host without clip distances (NVIDIA) gets them as one vec4 varying at Location 0 (the
    // old backend's cldist_attr0 and MaxEmulatedClipDistances): four distances, and the rest of
    // the outputs and inputs move one location up. Only the plain vertex stage emulates; the
    // hull/export-class stages that forward distances keep the old refusal below.
    const bool clip_emulation = profile.needs_clip_distance_emulation &&
                                info.hw_stage == Shader::HwStage::Vertex &&
                                info.sw_stage == Shader::SwStage::Vertex;
    out.clip_distance_emulation =
        profile.needs_clip_distance_emulation &&
        VertexEmulatesClipDistances(info, runtime, output_control);
    if (out.user_clip_plane_mask != 0) {
        if (clip_emulation) {
            if ((out.user_clip_plane_mask >> GcnV2::Spirv::EmulatedClipDistanceCount) != 0) {
                // The varying holds four distances; a plane beyond the fourth would be written
                // past it (the old backend writes into the same four-component array).
                reason = "vs_clip_planes";
                return false;
            }
        }
        if (clip_planes.size() < out.user_clip_planes.size()) {
            reason = "vs_clip_planes";
            return false;
        }
        for (u32 plane = 0; plane < out.user_clip_planes.size(); ++plane) {
            if ((out.user_clip_plane_mask & (1u << plane)) == 0) {
                continue;
            }
            const Gcn::ClipUserData& plane_data = clip_planes[plane];
            out.user_clip_planes[plane] = {plane_data.data_x, plane_data.data_y,
                                           plane_data.data_z, plane_data.data_w};
        }
    }
    // POS1..3 carry draw state, not program state: the same EXP target means the point size, a
    // layer or a distance depending on PA_CL_VS_OUT_CNTL. Passing the draw's map lets the
    // module export those components instead of being refused (export_target).
    out.exports = GcnV2::Spirv::VertexExportMapFromControl(output_control);
    if (profile.needs_clip_distance_emulation) {
        // A host without clip distances cannot take the built-in this module would write; the
        // old path lowers the distances to one varying instead (pipeline_key
        // NeedsClipDistanceEmulation, DistanceOutput). Four of the eight slots fit its vec4;
        // a cull distance has no emulated form at all (the same four slots hold clip
        // distances, and the host supports neither built-in).
        for (const auto& position : out.exports.position) {
            for (const auto& slot : position) {
                if (slot.output == GcnV2::Spirv::ExportOutput::ClipDistance) {
                    if (!clip_emulation) {
                        reason = "vs_clip_emulation";
                        return false;
                    }
                    if (slot.index >= GcnV2::Spirv::EmulatedClipDistanceCount) {
                        reason = "vs_clip_index";
                        return false;
                    }
                } else if (slot.output == GcnV2::Spirv::ExportOutput::CullDistance) {
                    if (!clip_emulation) {
                        reason = "vs_clip_emulation";
                        return false;
                    }
                    reason = "vs_cull_emulation";
                    return false;
                }
            }
        }
    }
    out.num_input_vgprs = runtime.props.num_input_vgprs;
    if (out.num_input_vgprs > 3) {
        // The old prologue writes v0 and then v1..v3; a larger count would leave undefined
        // values the old module does write.
        reason = "vs_input_vgprs";
        return false;
    }
    out.step_rate_0 = runtime.sw.vs.step_rate_0;
    out.step_rate_1 = runtime.sw.vs.step_rate_1;
    // The user data SGPRs the driver uses for an indirect draw's base vertex/instance; the old
    // prologue replaces them with the Vulkan draw parameters (translate.cpp EmitPrologue).
    const auto user_data_reg = [&info](u16 sgpr_offset) -> s8 {
        static constexpr std::array StageUserDataBase{0u, 0x4cu, 0u, 0xccu, 0u, 0x14cu};
        if (sgpr_offset == 0) {
            return -1;
        }
        const u32 reg = sgpr_offset - StageUserDataBase[u32(info.hw_stage)];
        if (reg >= Shader::NUM_USER_DATA_REGS) {
            return -1;
        }
        return s8(reg);
    };
    const s8 base_vertex_sgpr = user_data_reg(runtime.sw.vs.vertex_sgpr_offset);
    const s8 base_instance_sgpr = user_data_reg(runtime.sw.vs.instance_sgpr_offset);
    const Shader::Gcn::FetchShaderData* fetch =
        info.has_fetch_shader ? Shader::Gcn::ParseFetchShaderRef(info) : nullptr;
    if (info.has_fetch_shader && fetch == nullptr) {
        reason = "fetch_parse";
        return false;
    }
    if (fetch != nullptr) {
        // The old prologue asserts when the fetch shader adds a base vertex/instance from a
        // different SGPR; such a draw has no equivalent prologue value, so it is refused.
        if (base_vertex_sgpr != -1 && fetch->vertex_offset_sgpr != -1 &&
            fetch->vertex_offset_sgpr != base_vertex_sgpr) {
            reason = "fetch_base_vertex";
            return false;
        }
        if (base_instance_sgpr != -1 && fetch->instance_offset_sgpr != -1 &&
            fetch->instance_offset_sgpr != base_instance_sgpr) {
            reason = "fetch_base_instance";
            return false;
        }
        for (const auto& attrib : fetch->attributes) {
            if (attrib.semantic >= 32) {
                // The old backend asserts this: the semantic is the Vulkan input location and a
                // vertex module cannot declare more than the guaranteed 32.
                reason = "vs_attr_location";
                return false;
            }
            const auto sharp = attrib.GetSharp(info);
            const auto conversion = sharp.GetNumberConversion();
            if (conversion == Gcn::NumberConversion::SrgbToNorm) {
                // The old backend decodes sRGB with a pow(); the v2 component conversion has no
                // such form, and an sRGB vertex attribute is not a V# number format the remap
                // produces. Refuse instead of binding a module with different values.
                reason = "vs_attr_srgb";
                return false;
            }
            for (const auto& existing : out.attributes) {
                if (existing.location == attrib.semantic &&
                    existing.number_format != sharp.GetNumberFmt()) {
                    reason = "vs_attr_type";
                    return false;
                }
            }
            out.attributes.push_back({
                .location = attrib.semantic,
                .dest_vgpr = attrib.dest_vgpr,
                .number_format = sharp.GetNumberFmt(),
                .number_conversion = conversion,
                .swizzle = sharp.DstSelect(),
            });
        }
    }
    out.subtract_base_vertex =
        base_vertex_sgpr != -1 && (fetch == nullptr || fetch->vertex_offset_sgpr == -1);
    out.subtract_base_instance =
        base_instance_sgpr != -1 && (fetch == nullptr || fetch->instance_offset_sgpr == -1);
    out.base_vertex_sgpr = base_vertex_sgpr != -1 ? u32(base_vertex_sgpr) : GcnV2::Spirv::VertexStageInfo::NoSgpr;
    out.base_instance_sgpr =
        base_instance_sgpr != -1 ? u32(base_instance_sgpr) : GcnV2::Spirv::VertexStageInfo::NoSgpr;
    bool force_degamma = false;
    if (!FillSamplerSpecs(info, code, out.samplers, force_degamma)) {
        return false;
    }
    if (!FillImageSpecs(info, code, force_degamma, out.images, reason)) {
        return false;
    }
    reason.clear();
    return true;
}

bool BuildAuxStageImageSpecs(const Shader::Info& info, std::span<const u32> code,
                             GcnV2::Spirv::VertexStageInfo& out, std::string& reason) {
    bool force_degamma = false;
    if (!FillSamplerSpecs(info, code, out.samplers, force_degamma)) {
        return false;
    }
    if (!FillImageSpecs(info, code, force_degamma, out.images, reason)) {
        return false;
    }
    reason.clear();
    return true;
}

u64 VertexStageHash(const GcnV2::Spirv::VertexStageInfo& info) {
    u64 hash = info.attributes.size();
    for (const auto& attribute : info.attributes) {
        hash = HashCombine(
            hash, u64(attribute.location) | (u64(attribute.dest_vgpr) << 8) |
                      (u64(u32(attribute.number_format)) << 16) |
                      (u64(u32(attribute.number_conversion)) << 24) |
                      (u64(u32(attribute.swizzle.array[0])) << 32) |
                      (u64(u32(attribute.swizzle.array[1])) << 40) |
                      (u64(u32(attribute.swizzle.array[2])) << 48) |
                      (u64(u32(attribute.swizzle.array[3])) << 56));
    }
    hash = HashCombine(hash, u64(info.num_input_vgprs) | (u64(info.step_rate_0) << 32));
    hash = HashCombine(hash, u64(info.step_rate_1) | (u64(info.depth_negative_one_to_one) << 32) |
                                 (u64(info.clip_disabled) << 33) |
                                 (u64(info.subtract_base_vertex) << 34) |
                                 (u64(info.subtract_base_instance) << 35));
    hash = HashCombine(hash, u64(info.base_vertex_sgpr));
    hash = HashCombine(hash, u64(info.base_instance_sgpr));
    hash = HashCombine(hash, u64(info.max_viewport_width) | (u64(info.max_viewport_height) << 32));
    for (const auto& vector : info.exports.position) {
        for (const auto& slot : vector) {
            hash = HashCombine(hash, u64(u32(slot.output)) | (u64(slot.index) << 8));
        }
    }
    // The image specializations are module content (declared image types and coordinate
    // arity). Left out when empty (a plan without image slots, or BB_V2_EXTENDED_IMAGES=0) so
    // such a program keeps the hash -- and the cached module -- it had before the field existed.
    if (!info.images.empty()) {
        hash = HashCombine(hash, u64(info.images.size()));
        for (const auto& image : info.images) {
            hash = HashCombine(hash, u64(image.slot) | (u64(u32(image.dim)) << 8) |
                                         (u64(image.arrayed) << 16) |
                                         (u64(image.cube) << 17) |
                                         (u64(u32(image.sample)) << 18) |
                                         (u64(image.is_srgb) << 20) |
                                         (u64(u32(image.num_conversion)) << 21));
        }
    }
    // The sampler specializations change the emitted code (coordinate scaling, software
    // degamma); the same rule as the images keeps a stage without one on its old hash.
    if (!info.samplers.empty()) {
        hash = HashCombine(hash, u64(info.samplers.size()));
        for (const auto& sampler : info.samplers) {
            hash = HashCombine(hash, u64(sampler.slot) |
                                         (u64(sampler.force_unnormalized) << 32) |
                                         (u64(sampler.force_degamma) << 33));
        }
    }
    // The user clip planes are module content when the draw enables them: the module writes
    // their dot products into gl_ClipDistance. A draw without planes keeps its old hash.
    if (info.user_clip_plane_mask != 0) {
        hash = HashCombine(hash, u64(info.user_clip_plane_mask));
        for (u32 plane = 0; plane < info.user_clip_planes.size(); ++plane) {
            if ((info.user_clip_plane_mask & (1u << plane)) == 0) {
                continue;
            }
            const auto& equation = info.user_clip_planes[plane];
            hash = HashCombine(hash, u64(equation[0]) | (u64(equation[1]) << 32));
            hash = HashCombine(hash, u64(equation[2]) | (u64(equation[3]) << 32));
        }
    }
    // Only a motion module bakes the addresses; leaving the other hashes untouched keeps the
    // modules generated before this field existed valid on disk. A cached motion module from an
    // earlier session must not be reused: its addresses belong to that session's buffers.
    if (info.motion_vectors) {
        hash = HashCombine(hash, u64(1));
        hash = HashCombine(hash, info.motion_params_address);
        hash = HashCombine(hash, info.motion_positions_address);
    }
    // BB_V2_READY_VERTEX_PULL: the fetch layout the module loads itself; a stage without one
    // keeps its old hash.
    if (!info.pulled.empty()) {
        hash = HashCombine(hash, 0x50554C4C00000000ull | info.pulled.size());
        for (const auto& a : info.pulled) {
            hash = HashCombine(hash, u64(a.dest_vgpr) | (u64(a.sgpr_base) << 8) |
                                         (u64(a.dword_offset) << 16) | (u64(a.inst_offset) << 24) |
                                         (u64(a.instance_data) << 32) | (u64(a.data_format) << 40) |
                                         (u64(a.num_format) << 48));
            // BB_V2_READY_PULL_DST_SEL: the folded select is module content. Only then does it
            // enter the hash, so the modules built before this field keep their key.
            if (a.static_dst_sel) {
                hash = HashCombine(hash, 0x44535453454C0000ull | a.dst_sel);
            }
        }
    }
    if (info.scene_jitter) {
        hash = HashCombine(hash, u64(2));
        hash = HashCombine(hash, info.scene_jitter_address);
    }
    // The emulated clip distances change the module's interface (one varying at Location 0 and
    // every parameter one location up). A stage that does not emulate keeps its hash.
    if (info.clip_distance_emulation) {
        hash = HashCombine(hash, u64(4));
    }
    return hash;
}

bool BuildFragmentStageInfo(const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                            const Shader::Profile& profile,
                            std::span<const u32> code,
                            GcnV2::Spirv::FragmentStageInfo& out, std::string& reason) {
    if (info.hw_stage != Shader::HwStage::Fragment) {
        reason = "fs_stage";
        return false;
    }
    // The module's set-1 arrays: every sampled kind with BB_V2_BINDLESS_ALL (default 1).
    out.bindless_all = ShaderV2::BindlessAll();
    // Bloodborne's display LUT pass (0x38d65b32: a 1025x3 1D-array LUT plus the
    // FrameGeneration::NoteDisplayLut capture in the binder) needs no refusal of its own any
    // more: the LUT is an ImageSpecialization (Dim1D, arrayed) and v2_bind_image.cpp notes it
    // like the old path. BB_V2_EXTENDED_IMAGES=0 keeps the whole class on the old module.
    // A host without fragment-shader barycentrics (Pascal) cannot interpolate an integer
    // attribute exactly: the IR pass scales its truncations (interpolated_integer_pass in the old
    // backend). The stage flag is module content, so the hash below separates the two modules.
    out.integer_interpolation_fix = profile.needs_integer_interpolation_fix;
    const auto& fs = runtime.hw.fs;
    if (fs.addr_flags.pos_fixed_pt_ena) {
        // The old prologue writes nothing for the fixed-point position slot either: a program
        // that reads it reads an uninitialized VGPR. Keep such pairs on the old path rather than
        // guess a value the old module does not compute.
        reason = "fs_pos_fixed";
        return false;
    }
    const auto& addr = fs.addr_flags;
    out.persp_sample = addr.persp_sample_ena != 0;
    out.persp_center = addr.persp_center_ena != 0;
    out.persp_centroid = addr.persp_centroid_ena != 0;
    out.persp_pull_model = addr.persp_pull_model_ena != 0;
    out.linear_sample = addr.linear_sample_ena != 0;
    out.linear_center = addr.linear_center_ena != 0;
    out.linear_centroid = addr.linear_centroid_ena != 0;
    out.line_stipple = addr.line_stipple_tex_ena != 0;
    out.dual_source_blending = fs.dual_source_blending;
    out.pos_x = addr.pos_x_float_ena != 0;
    out.pos_y = addr.pos_y_float_ena != 0;
    out.pos_z = addr.pos_z_float_ena != 0;
    out.pos_w = addr.pos_w_float_ena != 0;
    out.front_face = addr.front_face_ena != 0;
    out.ancillary = addr.ancillary_ena != 0;
    out.sample_coverage = addr.sample_coverage_ena != 0;
    const auto& en = fs.en_flags;
    out.en_pos_x = en.pos_x_float_ena != 0;
    out.en_pos_y = en.pos_y_float_ena != 0;
    out.en_pos_z = en.pos_z_float_ena != 0;
    out.en_pos_w = en.pos_w_float_ena != 0;
    out.en_front_face = en.front_face_ena != 0;
    out.en_ancillary = en.ancillary_ena != 0;
    out.en_sample_coverage = en.sample_coverage_ena != 0;
    out.front_face_all_bits = fs.front_face_all_bits;
    out.num_samples = fs.num_samples;
    out.num_inputs = fs.num_inputs;
    for (u32 i = 0; i < out.inputs.size(); ++i) {
        const auto& input = fs.inputs[i];
        // The location the old module declares the interpolant at is SPI_PS_INPUT_CNTL's
        // OFFSET, not the slot number (backend/spirv/spirv_emit_context.cpp).
        out.inputs[i].location = input.param_index;
        out.inputs[i].default_value = input.default_value;
        out.inputs[i].is_default = input.IsDefault();
        out.inputs[i].is_flat = input.is_flat;
        out.inputs[i].is_passthrough = input.IsPassthrough();
    }
    // The host's barycentric interface decides how the module reads the interpolants and the
    // per-vertex inputs: AMD's explicit vertex parameters, the KHR fragment barycentrics (Turing
    // and later NVIDIA, Intel, RADV) or neither (Pascal, kept on the old module below).
    out.barycentrics = profile.supports_amd_shader_explicit_vertex_parameter
                           ? GcnV2::Spirv::BarycentricMode::Amd
                       : profile.supports_fragment_shader_barycentric
                           ? GcnV2::Spirv::BarycentricMode::Khr
                           : GcnV2::Spirv::BarycentricMode::None;
    // A host with barycentrics but no AMD explicit vertex parameters interpolates from the
    // per-vertex attributes by hand (the old frontend's needs_manual_interpolation). The v2
    // emitter has that path now (EmitInterp), so the pair no longer keeps the old module.
    out.manual_interpolation = profile.needs_manual_interpolation;
    // The vertex stage writes the clip distances as a varying at Location 0 (a host without the
    // clip-distance builtin); this module reads it, shifts its inputs and demotes.
    out.clip_distance_emulation = fs.clip_distance_emulation;
    out.motion_vectors = fs.motion_vectors;
    bool force_degamma = false;
    if (!FillSamplerSpecs(info, code, out.samplers, force_degamma)) {
        return false;
    }
    if (!FillImageSpecs(info, code, force_degamma, out.images, reason)) {
        return false;
    }
    reason.clear();
    return true;
}

u64 FragmentStageHash(const GcnV2::Spirv::FragmentStageInfo& info) {
    const auto combine = [](u64 hash, bool value) { return HashCombine(hash, u64(value)); };
    u64 hash = 0;
    hash = combine(hash, info.persp_sample);
    hash = combine(hash, info.persp_center);
    hash = combine(hash, info.persp_centroid);
    hash = combine(hash, info.persp_pull_model);
    hash = combine(hash, info.linear_sample);
    hash = combine(hash, info.linear_center);
    hash = combine(hash, info.linear_centroid);
    hash = combine(hash, info.line_stipple);
    hash = combine(hash, info.dual_source_blending);
    hash = combine(hash, info.pos_x);
    hash = combine(hash, info.pos_y);
    hash = combine(hash, info.pos_z);
    hash = combine(hash, info.pos_w);
    hash = combine(hash, info.front_face);
    hash = combine(hash, info.ancillary);
    hash = combine(hash, info.sample_coverage);
    hash = combine(hash, info.en_pos_x);
    hash = combine(hash, info.en_pos_y);
    hash = combine(hash, info.en_pos_z);
    hash = combine(hash, info.en_pos_w);
    hash = combine(hash, info.en_front_face);
    hash = combine(hash, info.en_ancillary);
    hash = combine(hash, info.en_sample_coverage);
    hash = combine(hash, info.front_face_all_bits);
    hash = HashCombine(hash, u64(u32(info.barycentrics)));
    // A program that interpolates by hand (a host with KHR barycentrics only) has another
    // module body and another interface; the same goes for the emulated clip distances and the
    // truncation scale of a host without barycentrics. Each keeps the hash it had when its flag
    // is off, so a host that does not need the fix keeps its cached modules.
    if (info.manual_interpolation) {
        hash = combine(hash, true);
    }
    if (info.integer_interpolation_fix) {
        hash = HashCombine(hash, u64(5));
    }
    if (info.clip_distance_emulation) {
        hash = HashCombine(hash, u64(3));
    }
    hash = combine(hash, info.bindless_all);
    hash = HashCombine(hash, u64(info.num_samples) | (u64(info.num_inputs) << 32));
    for (const auto& input : info.inputs) {
        hash = HashCombine(hash, u64(input.location) | (u64(input.default_value) << 8) |
                                     (u64(input.is_default) << 16) |
                                     (u64(input.is_flat) << 17) |
                                     (u64(input.is_passthrough) << 18));
    }
    if (!info.images.empty()) {
        hash = HashCombine(hash, u64(info.images.size()));
        for (const auto& image : info.images) {
            hash = HashCombine(hash, u64(image.slot) | (u64(u32(image.dim)) << 8) |
                                         (u64(image.arrayed) << 16) |
                                         (u64(image.cube) << 17) |
                                         (u64(u32(image.sample)) << 18) |
                                         (u64(image.is_srgb) << 20) |
                                         (u64(u32(image.num_conversion)) << 21));
        }
    }
    if (!info.samplers.empty()) {
        hash = HashCombine(hash, u64(info.samplers.size()));
        for (const auto& sampler : info.samplers) {
            hash = HashCombine(hash, u64(sampler.slot) |
                                         (u64(sampler.force_unnormalized) << 32) |
                                         (u64(sampler.force_degamma) << 33));
        }
    }
    if (info.motion_vectors) {
        hash = combine(hash, true);
    }
    return hash;
}

bool ModuleStageState(const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                      const Shader::Profile& profile,
                      const Gcn::VsOutputControl& output_control,
                      std::span<const Gcn::ClipUserData> clip_planes,
                      std::span<const u32> code, u64& hash,
                      GcnV2::Spirv::VertexStageInfo* vertex,
                      GcnV2::Spirv::FragmentStageInfo* fragment,
                      GcnV2::Spirv::FloatModes* float_modes, std::string& reason) {
    hash = 0;
    // The modes come from the stage's runtime registers and the program's widths; a module
    // under another mode is another module (the old backend declares them in the module).
    const GcnV2::Spirv::FloatModes modes = MakeFloatModes(
        runtime.props.fp_denorm_mode32, runtime.props.fp_denorm_mode16_64,
        runtime.props.fp_round_mode32, runtime.props.fp_round_mode16_64, profile, info.uses_fp16,
        info.uses_fp64);
    if (float_modes != nullptr) {
        *float_modes = modes;
    }
    u64 state = 0;
    if (info.sw_stage == Shader::SwStage::Vertex) {
        GcnV2::Spirv::VertexStageInfo local;
        GcnV2::Spirv::VertexStageInfo& stage = vertex != nullptr ? *vertex : local;
        if (!BuildVertexStageInfo(info, runtime, profile, output_control, clip_planes, code, stage,
                                  reason)) {
            return false;
        }
        state = VertexStageHash(stage);
    } else if (info.sw_stage == Shader::SwStage::Fragment) {
        GcnV2::Spirv::FragmentStageInfo local;
        GcnV2::Spirv::FragmentStageInfo& stage = fragment != nullptr ? *fragment : local;
        if (!BuildFragmentStageInfo(info, runtime, profile, code, stage, reason)) {
            return false;
        }
        state = FragmentStageHash(stage);
    } else {
        reason = "module_state_stage";
        return false;
    }
    // The same additions TryV2Stages makes to the module key, in its order: a device that needs
    // PushData::buf_offsets, the FP execution modes, the formatted V#'s formats, the formats read
    // from a constant table, and the fragment stage's bindless switch. The format halves stay in
    // the Ready key (BB_V2_READY_FORMATTED's runtime decoder changes the values, not the key) so
    // the selection and admission match the non-Ready path's per-format state.
    state ^= profile.needs_buffer_offsets ? (1ull << 63) : 0;
    state = HashCombine(state, FloatModesHash(modes));
    state = HashCombine(state, BufferFormatsState(info));
    state = HashCombine(state, TableFormatsState(info, code));
    if (info.sw_stage == Shader::SwStage::Fragment) {
        state = BindlessStageState(info, state);
    }
    state = HashCombine(state, u64(EffectiveSubgroupSize(info, code, profile)));
    hash = state;
    reason.clear();
    return true;
}

namespace {

GcnV2::Spirv::Stage SpirvStageOf(const Shader::Info& info) noexcept {
    if (info.sw_stage == Shader::SwStage::TessellationControl) {
        return GcnV2::Spirv::Stage::Hull;
    }
    if (info.sw_stage == Shader::SwStage::TessellationEval) {
        return GcnV2::Spirv::Stage::Domain;
    }
    if (info.sw_stage == Shader::SwStage::Geometry) {
        return GcnV2::Spirv::Stage::Geometry;
    }
    if (info.sw_stage == Shader::SwStage::Vertex) {
        if (info.hw_stage == Shader::HwStage::Local) {
            return GcnV2::Spirv::Stage::Local;
        }
        if (info.hw_stage == Shader::HwStage::Export) {
            return GcnV2::Spirv::Stage::Export;
        }
        return GcnV2::Spirv::Stage::Vertex;
    }
    if (info.sw_stage == Shader::SwStage::Compute || info.hw_stage == Shader::HwStage::Compute) {
        return GcnV2::Spirv::Stage::Compute;
    }
    return GcnV2::Spirv::Stage::Fragment;
}

/// The vertex-stage part of PairCompatible: what the v2 vertex module models of the draw's
/// vertex state. The same check gates a VS/PS pair and a depth-only pair (a draw with no
/// fragment program), so the two cannot drift apart.
bool VertexStageCompatible(const Shader::RuntimeInfo& vs_runtime, std::string& reason) {
    // The v2 vertex module emits the fetch inputs, the prologue's v0..v3, the old epilogue,
    // the POS1..3 exports the draw's PA_CL_VS_OUT_CNTL maps (point size, layer, viewport
    // index, clip/cull distances) and the user clip planes' distances. The GCN-only
    // edge/kill/cut flags have no Vulkan output; a draw that actually exported one does not run
    // through the old path either, so dropping them is not observed. Nothing here keeps the
    // pair old any more: the remaining refusals are in BuildVertexStageInfo (a host without clip
    // distances, an unmodeled fetch shader) and build no module at all.
    (void)vs_runtime;
    reason.clear();
    return true;
}

/// BB_V2_EXTENDED_IMAGES=0 restores the pre-specialization gate: only 2D/2D-array float T#s go
/// to v2, and everything that reads a 1D/3D/cube or integer image stays on the old module.
[[nodiscard]] bool ExtendedImages() {
    static const bool enabled = !bb_env_off("BB_V2_EXTENDED_IMAGES");
    return enabled;
}

/// The plan's image slots and where each T# dword comes from. The plan is built from the
/// program's code alone: the same program is drawn many times, so the decode is cached per
/// (program, hardware stage). Stage info and module generation then agree on the same slots
/// without a second translation.
struct PlanImageSlot {
    u32 slot = 0;
    ShaderV2::DescriptorBinding binding;
};

struct PlanImageSet {
    bool built = false;
    bool requires_wave64 = true;
    std::vector<PlanImageSlot> slots;
    std::vector<PlanImageSlot> samplers;
};

/// The key of one program's decode: the program cache's content hash plus the hardware stage
/// (the same program can only be one of them, but MakeDescriptor's bindings are stage-specific).
struct PlanKey {
    u64 pgm_hash = 0;
    u32 hw_stage = 0;

    bool operator==(const PlanKey&) const noexcept = default;
};

struct PlanKeyHash {
    size_t operator()(const PlanKey& key) const noexcept {
        return size_t(HashCombine(key.pgm_hash, u64(key.hw_stage)));
    }
};

std::shared_ptr<const PlanImageSet> DecodePlanImages(const Shader::Info& info,
                                                     std::span<const u32> code) {
    auto set = std::make_shared<PlanImageSet>();
    if (!code.empty()) {
        GcnV2::Plan::Plan plan;
        std::string reason;
        std::string detail;
        if (GcnV2::BuildProgramPlan(code, plan, reason, detail, SpirvStageOf(info),
                                    &set->requires_wave64)) {
            set->built = true;
            const u32 stage_slot = ShaderV2::StageSlot(u32(info.sw_stage));
            for (const auto& resource : plan.resources) {
                if (resource.kind != GcnV2::Plan::ResourceKind::Image &&
                    resource.kind != GcnV2::Plan::ResourceKind::Sampler) {
                    continue;
                }
                PlanImageSlot slot{resource.slot, ShaderV2::MakeDescriptor(resource, stage_slot)};
                if (resource.kind == GcnV2::Plan::ResourceKind::Sampler) {
                    set->samplers.push_back(slot);
                } else {
                    set->slots.push_back(slot);
                }
            }
        }
    }
    return set;
}

/// The program's decode, shared by every thread that draws it: the draw-prep workers and the GPU
/// thread gate the same programs, and a frame touches hundreds of them, so a per-thread ring of a
/// few entries decoded each program again on nearly every draw (the full GCN front end under
/// `A: pipeline`). The store is never erased, so a set lives for the process and the per-thread
/// cache can hold its address.
const PlanImageSet* CachedPlanImages(const Shader::Info& info, std::span<const u32> code) {
    struct L1Entry {
        u64 pgm_hash = ~0ull;
        u32 hw_stage = ~0u;
        const PlanImageSet* set = nullptr; ///< owned by the store below
    };
    // Direct-mapped and on the heap: the array is ~96 KiB, which must not become static TLS
    // (libbbgpu's PT_TLS is cut from the guest thread's stack). A conflict re-asks the store.
    static constexpr size_t L1Slots = 4096;
    static_assert((L1Slots & (L1Slots - 1)) == 0, "L1Slots must stay a power of two");
    static thread_local std::unique_ptr<std::array<L1Entry, L1Slots>> l1;
    static std::mutex mutex;
    static std::unordered_map<PlanKey, std::shared_ptr<const PlanImageSet>, PlanKeyHash> store;

    const u32 hw_stage = u32(info.hw_stage);
    // A span with no code has no plan. Do not remember that answer: a call that raced the
    // program's upload would otherwise keep the entry unbuilt for the rest of the process.
    static const PlanImageSet no_code;
    if (code.empty()) {
        return &no_code;
    }
    if (!l1) {
        l1 = std::make_unique<std::array<L1Entry, L1Slots>>();
    }
    L1Entry& entry = (*l1)[size_t(HashCombine(info.pgm_hash, u64(hw_stage))) & (L1Slots - 1)];
    if (entry.pgm_hash == info.pgm_hash && entry.hw_stage == hw_stage) {
        return entry.set;
    }
    const PlanKey key{info.pgm_hash, hw_stage};
    const PlanImageSet* set = nullptr;
    {
        // The decode runs under the lock: the first sight of a program builds it once for the
        // whole process, and a thread that missed L1 waits for that one instead of repeating the
        // GCN front end. No fault-recovery jump buffer (runtime_fault_recover) is active on this
        // path -- the draw-prep workers clear it when LookUpProgram returns, before the v2 stage
        // info is built -- so a jump cannot skip the unlock; a guest-memory fault here ends the
        // process as it did before this cache existed.
        std::lock_guard lock{mutex};
        auto& slot = store[key];
        if (!slot) {
            slot = DecodePlanImages(info, code);
        }
        set = slot.get();
    }
    entry = L1Entry{info.pgm_hash, hw_stage, set};
    return set;
}

/// The sampled type class of one T#: an integer format reads its texel words, everything else
/// (unorm/snorm/srgb) samples as float. `GetNumberFmt` is already remapped to the host view's
/// class (uscaled/sscaled read as Uint/Sint, snorm-nyz as Sint), so the module's declared image
/// type matches the view the binder creates. A number conversion the old path applies after the
/// fetch is module code (ImageSpecialization::num_conversion).
bool ImageSampleClassOf(const ::Gcn::Image& tsharp, GcnV2::Spirv::ImageSpecialization& spec,
                        std::string& /*reason*/) {
    spec.num_conversion = tsharp.GetNumberConversion();
    switch (::Gcn::GetNumberClass(tsharp.GetNumberFmt())) {
    case ::Gcn::NumberClass::Uint:
        spec.sample = GcnV2::Spirv::ImageSampleClass::UInt;
        break;
    case ::Gcn::NumberClass::Sint:
        spec.sample = GcnV2::Spirv::ImageSampleClass::SInt;
        break;
    default:
        spec.sample = GcnV2::Spirv::ImageSampleClass::Float;
        break;
    }
    return true;
}

/// The image specializations of the stage: every plan image slot whose draw T# is readable and
/// whose view is not the ABI's plain 2-D float default. The module declares exactly these types,
/// and the draw gate above admits only the forms the emitter lowers. A slot with no readable T#
/// keeps the module's 2-D default (the old gate let such a stage through: the draw binds a null
/// descriptor then). `force_degamma` is set when some S# of the stage asks for a software
/// sRGB->linear decode: the module then needs the T#'s own sRGB bit to skip a view the host
/// already decodes (the old frontend's `img.GetNumberFmt() != Srgb`).
bool FillImageSpecs(const Shader::Info& info, std::span<const u32> code, bool force_degamma,
                    std::vector<GcnV2::Spirv::ImageSpecialization>& images,
                    std::string& reason) {
    images.clear();
    if (!ExtendedImages()) {
        return true;
    }
    const PlanImageSet* set = CachedPlanImages(info, code);
    if (set == nullptr || !set->built || set->slots.empty()) {
        // The module generator reports the plan's own refusal with its reason. A program without
        // an image slot has nothing to resolve, and no user data needs reading for it.
        return true;
    }
    const auto flat = info.FlatUserData();
    for (const auto& entry : set->slots) {
        std::array<u32, 8> dwords{};
        if (!V2BindTables::Resolve(entry.binding, flat, dwords)) {
            // An unreadable T# binds a null descriptor at draw time; the module's 2-D default
            // is then the type of the empty slot (and the draw is refused by the binder).
            continue;
        }
        ::Gcn::Image tsharp{};
        std::memcpy(&tsharp, dwords.data(), sizeof(tsharp));
        if (!tsharp.Valid()) {
            continue;
        }
        GcnV2::Spirv::ImageSpecialization spec{};
        spec.slot = entry.slot;
        // The instruction's array bit selects a view of the T#; a cube stays a 2-D array
        // however it is sampled (the GCN face word is the third coordinate).
        const bool arrayed = (entry.binding.usage & u32(GcnV2::Plan::UsageArray)) != 0;
        const ::Gcn::ImageType view = tsharp.GetViewType(arrayed);
        switch (view) {
        case ::Gcn::ImageType::Color1D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
            break;
        case ::Gcn::ImageType::Color1DArray:
            spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
            spec.arrayed = true;
            break;
        case ::Gcn::ImageType::Color2D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
            break;
        case ::Gcn::ImageType::Color2DArray:
            spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
            spec.arrayed = true;
            break;
        case ::Gcn::ImageType::Color3D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim3D;
            break;
        case ::Gcn::ImageType::Color2DMsaa:
        case ::Gcn::ImageType::Color2DMsaaArray:
            // The module declares a single-sampled image; binding a multisampled view to it is
            // invalid, and v2 has no MSAA sample path.
            reason = "image_msaa";
            return false;
        default:
            reason = "image_dim";
            return false;
        }
        spec.cube = tsharp.IsCube();
        if (!ImageSampleClassOf(tsharp, spec, reason)) {
            return false;
        }
        // The host decodes an sRGB view itself, so only a non-sRGB T# needs the module's
        // software decode (the old frontend's condition). The flag is code when a degamma
        // sampler exists; without one it stays false and the module is unchanged.
        spec.is_srgb = force_degamma && tsharp.GetNumberFmt() == ::Gcn::NumberFormat::Srgb;
        // A plain 2-D float view is the ABI's default: the generator declares and samples the
        // same type for a slot with no entry (the array bit comes from the plan on both sides).
        // Leaving such a stage's vector empty keeps its hash -- and the module cached under it --
        // as it was before the field existed, and costs no allocation per stage info.
        if (spec.dim != GcnV2::Spirv::ImageDim::Dim2D || spec.cube ||
            spec.sample != GcnV2::Spirv::ImageSampleClass::Float ||
            spec.num_conversion != ::Gcn::NumberConversion::None || spec.is_srgb) {
            // `is_srgb` is what tells the module the host view already decodes the sRGB T#; a
            // plain 2-D float view with the flag set would otherwise look default and the
            // module would decode a second time (v1's `GetNumberFmt() != Srgb`).
            images.push_back(spec);
        }
    }
    return true;
}

/// The sampler specializations of the stage: every plan Sampler slot whose draw S# sets one of
/// the two bits the old frontend folds into the program at translation time. The module then
/// scales coordinates or decodes colour itself (resource_patching_pass.cpp PatchImageSample);
/// a stage without such an S# keeps an empty list, its old hash and its old module.
bool FillSamplerSpecs(const Shader::Info& info, std::span<const u32> code,
                      std::vector<GcnV2::Spirv::SamplerSpecialization>& samplers,
                      bool& force_degamma) {
    samplers.clear();
    force_degamma = false;
    const PlanImageSet* set = CachedPlanImages(info, code);
    if (set == nullptr || !set->built || set->samplers.empty()) {
        return true;
    }
    const auto flat = info.FlatUserData();
    for (const auto& entry : set->samplers) {
        std::array<u32, 8> dwords{};
        if (!V2BindTables::Resolve(entry.binding, flat, dwords)) {
            // A dynamic S# falls back to a sampler the module does not see; the draw gate
            // refuses it before a module is bound.
            continue;
        }
        ::Gcn::Sampler sharp{};
        std::memcpy(&sharp, dwords.data(),
                    std::min(sizeof(sharp), size_t(entry.binding.dwords) * sizeof(u32)));
        if (!sharp) {
            // An all-zero S# is the null descriptor the draw binds for a missing slot.
            continue;
        }
        const bool unnormalized = sharp.force_unnormalized != 0;
        const bool degamma = sharp.force_degamma != 0;
        if (!unnormalized && !degamma) {
            continue;
        }
        samplers.push_back({entry.slot, unnormalized, degamma});
        force_degamma |= degamma;
    }
    std::sort(samplers.begin(), samplers.end(),
              [](const GcnV2::Spirv::SamplerSpecialization& left,
                 const GcnV2::Spirv::SamplerSpecialization& right) {
                  return left.slot < right.slot;
              });
    return true;
}

} // namespace

u32 EffectiveSubgroupSize(const Shader::Info& info, std::span<const u32> code,
                          const Shader::Profile& profile) {
    const u32 sw_stage = u32(info.sw_stage);
    if (AutoWave32Enabled() && AutoWave32StageSupported(sw_stage)) {
        const PlanImageSet* set = CachedPlanImages(info, code);
        if (set != nullptr && set->built && !set->requires_wave64) {
            return 32u;
        }
    }
    return profile.SubgroupSize(sw_stage);
}

bool MatchReadyImageSlot(std::span<const u32, 8> dwords, u16 usage, bool force_degamma,
                         u32& out_spec_key, u8& out_bindless_kind, bool& out_is_null,
                         std::string* reason) {
    GcnV2::Plan::Resource tmp_res{};
    tmp_res.usage = usage;
    if (Shader::AbiV2::ReadyIsNullTSharp(dwords[0], dwords[1], dwords[3])) {
        out_spec_key = GcnV2::Spirv::ReadyImageSpecKey(tmp_res, nullptr);
        out_bindless_kind = u8(GcnV2::Spirv::BindlessImageKindOf(tmp_res, nullptr));
        out_is_null = true;
        return true;
    }
    ::Gcn::Image tsharp{};
    std::memcpy(&tsharp, dwords.data(), sizeof(tsharp));
    if (!tsharp.Valid()) {
        if (reason != nullptr) {
            *reason = "image_invalid";
        }
        return false;
    }
    GcnV2::Spirv::ImageSpecialization spec{};
    const bool arrayed = (usage & u32(GcnV2::Plan::UsageArray)) != 0;
    const ::Gcn::ImageType view = tsharp.GetViewType(arrayed);
    switch (view) {
    case ::Gcn::ImageType::Color1D:
        spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
        break;
    case ::Gcn::ImageType::Color1DArray:
        spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
        spec.arrayed = true;
        break;
    case ::Gcn::ImageType::Color2D:
        spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
        break;
    case ::Gcn::ImageType::Color2DArray:
        spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
        spec.arrayed = true;
        break;
    case ::Gcn::ImageType::Color3D:
        spec.dim = GcnV2::Spirv::ImageDim::Dim3D;
        break;
    case ::Gcn::ImageType::Color2DMsaa:
    case ::Gcn::ImageType::Color2DMsaaArray:
        if (reason != nullptr) {
            *reason = "image_msaa";
        }
        return false;
    default:
        if (reason != nullptr) {
            *reason = "image_dim";
        }
        return false;
    }
    spec.cube = tsharp.IsCube();
    std::string tmp_reason;
    if (!ImageSampleClassOf(tsharp, spec, tmp_reason)) {
        if (reason != nullptr) {
            *reason = std::move(tmp_reason);
        }
        return false;
    }
    spec.is_srgb = force_degamma && tsharp.GetNumberFmt() == ::Gcn::NumberFormat::Srgb;
    out_spec_key = GcnV2::Spirv::ReadyImageSpecKey(tmp_res, &spec);
    out_bindless_kind = u8(GcnV2::Spirv::BindlessImageKindOf(tmp_res, &spec));
    out_is_null = false;
    return true;
}

bool MatchReadySamplerSlot(std::span<const u32, 4> raw_dwords, u16 usage, u32 sampler_edits,
                           u32& out_spec_key, bool& out_is_null, bool apply_scene_mip_bias) {
    GcnV2::Plan::Resource tmp_res{};
    tmp_res.usage = usage;
    tmp_res.sampler_edits = sampler_edits;
    if (Shader::AbiV2::ReadyIsNullSSharp(raw_dwords[0], raw_dwords[1], raw_dwords[2],
                                         raw_dwords[3])) {
        out_spec_key = GcnV2::Spirv::ReadySamplerSpecKey(tmp_res, nullptr, apply_scene_mip_bias);
        out_is_null = true;
        return true;
    }
    ::Gcn::Sampler sharp{};
    std::memcpy(&sharp, raw_dwords.data(), sizeof(sharp));
    if (!sharp) {
        out_spec_key = GcnV2::Spirv::ReadySamplerSpecKey(tmp_res, nullptr, apply_scene_mip_bias);
        out_is_null = true;
        return true;
    }
    if ((usage & u16(GcnV2::Plan::UsageGatherLevelZero)) != 0 && sharp.force_unnormalized != 0) {
        return false;
    }
    GcnV2::Spirv::SamplerSpecialization spec{};
    spec.force_unnormalized = sharp.force_unnormalized != 0;
    spec.force_degamma = sharp.force_degamma != 0;
    out_spec_key = GcnV2::Spirv::ReadySamplerSpecKey(tmp_res, &spec, apply_scene_mip_bias);
    out_is_null = false;
    return true;
}

/// The v2 image emitter lowers 2D/2D-array float sampled images, and with the image
/// specialization (BB_V2_EXTENDED_IMAGES, on by default) also 1D/1D-array/3D/cube views and
/// integer (UInt/SInt) texels. Stages whose bound T#/S# still require an MSAA view, a number
/// conversion or a sharp post op stay on v1. The unnormalized/degamma S# bits are module
/// content now (SamplerSpecialization), so they no longer keep the stage old.
bool StageImagesCompatible(const Shader::Info& stage, std::string& reason) {
    const bool extended = ExtendedImages();
    for (const auto& img_desc : stage.images) {
        if (img_desc.mip_fallback_mode != Shader::MipStorageFallbackMode::None ||
            img_desc.post_op != Shader::SharpFetchPostOp::None) {
            reason = "image_post_op";
            return false;
        }
        const auto tsharp = img_desc.GetSharp(stage);
        if (!tsharp || !tsharp.Valid()) {
            continue;
        }
        if (tsharp.IsMsaa()) {
            reason = "image_msaa";
            return false;
        }
        if (tsharp.GetNumberConversion() != ::Gcn::NumberConversion::None && !extended) {
            reason = "image_format";
            return false;
        }
        if (!extended) {
            const auto view_type = tsharp.GetViewType(img_desc.is_array);
            // A cube T#'s view is the 2-D array one, so it needs its own test.
            if (tsharp.IsCube() || (view_type != ::Gcn::ImageType::Color2D &&
                                    view_type != ::Gcn::ImageType::Color2DArray)) {
                reason = "image_dim";
                return false;
            }
            if (::Gcn::IsInteger(tsharp.GetNumberFmt())) {
                reason = "image_format";
                return false;
            }
        }
    }
    // The S# force-unnormalized and force-degamma bits are not refusals any more: the module
    // reproduces the old frontend's coordinate scaling and software decode from them
    // (SamplerSpecialization above).
    return true;
}

bool PairCompatibleVertex(const Shader::Info& vs, const Shader::RuntimeInfo& vs_runtime,
                          std::string& reason) {
    if (vs.hw_stage != Shader::HwStage::Vertex) {
        reason = "stage";
        return false;
    }
    if (!StageImagesCompatible(vs, reason)) {
        return false;
    }
    return VertexStageCompatible(vs_runtime, reason);
}

bool FragmentStageCompatible(const Shader::Info& fs, const Shader::RuntimeInfo& fs_runtime,
                              bool vs_motion_vectors, bool vs_clip_emulation,
                              std::span<const Shader::PsColorBuffer> fs_key_colors,
                              const Shader::Profile& profile,
                              const FragmentInterface& v2_fs_iface, std::string& reason) {
    if (!StageImagesCompatible(fs, reason)) {
        return false;
    }
    const auto& f = fs_runtime.hw.fs;
    // Off by default now; =1 keeps the v1 fragment module on motion draws (the legacy refusal).
    static const bool refuse_fs_motion = bb_env_on("BB_V2_REFUSE_FS_MOTION");
    if (f.motion_vectors &&
        (refuse_fs_motion || !vs_motion_vectors ||
         Shader::MotionVectors::positions_address == 0)) {
        reason = "fs_motion";
        return false;
    }
    // The emulated clip distances arrive as Location 0 and every other input moves up; the
    // module is only correct over a producer that writes that varying. Only the plain vertex
    // stage lowers them (BuildVertexStageInfo); a domain or copy shader does not, and its
    // unshifted outputs would be read at the wrong locations.
    if (f.clip_distance_emulation && !vs_clip_emulation) {
        reason = "fs_clip";
        return false;
    }
    // The v2 module reproduces the old prologue's SPI_PS_INPUT_ADDR allocations in its entry
    // VGPRs (pos_xyz = FragCoord, pos_w = 1/w, front face, ancillary, sample coverage) and the
    // barycentrics the program's V_INTERP_P2 reads. The fixed-point position slot is the one
    // allocation the old prologue does not write either; such a pair keeps the old module.
    if (f.addr_flags.pos_fixed_pt_ena) {
        reason = "fs_pos_fixed";
        return false;
    }
    if ((f.mrtz_mask & 0xE) != 0) {
        reason = "fs_mrtz";
        return false;
    }
    if ((f.mrtz_mask & 1) != 0) {
        // Every uncompressed 32-bit Z format exports depth from src[0] (the old frontend's
        // ExportedComponents: R_32 keeps component 0, GR_32/AR_32/ABGR_32 keep it too), and the
        // v2 emitter writes that first source to gl_FragDepth. Zero exports nothing, so the two
        // paths would disagree; compressed formats have no depth form.
        switch (f.z_export_format) {
        case ::Gcn::ShaderExportFormat::R_32:
        case ::Gcn::ShaderExportFormat::GR_32:
        case ::Gcn::ShaderExportFormat::AR_32:
        case ::Gcn::ShaderExportFormat::ABGR_32:
            break;
        default:
            reason = "fs_depth_format";
            return false;
        }
    }
    // The module reads its VINTRP attributes at the location of the SPI_PS_INPUT_CNTL slot
    // (the old backend's OFFSET); a module built for another slot layout does not name the same
    // vertex output. A preloaded program's Info stores only its persistent prefix, so its
    // `loads` mask is empty: the module's own input list is what has to be checked here.
    for (u32 i = 0; i < 32; ++i) {
        if ((v2_fs_iface.inputs & (1u << i)) == 0) {
            continue;
        }
        if (i >= f.num_inputs) {
            reason = "fs_input_slot";
            return false;
        }
        const auto& input = f.inputs[i];
        if (v2_fs_iface.locations[i] != input.param_index) {
            reason = "fs_input_location";
            return false;
        }
        // Only an attribute the old module loads is one it declares; an attribute it does not
        // read needs no qualifier here. A preloaded program's Info is its persistent prefix
        // only, so its mask and qualifiers are empty together.
        //
        // The module reproduces every qualifier the old backend can declare for a slot: P2's
        // barycentric kind (smooth or no-perspective, with the centroid/sample auxiliary) and
        // MOV's flat value. A form the emitter cannot name (a non-flat per-vertex MOV, an
        // unmapped source VGPR, a MOV default slot, P2 and MOV on one slot) never produces a
        // module, so the pair is already refused with that module reason and no qualifier list
        // is needed here.
    }
    for (u32 cb = 0; cb < fs_runtime.hw.fs.color_buffers.size(); ++cb) {
        if ((fs.mrt_mask & (1u << cb)) == 0) {
            continue;
        }
        if (cb >= fs_key_colors.size()) {
            reason = "fs_color_key";
            return false;
        }
        const auto& color = fs_runtime.hw.fs.color_buffers[cb];
        // An export format of Zero (the SPI_SHADER_COL_FORMAT nibble) means the draw drops this
        // target's export, as the old frontend does. That is accepted only for the dummy V# such
        // a draw carries (an invalid data format: the renderer makes a placeholder image, no
        // attachment is written); a zero format over a real V# would leave the module storing
        // its previous (undefined) output value into a live attachment, so it stays refused.
        // The format comes from the pipeline key: the runtime info's copy is normalized away on
        // hosts without the unorm fixup (RuntimeInfo::NormalizeColorBuffers).
        if (color.export_format == ::Gcn::ShaderExportFormat::Zero) {
            if (fs_key_colors[cb].data_format == ::Gcn::DataFormat::FormatInvalid) {
                continue;
            }
            reason = "fs_color_zero_target";
            return false;
        }
        // The module writes float components: uncompressed 32-bit layouts, and the compressed
        // 16-bit targets whose pair is unpacked by the format the draw selects (a specialization
        // constant, spirv_memory.cpp UnpackColor16). The integer 16-bit targets keep integer
        // attachment types the module's float outputs do not model. The gate cannot see whether
        // an instruction is compressed (that is instruction state), so an uncompressed export
        // with a 16-bit format is admitted too; the module then writes nothing, as the old
        // BB_SPEC_CONST path does.
        switch (color.export_format) {
        case ::Gcn::ShaderExportFormat::ABGR_32:
        case ::Gcn::ShaderExportFormat::R_32:
        case ::Gcn::ShaderExportFormat::GR_32:
        case ::Gcn::ShaderExportFormat::AR_32:
        case ::Gcn::ShaderExportFormat::ABGR_FP16:
        case ::Gcn::ShaderExportFormat::ABGR_UNORM16:
        case ::Gcn::ShaderExportFormat::ABGR_SNORM16:
            break;
        default:
            // One line per (program, format) the gate does not model, bounded: the reason alone
            // does not say whether the target is an integer 16-bit one or a disabled export.
            {
                static std::mutex color_mutex;
                static std::set<std::tuple<u64, u32, u32, u32>> color_seen;
                std::scoped_lock color_lock{color_mutex};
                const auto key = std::tuple<u64, u32, u32, u32>{
                    fs.pgm_hash, u32(color.export_format), u32(color.data_format),
                    u32(color.num_format)};
                if (color_seen.size() < 24 && color_seen.insert(key).second) {
                    std::printf("V2 off: color format: ps %016llx export %u data %u number %u\n",
                                static_cast<unsigned long long>(fs.pgm_hash),
                                u32(color.export_format), u32(color.data_format),
                                u32(color.num_format));
                }
            }
            reason = "fs_color_format";
            return false;
        }
        if (color.num_conversion != ::Gcn::NumberConversion::None) {
            reason = "fs_color_convert";
            return false;
        }
        // The component order is draw state: the module selects each destination from the
        // pipeline key's swizzle (specialization constants 0..31, abi_v2/spec_constants.h).
        if (color.blend_self_scale) {
            reason = "fs_color_self_scale";
            return false;
        }
        if (::Gcn::GetNumberClass(color.num_format) != ::Gcn::NumberClass::Float) {
            reason = "fs_color_class";
            return false;
        }
        if (NeedsUnormFixup(profile, color)) {
            reason = "fs_color_unorm";
            return false;
        }
    }
    reason.clear();
    return true;
}

bool PairCompatible(const Shader::Info& vs, const Shader::RuntimeInfo& vs_runtime,
                    const Shader::Info& fs, const Shader::RuntimeInfo& fs_runtime,
                    std::span<const Shader::PsColorBuffer> fs_key_colors,
                    const Shader::Profile& profile,
                    const Gcn::VsOutputControl& vs_output_control, u32 v2_stages,
                    const FragmentInterface& v2_fs_iface, std::string& reason) {
    if (vs.hw_stage != Shader::HwStage::Vertex || fs.hw_stage != Shader::HwStage::Fragment) {
        reason = "stage";
        return false;
    }
    // A mixed pair keeps the old module for the stage the translator refused; that module carries
    // its own vertex fetch, interpolation prologue and epilogues, so only the replaced stage's
    // runtime state constrains the pair.
    const bool v2_vs = (v2_stages & (1u << u32(Shader::SwStage::Vertex))) != 0;
    const bool v2_fs = (v2_stages & (1u << u32(Shader::SwStage::Fragment))) != 0;
    if (!v2_vs && !v2_fs) {
        reason = "no_v2_stage";
        return false;
    }
    if (v2_vs && (!VertexStageCompatible(vs_runtime, reason) || !StageImagesCompatible(vs, reason))) {
        return false;
    }
    if (!v2_fs) {
        reason.clear();
        return true;
    }
    // The fragment module's emulated clip distances need the plain vertex module's varying at
    // Location 0 and its one-location shift; the fragment state's flag is the draw's (the same
    // registers both stages read). A hull/export producer never writes it. The same predicate
    // BuildVertexStageInfo uses keeps the two stages from disagreeing.
    const bool vs_clip_emulation =
        profile.needs_clip_distance_emulation &&
        VertexEmulatesClipDistances(vs, vs_runtime, vs_output_control);
    return FragmentStageCompatible(fs, fs_runtime, vs_runtime.hw.vs.motion_vectors,
                                   vs_clip_emulation, fs_key_colors, profile, v2_fs_iface, reason);
}

} // namespace Vulkan::ShaderV2
