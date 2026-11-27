// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport shader translator: the stages, and the state from the GPU registers a shader is
// compiled for (RuntimeInfo: per hardware and software stage). Two draws with the same program
// but different runtime info need different host shaders; it is part of the shader key.
#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

#include "common/types.h"
#include "gcn/formats.h"
#include "gcn/regs_geometry.h"
#include "gcn/regs_shader.h"
#include "gcn/xmacro.h"
#include "shader/frontend/tessellation.h"

// The tables below name the stages, the outputs and each stage's register state. The hardware's
// numbering stays explicit and a struct expands its table, so the field order (the layout) stays
// visible in one place.
#define BB_RT_HW_STAGES(X)                                                                        \
    X(Fragment, 0) X(Vertex, 1) X(Geometry, 2) X(Export, 3) X(Hull, 4) X(Local, 5) X(Compute, 6)
#define BB_RT_SW_STAGES(X)                                                                        \
    X(Fragment, 0) X(TessellationControl, 1) X(TessellationEval, 2) X(Vertex, 3)                   \
    X(Geometry, 4) X(Compute, 5) X(NumLogicalStages, 6)
#define BB_RT_OUTPUTS(X)                                                                          \
    X(None, 0) X(PointSize, 1) X(EdgeFlag, 2) X(KillFlag, 3) X(GsCutFlag, 4)                      \
    X(RenderTargetIndex, 5) X(ViewportIndex, 6) X(CullDist0, 7) X(CullDist1, 8)                   \
    X(CullDist2, 9) X(CullDist3, 10) X(CullDist4, 11) X(CullDist5, 12) X(CullDist6, 13)           \
    X(CullDist7, 14) X(ClipDist0, 15) X(ClipDist1, 16) X(ClipDist2, 17) X(ClipDist3, 18)          \
    X(ClipDist4, 19) X(ClipDist5, 20) X(ClipDist6, 21) X(ClipDist7, 22)
#define BB_RT_MRT_SWIZZLES(X) X(Identity, 0) X(Alt, 1) X(Reverse, 2) X(ReverseAlt, 3)

#define BB_RT_SW_VERTEX_FIELDS(X)                                                                 \
    X(u32, step_rate_0, ) X(u32, step_rate_1, ) X(u16, vertex_sgpr_offset, {})                    \
    X(u16, instance_sgpr_offset, {}) X(bool, tess_emulated_primitive, {})
#define BB_RT_LOCAL_FIELDS(X) X(u32, ls_stride, )
#define BB_RT_EXPORT_FIELDS(X) X(u32, vertex_data_size, )
#define BB_RT_VERTEX_FIELDS(X)                                                                    \
    X(u32, num_outputs, ) X(OutputMaps, outputs, )                                                \
    X(bool, emulate_depth_negative_one_to_one, {}) X(bool, clip_disable, {})                      \
    X(u32, user_clip_plane_mask, {}) X(bool, motion_vectors, {})
#define BB_RT_TESS_CONTROL_FIELDS(X)                                                              \
    X(u32, hs_output_cp_stride, ) X(u32, num_input_control_points, ) X(u32, num_threads, )        \
    X(::Gcn::TessellationType, tess_type, ) X(bool, offchip_lds_enable, ) X(u32, ls_stride, )     \
    X(u32, hs_output_base, )
#define BB_RT_TESS_EVAL_FIELDS(X)                                                                 \
    X(u32, hs_output_cp_stride, ) X(::Gcn::TessellationType, tess_type, )                         \
    X(::Gcn::TessellationTopology, tess_topology, )                                               \
    X(::Gcn::TessellationPartitioning, tess_partitioning, )
#define BB_RT_GEOMETRY_FIELDS(X)                                                                  \
    X(u32, num_outputs, ) X(OutputMaps, outputs, ) X(u32, num_invocations, {})                    \
    X(u32, output_vertices, {}) X(u32, in_vertex_data_size, {}) X(u32, out_vertex_data_size, {})  \
    X(::Gcn::PrimitiveType, in_primitive, ) X(GsOutputPrimTypes, out_primitive, )                 \
    X(::Gcn::GsScenario, mode, ) X(std::span<const u32>, vs_copy, ) X(u64, vs_copy_hash, )
#define BB_RT_PS_COLOR_BITS(X)                                                                    \
    X(::Gcn::DataFormat, data_format, 6) X(::Gcn::NumberFormat, num_format, 4)                    \
    X(::Gcn::NumberConversion, num_conversion, 3) X(::Gcn::ShaderExportFormat, export_format, 4)  \
    X(u32, blend_self_scale, 1)
#define BB_RT_PS_COLOR_FIELDS(X) X(::Gcn::CompMapping, swizzle)
#define BB_RT_PS_INPUT_FIELDS(X)                                                                  \
    X(u8, param_index, ) X(bool, is_default, ) X(bool, is_flat, ) X(u8, default_value, )
#define BB_RT_FRAGMENT_FIELDS(X)                                                                  \
    X(::Gcn::PsInput, en_flags, ) X(::Gcn::PsInput, addr_flags, ) X(u32, num_inputs, )            \
    X(PsInputs, inputs, ) X(ColorBuffers, color_buffers, )                                        \
    X(::Gcn::ShaderExportFormat, z_export_format, ) X(u8, num_samples, {1})                       \
    X(u8, mrtz_mask, {}) X(bool, front_face_all_bits, {false})                                    \
    X(bool, dual_source_blending, {false}) X(bool, clip_distance_emulation, {false})              \
    X(bool, motion_vectors, {false})
#define BB_RT_COMPUTE_FIELDS(X)                                                                   \
    X(u32, shared_memory_size, ) X(WorkgroupSize, workgroup_size, ) X(TgidEnables, tgid_enable, )
#define BB_RT_PROPERTIES_FIELDS(X)                                                                \
    X(::Gcn::FpDenormMode, fp_denorm_mode32, ) X(::Gcn::FpDenormMode, fp_denorm_mode16_64, )      \
    X(::Gcn::FpRoundMode, fp_round_mode32, ) X(::Gcn::FpRoundMode, fp_round_mode16_64, )          \
    X(u32, num_user_data, ) X(u32, num_input_vgprs, ) X(u32, num_allocated_vgprs, )
#define BB_RT_SW_INFO(X)                                                                          \
    X(SwVertexRuntimeInfo, vs) X(SwTessControlRuntimeInfo, tcs) X(SwTessEvalRuntimeInfo, tes)
#define BB_RT_HW_INFO(X)                                                                          \
    X(HwLocalRuntimeInfo, ls) X(HwExportRuntimeInfo, es) X(HwGeometryRuntimeInfo, gs)             \
    X(HwVertexRuntimeInfo, vs) X(HwFragmentRuntimeInfo, fs) X(HwComputeRuntimeInfo, cs)
#define BB_RT_HEAD_FIELDS(X) X(SwStage, sw_stage) X(HwStage, hw_stage)

namespace Shader {

/// The hardware stage a program runs as (its registers: PS, VS, GS, ES, HS, LS, CS).
enum class HwStage : u32 {
    BB_RT_HW_STAGES(BB_X_VALUE)
};

/// What the program does (Vertex after the tessellation stages: compilation order).
enum class SwStage : u32 {
    BB_RT_SW_STAGES(BB_X_VALUE)
};

constexpr u32 MaxStageTypes = u32(SwStage::NumLogicalStages);
constexpr u32 MaxEmulatedClipDistances = 4;

constexpr HwStage StageFromIndex(size_t stage_index) noexcept {
    return HwStage(stage_index);
}

/// What a VS/GS misc output vector component carries (SPI_SHADER_POS_FORMAT/PA_CL_VS_OUT_CNTL).
enum class Output : u8 {
    BB_RT_OUTPUTS(BB_X_VALUE)
};
using OutputMap = std::array<Output, 4>;
using OutputMaps = std::array<OutputMap, 3>;

struct SwVertexRuntimeInfo {
    BB_RT_SW_VERTEX_FIELDS(BB_X_DECL)

    bool operator==(const SwVertexRuntimeInfo& rhs) const noexcept = default;
};

/// Object motion vectors for temporal upscaling. G-buffer vertex shaders store their
/// clip-space positions per referenced vertex and read the previous frame's; the
/// fragment shader writes the screen-space difference to an extra color attachment.
struct MotionVectors {
    static constexpr u32 CurrentLocation = 30;  ///< varying: current clip position
    static constexpr u32 PreviousLocation = 31; ///< varying: previous clip position, z = valid
    static constexpr u32 Output = 7;            ///< color attachment index
    /// Per-draw parameters (u32x4: store base, load base, vertices per instance, flags) and
    /// the position array (vec4 per vertex; element 0 is scratch), fixed for the session.
    static inline u64 params_address = 0;
    static inline u64 positions_address = 0;
    static constexpr u32 FlagStore = 1;
    static constexpr u32 FlagLoad = 2;
    /// v2 vertex modules: the instance's entry of a per-draw table (u32 per instance at
    /// params_address + TableOffset + (offsets.w + instance) * 4) says what it does: 0xFFFFFFFF
    /// neither stores nor loads, 0 stores only, j + 1 also loads slot j of the load base
    /// (Motion::History::PrepareInstanced).
    static constexpr u32 FlagInstanceTable = 4;
    static constexpr u32 FrameSlots = 4;
    static constexpr u32 ParamsPerFrame = 8192;
    static constexpr u32 TableEntriesPerFrame = 32768;
    /// The tables follow the params (element 0 and FrameSlots x ParamsPerFrame, 32 bytes each).
    static constexpr u64 TableOffset = u64(1 + FrameSlots * ParamsPerFrame) * 32;
};

struct HwLocalRuntimeInfo {
    BB_RT_LOCAL_FIELDS(BB_X_DECL)

    bool operator==(const HwLocalRuntimeInfo& rhs) const noexcept = default;
};

struct HwExportRuntimeInfo {
    BB_RT_EXPORT_FIELDS(BB_X_DECL)

    bool operator==(const HwExportRuntimeInfo& rhs) const noexcept = default;
};

struct HwVertexRuntimeInfo {
    BB_RT_VERTEX_FIELDS(BB_X_DECL)

    bool operator==(const HwVertexRuntimeInfo& rhs) const noexcept = default;
};

struct SwTessControlRuntimeInfo {
    BB_RT_TESS_CONTROL_FIELDS(BB_X_DECL)

    bool operator==(const SwTessControlRuntimeInfo&) const = default;

    /// The hull shader writes no control points (output = input); a shader that only looks
    /// like one would just declare outputs the domain shader does not read.
    bool IsPassthrough() const {
        const bool no_base = hs_output_base == 0;
        return no_base && ls_stride == hs_output_cp_stride && num_threads == 1;
    };

    /// LS_HS_CONFIG holds the thread count, which passthrough shaders set to 1: then the
    /// output control points are the input ones.
    u32 NumOutputControlPoints() const {
        if (IsPassthrough()) {
            return num_input_control_points;
        }
        return num_threads;
    }
};

struct SwTessEvalRuntimeInfo {
    BB_RT_TESS_EVAL_FIELDS(BB_X_DECL)

    bool operator==(const SwTessEvalRuntimeInfo& rhs) const noexcept = default;
};

inline constexpr u32 GsMaxOutputStreams = 4;
using GsOutputPrimTypes = std::array<::Gcn::GsOutputPrimitiveType, GsMaxOutputStreams>;
struct HwGeometryRuntimeInfo {
    BB_RT_GEOMETRY_FIELDS(BB_X_DECL)

    bool operator==(const HwGeometryRuntimeInfo& rhs) const {
        if (num_outputs != rhs.num_outputs || !(outputs == rhs.outputs) ||
            num_invocations != rhs.num_invocations || output_vertices != rhs.output_vertices ||
            in_primitive != rhs.in_primitive) {
            return false;
        }
        return std::ranges::equal(out_primitive, rhs.out_primitive) &&
               vs_copy_hash == rhs.vs_copy_hash;
    }
};

enum class MrtSwizzle : u8 {
    BB_RT_MRT_SWIZZLES(BB_X_VALUE)
};
static constexpr u32 MaxColorBuffers = 8;

struct PsColorBuffer {
    BB_RT_PS_COLOR_BITS(BB_X_FIELD)
    BB_RT_PS_COLOR_FIELDS(BB_X_ALIAS)

    /// GCN applies blend factors to min/max while Vulkan ignores them: for min/max(src*src,
    /// dst*dst) the shader squares its output instead (the attachment stays squared).
    bool operator==(const PsColorBuffer& rhs) const = default;
};

using WorkgroupSize = std::array<u32, 3>;
using TgidEnables = std::array<bool, 3>;

struct HwFragmentRuntimeInfo {
    struct PsInput {
        BB_RT_PS_INPUT_FIELDS(BB_X_DECL)

        bool IsDefault() const {
            return !is_flat && is_default;
        }

        bool IsPassthrough() const {
            return is_default && is_flat;
        }

        bool operator==(const PsInput& rhs) const noexcept = default;
    };
    using PsInputs = std::array<PsInput, 32>;
    using ColorBuffers = std::array<PsColorBuffer, MaxColorBuffers>;
    BB_RT_FRAGMENT_FIELDS(BB_X_DECL)

    bool operator==(const HwFragmentRuntimeInfo& rhs) const noexcept {
        if (!(color_buffers == rhs.color_buffers) || !(en_flags == rhs.en_flags) ||
            !(addr_flags == rhs.addr_flags) || num_inputs != rhs.num_inputs ||
            z_export_format != rhs.z_export_format || num_samples != rhs.num_samples ||
            mrtz_mask != rhs.mrtz_mask || front_face_all_bits != rhs.front_face_all_bits ||
            dual_source_blending != rhs.dual_source_blending ||
            clip_distance_emulation != rhs.clip_distance_emulation ||
            motion_vectors != rhs.motion_vectors) {
            return false;
        }
        return std::ranges::equal(inputs.begin(), inputs.begin() + num_inputs, rhs.inputs.begin(),
                                  rhs.inputs.begin() + num_inputs);
    }
};

struct HwComputeRuntimeInfo {
    BB_RT_COMPUTE_FIELDS(BB_X_DECL)

    bool operator==(const HwComputeRuntimeInfo& rhs) const noexcept {
        if (shared_memory_size != rhs.shared_memory_size) {
            return false;
        }
        return workgroup_size == rhs.workgroup_size && tgid_enable == rhs.tgid_enable;
    }
};

/// The register state a shader is compiled for; compared per stage (the unions hold the
/// stage's member).
struct RuntimeInfo {
    BB_RT_HEAD_FIELDS(BB_X_ALIAS)
    struct Properties {
        BB_RT_PROPERTIES_FIELDS(BB_X_DECL)
        bool operator==(const Properties& rhs) const noexcept = default;
    } props;
    union SwInfo {
        BB_RT_SW_INFO(BB_X_ALIAS)
    } sw;
    union HwInfo {
        BB_RT_HW_INFO(BB_X_ALIAS)
    } hw;

    void Initialize(HwStage hw_stage_, SwStage sw_stage_) {
        std::memset(this, 0, sizeof(*this));
        hw_stage = hw_stage_;
        sw_stage = sw_stage_;
        if (hw_stage == HwStage::Fragment) {
            hw.fs.num_samples = 1;
        }
    }

    /// bbport: the color buffers as the translated code reads them: the number class of each
    /// (float, sint, uint) and no data format, unless the profile's unorm fixup reads both
    /// (KosmicKrisp). Bloodborne: the data format differed in 423 of its permutations' buffers,
    /// the number format in 226, the code not at all.
    void NormalizeColorBuffers(bool unorm_fixup) {
        if (hw_stage != HwStage::Fragment || unorm_fixup) {
            return;
        }
        for (auto& cb : hw.fs.color_buffers) {
            cb.data_format = {};
            const auto number_class = ::Gcn::GetNumberClass(cb.num_format);
            cb.num_format = number_class == ::Gcn::NumberClass::Sint   ? ::Gcn::NumberFormat::Sint
                            : number_class == ::Gcn::NumberClass::Uint ? ::Gcn::NumberFormat::Uint
                                                                       : ::Gcn::NumberFormat::Float;
        }
    }

    bool operator==(const RuntimeInfo& rhs) const noexcept {
        if (hw_stage != rhs.hw_stage || sw_stage != rhs.sw_stage || !(props == rhs.props)) {
            return false;
        }
        return HasSameSwInfo(rhs.sw) && HasSameHwInfo(rhs.hw);
    }

    bool HasSameSwInfo(const SwInfo& rhs) const noexcept {
        if (sw_stage == SwStage::Vertex) {
            return sw.vs == rhs.vs;
        }
        if (sw_stage == SwStage::TessellationControl) {
            return sw.tcs == rhs.tcs;
        }
        if (sw_stage == SwStage::TessellationEval) {
            return sw.tes == rhs.tes;
        }
        return true;
    }

    bool HasSameHwInfo(const HwInfo& rhs) const noexcept {
        if (hw_stage == HwStage::Local) {
            return hw.ls == rhs.ls;
        }
        if (hw_stage == HwStage::Export) {
            return hw.es == rhs.es;
        }
        if (hw_stage == HwStage::Geometry) {
            return hw.gs == rhs.gs;
        }
        if (hw_stage == HwStage::Vertex) {
            return hw.vs == rhs.vs;
        }
        if (hw_stage == HwStage::Fragment) {
            return hw.fs == rhs.fs;
        }
        if (hw_stage == HwStage::Compute) {
            return hw.cs == rhs.cs;
        }
        return true;
    }

    void InitFromTessConstants(Shader::TessellationDataConstantBuffer& constants) {
        switch (sw_stage) {
        case SwStage::TessellationControl:
            sw.tcs.hs_output_cp_stride = constants.hs_cp_stride;
            sw.tcs.ls_stride = constants.ls_stride;
            sw.tcs.hs_output_base = constants.hs_output_base;
            break;
        case SwStage::TessellationEval:
            sw.tes.hs_output_cp_stride = constants.hs_cp_stride;
            break;
        default:
            break;
        }
    }
};

} // namespace Shader

template <>
struct fmt::formatter<Shader::HwStage> {
    constexpr auto parse(format_parse_context& pc) {
        return pc.begin();
    }
    auto format(const Shader::HwStage stage, format_context& fc) const {
        static constexpr std::array labels{"fs", "vs", "gs", "es", "hs", "ls", "cs"};
        const size_t index = static_cast<size_t>(stage);
        return fmt::format_to(fc.out(), "{}", labels[index]);
    }
};
