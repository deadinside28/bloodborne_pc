// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "render/v2_stage_synth.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <unordered_map>

#include "gcn/formats.h"
#include "render/shader_v2.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "shader/v2/ir/mem.h"
#include "shader/v2/ir/op.h"
#include "shader/v2/plan/wave32.h"

namespace Vulkan::ShaderV2 {

namespace {

enum class ValueUseClass : u8 {
    None = 0,
    Float = 1u << 0,
    Int = 1u << 1,
};

u8 ClassifyOpUse(GcnV2::Ir::Op op) noexcept {
    using Op = GcnV2::Ir::Op;
    switch (op) {
    case Op::FAdd:
    case Op::FSub:
    case Op::FMul:
    case Op::FFma:
    case Op::FMin:
    case Op::FMax:
    case Op::FMin3:
    case Op::FMax3:
    case Op::FMed3:
    case Op::FNeg:
    case Op::FAbs:
    case Op::FFloor:
    case Op::FCeil:
    case Op::FTrunc:
    case Op::FRndNe:
    case Op::FFract:
    case Op::FExp2:
    case Op::FLog2:
    case Op::FRcp:
    case Op::FRsqrt:
    case Op::FSqrt:
    case Op::FSin:
    case Op::FCos:
    case Op::FLdexp:
    case Op::FConvert:
    case Op::FIsNan:
    case Op::FIsInf:
    case Op::FPClass:
    case Op::FCmp:
    case Op::CvtFToI:
    case Op::CvtFToU:
    case Op::F32ToF16:
    case Op::Pack2xF16:
    case Op::PackNormU16:
    case Op::PackNormI16:
    case Op::PackU8:
    case Op::Export:
    case Op::ImageSample:
    case Op::ImageGather:
        return u8(ValueUseClass::Float);
    case Op::IAdd:
    case Op::ISub:
    case Op::IMul:
    case Op::IMulHi:
    case Op::IMin:
    case Op::IMax:
    case Op::IAbs:
    case Op::INeg:
    case Op::ICmp:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Not:
    case Op::Shl:
    case Op::ShrL:
    case Op::ShrA:
    case Op::BitReverse:
    case Op::BitCount:
    case Op::FindLsb:
    case Op::FindMsb:
    case Op::FindSMsb:
    case Op::Bfe:
    case Op::Bfi:
    case Op::Bfm:
    case Op::AlignBit:
    case Op::AlignByte:
    case Op::SadU32:
    case Op::Select:
    case Op::CvtIToF:
    case Op::CvtUToF:
        return u8(ValueUseClass::Int);
    default:
        return u8(ValueUseClass::None);
    }
}

/// Collects consumer Op classification for every Entry VGPR, propagating through trivial Copy/Phi
/// chains so we can distinguish FragCoord (float) from FrontFacing (int/bool) and Float vs Uint
/// vertex attributes.
std::unordered_map<u32, u8> AnalyzeEntryVgprUses(const GcnV2::Ir::Program& ir) {
    std::unordered_map<u32, u32> value_to_entry_vgpr;
    for (u32 vid = 0; vid < ir.values.size(); ++vid) {
        const auto& val = ir.values[vid];
        if (val.kind == GcnV2::Ir::ValueKind::Entry && val.var != GcnV2::Ir::NoVar) {
            const auto vr = GcnV2::Ir::VariableOf(val.var);
            if (vr.kind == GcnV2::Ir::VarKind::Vgpr) {
                value_to_entry_vgpr.emplace(vid, vr.index);
            }
        }
    }

    // One forward pass over blocks propagates Copy/Bitcast aliases.
    for (const auto& block : ir.blocks) {
        for (const auto& inst : block.insts) {
            if (inst.result == GcnV2::Ir::NoValue || inst.args.empty()) {
                continue;
            }
            if (inst.op == GcnV2::Ir::Op::Copy || inst.op == GcnV2::Ir::Op::Bitcast) {
                if (const auto it = value_to_entry_vgpr.find(inst.args[0]);
                    it != value_to_entry_vgpr.end()) {
                    value_to_entry_vgpr.emplace(inst.result, it->second);
                }
            }
        }
    }

    std::unordered_map<u32, u8> vgpr_classes;
    for (const auto& block : ir.blocks) {
        for (const auto& inst : block.insts) {
            const u8 cls = ClassifyOpUse(inst.op);
            if (cls == 0) {
                continue;
            }
            for (const u32 arg : ir.Args(inst)) {
                if (const auto it = value_to_entry_vgpr.find(arg);
                    it != value_to_entry_vgpr.end()) {
                    vgpr_classes[it->second] |= cls;
                }
            }
        }
    }
    return vgpr_classes;
}

bool IsCubeIdSelectPattern(const GcnV2::Ir::Program& ir, u32 value_id, u32 depth = 0) {
    if (depth > 8 || value_id == GcnV2::Ir::NoValue || value_id >= ir.values.size()) {
        return false;
    }
    const auto& val = ir.Value(value_id);
    if (val.kind != GcnV2::Ir::ValueKind::Inst || val.block == GcnV2::Ir::NoBlock) {
        return false;
    }
    const auto& inst = ir.blocks[val.block].insts[val.index];
    if (inst.op == GcnV2::Ir::Op::Copy || inst.op == GcnV2::Ir::Op::Bitcast) {
        return !inst.args.empty() && IsCubeIdSelectPattern(ir, inst.args[0], depth + 1);
    }
    if (inst.op != GcnV2::Ir::Op::Select || inst.args.size() < 3) {
        return false;
    }
    auto is_const_f32 = [&](u32 id, float target) -> bool {
        if (id == GcnV2::Ir::NoValue || id >= ir.values.size()) {
            return false;
        }
        const auto& cv = ir.Value(id);
        if (cv.kind != GcnV2::Ir::ValueKind::Inst || cv.block == GcnV2::Ir::NoBlock) {
            return false;
        }
        const auto& cinst = ir.blocks[cv.block].insts[cv.index];
        if (cinst.op != GcnV2::Ir::Op::Const) {
            return false;
        }
        float f = 0.0f;
        std::memcpy(&f, &cinst.imm, sizeof(f));
        return f == target;
    };
    // V_CUBEID_F32 emits Select(z < 0, 5.0f, 4.0f) in its Z-major branch.
    if (is_const_f32(inst.args[1], 5.0f) && is_const_f32(inst.args[2], 4.0f)) {
        return true;
    }
    return IsCubeIdSelectPattern(ir, inst.args[1], depth + 1) ||
           IsCubeIdSelectPattern(ir, inst.args[2], depth + 1);
}

void SynthesizeImageAndSamplerSpecs(
    const GcnV2::FrontEnd& front,
    std::vector<GcnV2::Spirv::ImageSpecialization>& out_images,
    std::vector<GcnV2::Spirv::SamplerSpecialization>& out_samplers) {
    out_images.clear();
    out_samplers.clear();
    const auto& ir = front.ir;
    const auto& plan = front.plan;
    if (plan.resources.empty()) {
        return;
    }

    std::vector<bool> slot_cube(plan.resources.size(), false);
    std::vector<bool> slot_3d(plan.resources.size(), false);

    for (const auto& block : ir.blocks) {
        for (const auto& inst : block.insts) {
            if (inst.imm >= ir.mem.size() || inst.imm >= plan.node_slots.size()) {
                continue;
            }
            const auto& mem = ir.mem[inst.imm];
            if (mem.kind != GcnV2::Ir::MemKind::ImageSample &&
                mem.kind != GcnV2::Ir::MemKind::ImageGather &&
                mem.kind != GcnV2::Ir::MemKind::ImageLoad &&
                mem.kind != GcnV2::Ir::MemKind::ImageStore &&
                mem.kind != GcnV2::Ir::MemKind::ImageAtomic) {
                continue;
            }
            const u32 slot = plan.node_slots[inst.imm];
            if (slot == GcnV2::Plan::NoSlot || slot >= plan.resources.size()) {
                continue;
            }
            const u32 mod_words = GcnV2::Spirv::ImageModifierWords(mem.image_mods);
            if (mem.address_words <= mod_words) {
                continue;
            }
            const u32 coord_words = mem.address_words - mod_words;
            if (coord_words == 3 && mem.address_arg != GcnV2::Ir::NoArg) {
                const auto args = ir.Args(inst);
                const u32 third_coord_idx = mem.address_arg + mod_words + 2u;
                if (third_coord_idx < args.size() &&
                    IsCubeIdSelectPattern(ir, args[third_coord_idx])) {
                    slot_cube[slot] = true;
                } else if ((plan.resources[slot].usage & GcnV2::Plan::UsageArray) == 0) {
                    slot_3d[slot] = true;
                }
            }
        }
    }

    for (size_t i = 0; i < plan.resources.size(); ++i) {
        const auto& res = plan.resources[i];
        if (res.kind != GcnV2::Plan::ResourceKind::Image) {
            continue;
        }
        const bool is_cube = slot_cube[i];
        const bool is_3d = !is_cube && slot_3d[i];
        if (!is_cube && !is_3d) {
            continue;
        }
        GcnV2::Spirv::ImageSpecialization spec{};
        spec.slot = res.slot;
        spec.dim = is_3d ? GcnV2::Spirv::ImageDim::Dim3D : GcnV2::Spirv::ImageDim::Dim2D;
        spec.arrayed = !is_3d && ((res.usage & GcnV2::Plan::UsageArray) != 0);
        spec.cube = is_cube;
        out_images.push_back(spec);
    }
}

} // namespace

std::array<u32, Shader::AbiV2::SpecConstantCount> IdentityColorSpecConstants() {
    std::array<Shader::PsColorBuffer, Shader::MaxColorBuffers> buffers{};
    for (auto& cb : buffers) {
        cb.data_format = Gcn::DataFormat::Format8_8_8_8;
        cb.num_format = Gcn::NumberFormat::Unorm;
        cb.num_conversion = Gcn::NumberConversion::None;
        cb.export_format = Gcn::ShaderExportFormat::ABGR_32;
        cb.swizzle = Gcn::IdentityMapping;
    }
    std::array<u32, Shader::AbiV2::SpecConstantCount> values{};
    Shader::AbiV2::FillColorConstants(values, buffers);
    return values;
}

GcnV2::Spirv::ReadyInfo MakeCanonicalReadyInfo(const Shader::Profile& profile, bool flat_only,
                                               bool index_only, bool slim_6mrt) {
    GcnV2::Spirv::ReadyInfo ready{};
    ready.page_shift = profile.sparse_page_shift;
    ready.allow_images = true;
    ready.verify = false;
    ready.page_cache = true;
    ready.one_walk = true;
    ready.srt_direct = true;
    ready.typed_fast = true;
    ready.typed_spec = false;
    ready.typed_hw = false;
    ready.cost = 0;
    ready.tsharp_index = true;
    ready.flat_roots = true;
    ready.uniform_reads = true;
    ready.uniform_index = true;
    ready.lazy_sharp = true;
    ready.index_prologue = true;
    ready.index_only = index_only;
    ready.flat_cache = true;
    ready.slim_6mrt = slim_6mrt;
    ready.lane_ops = true;
    ready.scene_mip_bias = false;
    ready.smart_mip_bias = true;
    ready.allow_motion = false;
    ready.multistage = false;
    ready.gpu_flat_prep = false;
    ready.motion_param_from_row = false;
    ready.allow_formatted = true;
    ready.uniform_flat = true;
    ready.flat_only = flat_only;
    ready.bda_const = true;
    ready.typed_lazy_window = false;
    ready.nested_srt = true;
    return ready;
}

GcnV2::Spirv::FragmentStageInfo SynthesizeCanonicalFragmentStageInfo(
    const GcnV2::FrontEnd& front, const Shader::Profile& profile) {
    GcnV2::Spirv::FragmentStageInfo out{};
    out.bindless_all = false;
    out.integer_interpolation_fix = profile.needs_integer_interpolation_fix;
    out.barycentrics = profile.supports_amd_shader_explicit_vertex_parameter
                           ? GcnV2::Spirv::BarycentricMode::Amd
                       : profile.supports_fragment_shader_barycentric
                           ? GcnV2::Spirv::BarycentricMode::Khr
                           : GcnV2::Spirv::BarycentricMode::None;
    out.manual_interpolation = profile.needs_manual_interpolation;
    out.num_samples = 1;

    u32 interp_attrs = 0;
    u32 p2_attrs = 0;
    u32 mov_attrs = 0;
    u32 max_bary_pair = 0;
    bool has_bary = false;

    for (const auto& mem : front.ir.mem) {
        if (mem.kind != GcnV2::Ir::MemKind::Interp) {
            continue;
        }
        if (mem.attr < 32u) {
            interp_attrs |= 1u << mem.attr;
            if (mem.interp_mode == 2u) {
                mov_attrs |= 1u << mem.attr;
            } else {
                p2_attrs |= 1u << mem.attr;
            }
        }
        if (mem.interp_mode != 2u) {
            has_bary = true;
            max_bary_pair = std::max<u32>(max_bary_pair, u32(mem.interp_source) / 2u);
        }
    }

    if (has_bary) {
        const u32 pair_count = max_bary_pair + 1u;
        out.persp_center = true;
        if (pair_count >= 2u) {
            out.persp_centroid = true;
        }
        if (pair_count >= 3u) {
            out.persp_sample = true;
        }
    }

    const u32 bary_vgprs =
        (out.persp_sample ? 2u : 0u) + (out.persp_center ? 2u : 0u) + (out.persp_centroid ? 2u : 0u);

    const auto vgpr_uses = AnalyzeEntryVgprUses(front.ir);
    u32 max_pos_slot = 0;
    bool has_pos = false;
    bool has_front_face = false;
    for (const auto& [vgpr, cls] : vgpr_uses) {
        if (vgpr < bary_vgprs) {
            continue;
        }
        const u32 rel = vgpr - bary_vgprs;
        if (rel < 4u && (cls & u8(ValueUseClass::Float)) != 0) {
            has_pos = true;
            max_pos_slot = std::max(max_pos_slot, rel + 1u);
        } else if ((cls & u8(ValueUseClass::Int)) != 0) {
            has_front_face = true;
        }
    }

    if (has_pos) {
        if (max_pos_slot >= 1u) {
            out.pos_x = true;
            out.en_pos_x = true;
        }
        if (max_pos_slot >= 2u) {
            out.pos_y = true;
            out.en_pos_y = true;
        }
        if (max_pos_slot >= 3u) {
            out.pos_z = true;
            out.en_pos_z = true;
        }
        if (max_pos_slot >= 4u) {
            out.pos_w = true;
            out.en_pos_w = true;
        }
    }
    if (has_front_face) {
        out.front_face = true;
        out.en_front_face = true;
    }

    out.num_inputs = interp_attrs == 0u ? 0u : std::min<u32>(32u, u32(std::bit_width(interp_attrs)));
    for (u32 i = 0; i < out.num_inputs; ++i) {
        out.inputs[i].location = i;
        out.inputs[i].default_value = 0;
        out.inputs[i].is_default = false;
        out.inputs[i].is_flat = (((mov_attrs & ~p2_attrs) >> i) & 1u) != 0u;
        out.inputs[i].is_passthrough = false;
    }

    SynthesizeImageAndSamplerSpecs(front, out.images, out.samplers);
    return out;
}

GcnV2::Spirv::VertexStageInfo SynthesizeCanonicalVertexStageInfo(const GcnV2::FrontEnd& front,
                                                                 const Shader::Profile& profile,
                                                                 bool pulled) {
    GcnV2::Spirv::VertexStageInfo out{};
    out.max_viewport_width = profile.max_viewport_width;
    out.max_viewport_height = profile.max_viewport_height;
    out.exports = GcnV2::Spirv::DefaultVertexExportMap();
    out.clip_distance_emulation = profile.needs_clip_distance_emulation;

    const auto vgpr_uses = AnalyzeEntryVgprUses(front.ir);
    u32 num_sys_vgprs = 0;
    std::vector<u32> attr_bases;

    for (const auto& [vgpr, cls] : vgpr_uses) {
        (void)cls;
        if (vgpr < 4u) {
            num_sys_vgprs = std::max(num_sys_vgprs, vgpr + 1u);
        } else if (front.has_fetch_shader && !pulled) {
            attr_bases.push_back((vgpr / 4u) * 4u);
        }
    }
    out.num_input_vgprs = num_sys_vgprs;

    if (!attr_bases.empty()) {
        std::sort(attr_bases.begin(), attr_bases.end());
        attr_bases.erase(std::unique(attr_bases.begin(), attr_bases.end()), attr_bases.end());
        u32 location = 0;
        for (const u32 base : attr_bases) {
            if (location >= 32u) {
                break;
            }
            bool any_float = false;
            bool any_int = false;
            for (u32 c = 0; c < 4u; ++c) {
                if (const auto it = vgpr_uses.find(base + c); it != vgpr_uses.end()) {
                    any_float |= (it->second & u8(ValueUseClass::Float)) != 0;
                    any_int |= (it->second & u8(ValueUseClass::Int)) != 0;
                }
            }
            GcnV2::Spirv::VertexInputAttribute attr{};
            attr.location = location++;
            attr.dest_vgpr = base;
            attr.number_format =
                (any_int && !any_float) ? Gcn::NumberFormat::Uint : Gcn::NumberFormat::Float;
            attr.number_conversion = Gcn::NumberConversion::None;
            attr.swizzle = Gcn::IdentityMapping;
            out.attributes.push_back(attr);
        }
    }

    SynthesizeImageAndSamplerSpecs(front, out.images, out.samplers);
    return out;
}

GcnV2::Spirv::ComputeInfo SynthesizeCanonicalComputeInfo(const GcnV2::FrontEnd& front,
                                                         std::span<const u32> code) {
    (void)code;
    GcnV2::Spirv::ComputeInfo out{};
    out.num_thread = {64u, 1u, 1u};
    out.tgid_enable = {true, true, true};

    u32 max_ud = 0;
    for (const auto& val : front.ir.values) {
        if (val.kind != GcnV2::Ir::ValueKind::Entry || val.var == GcnV2::Ir::NoVar) {
            continue;
        }
        const auto vr = GcnV2::Ir::VariableOf(val.var);
        if (vr.kind == GcnV2::Ir::VarKind::Sgpr && vr.index < 16u) {
            max_ud = std::max(max_ud, vr.index + 1u);
        }
    }
    out.user_data_dwords = max_ud;

    u32 max_lds = 0;
    bool has_shared = false;
    for (const auto& mem : front.ir.mem) {
        if (mem.kind != GcnV2::Ir::MemKind::SharedLoad &&
            mem.kind != GcnV2::Ir::MemKind::SharedStore &&
            mem.kind != GcnV2::Ir::MemKind::SharedAtomic) {
            continue;
        }
        has_shared = true;
        const std::string_view name =
            mem.name < front.ir.mem_names.size() ? std::string_view{front.ir.mem_names[mem.name]}
                                                 : std::string_view{};
        const u32 bytes = GcnV2::Ir::DsElementBytes(name, mem.size);
        const u32 elem_bytes = bytes != 0u ? bytes : 4u;
        const u32 end0 = u32(mem.ds_offset0) + elem_bytes;
        const u32 end1 = (mem.flags & GcnV2::Ir::MemFlags::MemDual) != 0
                             ? (u32(mem.ds_offset1) + elem_bytes)
                             : 0u;
        max_lds = std::max({max_lds, end0, end1, u32(mem.ds_offset) + elem_bytes});
    }
    if (has_shared) {
        const u32 aligned = (std::max(max_lds, 256u) + 255u) & ~255u;
        out.lds_size = std::min(aligned, 65536u);
    }

    SynthesizeImageAndSamplerSpecs(front, out.images, out.samplers);
    return out;
}

CanonicalStageCompileResult TryCompileCanonicalStageSpirv(
    const GcnV2::FrontEnd& front, GcnV2::Spirv::Stage stage, const Shader::Profile& profile,
    const GcnV2::Spirv::ReadyInfo& ready_info, u64 program_hash, u32 subgroup_size) {
    CanonicalStageCompileResult res{};
    res.stage = stage;
    res.ready_info = ready_info;
    if (!front.ok) {
        res.reason = front.reason;
        res.detail = front.detail;
        return res;
    }
    res.requires_wave64 = GcnV2::Plan::RequiresWave64(front.ir, front.plan, stage);
    if (subgroup_size == 0u) {
        const u32 sw_stage = (stage == GcnV2::Spirv::Stage::Fragment)
                                 ? u32(Shader::SwStage::Fragment)
                             : (stage == GcnV2::Spirv::Stage::Compute)
                                 ? u32(Shader::SwStage::Compute)
                             : (stage == GcnV2::Spirv::Stage::Geometry)
                                 ? u32(Shader::SwStage::Geometry)
                             : (stage == GcnV2::Spirv::Stage::Hull)
                                 ? u32(Shader::SwStage::TessellationControl)
                             : (stage == GcnV2::Spirv::Stage::Domain)
                                 ? u32(Shader::SwStage::TessellationEval)
                                 : u32(Shader::SwStage::Vertex);
        if (AutoWave32Enabled() && AutoWave32StageSupported(sw_stage) && !res.requires_wave64) {
            subgroup_size = 32u;
        } else {
            subgroup_size = profile.SubgroupSize(sw_stage);
            if (subgroup_size == 0u) {
                subgroup_size = 64u;
            }
        }
    }
    res.subgroup_size = subgroup_size;

    GcnV2::TranslateOptions options{};
    options.subgroup_size = subgroup_size;
    options.user_data_binding = GcnV2::Spirv::IsVertexClass(stage) ? UserDataBindingVertex
                                                                   : UserDataBindingFragment;
    options.user_data_vertex = GcnV2::Spirv::IsVertexClass(stage);
    options.buffer_offsets = false;
    options.program_hash = program_hash;
    options.ready = (stage == GcnV2::Spirv::Stage::Compute) ? nullptr : &ready_info;

    u32 ud_mask = 0;
    for (const auto& val : front.ir.values) {
        if (val.kind == GcnV2::Ir::ValueKind::Entry && val.var != GcnV2::Ir::NoVar) {
            const auto vr = GcnV2::Ir::VariableOf(val.var);
            if (vr.kind == GcnV2::Ir::VarKind::Sgpr && vr.index < 16u) {
                ud_mask |= 1u << vr.index;
            }
        }
    }
    options.user_data_mask = ud_mask;

    if (stage == GcnV2::Spirv::Stage::Fragment) {
        res.fragment_info = SynthesizeCanonicalFragmentStageInfo(front, profile);
        options.fragment = &*res.fragment_info;
        options.bindless = false;
    } else if (GcnV2::Spirv::IsVertexClass(stage)) {
        res.vertex_info = SynthesizeCanonicalVertexStageInfo(front, profile, false);
        options.vertex = &*res.vertex_info;
        options.exports = &res.vertex_info->exports;
    } else if (stage == GcnV2::Spirv::Stage::Compute) {
        res.compute_info = SynthesizeCanonicalComputeInfo(front, front.code);
        options.compute = &*res.compute_info;
        options.ready = nullptr;
    } else {
        res.reason = "unsupported_stage";
        return res;
    }

    const GcnV2::Translation tr = GcnV2::Translate(front, stage, options);
    res.ok = tr.ok;
    res.reason = tr.reason;
    res.detail = tr.detail;
    res.spirv = std::move(tr.spirv);
    return res;
}

CanonicalStageCompileResult TryCompileCanonicalStageSpirv(
    const CachedFrontEnd& cached, const Shader::Profile& profile,
    const GcnV2::Spirv::ReadyInfo& ready_info) {
    if (cached.front == nullptr) {
        CanonicalStageCompileResult res{};
        res.stage = cached.stage;
        res.reason = "null_frontend";
        return res;
    }
    return TryCompileCanonicalStageSpirv(*cached.front, cached.stage, profile, ready_info,
                                         cached.code_hash, cached.subgroup_size);
}

} // namespace Vulkan::ShaderV2
