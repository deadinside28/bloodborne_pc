// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: the recorded inputs of a v2 shader module (".v2in"). ShaderV2::Generate takes
// the program's code and the stage's draw state only (its descriptors read guest sharp words at
// draw time), so a record of those inputs translates the exact module again without the game
// (shader_rebuild.cpp); BlobStore::Clear keeps it with the `.in` records.
#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/types.h"
#include "shader/v2/spirv/spirv.h"

namespace Serialization {
struct Reader;
struct Writer;
} // namespace Serialization

namespace Shader {
struct Info;
} // namespace Shader

namespace Vulkan::PipelineStore {

/// Shared stage-info serialization helpers (used by both `.v2in` and `gpl_states.bin`).
u32 PackFloatModeFlags(const GcnV2::Spirv::FloatModes& in);
void UnpackFloatModeFlags(u32 packed, GcnV2::Spirv::FloatModes& out);
void WriteImageSpecializations(Serialization::Writer& writer,
                               const std::vector<GcnV2::Spirv::ImageSpecialization>& images);
void ReadImageSpecializations(Serialization::Reader& reader,
                              std::vector<GcnV2::Spirv::ImageSpecialization>& out);
void WriteSamplerSpecializations(Serialization::Writer& writer,
                                 const std::vector<GcnV2::Spirv::SamplerSpecialization>& samplers);
void ReadSamplerSpecializations(Serialization::Reader& reader,
                                std::vector<GcnV2::Spirv::SamplerSpecialization>& out);
void WriteVertexStageInfo(Serialization::Writer& writer, const GcnV2::Spirv::VertexStageInfo& in);
void ReadVertexStageInfo(Serialization::Reader& reader, GcnV2::Spirv::VertexStageInfo& out);
void WriteFragmentStageInfo(Serialization::Writer& writer,
                            const GcnV2::Spirv::FragmentStageInfo& in);
void ReadFragmentStageInfo(Serialization::Reader& reader, GcnV2::Spirv::FragmentStageInfo& out);

/// Increment when the record's layout changes (a record of another layout is dropped).
constexpr u32 ShaderV2InputVersion =
    11u; // 3: table_draw_id; 5: is_srgb, samplers and the user clip planes in the stage info;
        // 6: the image specialization's number conversion; 7: BB_V2_BINDLESS_ALL in the
        // fragment flags; 8: scene_jitter and scene_jitter_address in the vertex stage info, and
        // the pulled vertex attributes (BB_V2_READY_VERTEX_PULL); 9: the barycentric mode, manual
        // interpolation and clip-distance emulation of both stages; 10: the record carries the
        // fields of 8 and 9 together (the Ready and lane branches merged); 11: a pulled vertex
        // attribute also carries its folded DST_SEL (BB_V2_READY_PULL_DST_SEL)

/// One module's inputs: what `ShaderV2::Generate` was called with, and the key its `.v2` is
/// stored under (ShaderV2ModuleKey of the stage hash).
struct V2Input {
    u64 key = 0;
    u64 pgm_hash = 0;
    u32 sw_stage = 0; ///< Shader::SwStage
    u32 hw_stage = 0; ///< Shader::HwStage
    u64 stage_state = 0;
    u32 ud_mask = 0; ///< Shader::Info::ud_mask: the user-data SGPRs the program reads
    u32 num_user_data = 0;
    std::array<u32, 16> user_data{};
    GcnV2::Spirv::FloatModes float_modes{};
    GcnV2::Spirv::VertexStageInfo vertex;
    GcnV2::Spirv::FragmentStageInfo fragment;
    bool has_vertex = false;
    bool has_fragment = false;
    bool table = false;    ///< BB_V2_TABLE: the module reads the set-2 rows
    bool bindless = false; ///< BB_V2_BINDLESS: the module reads the set-1 arrays
    bool table_draw_id = false; ///< BB_V2_TABLE_DRAW_ID: the row adds gl_DrawID
    bool wave32 = false; ///< BB_V2_AUTO_WAVE32: the module was built for a 32-lane subgroup
    std::vector<u32> code;
};

/// The record `SaveShaderV2Input` writes. `vertex`/`fragment` are the draw-state structs the
/// module was generated for (null for the other stage).
[[nodiscard]] std::vector<u8> SerializeV2Input(const Shader::Info& info, u32 sw_stage,
                                               u64 stage_state,
                                               const GcnV2::Spirv::VertexStageInfo* vertex,
                                               const GcnV2::Spirv::FragmentStageInfo* fragment,
                                               const GcnV2::Spirv::FloatModes& float_modes,
                                               bool bindless, bool table, std::span<const u32> code,
                                               bool table_draw_id = false, bool wave32 = false);

/// Reads a record; false for another layout or a damaged one (the game translates the module).
[[nodiscard]] bool ParseV2Input(std::span<const u8> bytes, V2Input& out);

/// Writes `<key>.v2in` beside the module (a write failure only leaves the game to translate it).
void SaveShaderV2Input(const Shader::Info& info, u32 sw_stage, u64 stage_state,
                       const GcnV2::Spirv::VertexStageInfo* vertex,
                       const GcnV2::Spirv::FragmentStageInfo* fragment,
                       const GcnV2::Spirv::FloatModes& float_modes, bool bindless, bool table,
                       std::span<const u32> code, bool table_draw_id = false,
                       bool wave32 = false);

} // namespace Vulkan::PipelineStore
