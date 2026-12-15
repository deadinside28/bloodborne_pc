// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/v2_stage_info.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/arch.h"
#include "gcn/sharps.h"
#include "shader/frontend/copy_shader.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shader/ir/attribute.h"
#include "shader/srt_walker.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/decode.h"
#include "shader/v2/ir/build.h"
#include "shader/v2/plan/plan.h"

#ifdef ARCH_X86_64
#include <xbyak/xbyak.h>
#endif

namespace Vulkan {

namespace {

using GcnV2::Ir::MemFlags;
using GcnV2::Ir::MemInfo;
using GcnV2::Ir::MemKind;
using GcnV2::Ir::Op;
using GcnV2::Plan::RefKind;
using Shader::IR::Attribute;

/// The whole v2 front end of one program, as the stage info needs it: the decoded instructions
/// (for S_SWAPPC_B64, which the IR does not carry), the IR and the resource plan. This is the
/// same sequence GcnV2::Translate runs before SPIR-V (shader/v2/pipeline.cpp BuildFrontEnd), so
/// the slots the Info names are the slots and flat locations the plan derives.
struct FrontEnd {
    std::vector<GcnV2::Inst> insts;
    GcnV2::Cfg::Program cfg;
    GcnV2::Cfg::Dominators dominators;
    GcnV2::Cfg::Tree tree;
    GcnV2::Ir::Program ir;
    GcnV2::Plan::Plan plan;
};

[[nodiscard]] bool BuildFrontEnd(std::span<const u32> code, FrontEnd& out) {
    const std::span<const u8> bytes{reinterpret_cast<const u8*>(code.data()),
                                    code.size() * sizeof(u32)};
    GcnV2::DecodeError decode_error;
    if (!GcnV2::DecodeProgram(bytes, out.insts, &decode_error)) {
        return false;
    }
    GcnV2::Cfg::BuildError cfg_error;
    if (!GcnV2::Cfg::Build(out.insts, out.cfg, &cfg_error)) {
        return false;
    }
    GcnV2::Cfg::AnalyzeExec(out.insts, out.cfg);
    GcnV2::Cfg::DomError dom_error;
    if (!GcnV2::Cfg::ComputeDominators(out.cfg, out.dominators, &dom_error)) {
        return false;
    }
    GcnV2::Cfg::LoopInfo loops;
    GcnV2::Cfg::LoopError loop_error;
    if (!GcnV2::Cfg::FindLoops(out.cfg, out.dominators, loops, &loop_error)) {
        return false;
    }
    GcnV2::Cfg::StructureError structure_error;
    if (!GcnV2::Cfg::Structure(out.cfg, out.dominators, loops, out.tree, &structure_error)) {
        return false;
    }
    GcnV2::Ir::BuildError ir_error;
    if (!GcnV2::Ir::BuildIr(out.insts, out.cfg, out.dominators, out.tree, out.ir, &ir_error)) {
        return false;
    }
    out.plan = GcnV2::Plan::BuildPlan(out.ir);
    return true;
}

[[nodiscard]] bool IsVertexClass(Shader::HwStage stage) noexcept {
    return stage == Shader::HwStage::Vertex || stage == Shader::HwStage::Export ||
           stage == Shader::HwStage::Local;
}

[[nodiscard]] const GcnV2::Ir::Inst* InstOf(const GcnV2::Ir::Program& program, u32 value) {
    if (value == GcnV2::Ir::NoValue || value >= program.values.size()) {
        return nullptr;
    }
    const GcnV2::Ir::ValueInfo& info = program.Value(value);
    if (info.kind != GcnV2::Ir::ValueKind::Inst || info.block == GcnV2::Ir::NoBlock) {
        return nullptr;
    }
    return &program.blocks[info.block].insts[info.index];
}

/// The V#/T#/S# dwords that live in a constant table (a user-data pointer, S_LOAD). `GetSharp`
/// reads descriptors out of `Info::FlatUserData()` only, so those words are appended after the
/// user-data registers and refilled at every `RefreshFlatBuf` by the generated walker below.
struct TableRead {
    u32 root = 0;   ///< user-data SGPR pair holding the 64-bit table pointer
    u32 offset = 0; ///< byte offset of the dword in that table
    u32 flat = 0;   ///< dword index in the flattened user data
};

class TableReads {
public:
    /// The flattened index of one table dword, shared by every descriptor that reads it.
    u32 Slot(u32 root, u32 offset) {
        for (const TableRead& read : reads_) {
            if (read.root == root && read.offset == offset) {
                return read.flat;
            }
        }
        reads_.push_back(TableRead{root, offset, next_});
        return next_++;
    }

    [[nodiscard]] const std::vector<TableRead>& Reads() const noexcept {
        return reads_;
    }

    [[nodiscard]] u32 Words() const noexcept {
        return next_ - Shader::NUM_USER_DATA_REGS;
    }

private:
    std::vector<TableRead> reads_;
    u32 next_ = Shader::NUM_USER_DATA_REGS;
};

/// Fills one resource's SharpFetch exactly as the old resource discovery pass does: a dword is
/// either the immediate bits, a flat-user-data index, or (for a table read) an appended slot.
template <typename Sharp>
[[nodiscard]] bool FillSharp(const GcnV2::Plan::Resource& resource, TableReads& tables,
                             Shader::SharpFetch<Sharp>& fetch) {
    constexpr size_t Count = Shader::SharpFetch<Sharp>::N;
    fetch = {};
    const u32 dwords = std::min<u32>(resource.dwords, u32(Count));
    for (u32 i = 0; i < dwords; ++i) {
        const GcnV2::Plan::DwordSource& source = resource.sources[i];
        if (source.kind == RefKind::Immediate) {
            fetch.immediates[i] = u32(source.value);
            continue;
        }
        if (source.kind != RefKind::UserData) {
            // A dynamic descriptor cannot be named; the caller keeps the resource out of the
            // lists (a drawn use of it binds an empty sharp, as the old path does).
            return false;
        }
        if (source.table) {
            fetch.offsets[i] = Shader::SharpLocation(tables.Slot(source.root, source.offset));
        } else {
            // The tracer's roots and offsets address the flattened user data the same way the
            // old SharpFetch does: the SGPR of dword 0 plus the dword distance.
            fetch.offsets[i] = Shader::SharpLocation(source.root + source.offset / 4);
        }
        fetch.load_mask |= u8(1u << i);
    }
    return true;
}

/// The x86 walker that refills the table dwords of `RefreshFlatBuf`: for every SRT table read,
/// load the 64-bit pointer the program keeps in its user data, mask it to the port's 48-bit guest
/// addresses and copy the dword. The destination of the load is R10D, the register the shared SRT
/// walker fault handler (srt_walker.cpp) supplies a zero for, so a stale
/// table pointer reads zero instead of stopping the port.
[[nodiscard]] Shader::PFN_SrtWalker BuildTableWalker(const std::vector<TableRead>& reads,
                                                    u32& size) {
    size = 0;
#ifdef ARCH_X86_64
    if (reads.empty()) {
        return nullptr;
    }
    Xbyak::CodeGenerator code{size_t(reads.size()) * 64 + 64};
    using namespace Xbyak::util;
    for (const TableRead& read : reads) {
        if (read.root + 1 >= Shader::NUM_USER_DATA_REGS) {
            // The pointer pair runs past the user data: an empty descriptor is the honest read.
            continue;
        }
        code.push(rdi);
        code.mov(rdi, code.ptr[rdi + read.root * 4]);
        code.mov(r10, 0xFFFFFFFFFFFFull);
        code.and_(rdi, r10);
        code.mov(r10d, code.dword[rdi + read.offset]);
        code.mov(code.dword[rsi + read.flat * 4], r10d);
        code.pop(rdi);
    }
    code.ret();
    code.ready();
    size = code.getSize();
    return Shader::RegisterWalkerCode(code.getCode(), size);
#else
    (void)reads;
    return nullptr;
#endif
}

/// Marks the entry SGPRs the program actually reads (0..NUM_USER_DATA_REGS-1). A register the
/// S_SWAPPC_B64 fetch pointer uses is not part of the IR, so it is not counted: the same set v1's
/// UserDataMask gets (the prologue's whole copy there is an artifact of the old backend's
/// GetUserData form; v2 packs only what the module reads into PushData::ud_regs).
void CollectUserDataMask(const GcnV2::Ir::Program& program, Shader::Info& info) {
    const auto note = [&program, &info](u32 value) {
        if (value == GcnV2::Ir::NoValue || value >= program.values.size()) {
            return;
        }
        const GcnV2::Ir::ValueInfo& entry = program.Value(value);
        if (entry.kind != GcnV2::Ir::ValueKind::Entry || entry.var == GcnV2::Ir::NoVar) {
            return;
        }
        const GcnV2::Ir::VarRef var = GcnV2::Ir::VariableOf(entry.var);
        if (var.kind == GcnV2::Ir::VarKind::Sgpr && var.index < Shader::NUM_USER_DATA_REGS) {
            info.ud_mask.Set(Shader::IR::ScalarReg(var.index));
        }
    };
    for (const GcnV2::Ir::Block& block : program.blocks) {
        for (const GcnV2::Ir::Inst& inst : block.insts) {
            for (const u32 arg : inst.args) {
                note(arg);
            }
        }
        for (const GcnV2::Ir::Phi& phi : block.phis) {
            for (const u32 incoming : phi.incoming) {
                note(incoming);
            }
        }
    }
}

Shader::IR::Attribute ExportAttribute(u32 target) {
    return Shader::IR::Attribute(u32(Shader::IR::Attribute::RenderTarget0) + target);
}

/// The ClipDistance/CullDistance index an output map entry names, or NoAttribute.
[[nodiscard]] bool MappedAttribute(Shader::Output output, Attribute& attribute) {
    if (output >= Shader::Output::ClipDist0 && output <= Shader::Output::ClipDist7) {
        attribute = Attribute::ClipDistance;
        return true;
    }
    if (output >= Shader::Output::CullDist0 && output <= Shader::Output::CullDist7) {
        attribute = Attribute::CullDistance;
        return true;
    }
    switch (output) {
    case Shader::Output::PointSize:
        attribute = Attribute::PointSize;
        return true;
    case Shader::Output::RenderTargetIndex:
        attribute = Attribute::RenderTargetIndex;
        return true;
    case Shader::Output::ViewportIndex:
        attribute = Attribute::ViewportIndex;
        return true;
    default:
        return false;
    }
}

/// The distance index of a ClipDist0..7 / CullDist0..7 entry (the component v1 stores).
u32 DistanceIndex(Shader::Output output) {
    return output >= Shader::Output::CullDist0
               ? u32(output) - u32(Shader::Output::CullDist0)
               : u32(output) - u32(Shader::Output::ClipDist0);
}

/// EXP: render targets (mrt_mask and stores), positions (mapped to the clip/cull distances, the
/// point size and the indices by the draw's PA_CL_VS_OUT_CNTL, as IR::ExportPosition does for
/// v1), the depth/stencil/sample-mask target and parameters. A fragment EXP with VM discards the
/// lanes outside EXEC (frontend/translate/export.cpp EmitExport).
void NoteExport(const MemInfo& mem, const Shader::RuntimeInfo& runtime, Shader::Info& info) {
    const u32 target = mem.exp_target;
    const u32 enabled = mem.exp_en;
    if (target <= 7) {
        info.mrt_mask |= u8(1u << target);
        if (enabled == 0) {
            return;
        }
        for (u32 comp = 0; comp < 4; ++comp) {
            if ((enabled & (1u << comp)) != 0) {
                info.stores.Set(ExportAttribute(target), comp);
            }
        }
        return;
    }
    if (target == 8) {
        if (runtime.hw_stage != Shader::HwStage::Fragment) {
            return;
        }
        // Depth, stencil and the sample mask, in the export's component order; the draw's
        // MRTZ mask decides which components this target carries.
        const u32 mask = enabled & runtime.hw.fs.mrtz_mask;
        static constexpr std::array attributes{Attribute::Depth, Attribute::StencilRef,
                                               Attribute::SampleMask};
        for (u32 comp = 0; comp < attributes.size(); ++comp) {
            if ((mask & (1u << comp)) != 0) {
                info.stores.Set(attributes[comp]);
            }
        }
        return;
    }
    if (target >= 12 && target <= 15) {
        const Attribute position = Attribute(u32(Attribute::Position0) + (target - 12));
        for (u32 comp = 0; comp < 4; ++comp) {
            if ((enabled & (1u << comp)) == 0) {
                continue;
            }
            if (target == 12) {
                info.stores.Set(position, comp);
                continue;
            }
            // POS1..3 carry draw-mapped system outputs; the union members share this layout (the
            // old frontend reads hw.vs for every stage too).
            Attribute mapped{};
            const Shader::Output output = runtime.hw.vs.outputs[target - 13][comp];
            if (!MappedAttribute(output, mapped)) {
                continue;
            }
            if (mapped == Attribute::ClipDistance || mapped == Attribute::CullDistance) {
                info.stores.Set(mapped, DistanceIndex(output));
            } else {
                info.stores.Set(mapped);
            }
        }
        return;
    }
    if (target >= 32 && target <= 63) {
        const Attribute param = Attribute(u32(Attribute::Param0) + (target - 32));
        for (u32 comp = 0; comp < 4; ++comp) {
            if ((enabled & (1u << comp)) != 0) {
                info.stores.Set(param, comp);
            }
        }
    }
}

/// The barycentric attribute a fragment prologue VGPR holds, in the allocation order of the old
/// frontend's IterateBarycentrics (frontend/translate/translate.cpp) and the v2 emitter's
/// BarycentricAt (shader/v2/spirv/spirv_interface.cpp). `first` is the VGPR of the I component
/// (or of the pull model's first component).
[[nodiscard]] bool BarycentricQualifier(const Shader::HwFragmentRuntimeInfo& fs, u32 vgpr,
                                        Shader::Qualifier& primary, Shader::Qualifier& auxiliary) {
    u32 at = 0;
    const auto pair = [&](bool allocated, Shader::Qualifier name,
                          Shader::Qualifier aux) -> bool {
        if (!allocated) {
            return false;
        }
        if (vgpr == at || vgpr == at + 1) {
            primary = name;
            auxiliary = aux;
            return true;
        }
        at += 2;
        return false;
    };
    if (pair(fs.addr_flags.persp_sample_ena, Shader::Qualifier::Smooth,
             Shader::Qualifier::Sample) ||
        pair(fs.addr_flags.persp_center_ena, Shader::Qualifier::Smooth,
             Shader::Qualifier::None) ||
        pair(fs.addr_flags.persp_centroid_ena, Shader::Qualifier::Smooth,
             Shader::Qualifier::Centroid)) {
        return true;
    }
    if (fs.addr_flags.persp_pull_model_ena) {
        if (vgpr >= at && vgpr < at + 3) {
            primary = Shader::Qualifier::Smooth;
            auxiliary = Shader::Qualifier::None;
            return true;
        }
        at += 3;
    }
    if (pair(fs.addr_flags.linear_sample_ena, Shader::Qualifier::NoPerspective,
             Shader::Qualifier::Sample) ||
        pair(fs.addr_flags.linear_center_ena, Shader::Qualifier::NoPerspective,
             Shader::Qualifier::None) ||
        pair(fs.addr_flags.linear_centroid_ena, Shader::Qualifier::NoPerspective,
             Shader::Qualifier::Centroid)) {
        return true;
    }
    return false;
}

/// The fragment program's inputs: the VINTRP slots it reads (with the qualifier their barycentric
/// or flat MOV source stands for, exactly as frontend/translate/vector_interpolation.cpp records
/// them) and the prologue attributes SPI_PS_INPUT_ADDR/ENA allocate for the draw's registers.
void CollectFragmentInputs(const GcnV2::Ir::Program& program,
                           const Shader::RuntimeInfo& runtime, const Shader::Profile& profile,
                           Shader::Info& info) {
    const Shader::HwFragmentRuntimeInfo& fs = runtime.hw.fs;
    for (const MemInfo& mem : program.mem) {
        if (mem.kind != MemKind::Interp || mem.attr >= Shader::IR::NumParams) {
            continue;
        }
        info.loads.Set(Attribute(u32(Attribute::Param0) + mem.attr), mem.chan);
        const Shader::HwFragmentRuntimeInfo::PsInput& input = fs.inputs[mem.attr];
        Shader::Info::Interpolation& interpolation = info.fs_interpolation[mem.attr];
        if (mem.interp_mode == 2) {
            // V_INTERP_MOV_F32: a flat value, or one vertex's value on a host with per-vertex
            // attribute access.
            const bool per_vertex = profile.supports_amd_shader_explicit_vertex_parameter ||
                                    profile.supports_fragment_shader_barycentric;
            interpolation.primary =
                per_vertex ? Shader::Qualifier::PerVertex : Shader::Qualifier::Flat;
            continue;
        }
        if (mem.interp_mode != 1 || input.IsDefault() || input.is_flat) {
            // P1 writes nothing when the host interpolates; a default slot's value is a constant
            // and a flat slot is interpolated by the hardware (both have no qualifier to record).
            continue;
        }
        if (profile.needs_manual_interpolation) {
            interpolation.primary = Shader::Qualifier::PerVertex;
            continue;
        }
        Shader::Qualifier primary{};
        Shader::Qualifier auxiliary{};
        if (BarycentricQualifier(fs, mem.interp_source, primary, auxiliary)) {
            interpolation.primary = primary;
            interpolation.auxiliary = auxiliary;
        }
    }

    // The prologue's SPI_PS_INPUT_ADDR allocations the draw enables: the fragment module builds
    // these from the register state, so the metadata names the same attributes the old prologue
    // read (frontend/translate/translate.cpp EmitPrologue).
    const Gcn::PsInput& addr = fs.addr_flags;
    const Gcn::PsInput& en = fs.en_flags;
    const auto enabled = [](bool allocated, bool on) { return allocated && on; };
    if (enabled(addr.pos_x_float_ena, en.pos_x_float_ena)) {
        info.loads.Set(Attribute::FragCoord, 0);
    }
    if (enabled(addr.pos_y_float_ena, en.pos_y_float_ena)) {
        info.loads.Set(Attribute::FragCoord, 1);
    }
    if (enabled(addr.pos_z_float_ena, en.pos_z_float_ena)) {
        info.loads.Set(Attribute::FragCoord, 2);
    }
    if (enabled(addr.pos_w_float_ena, en.pos_w_float_ena)) {
        info.loads.Set(Attribute::FragCoord, 3);
    }
    if (enabled(addr.front_face_ena, en.front_face_ena)) {
        info.loads.Set(Attribute::IsFrontFace);
    }
    if (enabled(addr.ancillary_ena, en.ancillary_ena)) {
        info.loads.Set(Attribute::PackedAncillary);
    }
    if (enabled(addr.sample_coverage_ena, en.sample_coverage_ena)) {
        info.loads.Set(Attribute::SampleMask);
        if (std::clamp<u32>(fs.num_samples, 1U, 16U) > 1) {
            info.loads.Set(Attribute::IsHelperInvocation);
        }
    }
    if (profile.supports_amd_shader_explicit_vertex_parameter ||
        profile.supports_fragment_shader_barycentric) {
        static constexpr std::array attributes{
            Attribute::BaryCoordNoPerspSample, Attribute::BaryCoordNoPersp,
            Attribute::BaryCoordNoPerspCentroid, Attribute::BaryCoordSmooth,
            Attribute::BaryCoordSmoothCentroid, Attribute::BaryCoordSmoothSample,
            Attribute::BaryCoordPullModel};
        const std::array<bool, 7> allocated{
            addr.linear_sample_ena, addr.linear_center_ena, addr.linear_centroid_ena,
            addr.persp_center_ena, addr.persp_centroid_ena, addr.persp_sample_ena,
            addr.persp_pull_model_ena};
        for (size_t i = 0; i < attributes.size(); ++i) {
            if (allocated[i]) {
                info.loads.Set(attributes[i]);
            }
        }
    }
}

/// The attributes a vertex-class program's prologue reads (frontend/translate/translate.cpp):
/// the vertex/instance ids and the indirect draw's base values.
void CollectVertexInputs(const Shader::RuntimeInfo& runtime, Shader::Info& info) {
    info.loads.Set(Attribute::VertexId);
    const u32 input_vgprs = runtime.props.num_input_vgprs;
    if (input_vgprs > 2 || (input_vgprs > 0 && runtime.sw.vs.step_rate_0 != 0) ||
        (input_vgprs > 1 && runtime.sw.vs.step_rate_1 != 0)) {
        info.loads.Set(Attribute::InstanceId);
    }
    if (runtime.sw.vs.vertex_sgpr_offset != 0) {
        info.loads.Set(Attribute::BaseVertex);
    }
    if (runtime.sw.vs.instance_sgpr_offset != 0) {
        info.loads.Set(Attribute::BaseInstance);
    }
}

void CollectComputeInputs(const Shader::RuntimeInfo& runtime, Shader::Info& info) {
    for (u32 i = 0; i < 3; ++i) {
        info.loads.Set(Attribute::LocalInvocationId, i);
        if (runtime.hw.cs.tgid_enable[i]) {
            info.loads.Set(Attribute::WorkgroupId, i);
        }
    }
}

/// The device features the program uses, from its IR ops and memory nodes. The names and the
/// opcode mapping mirror shader/ir/passes/shader_info_collection_pass.cpp; the v2-only parts
/// (a descriptor read the plan could not trace, DS_SWIZZLE's quad/shuffle modes) map to the same
/// flags the old backend would need for them.
void CollectFeatures(const GcnV2::Ir::Program& program, const GcnV2::Plan::Plan& plan,
                     Shader::Info& info) {
    for (const GcnV2::Ir::ValueInfo& value : program.values) {
        info.uses_fp16 |= value.type == GcnV2::Ir::Type::F16;
        info.uses_fp64 |= value.type == GcnV2::Ir::Type::F64;
    }
    for (const GcnV2::Ir::Block& block : program.blocks) {
        for (const GcnV2::Ir::Inst& inst : block.insts) {
            switch (inst.op) {
            case Op::Ballot:
                info.uses_group_ballot = true;
                info.uses_lane_id = true;
                break;
            case Op::Mbcnt:
                info.uses_lane_id = true;
                break;
            case Op::ReadLane:
            case Op::ReadFirstLane:
            case Op::WriteLane:
                info.uses_group_ballot = true;
                break;
            case Op::ScalarLoad:
            case Op::BufferLoad:
            case Op::BufferStore:
            case Op::BufferAtomic:
            case Op::ImageSample:
            case Op::ImageGather:
            case Op::ImageLoad:
            case Op::ImageStore:
            case Op::ImageAtomic:
            case Op::ImageQuery:
            case Op::SharedLoad:
            case Op::SharedStore:
            case Op::SharedAtomic:
            case Op::DataAppend:
            case Op::DataConsume: {
                if (inst.imm >= program.mem.size()) {
                    break;
                }
                const MemInfo& mem = program.mem[inst.imm];
                switch (mem.kind) {
                case MemKind::Clock:
                    info.uses_shader_clock = true;
                    break;
                case MemKind::DataAppend:
                case MemKind::DataConsume:
                    info.uses_group_ballot = true;
                    info.uses_lane_id = true;
                    break;
                case MemKind::Swizzle:
                    // DS_SWIZZLE_B32 lowers to a quad broadcast (quad permute mode) or a
                    // subgroup shuffle (bitmask mode), and some permutes compute the lane id
                    // (frontend/translate/data_share.cpp DS_SWIZZLE_B32).
                    info.uses_group_quad = true;
                    info.uses_group_shuffle = true;
                    info.uses_lane_id = true;
                    break;
                case MemKind::ScalarLoad: {
                    // A descriptor read the plan could not trace to user data is a raw guest
                    // address: the old frontend's ReadConst with unknown flags, i.e. DMA.
                    const bool traced =
                        inst.imm < plan.node_slots.size() &&
                        plan.node_slots[inst.imm] != GcnV2::Plan::NoSlot;
                    if (mem.resource_arg == GcnV2::Ir::NoArg && !traced &&
                        mem.kind != MemKind::Clock) {
                        info.uses_dma = true;
                    }
                    break;
                }
                default:
                    break;
                }
                break;
            }
            default:
                break;
            }
        }
    }
}

/// The plan's Buffer/Image/Sampler resources as the resource lists the renderer binds from: one
/// entry per plan slot with the sharp locations the old discovery pass produced (inline
/// user-data dwords, immediate bits, or the appended table slots). The order is the plan's slot
/// order, which is stable for one program.
void CollectResources(const GcnV2::Plan::Plan& plan, TableReads& tables, Shader::Info& info) {
    using GcnV2::Plan::ResourceKind;
    using GcnV2::Plan::ResourceUsage;
    for (const GcnV2::Plan::Resource& resource : plan.resources) {
        switch (resource.kind) {
        case ResourceKind::Buffer:
        case ResourceKind::Gds: {
            Shader::BufferResource buffer;
            if (!FillSharp(resource, tables, buffer.sharp_fetch)) {
                continue;
            }
            buffer.used_types = Shader::IR::Type::U32;
            buffer.buffer_type = resource.kind == ResourceKind::Gds ? Shader::BufferType::GdsBuffer
                                                                   : Shader::BufferType::Guest;
            buffer.is_written = (resource.usage & (ResourceUsage::UsageWrite |
                                                   ResourceUsage::UsageStore |
                                                   ResourceUsage::UsageAtomic)) != 0;
            buffer.is_formatted = (resource.usage & ResourceUsage::UsageFormatted) != 0;
            info.buffers.push_back(buffer);
            break;
        }
        case ResourceKind::Image: {
            Shader::ImageResource image;
            if (!FillSharp(resource, tables, image.sharp_fetch)) {
                continue;
            }
            image.is_array = (resource.usage & ResourceUsage::UsageArray) != 0;
            image.is_r128 = (resource.usage & ResourceUsage::UsageR128) != 0;
            image.is_written = (resource.usage & (ResourceUsage::UsageWrite |
                                                  ResourceUsage::UsageStore |
                                                  ResourceUsage::UsageAtomic)) != 0;
            image.is_atomic = (resource.usage & ResourceUsage::UsageAtomic) != 0;
            // A texel load or a size/LOD query needs the native-size image, not the reduced
            // scene proxy (the old pass's needs_native).
            image.needs_native = (resource.usage & (ResourceUsage::UsageLoad |
                                                    ResourceUsage::UsageQuery)) != 0;
            info.images.push_back(image);
            if (image.is_written) {
                info.has_storage_images = true;
            }
            info.has_image_gather |= (resource.usage & ResourceUsage::UsageGather) != 0;
            info.has_image_query |= (resource.usage & ResourceUsage::UsageQuery) != 0;
            break;
        }
        case ResourceKind::Sampler: {
            Shader::SamplerResource sampler;
            if (!FillSharp(resource, tables, sampler.sharp_fetch)) {
                continue;
            }
            sampler.is_depth = (resource.usage & ResourceUsage::UsageCompare) != 0;
            // SamplerReource::post_op is the old discovery pass's classification of the S#
            // rewrites it applied; v2's plan keeps them as SamplerEdit bits the descriptor binder
            // applies, so no post operation is claimed here.
            info.samplers.push_back(sampler);
            break;
        }
        default:
            break;
        }
    }
}

/// The tessellation-constants V# location of a hull/domain program: the descriptor read by a
/// constant-buffer load inside an LDS access address (the old frontend's FindTessConstants and
/// the v2 emitter's TessFindConstants walk the same way). v1 records it as
/// `tess_consts_ptr_base`/`tess_consts_dword_offset`; `Info::ReadTessConstantBuffer` reads the
/// V# through them.
void FindTessConstants(const GcnV2::Ir::Program& program, const GcnV2::Plan::Plan& plan,
                       Shader::Info& info) {
    const auto is_shared = [](Op op) {
        return op == Op::SharedLoad || op == Op::SharedStore || op == Op::SharedAtomic;
    };
    const GcnV2::Ir::Inst* found = nullptr;
    std::unordered_set<u32> visited;
    std::vector<u32> work;
    for (const GcnV2::Ir::Block& block : program.blocks) {
        for (const GcnV2::Ir::Inst& inst : block.insts) {
            if (!is_shared(inst.op)) {
                continue;
            }
            work.assign(inst.args.begin(), inst.args.end());
            while (!work.empty()) {
                const u32 value = work.back();
                work.pop_back();
                if (value == GcnV2::Ir::NoValue || !visited.insert(value).second) {
                    continue;
                }
                const GcnV2::Ir::Inst* const inst_at = InstOf(program, value);
                if (inst_at == nullptr) {
                    continue;
                }
                if (inst_at->op == Op::ScalarLoad && inst_at->imm < program.mem.size() &&
                    program.mem[inst_at->imm].resource_arg != GcnV2::Ir::NoArg) {
                    found = inst_at;
                    continue;
                }
                work.insert(work.end(), inst_at->args.begin(), inst_at->args.end());
            }
        }
    }
    if (found == nullptr) {
        return;
    }
    const u32 slot = found->imm < plan.node_slots.size() ? plan.node_slots[found->imm]
                                                         : GcnV2::Plan::NoSlot;
    if (slot == GcnV2::Plan::NoSlot || slot >= plan.resources.size()) {
        return;
    }
    const GcnV2::Plan::Resource& resource = plan.resources[slot];
    if (resource.kind != GcnV2::Plan::ResourceKind::Buffer || resource.source_count == 0) {
        return;
    }
    const GcnV2::Plan::DwordSource& first = resource.sources[0];
    if (first.kind != RefKind::UserData) {
        return;
    }
    if (first.table) {
        info.tess_consts_ptr_base = Shader::IR::ScalarReg(first.root);
        info.tess_consts_dword_offset = s32(first.offset / 4);
    } else {
        // The V# sits in the user data itself: IR::ScalarReg::Max names "read from the flat
        // registers at dword_offset" in ReadTessConstantBuffer.
        info.tess_consts_ptr_base = Shader::IR::ScalarReg::Max;
        info.tess_consts_dword_offset = s32(first.root + first.offset / 4);
    }
}

/// Whether a vertex-class program reads the ES/GS ring: MUBUF loads with both coherence bits, the
/// copy shader's signature (the v2 geometry stage classifies its own ring reads the same way,
/// shader/v2/spirv/spirv.h Stage::Geometry).
[[nodiscard]] bool ReadsGsVsRing(const GcnV2::Ir::Program& program) {
    for (const MemInfo& mem : program.mem) {
        if (mem.kind == MemKind::BufferLoad && (mem.flags & MemFlags::MemGlc) != 0 &&
            (mem.flags & MemFlags::MemSlc) != 0) {
            return true;
        }
    }
    return false;
}

} // namespace

bool PopulateInfoFromV2(Shader::Info& info, std::span<const u32> code,
                        const Shader::RuntimeInfo& runtime_info,
                        const Shader::Profile& profile) {
    info.hw_stage = runtime_info.hw_stage;
    info.sw_stage = runtime_info.sw_stage;
    info.pgm_base = reinterpret_cast<VAddr>(code.data());

    FrontEnd front;
    if (!BuildFrontEnd(code, front)) {
        // The contract of TranslateProgram's callers: the program cannot be translated, the draw
        // is skipped (the old path's fatal decode/IR failures).
        info.translation_failed = true;
        return false;
    }

    // The fetch shader: S_SWAPPC_B64 calls it and the IR does not carry the call (v1's
    // EmitFetch consumes it during translation). The scan is on the decoded instruction stream,
    // as pipeline_programs.cpp's ProgramDecodes does for a vertex class program.
    if (IsVertexClass(info.hw_stage)) {
        for (const GcnV2::Inst& inst : front.insts) {
            if (std::strcmp(inst.name, "S_SWAPPC_B64") == 0) {
                info.has_fetch_shader = true;
                info.fetch_shader_sgpr_base = inst.src[0].code;
                break;
            }
        }
        if (info.has_fetch_shader && !Shader::Gcn::ParseFetchShader(info).has_value()) {
            // The same contract as TranslateProgram: the stage cannot have its vertex inputs, so
            // the draw is skipped; the metadata below is still collected because callers may
            // look at the program's other fields while reporting the skip.
            info.fetch_shader_invalid = true;
        }
    }

    CollectUserDataMask(front.ir, info);
    for (const GcnV2::Ir::Block& block : front.ir.blocks) {
        for (const GcnV2::Ir::Inst& inst : block.insts) {
            if (inst.op != Op::Export || inst.imm >= front.ir.mem.size()) {
                continue;
            }
            const MemInfo& mem = front.ir.mem[inst.imm];
            NoteExport(mem, runtime_info, info);
            if (info.hw_stage == Shader::HwStage::Fragment &&
                (mem.flags & MemFlags::MemVm) != 0) {
                info.has_discard = true;
            }
        }
    }
    switch (info.sw_stage) {
    case Shader::SwStage::Vertex:
        CollectVertexInputs(runtime_info, info);
        break;
    case Shader::SwStage::Fragment:
        CollectFragmentInputs(front.ir, runtime_info, profile, info);
        break;
    case Shader::SwStage::Compute:
        CollectComputeInputs(runtime_info, info);
        break;
    default:
        break;
    }
    CollectFeatures(front.ir, front.plan, info);

    // `shared_memory_scratch_size` is v1's wave64-on-wave32 lowering scratch; the v2 modules use
    // a 64-lane subgroup (Spirv::Generate requires it), so there is no scratch beyond the
    // dispatch's own LDS size and the field stays zero.

    TableReads tables;
    CollectResources(front.plan, tables, info);
    if (info.sw_stage == Shader::SwStage::TessellationControl ||
        info.sw_stage == Shader::SwStage::TessellationEval) {
        FindTessConstants(front.ir, front.plan, info);
    }
    // The copy shader (the VS the hardware runs after a geometry shader): the geometry program's
    // info carries the ring map its outputs are read with (v1's ring_access_elimination.cpp), and
    // a vertex-class copy shader names its own map from its code. A hull shader's factor-store
    // flags (stores_tess_level_*) need the draw's factor-buffer SGPR (Spirv::TessellationInfo),
    // which is not part of RuntimeInfo: they stay false here.
    if (info.hw_stage == Shader::HwStage::Geometry && !runtime_info.hw.gs.vs_copy.empty()) {
        info.gs_copy_data = Shader::ParseCopyShader(runtime_info.hw.gs.vs_copy);
    } else if (IsVertexClass(info.hw_stage) && ReadsGsVsRing(front.ir)) {
        info.gs_copy_data = Shader::ParseCopyShader(code);
    }

    // The flattened user data: the registers, then the table dwords the resources above name.
    // RefreshFlatBuf re-runs the walker on every draw, so the table slots always hold what the
    // guest table says at that draw (Info::FlatUserData is what GetSharp reads).
    u32 walker_size = 0;
    const Shader::PFN_SrtWalker walker = BuildTableWalker(tables.Reads(), walker_size);
    info.srt_info.walker_func = walker;
    info.srt_info.walker_func_size = walker_size;
    info.srt_info.flattened_bufsize_dw = Shader::NUM_USER_DATA_REGS + tables.Words();
    info.RefreshFlatBuf();
    return true;
}

} // namespace Vulkan
