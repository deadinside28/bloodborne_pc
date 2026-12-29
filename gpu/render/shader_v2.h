// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, runtime slice 1: BB_SHADER_V2=on (default off) plus BB_SHADER_V2_ALLOW
// (a comma/space separated list of program hashes in hex, or "all"). A program is translated by
// v2 only when it fits ShaderV2::Generate; a VS/PS pair is bound to v2 modules only when both
// stages have one and ShaderV2::PairCompatible accepts the draw state. Everything else keeps the
// old translator and its pipeline cache (the fallback), counted by reason.
#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "gcn/regs_raster.h"
#include "shader/abi_v2/bindings.h"
#include "shader/v2/plan/motion_plan.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/plan/upscale_hints.h"

namespace Shader {
struct Info;
struct Profile;
struct PsColorBuffer;
struct RuntimeInfo;
} // namespace Shader

namespace Gcn {
struct VsOutputControl;
} // namespace Gcn

namespace GcnV2::Spirv {
struct ReadyInfo;
struct FloatModes;
struct FragmentStageInfo;
struct GeometryInfo;
struct TessellationInfo;
struct VertexExportMap;
struct VertexStageInfo;
} // namespace GcnV2::Spirv

namespace GcnV2::Inject {
struct Program;
} // namespace GcnV2::Inject

namespace Vulkan::ShaderV2 {

/// BB_SHADER_V2=on (any other value: off).
[[nodiscard]] bool Enabled();

/// The POS1..POS3 map as BuildRuntimeInfo filled it from PA_CL_VS_OUT_CNTL. GCN-only flags
/// (edge, kill, cut) have no Vulkan output and become None.
[[nodiscard]] GcnV2::Spirv::VertexExportMap
ExportMapFromRuntimeInfo(const Shader::RuntimeInfo& runtime_info);

/// BB_SHADER_V2_ALLOW contains this program hash ("all" accepts every one), and
/// BB_SHADER_V2_DENY does not (the built-in list is on unless DENY=none).
[[nodiscard]] bool Allowed(u64 pgm_hash);

/// BB_V2_BINDLESS=1 and the device has the set-1 arrays: this fragment program's sampled images
/// and samplers come from the set-1 arrays (BB_V2_BINDLESS_ALLOW names the programs, "all" takes
/// every one). Mutually exclusive with the mod injection: both write the push block at 128.
[[nodiscard]] bool BindlessWanted(const Shader::Info& info);

/// BB_V2_BINDLESS_ALL (default 1): a bindless fragment stage may put every sampled image kind
/// (1-D/3-D/cube/integer) in its own set-1 array. Module content: part of the stage hash.
[[nodiscard]] bool BindlessAll();

/// BB_V2_BINDLESS census: why a v2 fragment stage does not read the set-1 arrays. `None` means
/// it does. The pipeline adds the plan reasons its descriptors show (no images, storage image,
/// limits); `FragmentNotV2` covers a draw whose fragment stage kept the old module (or has no
/// fragment program at all, as a depth-only draw).
enum class BindlessRefusal : u8 {
    None = 0,
    FragmentNotV2,
    Disabled,     ///< BB_V2_BINDLESS is off
    Unavailable,  ///< the device lacks the arrays or the set could not be created
    Injection,    ///< the mod injection owns push offset 128
    NotAllowed,   ///< BB_V2_BINDLESS_ALLOW does not name the program
    NoImages,     ///< the fragment plan has no sampled image: the arrays would hold nothing
    StorageImage, ///< a storage image cannot live in a sampled-image array
    ImageLimit,   ///< more images than the 24 indices in the push block
    SamplerLimit, ///< more samplers than the 8 indices in the push block
    Other,        ///< mixed SPIR-V image types or another refusal the plan does not expose
    Count
};

/// BB_V2_BINDLESS census: why one sampled image of a bindless fragment stage stayed on its
/// set-0 descriptor (the draw is counted once, by the first such image). `None` means it is in
/// a set-1 array. The classes follow BB_V2_BINDLESS_ALL: with the flag on only a storage image
/// or a form the generator cannot type stays out.
enum class BindlessMiss : u8 {
    None = 0,
    Storage,
    Cube,
    Dim,     ///< 1-D or 3-D view
    Integer, ///< UInt/SInt texels
    Other,
    Count
};

/// BB_V2_READY_CENSUS: why a draw's selected graphics pipeline is not Ready. One class per
/// pipeline, set where the pair gate decides (TryV2Stages/ReadyModule); draw counts come from
/// the record phase, so the table is per draw, not per compiled pair. `None` = Ready.
enum class ReadyRefusal : u8 {
    None = 0,
    Unknown,          ///< no reason recorded (preloaded pipeline, worker path, or a miss)
    NotV2,            ///< the draw's pair never entered the v2 translator
    StageMode,        ///< LsHs/EsGs/other stage configuration (tessellation, geometry)
    MissingStage,     ///< no VS or PS program for the draw state
    VsState,          ///< ModuleStageState refused the vertex stage
    FsState,          ///< ModuleStageState refused the fragment stage
    Motion,           ///< object motion vectors: no plain Ready VS/PS
    Indirect,         ///< indirect draw (arguments in memory)
    Injection,        ///< BB_SHADER_V2 mod injection
    Table,            ///< BB_V2_TABLE pair (row-addressed modules)
    RowTessellation,  ///< RectList/QuadList: generated tessellation
    ReadyUnavailable, ///< BB_V2_READY unavailable
    NotAllowed,       ///< program not in the v2 allowlist
    KnownBad,         ///< program on the known-bad list
    NoModule,         ///< no translated module for the key (not compiled / cache miss)
    ReadyMode,        ///< ready_mode: not a plain VS/PS or an invalid page shift
    ReadyResource,    ///< ready_resource: writable/formatted/typed resource or bad sharp source
    ReadyMemory,      ///< ready_memory: memory operation outside the read-only subset
    ReadyDynamic,     ///< ready_dynamic: untraced V#/T#/S#
    ReadySharpSource, ///< ready_sharp_source: a sharp source is not UD/immediate
    Invalid,          ///< invalid: the generated module failed validation
    ModuleOther,      ///< another translator refusal
    GateCe,           ///< published, but PipelineAllowed: ce_touches
    GateUnbacked,     ///< published, but PipelineAllowed: unbacked
    GateGnm,          ///< published, but PipelineAllowed: gnm_unadmitted
    GateImages,       ///< published, but PipelineAllowed: images disabled/unavailable
    GateSceneMipBias, ///< published, but PipelineAllowed: scene_mip_bias
    GatePending,      ///< a Ready pipeline existed, but at record its resources were not published
    GateRecordUnready, ///< a Ready pipeline existed, but a stage program is on the unready list
    GateContext,      ///< a Ready pipeline existed, but bindless/context was unavailable
    GateIndex,        ///< a Ready pipeline existed, but a matched sharp had no mirror index entry
    PublishedImageless, ///< a Ready variant exists, but it has no T#/S# (CP skips it)
    NotAttempted,     ///< no Ready attempt reached the program registry
    Count
};

/// BB_V2_READY_CENSUS: the sub-class of a ReadyResource refusal, parsed from the module refusal
/// string (`reason: detail`). The detail starts with a stable token (spirv_ready.cpp), so the
/// census can count per draw which resource and which property refused the Ready subset.
enum class ReadyResourceDetail : u8 {
    None = 0,
    BufferWords,     ///< V# is not four dwords
    BufferWrite,     ///< V# is written (UsageWrite)
    BufferStore,     ///< V# is a store target (UsageStore)
    BufferAtomic,    ///< V# is atomic
    BufferFormatted, ///< formatted V# (dfmt/nfmt decode)
    BufferTyped,     ///< typed V# (MTBUF)
    ResourceShared,  ///< a Shared (LDS) resource
    ResourceGds,     ///< the 64 KiB GDS window
    ResourceImageOff,///< an image resource while Ready images are disabled
    ResourceSamplerOff, ///< a sampler while Ready images are disabled
    ResourceOther,   ///< another plan resource kind
    SamplerWords,    ///< S# is not four dwords
    ImageWords,      ///< T# is not eight dwords
    ImageWrite,      ///< sampled image is written
    ImageStore,      ///< sampled image is a store target
    ImageAtomic,     ///< sampled image is atomic
    ImageStorage,    ///< storage image
    ImageBindless,   ///< not bindless-eligible for the sampled arrays
    Count
};

/// Parses the refusal string NoteModuleRefusal/ModuleRefusal carry (`ready_resource: v#-...`).
[[nodiscard]] ReadyResourceDetail ReadyResourceDetailOf(std::string_view refusal) noexcept;
[[nodiscard]] const char* ReadyResourceDetailName(ReadyResourceDetail detail) noexcept;

/// The part of BindlessRefusal a stage alone decides (the program, its stage and the run's
/// toggles). A `None` result still needs the plan check: the caller's descriptors say whether
/// the module found images it could put in the arrays.
[[nodiscard]] BindlessRefusal BindlessRefusalFor(const Shader::Info& info);

/// The v2 module key half of BindlessWanted: a module built for the arrays and one built with
/// the per-slot descriptors must never share a cache entry.
[[nodiscard]] u64 BindlessStageState(const Shader::Info& info, u64 stage_state);

/// Fragment-stage overload taking only `pgm_hash` (for startup precompilation).
[[nodiscard]] u64 BindlessStageStateForFragment(u64 pgm_hash, u64 stage_state);

/// The formats of the stage's formatted V# buffers (info.buffers with is_formatted). A
/// BUFFER_*_FORMAT_* load lowers to unpack/conversion code chosen by the draw's V# format, so
/// the v2 module key has to name it exactly like the old path's BufferSpecs.
[[nodiscard]] u64 BufferFormatsState(const Shader::Info& info);

/// The formats of the stage's formatted V# buffers that live in a guest constant table (an SRT
/// V#). The plan reads them through the table pointer when it lowers BUFFER_*_FORMAT_* (the
/// format fetcher), so they are module content exactly like BufferFormatsState's flat V#s; the
/// old resource discovery never saw them, so neither that state nor the old permutation names
/// them. The program's table V#s come from its plan (BuildProgramPlan, once per program); each
/// draw's words are read as the binder reads them (V2BindTables::Resolve). Zero for a program
/// without such a V#.
[[nodiscard]] u64 TableFormatsState(const Shader::Info& info, std::span<const u32> code);

/// BB_V2_TABLE=1 and the device has buffer device addresses: this stage may read its PushData
/// and V# buffers from the per-draw row (set 2), leaving the row index in the push constant.
/// The plan still decides (TableCompatible): a written, atomic or formatted buffer keeps the
/// descriptor-bound module.
[[nodiscard]] bool TableWanted();

/// BB_V2_VSHARP_WRITABLE=1: writable/atomic V# buffers go through the v2 binding/in-place path
/// (and store-only TCS hull-factor V# descriptors are elided).
[[nodiscard]] bool VsharpWritableOn();

/// BB_V2_VSHARP_FMT_NULL=1: formatted V#s (SPIR-V decoded) and null/zero-size V#s bind without
/// per-draw stream copies.
[[nodiscard]] bool VsharpFmtNullOn();

/// The v2 module key half of TableWanted: a row-reading module and a descriptor-bound one must
/// never share a cache entry. `draw_id` also separates the two row-addressing modes.
[[nodiscard]] u64 TableStageState(u64 stage_state, bool table, bool draw_id = false);

/// BB_V2_READY=1|verify|measure (default off): GCN-style ready-draw fast path toggle.
[[nodiscard]] bool ReadyWanted();

/// BB_V2_READY_IMAGES=1 (default on when ReadyWanted()): allow admitted Ready images/samplers.
[[nodiscard]] bool ReadyImagesWanted();

/// BB_V2_READY_PAGE_CACHE: the Ready reader resolves a 64 KiB page once and keeps its base in a
/// shader register (function-local variable) instead of walking the page table per 4-byte read.
[[nodiscard]] bool ReadyPageCacheWanted();

/// BB_V2_READY_ONE_WALK (with BB_V2_READY_PAGE_CACHE): a read that stays inside one page
/// resolves the page once and loads both of its aligned dwords through that base; only a read
/// crossing the page boundary walks again, and a read that fits in its aligned dword makes no
/// second load.
[[nodiscard]] bool ReadyOneWalkWanted();

/// BB_V2_READY_SRT_DIRECT: a Ready module reads a run of SRT words with one 16-byte load per
/// 16-byte chunk (one page walk) instead of one page walk and one 4-byte load per dword.
[[nodiscard]] bool ReadySrtDirectWanted();

/// BB_V2_READY_FORMATTED: a read-only V# whose BUFFER_LOAD_FORMAT_* reads take dfmt/nfmt and
/// DST_SEL from the descriptor becomes Ready; the module decodes them at run time.
[[nodiscard]] bool ReadyFormattedWanted();

/// BB_V2_READY_TYPED_FAST: a Ready typed element (TBUFFER_LOAD_FORMAT_* / pulled vertex) is
/// read as one 16-byte-aligned chunk, two when it straddles the chunk, behind one readable
/// guard instead of one 4-byte read per dword (plus one for an unaligned element).
[[nodiscard]] bool ReadyTypedFastWanted();

/// BB_V2_READY_TYPED_SPEC: a typed/formatted element whose dfmt/nfmt/DST_SEL the module key
/// already names is decoded by a per-format module body with those constants folded in, instead
/// of the generic runtime decoder. Changes the module, so it is part of the stage state.
[[nodiscard]] bool ReadyTypedSpecWanted();

/// BB_V2_READY_TYPED_PULL (with BB_V2_READY_TYPED_SPEC): a pulled attribute loaded by
/// BUFFER_LOAD_FORMAT_* has no instruction format, so the draw's V# dfmt/nfmt is copied into the
/// pulled stage state (and its VertexStageHash) and the folded decoder can cover it too; a V#
/// format the typed decoder does not take keeps the generic decoder with that format still
/// keyed. Off keeps one shared pulled module across V# formats, whose decoder reads the format
/// at run time.
[[nodiscard]] bool ReadyTypedPullWanted();

/// BB_V2_READY_TYPED_HW: a pulled vertex attribute's V# words and resolved device address come
/// from the draw's flat row (resolved once per draw on the CPU or by BB_V2_GPU_FLAT_PREP), so
/// the module neither walks the page table for the V# per vertex nor for an element inside the
/// resolved range. Needs BB_V2_READY_FLAT_ROOTS.
[[nodiscard]] bool ReadyTypedHwWanted();

/// BB_V2_READY_UNIFORM_READS: a scalar (S_LOAD/SRT) read's address and value are wave uniform;
/// the module broadcasts them through the subgroup's first lane so the page check and the loads
/// take the driver's scalar path instead of one divergent access per fragment.
[[nodiscard]] bool ReadyUniformReadsWanted();

/// BB_V2_READY_UNIFORM_FLAT (with BB_V2_READY_FLAT_ROOTS): the prologue broadcasts each flat
/// root BDA and V# slot through the subgroup's first lane once, so the per-read flat guard is
/// a wave-uniform branch. The page-table reader's base is not broadcast (a cache miss may be
/// lane-varying). Values and refusals are unchanged.
[[nodiscard]] bool ReadyUniformFlatWanted();

/// BB_V2_READY_FLAT_ONLY (with BB_V2_READY_FLAT_ROOTS): a flat root/V# read has no page-table
/// fallback arm. The draw's flat row must be complete; an unresolved entry reads the zero page.
/// Defaults to on with BB_GAME_VK_DIRECT (outside BB_V2_READY=verify) unless set to 0.
[[nodiscard]] bool ReadyFlatOnlyWanted();

/// BB_V2_READY_PULL_FLAT_ONLY (with BB_V2_READY, BB_V2_READY_FLAT_ROOTS): a pulled Ready vertex
/// module gets BB_V2_READY_FLAT_ONLY's flat reads even when the global flag is off. The recorder's
/// rows are complete, so its pulled draws pay no page-table arm; the flag is part of the stage
/// state, so the inline (hardware fetch) modules keep the old shape.
[[nodiscard]] bool ReadyPullFlatOnlyWanted();

/// BB_V2_READY_PULL_DST_SEL (with BB_V2_READY and BB_V2_READY_TYPED_SPEC): a pulled attribute's
/// V# DST_SEL is copied into the pulled stage state and its hash, so the folded decoder emits
/// the component selects as constants. Changes the module, so it is part of the stage state.
[[nodiscard]] bool ReadyPullDstSelWanted();

/// BB_V2_READY_BDA_CONST: a read-only PhysicalStorageBuffer load is emitted through a
/// one-member Block with NonWritable, so the driver can use its constant (scalar) load path.
[[nodiscard]] bool ReadyBdaConstWanted();

/// BB_V2_READY_TYPED_LAZY_WINDOW: a typed element's page-table window is decoded only in the
/// arm that needs it; a flat hit skips the window arithmetic.
[[nodiscard]] bool ReadyTypedLazyWindowWanted();

/// BB_V2_READY_UNIFORM_INDEX: a Ready T#/S# bindless index whose sharp operands are statically
/// wave uniform is broadcast through the subgroup's first lane and not decorated NonUniform, so
/// the driver keeps the array access scalar and does not wrap each sample in a waterfall loop.
[[nodiscard]] bool ReadyUniformIndexWanted();

/// BB_V2_READY_LAZY_SHARP (with BB_V2_READY_TSHARP_INDEX): a descriptor S_LOAD used only by one
/// image's T#/S# operand is emitted in that image's hash-fallback branch, not at its guest
/// position, so a draw with a CPU index never loads the descriptor.
[[nodiscard]] bool ReadyLazySharpWanted();

/// BB_V2_READY_INDEX_PROLOGUE (with BB_V2_READY_TSHARP_INDEX and BB_V2_READY_FLAT_ROOTS): the
/// pickers take the flat row BDA and the control epoch from the shader prologue instead of
/// recomputing the row and loading the epoch per image sample.
[[nodiscard]] bool ReadyIndexPrologueWanted();

/// BB_V2_READY_INDEX_ONLY (with BB_V2_READY_TSHARP_INDEX, off in verify): for ordinals below
/// ReadyIndexPerStage, a missing/stale CPU index returns 0 (bindless null) without the 8-way
/// hash lookup. Ordinals >= ReadyIndexPerStage keep the hash lookup.
[[nodiscard]] bool ReadyIndexOnlyWanted();

/// BB_V2_READY_FLAT_CACHE (with BB_V2_READY_FLAT_ROOTS): cache ReadyFlatBufferBda and buffer
/// size within each straight-line block and hoist the zero-page OpSelect out of load_flat.
[[nodiscard]] bool ReadyFlatCacheWanted();

/// BB_V2_READY_SLIM_6MRT (with BB_V2_READY_FLAT_ROOTS, off in verify): trim residual Ready
/// branches and SALU in typed flat_only, index_only+index_prologue, zero-page BDA, and bounds.
[[nodiscard]] bool ReadySlim6MrtWanted();

/// BB_V2_READY_FLAT_ROOTS: the draw's root SRTs and its dense V# slots are resolved on the CPU
/// into ReadyFlatArgs device addresses and pushed as one BDA (members 28..29); a module reads a
/// root word or a typed element straight from that address, with no page walk. Needs the index
/// push block (members 12..27) and a push limit of 240 bytes.
[[nodiscard]] bool ReadyFlatRootsWanted();

/// BB_V2_READY_NESTED_SRT: resolve 2nd-level nested SRTs (ud -> SRT1 -> SRT2 -> V#/CB) and
/// extra flat V# slots (8..15).
[[nodiscard]] bool ReadyNestedSrtWanted();

/// BB_V2_READY_LANE_OPS: a Ready module may carry DS_SWIZZLE_B32 and the cache operations, the
/// two lowered kinds that touch no guest memory, so a fragment program using them keeps the
/// Ready path instead of falling back to the plain v2/v1 module.
[[nodiscard]] bool ReadyLaneOpsWanted();

/// BB_V2_READY_MIP_BIAS: G-buffer Ready draws bake sampler spec-key bit 8 (apply_scene_mip_bias)
/// when the temporal upscaler's scene LOD bias is active instead of failing the scene_mip_bias gate.
[[nodiscard]] bool ReadyMipBiasWanted();

/// BB_V2_READY_MOTION: Ready VS/PS and VertexPull modules may carry object motion vectors
/// (selection.motion) while the recorder supplies the camera and bone/instance descriptors.
[[nodiscard]] bool ReadyMotionWanted();
[[nodiscard]] bool ReadyMotionParamFromRowWanted();

/// BB_V2_READY_RECT_QUAD: a RectList/QuadList draw may take the Ready pair. The generated
/// RectListTCS/QuadListTCS and PassthroughTES stages neither read the Ready push block nor
/// declare the table row varying, and the Ready modules do not name the primitive type, so the
/// flag is not module content: it only relaxes the pair gate. Off keeps the old refusal.
[[nodiscard]] bool ReadyRectQuadWanted();

/// BB_V2_READY_GEOM_TESS: hardware tessellation (LsHs) and geometry (EsGs) pipelines may take
/// the Ready path, reading HS/DS/GS user data, roots, V#s and T#/S# indices from flat_bda + 512.
[[nodiscard]] bool ReadyGeomTessWanted();

/// BB_V2_GPU_FLAT_PREP: Ready draws use the compact 52-byte push block and a compute-prepared
/// row; `Verify` additionally builds and compares the CPU reference row.
[[nodiscard]] bool ReadyGpuFlatPrepWanted();
[[nodiscard]] bool ReadyGpuFlatPrepVerify();
/// BB_V2_GPU_FLAT_PREP_SINGLE: the single-draw compute dispatch a draw recorded outside an open
/// pass takes. Default on; =0 builds that draw's host row instead, so a thin pass pays no
/// compute dispatch and no full pipeline barriers for one row.
[[nodiscard]] bool ReadyGpuFlatPrepSingleWanted();
/// BB_V2_GPU_FLAT_PREP_NARROW: the post-dispatch barrier waits only for the graphics stages the
/// batch's plans actually fill rows for, instead of eAllGraphics.
[[nodiscard]] bool ReadyGpuFlatPrepNarrowWanted();

/// BB_V2_READY_COST (diagnostic, default off): a SPIR-V variant with one cost component removed,
/// to attribute the Ready draw's GPU time: 1 no page-table read, 2 no physical load (the walk
/// stays), 3 no T#/S# hash lookup. Values are wrong in these variants; change no other path.
[[nodiscard]] u32 ReadyCostMode();

/// BB_V2_READY=verify: emit GPU miss-counter checks in Ready SPIR-V and read them back on CPU.
[[nodiscard]] bool ReadyVerifyWanted();

/// BB_V2_READY_LOG=1 (default off): diagnostic logging for the ready path.
[[nodiscard]] bool ReadyLog();

/// BB_SHADER_V2=on (unless BB_SHADER_V2_COMPUTE=0): compute dispatches may use a v2 module
/// too. The heavy-scene frame is clean with the remainder (paged V#s, atomic/loaded images) on
/// the old path.
[[nodiscard]] bool ComputeEnabled();

/// The v2 ABI: set 0, the stage's Plan resources at the bindings from Shader::AbiV2
/// (ResourceBinding: the fragment stage keeps the plan slot, the vertex stage has its own range),
/// and the draw's flattened user data as a storage buffer. The ranges are far above the old
/// backend's stage range, so a v2 stage's layout never aliases the old path's descriptors.
enum class DescriptorKind : u8 {
    StorageBuffer,
    Constants, ///< a guest buffer at the user-data table pointer (S_LOAD through an address)
    SampledImage,
    StorageImage,
    Sampler,
    /// The 64 KiB GDS window (BufferCache::GetGdsBuffer) at byte offset 0: compute append/consume
    /// addresses the counter as `(M0[31:16] + DS offset) / 4` dwords from the window's start.
    GdsBuffer,
    /// BB_LAYER_MEMORY: the compute module's BDA page table (AbiV2::BdaPageTableBinding). One
    /// descriptor per dispatch whose plan has a paged buffer.
    BdaPageTable,
};

/// One draw-time descriptor of a v2 module: where the dwords of its V#/T#/S# come from. The
/// dwords are read from the stage's flattened user data at `source[i]` (a flat dword index), are
/// the immediate bits in `immediate[i]`, or -- when `table_mask` has bit i -- are read from the
/// guest constant table the user-data pointer at `source[i]` names, at byte offset
/// `table_offset[i]` (the old SRT walker's read); the binder rebuilds the sharp and binds a
/// Vulkan object. Resources the binder cannot rebuild (a written or formatted V#) are refused by
/// the gate.
struct DescriptorBinding {
    static constexpr u32 FlatNone = 0xFFFFFFFFu;
    u32 binding = 0;        ///< descriptor binding (Shader::AbiV2::ResourceBinding)
    u32 offset_index = 0;   ///< PushData::buf_offsets byte (dense buffer ordinal, stage split)
    DescriptorKind kind = DescriptorKind::StorageBuffer;
    u8 dwords = 0;
    u16 usage = 0; ///< GcnV2::Plan::ResourceUsage bits (arrayed, compare, gather-lz)
    u32 sampler_edits = 0; ///< GcnV2::Plan::SamplerEdit bits of the S#
    u8 table_mask = 0; ///< bit i: source[i] is the table pointer's flat SGPR index
    u8 nested_mask = 0; ///< bit i: dword i is at *(*(ud[source[i]] + ptr_offset[i]) + table_offset[i])
    std::array<u32, 8> source{};
    std::array<u32, 8> immediate{};
    std::array<u32, 8> table_offset{}; ///< byte offset in the table of a table_mask dword
    std::array<u32, 8> ptr_offset{};   ///< byte offset in SRT1 of SRT2 pointer (nested_mask)
    /// BB_V2_TABLE: dense index of a Buffer among the stage's buffers (the row's entry order).
    u8 table_index = 0;
    /// BB_V2_BINDLESS: a sampled image or sampler the module reads from the set-1 arrays; the
    /// binder resolves it as usual, acquires a slot and puts the index into the push block
    /// instead of writing a descriptor binding.
    bool bindless = false;
    /// The set-1 array of a bindless sampled image (Shader::AbiV2::BindlessImageKind); the
    /// binder acquires the slot from the same array the module declares. The module's class can
    /// differ from the plan's usage bits (dimension, sampled type), so the generator's answer
    /// travels with the descriptor instead of being recomputed at bind time.
    u8 bindless_kind = 0;
    /// BindlessMiss of a sampled image this draw binds through set 0.
    u8 bindless_miss = 0;
    /// BB_LAYER_MEMORY: the plan Buffer is paged on this dispatch. The binder binds the slot's
    /// 32-byte PagedRecord instead of the V# range and the module follows the BDA page table.
    bool paged = false;
    /// A fragment sampler every sample of which takes interpolated surface UVs
    /// (UpscaleHints::sampler_surface_mask): only those get the upscaler's negative LOD bias
    /// under BB_V2_SMART_MIP_BIAS. True for every other descriptor (the unchanged behaviour).
    bool surface_uv = true;
    /// BB_V2_READY_MIP_BIAS: this Ready sampler bakes bit 8 (apply_scene_mip_bias) into its
    /// expected ReadySamplerSpecKey, index push/memo and sampler publication.
    bool apply_scene_mip_bias = false;
    /// BB_V2_GPU_FLAT_PREP: the ReadyImageSpecKey/ReadySamplerSpecKey the module was specialized
    /// with. The compute plan is immutable per pipeline, so it must use this compile-time key
    /// rather than guessing one from whichever draw happened to build the plan first.
    u32 ready_spec_key = 0;
    bool has_ready_spec_key = false;
};

// Each stage's flat user-data record, so one draw's stages never share the descriptor
// (shader/abi_v2/bindings.h).
inline constexpr u32 UserDataBindingVertex = ::Shader::AbiV2::UserDataBindingVertex;
inline constexpr u32 UserDataBindingFragment = ::Shader::AbiV2::UserDataBindingFragment;
inline constexpr u32 UserDataBindingTessellationControl =
    ::Shader::AbiV2::UserDataBindingTessellationControl;
inline constexpr u32 UserDataBindingTessellationEval =
    ::Shader::AbiV2::UserDataBindingTessellationEval;
inline constexpr u32 UserDataBindingGeometry = ::Shader::AbiV2::UserDataBindingGeometry;

/// The user-data binding of a software stage (u32(Shader::SwStage)); the vertex stage has its
/// own because both stages of a draw bind different records at the same time.
[[nodiscard]] u32 UserDataBinding(u32 sw_stage);

/// The Shader::AbiV2 stage slot of a software stage (u32(Shader::SwStage)): the order the
/// Set-0 resource, constant-table and buffer-offset ranges are laid out in. Fragment and
/// Vertex return the slots a plain VS+PS pair always had.
[[nodiscard]] u32 StageSlot(u32 sw_stage);

/// The fragment module's VINTRP interface: bit i of `inputs` says the module reads attribute i;
/// `locations[i]` is the input location it is bound at (the old backend's SPI_PS_INPUT_CNTL
/// OFFSET). Both are module content and part of the module key.
struct FragmentInterface {
    u32 inputs = 0;
    std::array<u32, 32> locations{};
};

struct ReadyResourceSlot {
    DescriptorBinding binding;
    u32 plan_slot = 0;         ///< GcnV2::Plan::Resource::slot (index into stage specs)
    /// Dense ordinal among the plan resources of the same kind, as the module bindless arrays
    /// count them (GcnV2::Spirv::OrdinalOf): every Image, storage ones included, then every
    /// Sampler. BB_V2_READY_INDEX_ON_WORKERS packs a worker-computed index at this entry.
    u32 ordinal = 0;
    u32 expected_spec_key = 0; ///< ReadyImageSpecKey / ReadySamplerSpecKey baked into the module
    u8 bindless_kind = 0;      ///< Shader::AbiV2::BindlessImageKind for sampled images
    bool is_depth = false;     ///< True for comparison samplers (UsageCompare)
};

struct ReadyNestedSrtSpan {
    u8 root = 0;       ///< user-data SGPR pair (ud[root], ud[root+1]) for SRT1
    u32 ptr_offset = 0;///< byte offset in SRT1 of the 64-bit SRT2 pointer
    u32 bytes = 0;     ///< extent in bytes read from SRT2 (<= 4096)
};

struct Generated {
    bool ok = false;
    std::string reason; ///< refusal class when !ok
    std::string detail; ///< context of the refusal (the V# format, opcode, ...)
    std::vector<u32> spirv;
    std::vector<DescriptorBinding> descriptors; ///< Plan resources (empty in this slice)
    /// BB_V2_BINDLESS: the fragment module reads its sampled images and samplers from set 1.
    bool bindless = false;
    /// BB_V2_TABLE: the module reads PushData and its V# buffers from the row (set 2).
    bool table = false;
    /// BB_V2_TABLE_DRAW_ID: the row is the pushed base row plus gl_DrawID (vertex) and a flat
    /// varying (fragment).
    bool table_draw_id = false;
    u16 ready_root_mask = 0;
    u16 ready_cpu_root_mask = 0;
    u16 ready_const_only_root_mask = 0;
    std::array<u32, 16> ready_root_bytes{};
    std::vector<ReadyNestedSrtSpan> ready_nested_srts;
    /// Bit s: user-data SGPR s feeds a T#, S#, or SRT pointer used by a Ready image/sampler slot.
    u16 ready_sharp_ud_mask = 0;
    bool ready_force_degamma = false;
    bool ready_scene_mip_bias = false;
    std::vector<ReadyResourceSlot> ready_resources;
    /// The module declares the flat user-data record (Translation::uses_flat_ud): only then do
    /// stage A copy it and stage B bind it.
    bool uses_flat_ud = false;
    /// What the program says about its role in a frame (Translation::upscale).
    GcnV2::Plan::UpscaleHints upscale;
    /// The fragment module's VINTRP interface. Bit i: the module interpolates fragment attribute
    /// i; `interp_locations[i]` is the input location it is bound at (the old backend's
    /// SPI_PS_INPUT_CNTL.OFFSET). The draw gate compares both with the old path's draw state: the
    /// pipeline cache stores only InfoPersistent, so a preloaded old module's `loads` mask is
    /// empty and cannot name the inputs.
    FragmentInterface interp;
    u32 user_data_binding = UserDataBindingFragment;
    /// The vertex program's POS0 motion plan: camera, bone palette and per-instance world
    /// matrix sources (shader/v2/plan/motion_plan.h). The renderer's universal camera tracker
    /// and instance history read it; empty for a fragment module.
    GcnV2::Plan::MotionPlan motion;
    /// Store-only Hull (TCS) tess-factor V# descriptors elided by this module (`Stage::Hull`,
    /// `BB_V2_VSHARP_WRITABLE=1` on set-0 path).
    u32 elided_tcs_factors = 0;
};

/// The descriptor of one plan resource, exactly as Generate declares it (without the module's
/// bindless/surface-uv decisions, which the generated module sets). A stage adapter that needs
/// the draw's T# before the module exists resolves this descriptor's dwords itself
/// (V2BindTables::Resolve), which is how the image specializations are found.
/// `buffer_ordinal` is this Buffer's dense position among the plan's Buffer resources -- the
/// PushData::buf_offsets byte the module adds (Shader::AbiV2::BufferOffsetIndex); callers that
/// only read the descriptor's dwords leave it at 0.
[[nodiscard]] DescriptorBinding MakeDescriptor(const GcnV2::Plan::Resource& resource,
                                               u32 stage_slot, u32 buffer_ordinal = 0);

/// Evaluates a resolved runtime T# using the exact same specialization rules as FillImageSpecs.
/// Returns false with `reason` when the T# has an unsupported MSAA/dimension/format form.
[[nodiscard]] bool MatchReadyImageSlot(std::span<const u32, 8> dwords, u16 usage, bool force_degamma,
                                       u32& out_spec_key, u8& out_bindless_kind,
                                       bool& out_is_null, std::string* reason = nullptr);

/// Evaluates a resolved runtime raw S# using the exact same specialization rules as
/// FillSamplerSpecs and packs ReadySamplerSpecKey(usage, sampler_edits, ...).
[[nodiscard]] bool MatchReadySamplerSlot(std::span<const u32, 4> raw_dwords, u16 usage,
                                         u32 sampler_edits, u32& out_spec_key,
                                         bool& out_is_null,
                                         bool apply_scene_mip_bias = false);

/// The vertex program's draw state as the v2 VS module needs it: the fetch shader's attributes
/// (locations, types, conversions), the old prologue's VGPR ids and the old epilogue's flags.
/// `code` is the program the module is built from: the plan's image slots (and each slot's T#)
/// decide the image types the module declares, so they are stage info too.
/// Returns false with `reason` when that state cannot be reproduced (a fetch shader that does
/// not decode, a base-vertex register the fetch shader disagrees about, an sRGB attribute).
/// Every field is module content and belongs to the module and pipeline keys.
[[nodiscard]] bool BuildVertexStageInfo(const Shader::Info& info,
                                        const Shader::RuntimeInfo& runtime,
                                        const Shader::Profile& profile,
                                        const Gcn::VsOutputControl& output_control,
                                        std::span<const Gcn::ClipUserData> clip_planes,
                                        std::span<const u32> code,
                                        GcnV2::Spirv::VertexStageInfo& out,
                                        std::string& reason);

/// The hash of the fields above: the v2 module of one program differs per vertex state.
[[nodiscard]] u64 VertexStageHash(const GcnV2::Spirv::VertexStageInfo& info);

/// The image and sampler specializations of a hull or geometry stage. Those stages have no
/// fetch shader or prologue VGPRs, but the module declares the plan's image types and the
/// sampler behaviours the same way the vertex and fragment stages do (spirv_generate reads the
/// carrier's `images`/`samplers`). The carrier's other fields stay default; its hash is
/// VertexStageHash, which covers the two lists.
[[nodiscard]] bool BuildAuxStageImageSpecs(const Shader::Info& info, std::span<const u32> code,
                                           GcnV2::Spirv::VertexStageInfo& out,
                                           std::string& reason);

/// The fragment program's draw state as the v2 PS module needs it: the SPI_PS_INPUT_ADDR
/// allocations (barycentrics, position, front face, ...), SPI_PS_INPUT_ENA, and the
/// SPI_PS_INPUT_CNTL slots' locations/defaults. Returns false with `reason` when the module
/// cannot reproduce the old one (manual interpolation, the fixed-point position slot). Every
/// field is module content and belongs to the module and pipeline keys.
[[nodiscard]] bool BuildFragmentStageInfo(const Shader::Info& info,
                                          const Shader::RuntimeInfo& runtime,
                                          const Shader::Profile& profile,
                                          std::span<const u32> code,
                                          GcnV2::Spirv::FragmentStageInfo& out,
                                          std::string& reason);

/// The hash of the fields above: the v2 fragment module of one program differs per SPI state.
[[nodiscard]] u64 FragmentStageHash(const GcnV2::Spirv::FragmentStageInfo& info);

/// The stage state a v2 module is keyed by beyond the program: the stage info's hash
/// (VertexStageHash/FragmentStageHash), the device's buffer-offset bit, the FP execution modes,
/// the formatted V# formats and the constant-table formats (the fragment stage also its
/// bindless switch). The v1 StageSpecialization does not name some of these fields, notably a
/// T#'s exact sampled class (UInt vs SInt) and a fetch attribute's exact number format and
/// conversion, so a remembered pipeline must compare this state too. `vertex`/`fragment`
/// receive the stage info the module is generated from when non-null; `float_modes` the modes
/// it declares. False with `reason` when the stage has no v2 state (`hash` is then 0).
[[nodiscard]] bool ModuleStageState(const Shader::Info& info,
                                    const Shader::RuntimeInfo& runtime,
                                    const Shader::Profile& profile,
                                    const Gcn::VsOutputControl& output_control,
                                    std::span<const Gcn::ClipUserData> clip_planes,
                                    std::span<const u32> code, u64& hash,
                                    GcnV2::Spirv::VertexStageInfo* vertex,
                                    GcnV2::Spirv::FragmentStageInfo* fragment,
                                    GcnV2::Spirv::FloatModes* float_modes,
                                    std::string& reason);

/// Counts a module refusal the caller found before Generate (the same counters and summary as
/// Generate's own refusals).
void NoteRefusal(std::string reason);

/// Translates one program with the v2 chain and applies the program-only slice gate. The old
/// Info is read only to reject programs whose old form needs descriptors (`BindablePlan`).
/// `user_data_binding` selects which stage's record the module reads; `vertex` is the draw
/// state of a Stage::Vertex program and `fragment` that of a Stage::Fragment program (null for
/// the other stages and for synthetic modules). `bindless_override` is for translating a cached
/// module again without a device (shader_rebuild.cpp): the record says whether the module read
/// the set-1 arrays, which `BindlessWanted` cannot answer there. `subgroup_size` is the device's
/// wave size (`Shader::Profile::subgroup_size`): DS_SWIZZLE_B32 needs it (0 refuses that op),
/// so a caller that knows the device must pass it.
[[nodiscard]] Generated Generate(const Shader::Info& info, std::span<const u32> code,
                                 u32 user_data_binding = UserDataBindingFragment,
                                 const GcnV2::Spirv::VertexStageInfo* vertex = nullptr,
                                 const GcnV2::Spirv::FragmentStageInfo* fragment = nullptr,
                                 bool buffer_offsets = true,
                                 const GcnV2::Spirv::FloatModes* float_modes = nullptr,
                                 const GcnV2::Inject::Program* injection = nullptr,
                                 bool table = false, bool table_draw_id = false,
                                 std::optional<bool> bindless_override = std::nullopt,
                                 u32 subgroup_size = 0,
                                 const GcnV2::Spirv::TessellationInfo* tess = nullptr,
                                 const GcnV2::Spirv::GeometryInfo* geometry = nullptr,
                                 bool multistage = false,
                                 const GcnV2::Spirv::ReadyInfo* ready = nullptr,
                                 std::optional<bool> vsharp_writable_override = std::nullopt);

/// The pipeline key's stage hash of a v2 module: the old permutation hashes never select it,
/// and two v2 programs (or one program with different vertex state) never share a pipeline.
[[nodiscard]] u64 StageHash(u64 pgm_hash, u32 sw_stage, u64 stage_state = 0);

/// The draw-state half of the gate: a v2 VS/PS pair is equivalent to the old one only when the
/// old epilogues, interpolation mapping and color exports are the identity this slice emits.
/// `fs_key_colors` are the pipeline key's color buffers: the runtime info drops the data formats
/// on hosts without the unorm fixup (RuntimeInfo::NormalizeColorBuffers), and the gate needs the
/// draw's real one to tell a dummy V# from a live attachment.
/// `v2_fs` is the fragment module's FragmentInterface (empty when it has no v2 fragment stage),
/// so the check names the attributes the module actually reads and where it binds them.
[[nodiscard]] bool PairCompatible(const Shader::Info& vs, const Shader::RuntimeInfo& vs_runtime,
                                  const Shader::Info& fs, const Shader::RuntimeInfo& fs_runtime,
                                  std::span<const Shader::PsColorBuffer> fs_key_colors,
                                  const Shader::Profile& profile,
                                  const Gcn::VsOutputControl& vs_output_control, u32 v2_stages,
                                  const FragmentInterface& v2_fs, std::string& reason);

/// The vertex half of PairCompatible for a draw with no fragment program at all (a depth-only
/// draw): the old pipeline has no fragment module either, so only the vertex module and its
/// draw state are paired. The fragment side's checks (interpolation, colour exports) do not
/// apply; the caller refuses a draw whose absent fragment stage would still carry the generated
/// clip-distance discard shader.
[[nodiscard]] bool PairCompatibleVertex(const Shader::Info& vs,
                                        const Shader::RuntimeInfo& vs_runtime,
                                        std::string& reason);

/// The fragment half of PairCompatible, for a multi-stage pipeline whose vertex-class stage is
/// an export or local program (a domain stage exports the fragment attributes there too). The
/// caller passes the program that owns the fragment's varying layout and whether it writes
/// motion vectors and the emulated clip-distance varying (see BuildVertexStageInfo: only a plain
/// vertex program writes it; a domain or copy shader has no such output and the fragment module's
/// shifted inputs would read undefined values).
/// The stage's bound images the v2 emitter can lower: no MSAA view, no number conversion and no
/// sharp post op. A stage that samples anything else keeps its old module, because the v2 image
/// type would not match the view the draw binds. Shared by the pair gate and BB_V2_MULTISTAGE.
[[nodiscard]] bool StageImagesCompatible(const Shader::Info& stage, std::string& reason);

[[nodiscard]] bool FragmentStageCompatible(
    const Shader::Info& fs, const Shader::RuntimeInfo& fs_runtime, bool vs_motion_vectors,
    bool vs_clip_emulation, std::span<const Shader::PsColorBuffer> fs_key_colors,
    const Shader::Profile& profile, const FragmentInterface& v2_fs, std::string& reason);

/// Statistics: a pair was bound to v2 modules, or refused for `reason` after both modules existed.
void NotePair(bool used, std::string reason);

/// Per-program-pair draw counts of the pair gate; the top pairs, with their dominant reason, are
/// printed every 10 s because a run stopped by the benchmark wrapper loses the exit summary.
void NotePairDraw(u64 vs_hash, u64 ps_hash, std::string reason);

/// Why a v2 module was not generated for this StageHash key (once per key); empty when it was.
void NoteModuleRefusal(u64 stage_hash, std::string reason);
[[nodiscard]] std::string ModuleRefusal(u64 stage_hash);

/// BB_V2_AUTO_WAVE32=1: compile and run eligible v2 modules and pipelines with a 32-lane subgroup.
[[nodiscard]] bool AutoWave32Enabled();
void SetAutoWave32Stages(u32 sw_stage_mask);
[[nodiscard]] bool AutoWave32StageSupported(u32 sw_stage);
[[nodiscard]] u32 EffectiveSubgroupSize(const Shader::Info& info, std::span<const u32> code,
                                        const Shader::Profile& profile);
void NoteModuleSubgroupSize(u64 module_key, u32 subgroup_size, bool auto_wave32 = false);
[[nodiscard]] bool IsWave32ModuleKey(u64 module_key);
void NoteComputeModuleSubgroupSize(u64 module_key, u64 pgm_hash, u32 subgroup_size,
                                   bool auto_wave32 = false);
[[nodiscard]] bool IsAutoWave32ComputeProgram(u64 pgm_hash);
void NotePipelineSubgroupSize(bool any_wave32);
void PrintAutoWave32Summary(const char* when = "exit");

void PrintSummary();

} // namespace Vulkan::ShaderV2
