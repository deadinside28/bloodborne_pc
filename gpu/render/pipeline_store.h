// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: the pipeline cache on disk (render/blob_store.h). Every translated permutation
// is stored as its SPIR-V ("<program hash>_<index>") and its metadata (the specialization and
// Info, by permutation hash); every pipeline as its key and what recreating it needs. At start
// the pipelines are preloaded (PipelineCache::WarmUp). Entries written by another build or for
// another GPU, or damaged, make the whole cache be rebuilt.
#pragma once

#include <vector>

#include "common/hash.h"
#include "common/types.h"
#include "games/game_profile.h"
#include "render/pipeline.h"
#include "render/shader_v2.h"
#include "shim/bb_env.h"

namespace Shader {
struct Info;
struct StageSpecialization;
} // namespace Shader

namespace Vulkan::PipelineStore {

/// Increment the one whose layout changes.
constexpr u32 ShaderBinaryVersion = 30u; // BB_GCN_NAN: another translation of min/max and the rest
/// BB_SHADER_OPT=1 writes another cache version: its modules passed SPIRV-Tools -O. The high bit
/// keeps it out of the normal version's range (future normal versions must not collide).
/// Switching the flag invalidates the cache; the game's startup RebuildCaches (or bb-probe's copy
/// rebuild) regenerates it from the .in records, so the two paths do not mix modules.
constexpr u32 ShaderBinaryVersionOpt = ShaderBinaryVersion | 0x80000000u;
/// BB_SPEC_CONST=1: modules carry Vulkan specialization constants instead of the color-export
/// state. A third version keeps both switches' caches apart (the bits do not overlap).
constexpr u32 ShaderBinaryVersionSpecConst = ShaderBinaryVersion | 0x40000000u;
/// BB_GCN_NAN=1 translates another SPIR-V for the same programs: a fourth cache version, or the
/// first run with the switch would take the other rules' modules from the disk cache.
constexpr u32 ShaderBinaryVersionGcnNanBit = 0x20000000u;
constexpr u32 ShaderBinaryVersionGcnNan = ShaderBinaryVersion | ShaderBinaryVersionGcnNanBit;
// Also bump when resource discovery/flattening semantics change: native recipes may reuse
// Info/SRT metadata across module-only translator changes.
constexpr u32 ShaderMetaVersion = 8u;    // the object motion buffer addresses
constexpr u32 PipelineKeyVersion = 16u;  // 16: v2 image specializations + v2 fragment motion vectors on by default; 7: GraphicsPipelineKey::v2_stages; 8: v2_backing; 9: v2_stages TableStageBit; 10: v2_stages FlatStageBit; 11: BB_SHADER_V2 on by default; 12: v2 fragment motion vectors; 13: refuse non-2D/LUT images and table image modifiers in v2; 14: refuse fs_motion by default and skybox pair b28f5a56/dda49e89
/// BB_SHADER_V2 module layout in the cache (descriptors, SPIR-V and the key's fields): bump when
/// the v2 translator's output or the descriptor record changes. The key of a v2 stage mixes it
/// in, so a bump makes the old modules and the pipeline keys naming them stale (they are skipped
/// and translated again), without discarding the old translator's cache.
// 2: FragmentInterface (inputs and VINTRP locations); 3: VM export discard (EXEC at the
// export) and EXEC-masked vector writeback; 4: the type notes on every regenerated fragment
// builtin; 5: the merged branch (3 and 4 were separate branches, so neither number alone names
// this layout); 6: the state-machine fallback, which emits SPIR-V for programs that used to be
// refused; 7: the compute descriptors carry their PushData::buf_offsets index; 8: a buffer
// store in a divergent block is guarded by the lane's EXEC bit; 9: that guard keeps the block's
// exit label (8 could produce an OpPhi parent naming a non-predecessor); 10: a store-only
// compute image is a format-less storage image (the guest T# view carries the format); 11: a VM
// export demotes only in a divergent block, so a shader with a full EXEC keeps the early-Z test
// 12: an address with a translation-time offset names a constant access-chain index (the driver
// combines the reads again), SGPR entry values come from PushData::ud_regs, and a device whose
// storage alignment is 4 bytes no longer adds the (zero) PushData::buf_offsets; 13: the Sample
// interpolation decoration declares the SampleRateShading capability; 14: buffer and LDS atomics
// in a divergent block are guarded by the lane's EXEC bit and merge a zero result through an
// OpPhi (an inactive lane's payload is the old, possibly undefined, register value);
// 15: V_SIN/V_COS multiply by 2π (GCN revolutions, as the old frontend does);
// 16: V_MADAK_F32 is fused, matching the old frontend's FPFma; 18: every module declares the
// stage's FP execution modes (denorm/round registers and the device's signed-zero/Inf/NaN
// preserve mode), as the old backend's modules do; a module without them runs in whatever FP
// mode the previous shader set, and the modes are part of the module key; 20: bindless images
// are read from one set-1 array per image type (plain 2D, 2D array/cube, depth compare);
// 24: the cache entry carries the vertex program's POS0 motion plan (the universal camera and
// instance history read it from the module; old entries have no plan and are translated again);
// 25: the record carries the upscale hints and a sampler descriptor its surface-UV flag;
// 26: rebuild cached v2 modules after restoring table+image_mods refusal and non-2D LUT gating;
// 27: the module declares the draw T#'s dimension and sampled type (ImageSpecialization).
// 28: coarse derivatives and the LOD clamp lower (BB_V2_IMAGE_MODS), formatted V# formats are
//     part of the module key and read through a BufferFormatFetcher, and a buffer slot above
//     NUM_BUFFERS is no longer refused on a host that needs no PushData::buf_offsets;
// 29: the table row may add gl_DrawID (Location 29 flat varying);
// 30: dual-source blending exports output 0's two indices; 31: software degamma, the
//     unnormalized-coordinate scaling and the user clip planes change the emitted code;
// 32: the image specialization's number conversion and a runtime sample offset change the code.
// 33: the debug section names the GCN program (OpString/OpSource "GCN_<stage>_<pgm_hash>") for
//     the shader-mod layer; a module cached before it has no name. The key is recomputed from the
//     record, so the translator hash alone does not reject the old file: this version does.
// 35: the set-1 image arrays cover every sampled class (1-D/3-D/cube/integer, BB_V2_BINDLESS_ALL)
//     and a descriptor record carries its array kind.
// 36: Ready read-only modules use raw user-data pushes and the guest-VA page table.
// 37: live image-less Ready selection and raw-UD translation mode.
// 38: Ready Set 2 image/sampler tables + Set 1 NonUniform lookup + verify miss counter.
// 39: 168-byte ReadyPushData (epoch + packed table masks) + full NonUniform image/sampler chain.
// 40: BB_V2_READY_VERTEX_PULL: Ready vertex modules may load fetch attributes themselves.
// 41: the lane branch's module changes: BB_V2_JITTER_SHADER adds a per-pass BDA scene-jitter shift
//     after object motion in vertex modules; BB_V2_VSHARP_WRITABLE/FMT_NULL let writable and
//     atomic v2 V# buffers bind in place (BB_V2_TABLE range-guarded stores/atomics; a store the
//     guard cannot wrap falls back to set-0), formatted V# skips the texel stream copy, and
//     null/zero-size V# reads zeros. A module record also stores the exact `elided_tcs_factors`
//     count, and PushData::buf_offsets is indexed by the buffer's dense ordinal among the plan's
//     Buffer resources, not by its plan slot (images/samplers advance a slot past NUM_BUFFERS,
//     which refused or aliased those programs on a host whose storage alignment needs offsets).
// 42: BB_V2_READY_TSHARP_INDEX: a Ready image/sampler module may read its bindless index from
//     the 232-byte push block (members 12..27) and fall back to the Set 2 hash lookup; the stage
//     state gains bit 14, so indexed and hash-only modules never share a key.
//     BB_V2_READY_SRT_DIRECT: a run of SRT words is read as one 16-byte load per 16-byte chunk
//     when the address is aligned (stage-state bit 13), so a wide-read module never shares a key
//     with a per-dword one.
constexpr u32 ShaderV2ModuleVersion = 42u;

/// The hash of the translator sources this build was made from (render/v2_translator_hash.cmake).
[[nodiscard]] u64 ShaderV2TranslatorHash();

/// The key of a v2 module: the stage hash (program, stage, draw state) plus the module version
/// and the translator's source hash (a build with another translator never loads these modules).
/// This is also the stage hash written into GraphicsPipelineKey, so a pipeline key names the
/// exact module it was built from.
[[nodiscard]] inline u64 ShaderV2ModuleKey(u64 stage_hash) {
    // Code generation switches that change the emitted module (the variables, else the game
    // profile: Game::V2DeferLaneSelect, Game::V2LaneRegions). Asked each time: the profile is
    // chosen at start, a cached answer from before it would name modules wrongly.
    const u64 codegen = (Game::V2DeferLaneSelect() ? 0x300000000ull : 0) ^
                        (Game::V2LaneRegions() ? 0x400000000ull : 0) ^
                        (ShaderV2::VsharpWritableOn() ? 0x500000000ull : 0) ^
                        (ShaderV2::VsharpFmtNullOn() ? 0x600000000ull : 0) ^
                        (Game::V2AccessWords() ? 0x800000000ull : 0) ^
                        (Game::V2ExportF16Direct() ? 0x900000000ull : 0) ^
                        (bb_env_on("BB_V2_LOCAL_PREDICATE") != 0 ? 0x1000000000ull : 0) ^
                        (bb_env_on("BB_V2_STRUCTURED_EXEC") != 0 ? 0x2000000000ull : 0) ^
                        (bb_env_on("BB_V2_STRUCTURED_EXEC_LOOP") != 0 ? 0x4000000000ull : 0) ^
                        (ShaderV2::ReadyNestedSrtWanted() ? 0x8000000000ull : 0);
    return HashCombine(HashCombine(stage_hash, (0x7632000000000000ull | ShaderV2ModuleVersion) ^ codegen),
                       ShaderV2TranslatorHash());
}

/// A v2 module read from or written to the cache. `key` is ShaderV2ModuleKey's value.
struct V2Module {
    u64 key{};
    u32 sw_stage = 0;
    std::vector<ShaderV2::DescriptorBinding> descriptors;
    std::vector<u32> spirv;
    ShaderV2::FragmentInterface interp;
    GcnV2::Plan::MotionPlan motion;
    bool table = false; ///< BB_V2_TABLE: the module reads the set-2 rows
    bool uses_flat_ud = false; ///< the module reads the flat user-data record
    /// BB_V2_TABLE_DRAW_ID: the row is the pushed base row plus gl_DrawID (a flat varying in the
    /// fragment stage). A module of the other row-addressing mode must not be reused.
    bool table_draw_id = false;
    u32 elided_tcs_factors = 0;
    bool wave32 = false;
    GcnV2::Plan::UpscaleHints upscale;
};

/// The shader binary version this process writes and accepts (BB_SHADER_OPT picks one).
[[nodiscard]] u32 CurrentShaderBinaryVersion();

/// The synthetic object-motion target of a graphics key: the attachment bit and count, the gap
/// formats, and the R32G32_UINT target 7 with its write mask and one sample. The single place
/// both key builders (PipelineCache::RefreshGraphicsKey and ReadyKeyShadow::Build) fill it, so a
/// recorded motion draw finds the pipeline stage B compiled (the lookup is a byte compare).
void FillMotionTarget(GraphicsPipelineKey& key);

void SaveCompute(const ComputePipelineKey& key, const ComputePipeline::SerializationSupport& sdata);
void SaveGraphics(const GraphicsPipelineKey& key, u64 hash,
                  const GraphicsPipeline::SerializationSupport& sdata);
void SaveShaderMeta(const Shader::Info& info, const Shader::StageSpecialization& spec,
                    u64 perm_hash, size_t perm_idx);
void SaveShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx);
/// The inputs of a permutation's compilation (shader_capture.h TakeInput).
void SaveShaderInput(std::vector<u8>&& input, u64 pgm_hash, size_t perm_idx);

/// BB_SHADER_V2=on: a module the v2 translator generated, keyed by ShaderV2ModuleKey of the
/// stage hash the selection used (pipeline_compile.cpp CompileV2Module).
void SaveShaderV2Module(const Shader::Info& info, u32 sw_stage, u64 stage_state,
                        std::vector<u32>&& spirv,
                        const std::vector<ShaderV2::DescriptorBinding>& descriptors,
                        const ShaderV2::FragmentInterface& interp,
                        const GcnV2::Plan::MotionPlan& motion, bool table = false,
                        bool uses_flat_ud = false,
                        const GcnV2::Plan::UpscaleHints& upscale = {},
                        bool table_draw_id = false,
                        u32 elided_tcs_factors = 0,
                        bool wave32 = false);
/// Reads one cache entry (WarmUp). False: another module version (the modules are translated
/// again); a damaged entry throws Serialization::CorruptData and the cache is rebuilt.
[[nodiscard]] bool ParseShaderV2Module(std::vector<u8>&& data, V2Module& module);

/// The bytes of a module's cache entry (pipeline_store_v2.cpp). SaveShaderV2Module stores them
/// in BlobStore; shader_rebuild.cpp writes `<key>.v2` for a record without the game.
[[nodiscard]] std::vector<u8> SerializeShaderV2Module(
    const Shader::Info& info, u32 sw_stage, u64 stage_state, const std::vector<u32>& spirv,
    const std::vector<ShaderV2::DescriptorBinding>& descriptors,
    const ShaderV2::FragmentInterface& interp, const GcnV2::Plan::MotionPlan& motion, bool table,
    bool uses_flat_ud, const GcnV2::Plan::UpscaleHints& upscale, bool table_draw_id = false,
    u32 elided_tcs_factors = 0, bool wave32 = false);

} // namespace Vulkan::PipelineStore
