// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the ".v2in" record (shader_v2_input.h): written beside a v2 module, kept when
// the cache is cleared, and read by shader_rebuild.cpp to translate the module again.
#include "render/shader_v2_input.h"

#include <algorithm>
#include <cstring>
#include <iterator>

#include <fmt/format.h>

#include "common/serdes.h"
#include "render/blob_store.h"
#include "render/pipeline_store.h"
#include "render/shader_v2.h"
#include "shader/info.h"

namespace Vulkan::PipelineStore {

namespace {

/// One fragment slot's flags: the struct's bools, packed (the record's layout stays fixed).
u32 FragmentFlags(const GcnV2::Spirv::FragmentStageInfo& in) {
    const bool flags[] = {
        in.persp_sample,      in.persp_center,     in.persp_centroid, in.persp_pull_model,
        in.linear_sample,     in.linear_center,    in.linear_centroid, in.line_stipple,
        in.pos_x,             in.pos_y,            in.pos_z,          in.pos_w,
        in.front_face,        in.ancillary,        in.sample_coverage, in.en_pos_x,
        in.en_pos_y,          in.en_pos_z,         in.en_pos_w,       in.en_front_face,
        in.en_ancillary,      in.en_sample_coverage, in.front_face_all_bits,
        in.dual_source_blending, in.bindless_all,
        // Appended after the previous fields: records written before the flag existed leave the
        // bit zero, which is what those hosts built.
        in.integer_interpolation_fix,
    };
    u32 packed = 0;
    for (size_t i = 0; i < std::size(flags); ++i) {
        packed |= u32(flags[i]) << i;
    }
    return packed;
}

void UnpackFragmentFlags(u32 packed, GcnV2::Spirv::FragmentStageInfo& out) {
    bool* fields[] = {
        &out.persp_sample,      &out.persp_center,     &out.persp_centroid, &out.persp_pull_model,
        &out.linear_sample,     &out.linear_center,    &out.linear_centroid, &out.line_stipple,
        &out.pos_x,             &out.pos_y,            &out.pos_z,          &out.pos_w,
        &out.front_face,        &out.ancillary,        &out.sample_coverage, &out.en_pos_x,
        &out.en_pos_y,          &out.en_pos_z,         &out.en_pos_w,       &out.en_front_face,
        &out.en_ancillary,      &out.en_sample_coverage, &out.front_face_all_bits,
        &out.dual_source_blending, &out.bindless_all,
        &out.integer_interpolation_fix,
    };
    for (size_t i = 0; i < std::size(fields); ++i) {
        *fields[i] = (packed & (1u << i)) != 0;
    }
}

u32 FloatModeFlags(const GcnV2::Spirv::FloatModes& in) {
    const bool flags[] = {
        in.denorm_flush32,     in.denorm_flush16,      in.denorm_flush64,
        in.denorm_preserve16,  in.denorm_preserve64,   in.round_to_zero32,
        in.round_to_zero16,    in.round_to_zero64,     in.signed_zero_inf_nan16,
        in.signed_zero_inf_nan32, in.signed_zero_inf_nan64,
    };
    u32 packed = 0;
    for (size_t i = 0; i < std::size(flags); ++i) {
        packed |= u32(flags[i]) << i;
    }
    return packed;
}

void WriteImages(Serialization::Writer& writer,
                 const std::vector<GcnV2::Spirv::ImageSpecialization>& images) {
    writer.Write(u32(images.size()));
    for (const auto& image : images) {
        writer.Write(image.slot);
        writer.Write(u32(image.dim));
        writer.Write(u32(image.arrayed) | (u32(image.cube) << 1) | (u32(image.sample) << 2) |
                     (u32(image.is_srgb) << 4) | (u32(image.num_conversion) << 5) |
                     (u32(image.storage_swizzle) << 8));
    }
}

void ReadImages(Serialization::Reader& reader,
                std::vector<GcnV2::Spirv::ImageSpecialization>& out) {
    u32 count = 0;
    reader.Read(count);
    if (count > 256) {
        throw Serialization::CorruptData{"v2 input: image specializations"};
    }
    out.clear();
    out.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        GcnV2::Spirv::ImageSpecialization image{};
        u32 dim = 0;
        u32 flags = 0;
        reader.Read(image.slot);
        reader.Read(dim);
        reader.Read(flags);
        image.dim = GcnV2::Spirv::ImageDim(dim);
        image.arrayed = (flags & 1u) != 0;
        image.cube = (flags & 2u) != 0;
        image.sample = GcnV2::Spirv::ImageSampleClass((flags >> 2) & 3u);
        image.is_srgb = (flags & 16u) != 0;
        image.num_conversion = Gcn::NumberConversion((flags >> 5) & 7u);
        image.storage_swizzle = u16((flags >> 8) & 0xFFFu);
        out.push_back(image);
    }
}

void WriteSamplers(Serialization::Writer& writer,
                   const std::vector<GcnV2::Spirv::SamplerSpecialization>& samplers) {
    writer.Write(u32(samplers.size()));
    for (const auto& sampler : samplers) {
        writer.Write(sampler.slot);
        writer.Write(u32(sampler.force_unnormalized) |
                     (u32(sampler.force_degamma) << 1));
    }
}

void ReadSamplers(Serialization::Reader& reader,
                  std::vector<GcnV2::Spirv::SamplerSpecialization>& out) {
    u32 count = 0;
    reader.Read(count);
    if (count > 256) {
        throw Serialization::CorruptData{"v2 input: sampler specializations"};
    }
    out.clear();
    out.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        GcnV2::Spirv::SamplerSpecialization sampler{};
        u32 flags = 0;
        reader.Read(sampler.slot);
        reader.Read(flags);
        sampler.force_unnormalized = (flags & 1u) != 0;
        sampler.force_degamma = (flags & 2u) != 0;
        out.push_back(sampler);
    }
}

void WriteVertex(Serialization::Writer& writer, const GcnV2::Spirv::VertexStageInfo& in) {
    writer.Write(u32(in.attributes.size()));
    for (const auto& attribute : in.attributes) {
        writer.Write(attribute.location);
        writer.Write(attribute.dest_vgpr);
        writer.Write(u32(attribute.number_format));
        writer.Write(u32(attribute.number_conversion));
        for (const auto comp : attribute.swizzle.array) {
            writer.Write(u32(comp));
        }
    }
    writer.Write(in.num_input_vgprs);
    writer.Write(in.step_rate_0);
    writer.Write(in.step_rate_1);
    u32 flags = u32(in.depth_negative_one_to_one) | (u32(in.clip_disabled) << 1) |
                (u32(in.subtract_base_vertex) << 2) | (u32(in.subtract_base_instance) << 3) |
                (u32(in.clip_distance_emulation) << 4);
    writer.Write(flags);
    writer.Write(in.base_vertex_sgpr);
    writer.Write(in.base_instance_sgpr);
    writer.Write(in.max_viewport_width);
    writer.Write(in.max_viewport_height);
    for (const auto& position : in.exports.position) {
        for (const auto& slot : position) {
            writer.Write(u32(slot.output));
            writer.Write(slot.index);
        }
    }
    writer.Write(u32(in.motion_vectors));
    writer.Write(in.motion_params_address);
    writer.Write(in.motion_positions_address);
    writer.Write(u32(in.scene_jitter));
    writer.Write(in.scene_jitter_address);
    writer.Write(u32(in.user_clip_plane_mask));
    // The planes are module content only for the enabled bits; the empty case keeps the record
    // short and a zero mask can never select a stale plane.
    if (in.user_clip_plane_mask != 0) {
        for (const auto& plane : in.user_clip_planes) {
            for (const u32 value : plane) {
                writer.Write(value);
            }
        }
    }
    WriteImages(writer, in.images);
    WriteSamplers(writer, in.samplers);
    writer.Write(u32(in.pulled.size()));
    for (const auto& a : in.pulled) {
        writer.Write(u32(a.dest_vgpr) | (u32(a.sgpr_base) << 8) | (u32(a.dword_offset) << 16) |
                     (u32(a.inst_offset) << 24));
        writer.Write(u32(a.instance_data) | (u32(a.data_format) << 8) | (u32(a.num_format) << 16));
        // BB_V2_READY_PULL_DST_SEL: the folded V# select; the writer and the reader are the
        // same binary (a shader-import worker), so the record simply grows by one word.
        writer.Write(u32(a.dst_sel) | (u32(a.static_dst_sel) << 16));
    }
}

void ReadVertex(Serialization::Reader& reader, GcnV2::Spirv::VertexStageInfo& out) {
    u32 count = 0;
    reader.Read(count);
    if (count > 64) {
        throw Serialization::CorruptData{"v2 input: vertex attributes"};
    }
    out.attributes.clear();
    out.attributes.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        GcnV2::Spirv::VertexInputAttribute attribute{};
        u32 number_format = 0, number_conversion = 0;
        reader.Read(attribute.location);
        reader.Read(attribute.dest_vgpr);
        reader.Read(number_format);
        reader.Read(number_conversion);
        attribute.number_format = Gcn::NumberFormat(number_format);
        attribute.number_conversion = Gcn::NumberConversion(number_conversion);
        for (auto& comp : attribute.swizzle.array) {
            u32 value = 0;
            reader.Read(value);
            comp = Gcn::CompSwizzle(value);
        }
        out.attributes.push_back(attribute);
    }
    reader.Read(out.num_input_vgprs);
    reader.Read(out.step_rate_0);
    reader.Read(out.step_rate_1);
    u32 flags = 0;
    reader.Read(flags);
    out.depth_negative_one_to_one = (flags & 1u) != 0;
    out.clip_disabled = (flags & 2u) != 0;
    out.subtract_base_vertex = (flags & 4u) != 0;
    out.subtract_base_instance = (flags & 8u) != 0;
    out.clip_distance_emulation = (flags & 16u) != 0;
    reader.Read(out.base_vertex_sgpr);
    reader.Read(out.base_instance_sgpr);
    reader.Read(out.max_viewport_width);
    reader.Read(out.max_viewport_height);
    for (auto& position : out.exports.position) {
        for (auto& slot : position) {
            u32 output = 0;
            reader.Read(output);
            reader.Read(slot.index);
            slot.output = GcnV2::Spirv::ExportOutput(output);
        }
    }
    u32 motion = 0;
    reader.Read(motion);
    out.motion_vectors = motion != 0;
    reader.Read(out.motion_params_address);
    reader.Read(out.motion_positions_address);
    u32 scene_jitter = 0;
    reader.Read(scene_jitter);
    out.scene_jitter = scene_jitter != 0;
    reader.Read(out.scene_jitter_address);
    u32 clip_mask = 0;
    reader.Read(clip_mask);
    out.user_clip_plane_mask = u8(clip_mask);
    if (clip_mask != 0) {
        for (auto& plane : out.user_clip_planes) {
            for (u32& value : plane) {
                reader.Read(value);
            }
        }
    }
    ReadImages(reader, out.images);
    ReadSamplers(reader, out.samplers);
    u32 pulled = 0;
    reader.Read(pulled);
    if (pulled > 64) {
        throw Serialization::CorruptData{"v2 input: pulled vertex attributes"};
    }
    out.pulled.clear();
    for (u32 i = 0; i < pulled; ++i) {
        u32 first = 0, second = 0, third = 0;
        reader.Read(first);
        reader.Read(second);
        reader.Read(third);
        out.pulled.push_back({.dest_vgpr = u8(first), .sgpr_base = u8(first >> 8),
                              .dword_offset = u8(first >> 16), .inst_offset = u8(first >> 24),
                              .instance_data = u8(second), .data_format = u8(second >> 8),
                              .num_format = u8(second >> 16),
                              .dst_sel = u16(third & 0xFFFFu),
                              .static_dst_sel = (third >> 16) != 0});
    }
}

void WriteFragment(Serialization::Writer& writer, const GcnV2::Spirv::FragmentStageInfo& in) {
    writer.Write(FragmentFlags(in));
    writer.Write(in.num_samples);
    writer.Write(in.num_inputs);
    for (const auto& input : in.inputs) {
        writer.Write(input.location);
        writer.Write(input.default_value);
        u32 flags = u32(input.is_default) | (u32(input.is_flat) << 1) |
                    (u32(input.is_passthrough) << 2);
        writer.Write(flags);
    }
    // The host's barycentric interface and the two module-interface switches, in one word: the
    // module reads different builtins and the clip-distance emulation moves every location.
    const u32 interpolation = u32(in.barycentrics) | (u32(in.manual_interpolation) << 2) |
                              (u32(in.clip_distance_emulation) << 3);
    writer.Write(interpolation);
    writer.Write(u32(in.motion_vectors));
    WriteImages(writer, in.images);
    WriteSamplers(writer, in.samplers);
}

void ReadFragment(Serialization::Reader& reader, GcnV2::Spirv::FragmentStageInfo& out) {
    u32 flags = 0;
    reader.Read(flags);
    UnpackFragmentFlags(flags, out);
    reader.Read(out.num_samples);
    reader.Read(out.num_inputs);
    for (auto& input : out.inputs) {
        reader.Read(input.location);
        reader.Read(input.default_value);
        u32 slot_flags = 0;
        reader.Read(slot_flags);
        input.is_default = (slot_flags & 1u) != 0;
        input.is_flat = (slot_flags & 2u) != 0;
        input.is_passthrough = (slot_flags & 4u) != 0;
    }
    u32 interpolation = 0, motion = 0;
    reader.Read(interpolation);
    reader.Read(motion);
    out.barycentrics = GcnV2::Spirv::BarycentricMode(interpolation & 3u);
    out.manual_interpolation = (interpolation & 4u) != 0;
    out.clip_distance_emulation = (interpolation & 8u) != 0;
    out.motion_vectors = motion != 0;
    ReadImages(reader, out.images);
    ReadSamplers(reader, out.samplers);
}

} // namespace

u32 PackFloatModeFlags(const GcnV2::Spirv::FloatModes& in) {
    return FloatModeFlags(in);
}

void UnpackFloatModeFlags(u32 packed, GcnV2::Spirv::FloatModes& out) {
    // Call the anonymous-namespace helper via a lambda or directly? Wait: both have the same name!
    // Unpack directly:
    bool* fields[] = {
        &out.denorm_flush32,     &out.denorm_flush16,      &out.denorm_flush64,
        &out.denorm_preserve16,  &out.denorm_preserve64,   &out.round_to_zero32,
        &out.round_to_zero16,    &out.round_to_zero64,     &out.signed_zero_inf_nan16,
        &out.signed_zero_inf_nan32, &out.signed_zero_inf_nan64,
    };
    for (size_t i = 0; i < std::size(fields); ++i) {
        *fields[i] = (packed & (1u << i)) != 0;
    }
}

void WriteImageSpecializations(Serialization::Writer& writer,
                               const std::vector<GcnV2::Spirv::ImageSpecialization>& images) {
    WriteImages(writer, images);
}

void ReadImageSpecializations(Serialization::Reader& reader,
                              std::vector<GcnV2::Spirv::ImageSpecialization>& out) {
    ReadImages(reader, out);
}

void WriteSamplerSpecializations(Serialization::Writer& writer,
                                 const std::vector<GcnV2::Spirv::SamplerSpecialization>& samplers) {
    WriteSamplers(writer, samplers);
}

void ReadSamplerSpecializations(Serialization::Reader& reader,
                                std::vector<GcnV2::Spirv::SamplerSpecialization>& out) {
    ReadSamplers(reader, out);
}

void WriteVertexStageInfo(Serialization::Writer& writer, const GcnV2::Spirv::VertexStageInfo& in) {
    WriteVertex(writer, in);
}

void ReadVertexStageInfo(Serialization::Reader& reader, GcnV2::Spirv::VertexStageInfo& out) {
    ReadVertex(reader, out);
}

void WriteFragmentStageInfo(Serialization::Writer& writer,
                            const GcnV2::Spirv::FragmentStageInfo& in) {
    WriteFragment(writer, in);
}

void ReadFragmentStageInfo(Serialization::Reader& reader, GcnV2::Spirv::FragmentStageInfo& out) {
    ReadFragment(reader, out);
}

std::vector<u8> SerializeV2Input(const Shader::Info& info, u32 sw_stage, u64 stage_state,
                                 const GcnV2::Spirv::VertexStageInfo* vertex,
                                 const GcnV2::Spirv::FragmentStageInfo* fragment,
                                 const GcnV2::Spirv::FloatModes& float_modes, bool bindless,
                                 bool table, std::span<const u32> code, bool table_draw_id,
                                 bool wave32) {
    Serialization::Archive ar;
    Serialization::Writer writer{ar};
    writer.Write(ShaderV2InputVersion);
    writer.Write(ShaderV2ModuleKey(ShaderV2::StageHash(info.pgm_hash, sw_stage, stage_state)));
    writer.Write(u64(info.pgm_hash));
    writer.Write(sw_stage);
    writer.Write(u32(info.hw_stage));
    writer.Write(stage_state);
    writer.Write(info.ud_mask.mask);
    const std::array<u32, 16> user_data = [&] {
        std::array<u32, 16> words{};
        const size_t count = std::min(info.user_data.size(), words.size());
        std::memcpy(words.data(), info.user_data.data(), count * sizeof(u32));
        return words;
    }();
    writer.Write(u32(info.user_data.size()));
    for (const u32 word : user_data) {
        writer.Write(word);
    }
    writer.Write(FloatModeFlags(float_modes));
    writer.Write(u32(vertex != nullptr));
    writer.Write(u32(fragment != nullptr));
    writer.Write(u32(table));
    writer.Write(u32(bindless));
    writer.Write(u32(table_draw_id) | (wave32 ? 2u : 0u));
    WriteVertex(writer, vertex != nullptr ? *vertex : GcnV2::Spirv::VertexStageInfo{});
    WriteFragment(writer, fragment != nullptr ? *fragment : GcnV2::Spirv::FragmentStageInfo{});
    writer.Write(u32(code.size()));
    for (const u32 word : code) {
        writer.Write(word);
    }
    return ar.TakeOff();
}

bool ParseV2Input(std::span<const u8> bytes, V2Input& out) {
    Serialization::Archive ar{std::vector<u8>(bytes.begin(), bytes.end())};
    Serialization::Reader reader{ar};
    u32 version = 0;
    reader.Read(version);
    if (version != ShaderV2InputVersion) {
        return false;
    }
    u32 has_vertex = 0, has_fragment = 0, table = 0, bindless = 0, table_draw_id = 0;
    reader.Read(out.key);
    reader.Read(out.pgm_hash);
    reader.Read(out.sw_stage);
    reader.Read(out.hw_stage);
    reader.Read(out.stage_state);
    reader.Read(out.ud_mask);
    reader.Read(out.num_user_data);
    for (u32& word : out.user_data) {
        reader.Read(word);
    }
    u32 float_flags = 0;
    reader.Read(float_flags);
    UnpackFloatModeFlags(float_flags, out.float_modes);
    reader.Read(has_vertex);
    reader.Read(has_fragment);
    reader.Read(table);
    reader.Read(bindless);
    reader.Read(table_draw_id);
    out.has_vertex = has_vertex != 0;
    out.has_fragment = has_fragment != 0;
    out.table = table != 0;
    out.bindless = bindless != 0;
    out.table_draw_id = (table_draw_id & 1u) != 0;
    out.wave32 = (table_draw_id & 2u) != 0;
    ReadVertex(reader, out.vertex);
    ReadFragment(reader, out.fragment);
    u32 words = 0;
    reader.Read(words);
    if (words > (64u << 10)) {
        return false;
    }
    out.code.resize(words);
    for (u32& word : out.code) {
        reader.Read(word);
    }
    // `key` is the module key the record was saved under (the version in it is the one of that
    // build): the fields are what translates the module again, and the reader names the module
    // with this build's key (shader_rebuild.cpp), so a v2 module version does not strand it.
    return out.key != 0 && ar.IsEoS() && out.num_user_data <= 16 &&
           out.fragment.num_inputs <= out.fragment.inputs.size();
}

void SaveShaderV2Input(const Shader::Info& info, u32 sw_stage, u64 stage_state,
                       const GcnV2::Spirv::VertexStageInfo* vertex,
                       const GcnV2::Spirv::FragmentStageInfo* fragment,
                       const GcnV2::Spirv::FloatModes& float_modes, bool bindless, bool table,
                       std::span<const u32> code, bool table_draw_id, bool wave32) {
    if (!BbCache::BlobStore::Instance().IsOpened()) {
        return;
    }
    const u64 key = ShaderV2ModuleKey(ShaderV2::StageHash(info.pgm_hash, sw_stage, stage_state));
    auto bytes = SerializeV2Input(info, sw_stage, stage_state, vertex, fragment, float_modes,
                                  bindless, table, code, table_draw_id, wave32);
    BbCache::BlobStore::Instance().Save(BbCache::BlobType::ShaderV2Input,
                                        fmt::format("{:#018x}", key), std::move(bytes));
}

} // namespace Vulkan::PipelineStore
