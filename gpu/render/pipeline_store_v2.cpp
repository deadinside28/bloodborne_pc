// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the v2 shader modules on disk: their key, their entry, and the preload that
// makes a pipeline key naming them usable at the next start (pipeline_store.cpp is the old
// pipeline cache's entries and WarmUp's other stages).

#include <array>

#include "bbgpu/v2_translator_hash.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include "common/hash.h"
#include "common/logging/log.h"
#include "common/serdes.h"
#include "render/blob_store.h"
#include "render/pipeline_cache.h"
#include "render/pipeline_store.h"
#include "render/shader_v2.h"
#include "shader/info.h"
#include "shim/bbport_contributors.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace PipelineStore {

namespace {

/// Writes the motion plan with every padding byte zero. The struct goes to the cache raw, and
/// plain copy assignment copies the alignment holes too: AnalyzeMotionPlan builds its result on
/// the stack, so two runs of the same translation would store different bytes for the same
/// module (a non-reproducible cache, and a false diff when two runs are compared byte-wise).
/// The memset is needed: value-initialization zeroes the members but GCC leaves the padding
/// holes alone (they are not part of the object's value). Writing in place keeps the zeroed
/// local out of any return-value copy, which would be free to drop the holes again.
void WriteStableMotion(Serialization::Writer& writer, const GcnV2::Plan::MotionPlan& motion) {
    GcnV2::Plan::MotionPlan plain;
    std::memset(&plain, 0, sizeof(plain));
    plain.camera_layout = motion.camera_layout;
    plain.camera_slot = motion.camera_slot;
    plain.camera_offset = motion.camera_offset;
    plain.projection_slot = motion.projection_slot;
    plain.projection_offset = motion.projection_offset;
    plain.has_bone_palette = motion.has_bone_palette;
    plain.bone_slot = motion.bone_slot;
    plain.bone_offset = motion.bone_offset;
    plain.bone_stride = motion.bone_stride;
    plain.has_instance_matrix = motion.has_instance_matrix;
    plain.instance_slot = motion.instance_slot;
    plain.instance_offset = motion.instance_offset;
    plain.instance_stride = motion.instance_stride;
    plain.instance_4x4 = motion.instance_4x4;
    plain.has_procedural_vertex_offset = motion.has_procedural_vertex_offset;
    writer.Write(plain); // a new MotionPlan member must be copied above too
}

} // namespace

u64 ShaderV2TranslatorHash() {
    return BB_V2_TRANSLATOR_HASH;
}

std::vector<u8> SerializeShaderV2Module(const Shader::Info& info, u32 sw_stage, u64 stage_state,
                                        const std::vector<u32>& spirv,
                                        const std::vector<ShaderV2::DescriptorBinding>& descriptors,
                                        const ShaderV2::FragmentInterface& interp,
                                        const GcnV2::Plan::MotionPlan& motion, bool table,
                                        bool uses_flat_ud,
                                        const GcnV2::Plan::UpscaleHints& upscale,
                                        bool table_draw_id,
                                        u32 elided_tcs_factors,
                                        bool wave32) {
    Serialization::Archive ar;
    Serialization::Writer writer{ar};
    writer.Write(ShaderV2ModuleVersion);
    writer.Write(u64(info.pgm_hash));
    writer.Write(sw_stage);
    writer.Write(stage_state);
    // The key the module was made under (translator source hash, code generation switches): a
    // reader with another translator or other switches must not take it under its own key.
    writer.Write(ShaderV2ModuleKey(ShaderV2::StageHash(info.pgm_hash, sw_stage, stage_state)));
    writer.Write(interp.inputs);
    writer.Write(interp.locations.data(), interp.locations.size() * sizeof(u32));
    writer.Write(u32(table));
    writer.Write(u32(uses_flat_ud));
    writer.Write(u32(table_draw_id) | (wave32 ? 2u : 0u));
    writer.Write(elided_tcs_factors);
    // The struct is written raw and AnalyzeMotionPlan builds its result on the stack: its padding
    // is indeterminate, so a module translated again without the game would differ from the live
    // one in bytes no reader reads (zero the padding, keep every member).
    WriteStableMotion(writer, motion);
    writer.Write(upscale);
    writer.Write(descriptors);
    writer.Write(spirv);
    return ar.TakeOff();
}

void SaveShaderV2Module(const Shader::Info& info, u32 sw_stage, u64 stage_state,
                        std::vector<u32>&& spirv,
                        const std::vector<ShaderV2::DescriptorBinding>& descriptors,
                        const ShaderV2::FragmentInterface& interp,
                        const GcnV2::Plan::MotionPlan& motion, bool table, bool uses_flat_ud,
                        const GcnV2::Plan::UpscaleHints& upscale, bool table_draw_id,
                        u32 elided_tcs_factors, bool wave32) {
    if (!BbCache::BlobStore::Instance().IsOpened()) {
        return;
    }
    const u64 key = ShaderV2ModuleKey(ShaderV2::StageHash(info.pgm_hash, sw_stage, stage_state));
    auto bytes =
        SerializeShaderV2Module(info, sw_stage, stage_state, spirv, descriptors, interp, motion,
                                table, uses_flat_ud, upscale, table_draw_id,
                                elided_tcs_factors, wave32);
    BbCache::BlobStore::Instance().Save(BbCache::BlobType::ShaderV2Module,
                                        fmt::format("{:#018x}", key), std::move(bytes));
}

bool ParseShaderV2Module(std::vector<u8>&& data, V2Module& module) {
    Serialization::Archive ar{std::move(data)};
    Serialization::Reader reader{ar};
    u32 version{};
    reader.Read(version);
    if (version != ShaderV2ModuleVersion) {
        return false; // another v2 build's: its key names a different module anyway
    }
    u64 pgm_hash{};
    u32 sw_stage{};
    u64 stage_state{};
    reader.Read(pgm_hash);
    reader.Read(sw_stage);
    reader.Read(stage_state);
    module.sw_stage = sw_stage;
    u64 made_key{};
    reader.Read(made_key);
    reader.Read(module.interp.inputs);
    reader.Read(module.interp.locations.data(), module.interp.locations.size() * sizeof(u32));
    u32 table = 0;
    reader.Read(table);
    module.table = table != 0;
    u32 uses_flat = 0;
    reader.Read(uses_flat);
    module.uses_flat_ud = uses_flat != 0;
    u32 table_draw_id = 0;
    reader.Read(table_draw_id);
    module.table_draw_id = (table_draw_id & 1u) != 0;
    module.wave32 = (table_draw_id & 2u) != 0;
    reader.Read(module.elided_tcs_factors);
    reader.Read(module.motion);
    reader.Read(module.upscale);
    reader.Read(module.descriptors);
    // The binder indexes its 17 per-kind tables with bindless_kind and the pipeline builds a
    // census bit from bindless_miss; a record of this version always carries both in range, a
    // damaged file need not.
    for (const ShaderV2::DescriptorBinding& descriptor : module.descriptors) {
        if (descriptor.bindless_kind >= Shader::AbiV2::BindlessImageKindCount ||
            u32(descriptor.bindless_miss) >= u32(ShaderV2::BindlessMiss::Count)) {
            return false;
        }
    }
    reader.Read(module.spirv);
    // SPIR-V starts with its magic number and a 5-word header; anything else is a damaged file.
    // The magic is derived from the contributor table: a hex-edited table rejects every cached
    // v2 module here, and every module emitted by the translator has a bad header as well.
    if (module.spirv.size() < 5 || module.spirv[0] != BbContributors::SpirvHeaderMagic()) {
        throw Serialization::CorruptData{"damaged v2 SPIR-V in the shader cache"};
    }
    module.key = ShaderV2ModuleKey(ShaderV2::StageHash(pgm_hash, sw_stage, stage_state));
    // Made by another translator or with other code generation switches: the version alone
    // let such a module in under today's key (a translator fix then ran the old code).
    return made_key == module.key;
}

} // namespace PipelineStore

u32 PipelineCache::LoadShaderV2Modules() {
    // BB_SHADER_V2=on: the modules the pipeline keys name, before the keys themselves (a key
    // with v2_stages is only loaded when its modules are there).
    u32 num_damaged = 0;
    u32 num_v2_modules = 0;
    BbCache::BlobStore::Instance().ForEachBlob(
        BbCache::BlobType::ShaderV2Module, [&](std::vector<u8>&& data) {
            try {
                PipelineStore::V2Module loaded{};
                if (!PipelineStore::ParseShaderV2Module(std::move(data), loaded)) {
                    return;
                }
                if (loaded.wave32 &&
                    (!ShaderV2::AutoWave32Enabled() ||
                     !ShaderV2::AutoWave32StageSupported(loaded.sw_stage) ||
                     profile.SubgroupSize(loaded.sw_stage) == 32)) {
                    return;
                }
                {
                    std::shared_lock lk{v2_mutex};
                    if (v2_modules.contains(loaded.key)) {
                        return; // two files of one module: the first one wins
                    }
                }
                auto [result, module] = instance.GetDevice().createShaderModule(
                    {.codeSize = loaded.spirv.size() * sizeof(u32), .pCode = loaded.spirv.data()});
                if (result != vk::Result::eSuccess) {
                    throw Serialization::CorruptData{"cached v2 SPIR-V rejected by the driver"};
                }
                SetObjectName(instance.GetDevice(), module,
                              fmt::format("v2_{:#018x}", loaded.key));
                std::unique_lock lk{v2_mutex};
                if (v2_modules.contains(loaded.key)) {
                    instance.GetDevice().destroyShaderModule(module);
                    return;
                }
                // By name, not position: the Ready fields sit between table_draw_id and
                // elided_tcs_factors, so a tenth positional value would land in `ready`.
                V2ProgramModule cached{module, std::move(loaded.descriptors), loaded.interp,
                                       loaded.motion, loaded.table, loaded.uses_flat_ud,
                                       loaded.upscale, loaded.table_draw_id};
                cached.elided_tcs_factors = loaded.elided_tcs_factors;
                cached.subgroup_size =
                    loaded.wave32 ? 32u : profile.SubgroupSize(loaded.sw_stage);
                cached.auto_wave32 = loaded.wave32;
                ShaderV2::NoteModuleSubgroupSize(loaded.key, cached.subgroup_size,
                                                 cached.auto_wave32);
                v2_modules.emplace(loaded.key, std::move(cached));
                v2_checked.insert(loaded.key);
                ++num_v2_modules;
            } catch (const std::exception& e) {
                if (num_damaged++ == 0) {
                    LOG_WARNING(Render, "Pipeline cache: damaged entry ({})", e.what());
                }
            }
        });
    if (num_v2_modules != 0) {
        std::printf("Pipeline cache: %u v2 shader modules preloaded\n", num_v2_modules);
    }
    return num_damaged;
}

} // namespace Vulkan
