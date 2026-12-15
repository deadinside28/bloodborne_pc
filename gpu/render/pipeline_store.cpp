// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: saving to and preloading from the pipeline cache on disk (pipeline_store.h).

#include <array>
#include "shim/bb_env.h"
#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "bbport_settings.h"
#include "common/hash.h"
#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "gcn/regs.h"
#include "render/bindless.h"
#include "render/blob_store.h"
#include "render/pipeline_cache.h"
#include "render/driver_pcache.h"
#include "render/gpl_state_cache.h"
#include "render/pipeline_gpl.h"
#include "render/pipeline_motion.h"
#include "render/pipeline_store.h"
#include "render/shader_v2.h"
#include "render/v2_stage_synth.h"
#include "render/v2_table.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/info.h"
#include "shader/specialization.h"
#include "shader/spirv_opt.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

bool CacheTrace() {
    static const bool on = bb_env_on("BB_CACHE_TRACE") != 0;
    return on;
}

/// BB_CACHE_TRACE: why two cached specializations that StageSpecialization::operator== calls equal
/// still came from different modules (a permutation saved at a second index, rejected by the
/// preload). Prints the fields the operator skips (buffers/images without a bound sharp).
void TraceSpecDiff(const Shader::StageSpecialization& cached, const Shader::StageSpecialization& loaded) {
    std::printf("Cache trace:   start %u/%u/%u vs %u/%u/%u rt-eq %d fetch %d/%d sizes "
                "vs %zu/%zu buf %zu/%zu img %zu/%zu fmask %zu/%zu smp %zu/%zu\n",
                cached.start.unified, cached.start.buffer, cached.start.user_data,
                loaded.start.unified, loaded.start.buffer, loaded.start.user_data,
                int(cached.runtime_info == loaded.runtime_info),
                int(cached.fetch_shader_data.has_value()),
                int(loaded.fetch_shader_data.has_value()), cached.vs_attribs.size(),
                loaded.vs_attribs.size(), cached.buffers.size(), loaded.buffers.size(),
                cached.images.size(), loaded.images.size(), cached.fmasks.size(),
                loaded.fmasks.size(), cached.samplers.size(), loaded.samplers.size());
    std::printf("Cache trace:   bits %s / %s\n", cached.bitset.to_string().c_str(),
                loaded.bitset.to_string().c_str());
    for (size_t i = 0; i < std::max(cached.buffers.size(), loaded.buffers.size()); ++i) {
        Shader::BufferSpecialization a{}, b{};
        if (i < cached.buffers.size()) a = cached.buffers[i];
        if (i < loaded.buffers.size()) b = loaded.buffers[i];
        if (!(a == b)) {
            std::printf("Cache trace:   buffer %zu: stride %u/%u fmt %u/%u swz %u/%u df %u/%u nf "
                        "%u/%u idx %u/%u el %u/%u paged %u/%u\n",
                        i, a.stride, b.stride, u32(a.is_formatted), u32(b.is_formatted),
                        u32(a.swizzle_enable), u32(b.swizzle_enable), a.data_format,
                        b.data_format, a.num_format, b.num_format, a.index_stride, b.index_stride,
                        a.element_size, b.element_size, u32(a.paged), u32(b.paged));
        }
    }
    for (size_t i = 0; i < std::max(cached.images.size(), loaded.images.size()); ++i) {
        Shader::ImageSpecialization a{}, b{};
        if (i < cached.images.size()) a = cached.images[i];
        if (i < loaded.images.size()) b = loaded.images[i];
        if (!(a == b)) {
            std::printf("Cache trace:   image %zu: type %u/%u int %u/%u storage %u/%u cube %u/%u "
                        "srgb %u/%u bindings %u/%u\n",
                        i, u32(a.type), u32(b.type), u32(a.is_integer), u32(b.is_integer),
                        u32(a.is_storage), u32(b.is_storage), u32(a.is_cube), u32(b.is_cube),
                        u32(a.is_srgb), u32(b.is_srgb), a.num_bindings, b.num_bindings);
        }
    }
    for (size_t i = 0; i < std::max(cached.samplers.size(), loaded.samplers.size()); ++i) {
        Shader::SamplerSpecialization a{}, b{};
        if (i < cached.samplers.size()) a = cached.samplers[i];
        if (i < loaded.samplers.size()) b = loaded.samplers[i];
        if (!(a == b)) {
            std::printf("Cache trace:   sampler %zu: unnormalized %u/%u degamma %u/%u\n", i,
                        u32(a.force_unnormalized), u32(b.force_unnormalized),
                        u32(a.force_degamma), u32(b.force_degamma));
        }
    }
}

/// The preload asks whether two *cached* specializations name the same module, and the metas come
/// from a directory walk in no fixed order. StageSpecialization::operator== skips a resource slot
/// the other side has no sharp for (as the per-draw Matches does), so a program dispatched once
/// with a buffer bound and once without had its second permutation taken for the first: whichever
/// meta loaded first won, the other was rejected as a conflict and the pipelines naming it were
/// stale. Every field must match here; an unbound slot's entry is zero by construction.
bool SameCachedSpec(const Shader::StageSpecialization& a, const Shader::StageSpecialization& b) {
    if (!(a == b)) {
        return false;
    }
    // operator== compared only the slots b's bitset marks; a != b is already false above.
    for (size_t i = 0; i < a.buffers.size(); ++i) {
        if (!(a.buffers[i] == b.buffers[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < a.images.size(); ++i) {
        if (!(a.images[i] == b.images[i])) {
            return false;
        }
    }
    return true;
}

BbCache::BlobStore& Store() {
    return BbCache::BlobStore::Instance();
}

std::string MetaName(u64 perm_hash) {
    return fmt::format("{:#018x}", perm_hash);
}

std::string BinaryName(u64 pgm_hash, size_t perm_idx) {
    return fmt::format("{:#018x}_{}", pgm_hash, perm_idx);
}

/// Pipeline entries: the version, graphics (0) or compute (1), the key, the support data.
template <typename Key, typename Support>
void SavePipeline(const Key& key, const Support& sdata, u32 is_compute, const std::string& name) {
    if (!Store().IsOpened()) {
        return;
    }
    Serialization::Archive ar{};
    Serialization::Writer writer{ar};
    writer.Write(PipelineStore::PipelineKeyVersion);
    writer.Write(is_compute);
    key.Serialize(ar);
    sdata.Serialize(ar);
    Store().Save(BbCache::BlobType::PipelineKey, name, ar.TakeOff());
}

/// A permutation's metadata. False when it is from another build, or a motion vertex shader:
/// those embed session-local buffer device addresses and are translated again.
bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    Shader::StageSpecialization& spec, size_t& perm_idx) {
    Serialization::Reader reader{ar};
    u32 meta_version{}, binary_version{};
    reader.Read(meta_version);
    if (meta_version != PipelineStore::ShaderMetaVersion) {
        if (CacheTrace()) {
            std::printf("Cache trace: meta version %u != %u\n", meta_version,
                        PipelineStore::ShaderMetaVersion);
        }
        return false;
    }
    reader.Read(binary_version);
    if (binary_version != PipelineStore::CurrentShaderBinaryVersion()) {
        if (CacheTrace()) {
            std::printf("Cache trace: binary version %#x != %#x\n", binary_version,
                        PipelineStore::CurrentShaderBinaryVersion());
        }
        return false;
    }
    u64 perm_hash{};
    reader.Read(perm_hash);
    reader.Read(perm_idx);
    u64 motion_params{}, motion_positions{};
    reader.Read(motion_params);
    reader.Read(motion_positions);
    spec.Deserialize(ar);
    info.Deserialize(ar);
    // A motion vertex shader embeds the object motion buffers' addresses: kept when this session
    // has them at the same addresses (vk_object_motion.cpp replays them).
    const bool motion = info.hw_stage == Shader::HwStage::Vertex &&
                        spec.runtime_info.hw.vs.motion_vectors;
    const bool usable = !motion || (motion_params == Shader::MotionVectors::params_address &&
                                    motion_positions == Shader::MotionVectors::positions_address &&
                                    motion_params != 0);
    if (!usable && CacheTrace()) {
        std::printf("Cache trace: meta %#llx (program %#llx stage %u idx %zu) is a motion shader "
                    "of addresses %#llx/%#llx, now %#llx/%#llx\n",
                    perm_hash, info.pgm_hash, u32(info.hw_stage), perm_idx, motion_params,
                    motion_positions, Shader::MotionVectors::params_address,
                    Shader::MotionVectors::positions_address);
    }
    return usable;
}

} // namespace

namespace PipelineStore {

u32 CurrentShaderBinaryVersion() {
    u32 version = ShaderBinaryVersion;
    if (Shader::SpirvOpt::Enabled()) {
        version |= ShaderBinaryVersionOpt & 0x80000000u;
    }
    if (Shader::AbiV2::Enabled()) {
        version |= ShaderBinaryVersionSpecConst & 0x40000000u;
    }
    if (bb_env_on("BB_GCN_NAN")) {
        version |= ShaderBinaryVersionGcnNanBit;
    }
    if (!ShaderV2::Enabled()) {
        version |= 0x10000000u;
    }
    return version;
}

bool MotionPossibleFromRegs(const Gcn::Regs& regs) noexcept {
    // Not for FSR 1 (spatial: no motion vectors).
    const auto& db = regs.depth_buffer;
    const bool color_disabled =
        regs.color_control.mode == Gcn::ColorControl::OperationMode::Disable;
    u32 num_bound = 0;
    for (u32 cb = 0; cb < Gcn::NUM_COLOR_BUFFERS; ++cb) {
        num_bound += !color_disabled && regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb);
    }
    return Shader::MotionVectors::positions_address != 0 && num_bound >= 5 &&
           !BbSettings::IsSpatial(BbSettings::Get().upscaler.load(std::memory_order_relaxed)) &&
           !regs.color_buffers[Shader::MotionVectors::Output] && db.DepthValid() &&
           db.NumSamples() == 1 && !regs.IsClipDisabled() &&
           regs.stage_enable.raw == Gcn::ShaderStageEnable::VgtStages::Vs;
}

bool MotionStagesConsistent(const u32 key_motion, const Shader::RuntimeInfo* fragment,
                            const Shader::RuntimeInfo* vertex) {
    // The union members are read only for the stage they belong to: a tessellation or geometry
    // vertex slot has another member in RuntimeInfo::hw.
    const bool fragment_motion = fragment && fragment->hw_stage == Shader::HwStage::Fragment &&
                                 fragment->hw.fs.motion_vectors;
    const bool vertex_motion =
        vertex && vertex->hw_stage == Shader::HwStage::Vertex &&
        vertex->sw_stage == Shader::SwStage::Vertex && vertex->hw.vs.motion_vectors;
    // The vertex stage and the key agree, and a fragment stage (when the draw has one: a
    // depth-only or clip-discard pipeline has none) agrees with them. A fragment stage with the
    // motion inputs needs the vertex stage's outputs at 30/31.
    return vertex_motion == (key_motion != 0) && (!fragment || fragment_motion == vertex_motion);
}

void ClearMotionGapFormats(const u32 mrt_mask, const bool motion,
                           const std::span<Shader::PsColorBuffer> color_buffers) {
    if (!motion) {
        return;
    }
    constexpr u32 motion_attachment = Shader::MotionVectors::Output;
    // Every target below the motion attachment that the fragment stage does not export is left
    // null in the render pass. The register-bound ones the key builder already clears; a key
    // from an older cache may still carry formats in a gap (08912).
    for (u32 cb = 0; cb < motion_attachment && cb < color_buffers.size(); ++cb) {
        if ((mrt_mask & (1u << cb)) == 0) {
            color_buffers[cb] = {};
        }
    }
}

void FillMotionTarget(GraphicsPipelineKey& key) {
    constexpr u32 mv = Shader::MotionVectors::Output;
    key.motion_vectors = 1;
    key.mrt_mask |= 1u << mv;
    key.num_color_attachments = mv + 1;
    // The targets between the ones the fragment stage writes and the motion attachment are
    // bound in the registers but not exported: their formats were filled before and would make
    // the pipeline declare a format for an attachment the draw leaves null
    // (VUID-vkCmdDrawIndexed-dynamicRenderingUnusedAttachments-08912).
    ClearMotionGapFormats(key.mrt_mask, true, key.color_buffers);
    auto& color_buffer = key.color_buffers[mv];
    // R32G32_UINT: the vector as two halves, the depth with the "written" flag in its sign
    // (8 bytes a pixel of the G-buffer instead of 16: EmitFragmentMotion).
    color_buffer.data_format = Gcn::DataFormat::Format32_32;
    color_buffer.num_format = Gcn::NumberFormat::Uint;
    color_buffer.swizzle = Gcn::IdentityMapping;
    key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG;
    key.color_samples[mv] = 1;
}

void SaveCompute(const ComputePipelineKey& key, const ComputePipeline::SerializationSupport& sdata) {
    SavePipeline(key, sdata, 1, fmt::format("c_{:#018x}", key.value));
}

void SaveGraphics(const GraphicsPipelineKey& key, u64 hash,
                  const GraphicsPipeline::SerializationSupport& sdata) {
    // An injected pipeline carries the mod's params and the second push range: its module is
    // cached by its own key, but the pipeline is rebuilt (with the file's current params).
    if ((key.v2_stages & (Shader::AbiV2::ModPushStageBit | Shader::AbiV2::ReadyStageBit)) != 0) {
        return;
    }
    SavePipeline(key, sdata, 0, fmt::format("g_{:#018x}", hash));
}

void SaveShaderMeta(const Shader::Info& info, const Shader::StageSpecialization& spec,
                    u64 perm_hash, size_t perm_idx) {
    if (!Store().IsOpened()) {
        return;
    }
    Serialization::Archive ar;
    Serialization::Writer writer{ar};
    writer.Write(ShaderMetaVersion);
    writer.Write(CurrentShaderBinaryVersion());
    writer.Write(perm_hash);
    writer.Write(perm_idx);
    writer.Write(Shader::MotionVectors::params_address);
    writer.Write(Shader::MotionVectors::positions_address);
    spec.Serialize(ar);
    info.Serialize(ar);
    Store().Save(BbCache::BlobType::ShaderMeta, MetaName(perm_hash), ar.TakeOff());
}

void SaveShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Store().IsOpened()) {
        return;
    }
    Store().Save(BbCache::BlobType::ShaderBinary, BinaryName(pgm_hash, perm_idx), std::move(spv));
}

void SaveShaderInput(std::vector<u8>&& input, u64 pgm_hash, size_t perm_idx) {
    if (!Store().IsOpened()) {
        return;
    }
    Store().Save(BbCache::BlobType::ShaderInput, BinaryName(pgm_hash, perm_idx), std::move(input));
}

} // namespace PipelineStore

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer{ar}.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader{ar}.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive&) const {}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive&) {
    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer{ar}.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader{ar}.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer writer{ar};
    writer.Write(&vertex_attributes, sizeof(vertex_attributes));
    writer.Write(&vertex_bindings, sizeof(vertex_bindings));
    writer.Write(&divisors, sizeof(divisors));
    writer.Write(multisampling);
    writer.Write(tcs);
    writer.Write(tes);
    writer.Write(fragment);
    writer.Write(v2_backing.data(), sizeof(v2_backing));
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader reader{ar};
    reader.Read(&vertex_attributes, sizeof(vertex_attributes));
    reader.Read(&vertex_bindings, sizeof(vertex_bindings));
    reader.Read(&divisors, sizeof(divisors));
    reader.Read(multisampling);
    reader.Read(tcs);
    reader.Read(tes);
    // The clip distance discard shader is stored since 2026-10-13; older entries end before it
    // (their pipelines are recreated without it, as they were before).
    if (!ar.IsEoS()) {
        reader.Read(fragment);
    }
    // Version 8: the old permutation behind each v2 stage (PipelineKeyVersion 8).
    if (!ar.IsEoS()) {
        reader.Read(v2_backing.data(), sizeof(v2_backing));
    }
    return true;
}

/// Loads one stage of a cached pipeline key: its meta (Info and specialization) and, unless
/// `binary` is false, the v2 backing's old SPIR-V module. A v2 stage's backing meta only restores
/// the Program::info and draw state the rasterizer reads; its module comes from the v2 cache and
/// the legacy `<perm_hash>.spv` no longer exists (a 14C cache), so requiring it would refuse
/// every preloaded v2 pipeline.
bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage,
                                      const Shader::StageSpecialization** spec_out, bool binary) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, spec, perm_idx)) {
        if (CacheTrace()) {
            std::printf("Cache trace: stage %zu meta failed to load\n", stage);
        }
        return false;
    }
    if (spec.fetch_shader_data) {
        sel.fetch_shader = spec.fetch_shader_data; // the vertex stage's (as when selected)
    }

    // A module the driver rejects is a damaged entry (the cache is rebuilt), not a fatal error.
    const auto compile = [&] {
        std::vector<u32> spv{};
        Store().Load(BbCache::BlobType::ShaderBinary, BinaryName(program->info.pgm_hash, perm_idx),
                     spv);
        // SPIR-V starts with its magic number and a 5-word header; anything else is a damaged
        // file (a crash or power loss while it was written) the driver must not see.
        if (spv.size() < 5 || spv[0] != 0x07230203u) {
            if (!spv.empty()) {
                throw Serialization::CorruptData{"damaged SPIR-V in the shader cache"};
            }
            return vk::ShaderModule{};
        }
        auto [result, created] = instance.GetDevice().createShaderModule(
            {.codeSize = spv.size() * sizeof(u32), .pCode = spv.data()});
        if (result != vk::Result::eSuccess) {
            throw Serialization::CorruptData{"cached SPIR-V rejected by the driver"};
        }
        return created;
    };

    vk::ShaderModule module{};
    auto it_pgm = program_cache.find(program->info.pgm_hash);
    if (it_pgm == program_cache.end()) {
        if (binary) {
            module = compile();
            if (!module) {
                return false;
            }
        }
        const u64 pgm_hash = program->info.pgm_hash;
        it_pgm = program_cache.emplace(pgm_hash, std::move(program)).first;
    } else {
        auto& modules = it_pgm.value()->modules;
        const auto it = std::ranges::find_if(
            modules, [&](const Program::Module& module) { return SameCachedSpec(module.spec, spec); });
        if (it == modules.end()) {
            if (binary) {
                module = compile();
                if (!module) {
                    return false;
                }
            }
        } else {
            // A permutation is valid only at its original index (its hash includes it): another
            // index means entries of more than one cache generation, so the pipeline is left to
            // compile at run time. BB_SPEC_CONST makes this normal: permutations that differed
            // only in color-export state now share one module, and the cache keeps their indices
            // (their pipeline keys point at them).
            const size_t idx = std::distance(modules.begin(), it);
            if (perm_idx != idx && !Shader::AbiV2::Enabled()) {
                static u32 reported = 0; // old caches hold many: the first few tell the story
                if (reported++ < 3) LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                if (CacheTrace()) {
                    std::printf("Cache trace: conflict %#llx stage %s perm %zu (meta idx) vs "
                                "loaded %zu: modules from different indices compare equal\n",
                                (unsigned long long)program->info.pgm_hash,
                                fmt::format("{}", program->info.hw_stage).c_str(), perm_idx, idx);
                    TraceSpecDiff(modules[idx].spec, spec);
                }
                return false;
            }
            if (binary) {
                module = it->module;
            }
        }
    }
    spec.info = &it_pgm.value()->info; // not the loaded program's temporary Info
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);
    if (spec_out) {
        // The specialization this key's stage resolves to; equal specializations share a module,
        // so the stored one describes the module whichever index it was first loaded at.
        *spec_out = &it_pgm.value()->modules[perm_idx].spec;
    }
    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;
    return true;
}

std::optional<size_t> PipelineCache::AdoptImportedPermutation(std::vector<u8>&& meta,
                                                              std::vector<u32>&& spv,
                                                              std::vector<u8>&& input, bool metadata_only) {
    Shader::Info info{};
    Shader::StageSpecialization spec{};
    spec.info = &info;
    size_t import_idx{};
    try {
        Serialization::Archive ar{std::move(meta)};
        if (!LoadShaderMeta(ar, info, spec, import_idx)) {
            return std::nullopt;
        }
    } catch (const std::exception&) {
        return std::nullopt;
    }
    const auto it = program_cache.find(info.pgm_hash);
    if (it == program_cache.end()) {
        return std::nullopt;
    }
    Program& program = *it.value();
    auto& modules = program.modules;
    if (const auto found = std::ranges::find(modules, spec, &Program::Module::spec);
        found != modules.end()) {
        return size_t(std::distance(modules.begin(), found));
    }
    vk::ShaderModule module{};
    if (!metadata_only) {
        if (spv.size() < 5 || spv[0] != 0x07230203u) return std::nullopt;
        auto [result, made] = instance.GetDevice().createShaderModule(
            {.codeSize = spv.size() * sizeof(u32), .pCode = spv.data()});
        if (result != vk::Result::eSuccess) return std::nullopt;
        module = made;
    }
    // As the game numbers a new permutation (GetProgram): the next index, saved under it.
    const size_t idx = modules.size();
    PipelineStore::SaveShaderMeta(info, spec, HashCombine(info.pgm_hash, idx), idx);
    if (!metadata_only) PipelineStore::SaveShaderBinary(std::move(spv), info.pgm_hash, idx);
    if (!input.empty()) {
        PipelineStore::SaveShaderInput(std::move(input), info.pgm_hash, idx);
    }
    spec.info = &program.info;
    program.InsertPermut(module, std::move(spec), idx);
    return idx;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    compute_key.Deserialize(ar);
    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta;
    Store().Load(BbCache::BlobType::ShaderMeta, MetaName(compute_key.value), meta);
    if (meta.empty()) {
        if (CacheTrace()) {
            std::printf("Cache trace: compute key %#llx stale: meta %s missing\n",
                        compute_key.value, MetaName(compute_key.value).c_str());
        }
        return false;
    }
    Serialization::Archive meta_ar{std::move(meta)};
    if (!LoadPipelineStage(meta_ar, 0)) {
        if (CacheTrace()) {
            std::printf("Cache trace: compute key %#llx stale: meta %s unloadable\n",
                        compute_key.value, MetaName(compute_key.value).c_str());
        }
        return false;
    }
    // Built before it is inserted: a pipeline the driver rejects throws
    // (Serialization::CorruptData) and leaves no empty entry behind.
    auto pipeline =
        std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile, *pipeline_cache,
                                          compute_key, *sel.infos[0], sel.modules[0], sdata, true);
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);
    it.value() = std::move(pipeline);
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar, std::vector<PreloadJob>& jobs) {
    // An entry left half loaded must not lend its stages to this one.
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.v2_descriptors.fill(nullptr);
    sel.v2_motion.fill(nullptr);
    sel.v2_upscale.fill({});
    sel.v2_table_draw_id = false;
    sel.v2_elided_tcs_factors = 0;
    sel.fetch_shader.reset();
    sel.graphics_key.Deserialize(ar);
    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);
    // A v2 pipeline is only usable when this run has the translator on and the modules loaded;
    // a run without it leaves the entry to the runs that have them (the cache holds both).
    if (sel.graphics_key.v2_stages != 0 && !ShaderV2::Enabled()) {
        return false;
    }
    // An injection pipeline is never saved (its params come from the mod's file at run time).
    if ((sel.graphics_key.v2_stages & Shader::AbiV2::ModPushStageBit) != 0) {
        return false;
    }
    // A table pipeline reads its V#s from set 2, which only exists when this run initialized the
    // table (BB_V2_TABLE and buffer device address). The layout would use an empty layout handle
    // at index 2, and RADV 26.2.5 crashed creating such a pipeline (GraphicsPipeline::Build,
    // address 0xb0). The cache holds both modes: leave the entry to the runs that have the table.
    if ((sel.graphics_key.v2_stages & Shader::AbiV2::TableStageBit) != 0 &&
        !V2Table::Available()) {
        return false;
    }
    // The recipe pack (and caches of earlier builds) holds motion keys with formats for the
    // targets between the exported ones and the motion attachment. The renderer leaves those
    // targets null and the key built at run time no longer carries their formats; clearing them
    // here too makes the preloaded pipeline match the draw's key (and removes the format the
    // draw's null attachment would disagree with: dynamicRenderingUnusedAttachments-08912).
    PipelineStore::ClearMotionGapFormats(sel.graphics_key.mrt_mask,
                                         sel.graphics_key.motion_vectors != 0,
                                         sel.graphics_key.color_buffers);

    std::array<std::optional<Shader::RuntimeInfo>, MaxShaderStages> runtime_infos{};
    for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
        const u64 hash = sel.graphics_key.stage_hashes[stage];
        if (!hash) {
            continue;
        }
        if ((sel.graphics_key.v2_stages & (1u << stage)) != 0) {
            // The key names the v2 module; the stage's old permutation (v2_backing) is loaded
            // for the Program::info the rasterizer refreshes and reads every draw (fetch shader
            // attributes, special buffers) and for the motion check above. The old module
            // loaded with it stays the fallback for draws the pair gate refuses.
            const u64 backing = sdata.v2_backing[stage];
            if (!backing) {
                return false;
            }
            std::vector<u8> meta;
            Store().Load(BbCache::BlobType::ShaderMeta, MetaName(backing), meta);
            if (meta.empty()) {
                return false;
            }
            Serialization::Archive meta_ar{std::move(meta)};
            const Shader::StageSpecialization* spec = nullptr;
            if (!LoadPipelineStage(meta_ar, stage, &spec, false)) {
                return false;
            }
            if (spec) {
                runtime_infos[stage] = spec->runtime_info;
            }
            const V2ProgramModule* v2 = FindV2ModuleByKey(hash);
            if (v2 == nullptr) {
                return false; // its module is not in the cache: translated when drawn
            }
            const bool stage_wave32_allowed =
                profile.SubgroupSize(stage) == 32 ||
                (ShaderV2::AutoWave32Enabled() && ShaderV2::AutoWave32StageSupported(stage));
            if ((v2->subgroup_size == 32 && !stage_wave32_allowed) ||
                (v2->auto_wave32 &&
                 (!ShaderV2::AutoWave32Enabled() || !ShaderV2::AutoWave32StageSupported(stage) ||
                  profile.SubgroupSize(stage) == 32))) {
                return false;
            }
            // A pipeline whose module reads the set-1 arrays is only usable in a run that has
            // them: creating its layout with a null set-1 handle (Bindless::Layout() is empty
            // without BB_V2_BINDLESS) would be invalid. The entry stays for the runs that do.
            if (!Bindless::Available() &&
                std::ranges::any_of(v2->descriptors, [](const ShaderV2::DescriptorBinding& d) {
                    return d.bindless;
                })) {
                return false;
            }
            sel.modules[stage] = v2->module;
            sel.v2_descriptors[stage] = &v2->descriptors;
            sel.v2_motion[stage] = &v2->motion;
            sel.v2_upscale[stage] = v2->upscale;
            // The module (its key covers the mode) says how a table pipeline addresses its row.
            if (v2->table_draw_id) {
                sel.v2_table_draw_id = true;
            }
            if (stage == u32(Shader::SwStage::TessellationControl)) {
                sel.v2_elided_tcs_factors = v2->elided_tcs_factors;
            }
            continue;
        }
        std::vector<u8> meta;
        Store().Load(BbCache::BlobType::ShaderMeta, MetaName(hash), meta);
        if (meta.empty()) {
            if (CacheTrace()) {
                std::printf("Cache trace: graphics key %#llx stale: stage %u meta %s missing\n",
                            std::hash<GraphicsPipelineKey>{}(sel.graphics_key), stage,
                            MetaName(hash).c_str());
            }
            return false;
        }
        Serialization::Archive meta_ar{std::move(meta)};
        const Shader::StageSpecialization* spec = nullptr;
        if (!LoadPipelineStage(meta_ar, stage, &spec)) {
            if (CacheTrace()) {
                std::printf("Cache trace: graphics key %#llx stale: stage %u meta %s unloadable\n",
                            std::hash<GraphicsPipelineKey>{}(sel.graphics_key), stage,
                            MetaName(hash).c_str());
            }
            return false;
        }
        if (spec) {
            // Copied: a later stage of this key could insert a permutation into the same
            // Program and move its module storage.
            runtime_infos[stage] = spec->runtime_info;
        }
    }
    // The recipe pack shipped with the port holds keys exported before the vertex stage's motion
    // outputs were part of its module key: a fragment stage with motion inputs and a vertex stage
    // without the outputs at 30/31 (VUID-RuntimeSpirv-OpEntryPoint-08743). The pair is rebuilt
    // at run time, when both stages are selected with the same motion flag, instead.
    constexpr u32 fragment_slot = u32(Shader::SwStage::Fragment);
    constexpr u32 vertex_slot = u32(Shader::SwStage::Vertex);
    const auto* fragment_info =
        runtime_infos[fragment_slot] ? &*runtime_infos[fragment_slot] : nullptr;
    const auto* vertex_info =
        runtime_infos[vertex_slot] ? &*runtime_infos[vertex_slot] : nullptr;
    if (!PipelineStore::MotionStagesConsistent(sel.graphics_key.motion_vectors, fragment_info,
                                               vertex_info)) {
        static std::atomic<u32> reported{0};
        if (reported++ < 4) {
            LOG_WARNING(Render_Vulkan,
                        "Cached pipeline {:#x}: its stages' motion state differs from the key "
                        "({}): skipped, it is compiled when drawn",
                        std::hash<GraphicsPipelineKey>{}(sel.graphics_key),
                        sel.graphics_key.motion_vectors);
        }
        return false;
    }
    // Created later, on several threads: the driver compiles them (seconds with a cold driver
    // cache, the first start after a driver or SPIR-V change).
    jobs.emplace_back(sel.graphics_key,
                      [this, key = sel.graphics_key, infos = sel.infos,
                       runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                       modules = sel.modules, v2_descriptors = sel.v2_descriptors,
                       v2_motion = sel.v2_motion, v2_upscale = sel.v2_upscale,
                       sdata = std::move(sdata),
                       table_draw_id = sel.v2_table_draw_id,
                       elided_tcs_factors = sel.v2_elided_tcs_factors]() mutable {
                          return std::make_unique<GraphicsPipeline>(
                              instance, scheduler, desc_heap, profile, key, *pipeline_cache,
                              infos, runtime_infos, fetch, modules, sdata, true, nullptr,
                              nullptr, v2_descriptors, v2_motion, false,
                              std::array<float, 16>{}, v2_upscale, table_draw_id,
                              elided_tcs_factors);
                      });
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.v2_descriptors.fill(nullptr);
    sel.v2_motion.fill(nullptr);
    sel.fetch_shader.reset();
    return true;
}

namespace {
/// The cache's header: a tag and the versions; the device profile follows. A function, not a
/// constant: --shader-stats switches BB_GCN_NAN to the cache's rules after startup, and the header
/// it checks and writes must carry that flag's version, not the process's first one.
std::array<u32, 4> CacheVersions() {
    return {0x42425043u, PipelineStore::CurrentShaderBinaryVersion(),
            PipelineStore::ShaderMetaVersion, PipelineStore::PipelineKeyVersion};
}
constexpr size_t HeaderSize = 4 * sizeof(u32);
} // namespace

void PipelineCache::SaveProfile() {
    const auto versions = CacheVersions();
    std::vector<u8> data(HeaderSize + sizeof(profile));
    std::memcpy(data.data(), versions.data(), HeaderSize);
    std::memcpy(data.data() + HeaderSize, &profile, sizeof(profile));
    Store().Save(BbCache::BlobType::ShaderProfile, "profile", std::move(data));
}

void PipelineCache::DropPreloaded() {
    // Modules of a damaged entry may sit in programs that later lookups would reuse: nothing
    // preloaded is kept.
    // Invariant: only before the first draw. The Ready read ring (V2ReadyReads) keeps raw
    // Pipeline* of queued draws without a reference, and this frees them; every call today is
    // the startup preload's damaged-cache rebuild (Ready pipelines compile synchronously, no
    // swap in FinishPipeline), so a queue cannot exist yet. Do not call it once draws run.
    {
        // The catalog maps name pipelines of `graphics_pipelines`; drop them before the map that
        // owns those objects.
        const std::lock_guard lock{catalog_twins_mutex};
        catalog_twins.clear();
        catalog_twin_attempts.clear();
    }
    {
        std::unique_lock lk{graphics_mutex};
        graphics_pipelines.clear();
    }
    compute_pipelines.clear();
    ForgetRemembered();
    {
        std::unique_lock lk{v2_mutex};
        for (auto& [_, module] : v2_modules) {
            instance.GetDevice().destroyShaderModule(module.module);
        }
        v2_modules.clear();
        v2_checked.clear();
    }
    std::unordered_set<VkShaderModule> modules;
    for (const auto& [_, program] : program_cache) {
        if (!program) {
            continue;
        }
        for (const auto& permutation : program->modules) {
            if (permutation.module) {
                modules.insert(VkShaderModule(permutation.module));
            }
        }
    }
    for (const VkShaderModule module : modules) {
        instance.GetDevice().destroyShaderModule(vk::ShaderModule{module});
    }
    program_cache.clear();
}

void PipelineCache::WarmUp() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    const auto warm_start = std::chrono::steady_clock::now();
    Store().Open();
    const auto rebuild = [&] {
        Store().Clear();
        Store().FinishPreload();
        SaveProfile();
    };

    // Metadata and SPIR-V share permutation indices: blobs of another build next to this one's
    // could pair a valid metadata entry with another binary. The whole cache is rebuilt when the
    // versions or the device profile differ (or are missing: unknown compatibility). Before,
    // such a cache was only ignored and every later session compiled every shader again.
    std::vector<u8> header{};
    Store().Load(BbCache::BlobType::ShaderProfile, "profile", header);
    if (header.empty()) {
        rebuild();
        return;
    }
    const auto versions = CacheVersions();
    bool compatible = header.size() == HeaderSize + sizeof(Shader::Profile) &&
                      std::memcmp(header.data(), versions.data(), HeaderSize) == 0;
    if (compatible) {
        Shader::Profile cached{};
        std::memcpy(&cached, header.data() + HeaderSize, sizeof(cached));
        compatible = cached == profile;
    }
    if (!compatible) {
        LOG_WARNING(Render,
                    "Pipeline cache isn't compatible with current compiler/system: rebuilding it");
        rebuild();
        return;
    }

    u32 num_pipelines = 0, num_total = 0, num_damaged = 0;
    // BB_SHADER_V2=on: the modules the pipeline keys name, before the keys themselves (a key
    // with v2_stages is only loaded when its modules are there).
    if (ShaderV2::Enabled()) {
        num_damaged += LoadShaderV2Modules();
    }
    std::vector<PreloadJob> jobs;
    Store().ForEachBlob(BbCache::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
        ++num_total;
        // A damaged entry (cut short by a crash or a power loss, or rejected by the driver) used
        // to stop the game at every start until the cache was deleted by hand (issues #28, #38,
        // #39): it is counted and the cache rebuilt below.
        try {
            Serialization::Archive ar{std::move(data)};
            Serialization::Reader reader{ar};
            u32 version{}, is_compute{};
            reader.Read(version);
            if (version != PipelineStore::PipelineKeyVersion) {
                return;
            }
            reader.Read(is_compute);
            if (is_compute ? LoadComputePipeline(ar) : LoadGraphicsPipeline(ar, jobs)) {
                ++num_pipelines;
            }
        } catch (const std::exception& e) {
            if (num_damaged++ == 0) {
                LOG_WARNING(Render, "Pipeline cache: damaged entry ({})", e.what());
            }
            sel.infos.fill(nullptr);
            sel.modules.fill(nullptr);
            sel.fetch_shader.reset();
        }
    });

    // Every other cached permutation too: one in no pipeline (an object motion draw selects its
    // stages without motion first, then with it) was translated again at every start, and at
    // another index each time.
    u32 num_stages = 0;
    if (!num_damaged) {
        Store().ForEachBlob(BbCache::BlobType::ShaderMeta, [&](std::vector<u8>&& data) {
            try {
                Serialization::Archive ar{std::move(data)};
                num_stages += LoadPipelineStage(ar, 0) ? 1 : 0;
            } catch (const std::exception& e) {
                if (num_damaged++ == 0) {
                    LOG_WARNING(Render, "Pipeline cache: damaged entry ({})", e.what());
                }
            }
            sel.infos.fill(nullptr);
            sel.modules.fill(nullptr);
            sel.fetch_shader.reset();
        });
    }

    // The graphics pipelines: in the background (QueuePreloaded), or here on several threads (each
    // job only reads the programs above).
    static const bool background = !bb_env_off("BB_PRELOAD_BACKGROUND");
    if (!num_damaged && !jobs.empty() && background) {
        QueuePreloaded(jobs);
    } else if (!num_damaged && !jobs.empty()) {
        std::vector<std::unique_ptr<GraphicsPipeline>> made(jobs.size());
        std::atomic<size_t> next{0};
        std::atomic<u32> failed{0};
        const u32 threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        const auto work = [&] {
            for (size_t i; (i = next.fetch_add(1)) < jobs.size();) {
                try {
                    made[i] = jobs[i].second();
                } catch (const std::exception&) {
                    failed.fetch_add(1);
                }
            }
        };
        std::vector<std::thread> pool;
        for (u32 t = 1; t < threads; ++t) {
            pool.emplace_back(work);
        }
        work();
        for (auto& thread : pool) {
            thread.join();
        }
        num_damaged += failed.load();
        for (size_t i = 0; i < jobs.size(); ++i) {
            if (made[i]) {
                std::unique_lock lk{graphics_mutex};
                graphics_pipelines.try_emplace(jobs[i].first).first.value() = std::move(made[i]);
            }
        }
    }

    if (num_damaged) {
        LOG_WARNING(Render, "Pipeline cache: {} damaged entries, rebuilding it", num_damaged);
        DropPreloaded();
        rebuild();
        return;
    }
    std::printf("Pipeline cache: %u pipelines, %u shader permutations preloaded in %.0f ms%s\n",
                num_pipelines, num_stages,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warm_start).count(),
                preload_total ? " (graphics pipelines created in the background)" : "");
    if (num_total > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total - num_pipelines);
    }
    Store().FinishPreload();
}

void PipelineCache::Sync() {
    StopGplBackgroundTasks();
    if (GplManager::IsEnabledByEnv()) {
        const auto ready_info = ShaderV2::MakeCanonicalReadyInfo(profile);
        ShaderV2::GplStateCache::Global().SaveIfDirty(
            ShaderV2::GplStateCache::DefaultPath(),
            ShaderV2::MakeDefaultGplStateCacheKey(ready_info, &profile, gpl_scan_fingerprint));
    }
    if (driver_pcache) {
        driver_pcache->SaveNow();
    }
    Store().Close();
}

} // namespace Vulkan
