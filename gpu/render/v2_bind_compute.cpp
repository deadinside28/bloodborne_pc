// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, compute slice. The gate and the module cache live here; the dispatch
// binder and the host comparison are Rasterizer members (rasterizer.h) so they can use the same
// buffer/texture caches and the same hazard tracking as the old compute path.
//
// Why a separate file: the draw slices (buffers, tables, image modifiers, render targets) change
// raster_bind.cpp and shader_v2.cpp in parallel; compute only needs one call site in each.

#include "render/v2_bind_compute.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "buffers/buffer.h"
#include "buffers/buffer_cache.h"
#include "common/alignment.h"
#include "common/hash.h"
#include "games/game_profile.h"
#include "gcn/formats.h"
#include "gcn/regs_shader.h"
#include "gcn/sharps.h"
#include "render/pipeline_cache.h"
#include "render/raster_internal.h"
#include "render/shader_v2.h"
#include "render/v2_bind_tables.h"
#include "render/v2_float_modes.h"
#include "render/v2_vsharp_bind.h"
#include "render/v2_vsharp_inplace.h"
#include "shader/abi_v2/bindings.h"
#include "shader/info.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/validate.h"
#include "shader/resource.h"
#include "shim/bb_env.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {
namespace {

constexpr u64 ComputeSalt = 0x43324D5055544531ull; ///< a v2 compute key never equals an old one

struct Stats {
    std::atomic<u64> seen{0};  ///< dispatches seen while the gate is on
    std::atomic<u64> bound{0}; ///< dispatches whose pipeline is a v2 compute one
    std::atomic<u32> rate_calls{0};
    std::chrono::steady_clock::time_point rate_time = std::chrono::steady_clock::now();
    std::mutex mutex;
    std::map<std::string, u64> reasons; ///< refused programs by reason, once each
};

Stats& State() {
    static Stats stats;
    return stats;
}

void PrintProgramsLocked(); // after the module cache: its per-program dispatch counts

void PrintSummaryLocked() {
    Stats& s = State();
    const u64 seen = s.seen.load(std::memory_order_relaxed);
    const u64 bound = s.bound.load(std::memory_order_relaxed);
    if (seen == 0) {
        return;
    }
    std::printf("V2 compute: %llu of %llu dispatches bound (%.1f%%)\n",
                static_cast<unsigned long long>(bound),
                static_cast<unsigned long long>(seen),
                seen != 0 ? 100.0 * double(bound) / double(seen) : 0.0);
    // Which programs the dispatches are: the hottest ones are what a correctness check can start
    // with, and a refused program's dispatches show how much of the frame the refusal costs. Also
    // the refusal classes, which are updated under the module cache's lock (not State's).
    PrintProgramsLocked();
    std::fflush(stdout);
}

void PrintAtExit() {
    std::scoped_lock lock{State().mutex};
    PrintSummaryLocked();
}

void NoteReasonLocked(std::string reason) {
    ++State().reasons[std::move(reason)];
}

struct ModuleEntry {
    bool ok = false;
    std::string reason;
    std::string detail; ///< the translator's own message, for the next slice's log
    vk::ShaderModule module;
    std::vector<ShaderV2::DescriptorBinding> descriptors;
    u64 state = 0;
    u64 pgm = 0;        ///< the program, to sum its states in the exit summary
    u64 dispatches = 0; ///< dispatches this entry was selected for (its state)
};

std::mutex& CacheMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<u64, ModuleEntry>& Cache() {
    static std::unordered_map<u64, ModuleEntry> cache;
    // The exit summary reads the cache and its lock: register it after both are constructed, so
    // it runs before their destructors. Registered here rather than at the first refusal, which
    // happens before the cache exists (an earlier handler would run after the destruction).
    static const bool summary = [] {
        std::atexit(PrintAtExit);
        return true;
    }();
    (void)summary;
    return cache;
}

void PrintProgramsLocked() {
    std::map<u64, u64> bound_by_program;
    std::map<std::string, u64> refused_dispatches;
    std::map<std::string, u64> refused_programs;
    std::map<std::pair<u64, std::string>, u64> refused_by_program;
    {
        std::scoped_lock cache_lock{CacheMutex()};
        refused_programs = State().reasons; // its writers hold this lock, not State's
        for (const auto& [key, entry] : Cache()) {
            if (entry.dispatches == 0) {
                continue;
            }
            if (entry.ok) {
                bound_by_program[entry.pgm] += entry.dispatches;
            } else {
                refused_dispatches[entry.reason] += entry.dispatches;
                refused_by_program[{entry.pgm, entry.reason}] += entry.dispatches;
            }
        }
    }
    if (!refused_programs.empty()) {
        std::printf("V2 compute refusals:");
        for (const auto& [reason, count] : refused_programs) {
            std::printf(" %s %llu;", reason.c_str(), static_cast<unsigned long long>(count));
        }
        std::printf("\n");
    }
    if (!refused_dispatches.empty()) {
        std::printf("V2 compute refusals (dispatches):");
        for (const auto& [reason, count] : refused_dispatches) {
            std::printf(" %s %llu;", reason.c_str(), static_cast<unsigned long long>(count));
        }
        std::printf("\n");
    }
    if (!bound_by_program.empty()) {
        std::vector<std::pair<u64, u64>> top{bound_by_program.begin(), bound_by_program.end()};
        std::ranges::sort(top, std::greater{}, &std::pair<u64, u64>::second);
        std::printf("V2 compute top programs:");
        for (size_t i = 0; i < std::min<size_t>(8, top.size()); ++i) {
            std::printf(" %016llx %llu;", static_cast<unsigned long long>(top[i].first),
                        static_cast<unsigned long long>(top[i].second));
        }
        std::printf("\n");
    }
    if (!refused_by_program.empty()) {
        // Which program carries each refusal class: the count above says how many dispatches
        // stay on the old path, this line says what to translate or bind next.
        std::vector<std::pair<std::pair<u64, std::string>, u64>> top{refused_by_program.begin(),
                                                                     refused_by_program.end()};
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::printf("V2 compute top refused programs:");
        for (size_t i = 0; i < std::min<size_t>(8, top.size()); ++i) {
            std::printf(" %016llx %s %llu;",
                        static_cast<unsigned long long>(top[i].first.first),
                        top[i].first.second.c_str(),
                        static_cast<unsigned long long>(top[i].second));
        }
        std::printf("\n");
    }
}

u32 FlatIndex(const GcnV2::Plan::DwordSource& source) {
    return source.root + source.offset / 4;
}

/// Where one Plan descriptor's dwords come from, as the v2 binder reads them: flat user-data
/// indices, immediate bits, or a guest table pointer plus byte offset.
void SetDescriptorSources(const GcnV2::Plan::Resource& resource,
                          ShaderV2::DescriptorBinding& descriptor) {
    for (u32 i = 0; i < resource.dwords && i < 8; ++i) {
        const auto& source = resource.sources[i];
        if (source.table) {
            descriptor.source[i] = source.root;
            descriptor.table_offset[i] = source.offset;
            descriptor.table_mask |= u8(1u << i);
        } else if (source.kind == GcnV2::Plan::RefKind::UserData) {
            descriptor.source[i] = FlatIndex(source);
        } else {
            descriptor.source[i] = ShaderV2::DescriptorBinding::FlatNone;
            descriptor.immediate[i] = u32(source.value);
        }
    }
}

/// A program with a V# the old path reaches through the layer page table: the module binds a
/// sharp's base address directly, so such a dispatch stays on the old pipeline.
bool PagedBuffer(const Shader::Info& info) {
    if (!VideoCore::BufferCache::LayerPagedActive()) {
        return false;
    }
    for (const auto& buffer : info.buffers) {
        if (buffer.IsSpecial()) {
            continue; // GDS/LDS/flatbuf: bound by the binder itself, never paged
        }
        // The binder below classifies the sharp with formatted=false; the module cannot read a
        // page table either way, so the gate must agree with it (a formatted crossing V# would
        // otherwise pass when BB_PAGED_FORMATTED=0 and be signed as a zero dword).
        if (Shader::IsPagedBuffer(true, buffer.GetSharp(info), false, info.pgm_hash)) {
            return true;
        }
    }
    return false;
}

ShaderV2::DescriptorBinding SourceBinding(const GcnV2::Plan::Resource& resource);

/// The V# formats the old path's specialization bakes in: a formatted buffer's access format is
/// read from the dispatch's V#, so a module is only valid for the formats it was translated with.
/// The module cache adds this to its key (the key otherwise has only the program and the compute
/// state, which do not change when a buffer is rebound with another format). The translator reads
/// the same dwords through the plan, so the salt uses the raw sharp too: a V# neither can read has
/// no key-able format (refuse it, never reuse a module translated with another one), and the zero
/// format (dfmt 0) is key-able like any other.
std::optional<u64> FormatSalt(const Shader::Info& info) {
    u64 salt = 0;
    const std::span<const u32> flat = info.FlatUserData();
    for (const auto& buffer : info.buffers) {
        if (!buffer.is_formatted || buffer.IsSpecial()) {
            continue;
        }
        Gcn::Buffer sharp;
        if (flat.empty() || !buffer.sharp_fetch.Fetch(flat.data(), &sharp)) {
            return std::nullopt;
        }
        const auto format = GcnV2::Plan::FormatOfSharp(sharp);
        salt = HashCombine(salt, u64(u32(format.data_format)) |
                                     (u64(u32(format.num_format)) << 8) |
                                     (u64(u32(format.num_conversion)) << 16) |
                                     (u64(u32(format.swizzle.array[0])) << 24) |
                                     (u64(u32(format.swizzle.array[1])) << 32) |
                                     (u64(u32(format.swizzle.array[2])) << 40) |
                                     (u64(u32(format.swizzle.array[3])) << 48));
    }
    return salt;
}

/// A formatted buffer access needs the V# the old path reads for its specialization: the plan
/// knows which user-data dwords describe it, so read them from the flattened user data of this
/// dispatch (the binder later resolves the same dwords). Constants the plan folded are read as
/// immediates, like the binder does.
bool FetchBufferFormat(const Shader::Info& info, const GcnV2::Plan::Resource& resource,
                       Gcn::Buffer& sharp) {
    if (resource.dwords != 4 || resource.source_count != 4) {
        return false;
    }
    // The dwords may live in a guest constant table (an SRT V#): V2BindTables::Resolve reads
    // them through the user-data pointer, which a flat root + offset index cannot address.
    std::array<u32, 8> dwords{};
    if (!V2BindTables::Resolve(SourceBinding(resource), info.FlatUserData(), dwords)) {
        return false;
    }
    std::memcpy(&sharp, dwords.data(), sizeof(sharp));
    return true;
}

/// The descriptor dwords of a resource come from the stage's flattened user data or from
/// immediates, never from a table or a runtime value: those stay on the old path.
bool BindableSources(const GcnV2::Plan::Resource& resource, u32 count, std::string& reason) {
    u32 table_root = ~0u;
    for (u32 i = 0; i < count; ++i) {
        const auto& source = resource.sources[i];
        if (source.modified != 0) {
            // A rewritten descriptor dword has no binder rule; a table word would also have to
            // be rewritten in the snapshot.
            reason = "plan_modified";
            return false;
        }
        if (source.table) {
            // A V#/T#/S# in a guest constant table: the binder reads the words through the
            // user-data pointer (V2BindTables::Resolve), as the old SRT walker read them. The
            // pointer itself must be a user-data SGPR pair: an immediate table address has no
            // guest range the binder can follow. Resolve reads every table word of the
            // descriptor through one pointer, so a descriptor assembled from two tables is not
            // bindable.
            if (source.kind != GcnV2::Plan::RefKind::UserData) {
                reason = "plan_table";
                return false;
            }
            if (table_root != ~0u && table_root != source.root) {
                reason = "plan_table";
                return false;
            }
            table_root = source.root;
            continue;
        }
        if (source.kind == GcnV2::Plan::RefKind::Dynamic) {
            reason = "plan_dynamic";
            return false;
        }
        if (source.kind != GcnV2::Plan::RefKind::UserData &&
            source.kind != GcnV2::Plan::RefKind::Immediate) {
            reason = "plan_ref";
            return false;
        }
    }
    return true;
}

/// The program-only part of the compute gate: the plan resources the compute binder rebuilds.
/// The old compute path binds LDS as a storage buffer and GDS from its own buffer; v2 declares
/// LDS as Workgroup storage (no descriptor) and GDS at a plan slot, so both are accepted here.
bool BindableComputePlan(const GcnV2::Plan::Plan& plan, const GcnV2::Spirv::ComputeInfo& info,
                         std::string& reason) {
    using Kind = GcnV2::Plan::ResourceKind;
    if (!plan.dynamic.empty()) {
        reason = "plan_dynamic";
        return false;
    }
    if (plan.shared_uses != 0 && info.lds_size == 0) {
        // A DS access without an allocated window cannot be given a Workgroup array.
        reason = "compute_lds";
        return false;
    }
    u32 buffers = 1; // the user-data record is a storage buffer too
    u32 images = 0;
    for (const auto& resource : plan.resources) {
        switch (resource.kind) {
        case Kind::Shared:
            break; // Workgroup storage, no descriptor
        case Kind::Gds:
            ++buffers;
            break;
        case Kind::Constant:
            if (resource.ref != GcnV2::Plan::RefKind::UserData || resource.source_count != 1 ||
                resource.sources[0].kind != GcnV2::Plan::RefKind::UserData) {
                reason = "plan_constant_ref";
                return false;
            }
            ++buffers;
            break;
        case Kind::Buffer:
            // A V# read from the user data, as the old compute path fetches it.
            if (resource.ref != GcnV2::Plan::RefKind::UserData || resource.dwords != 4 ||
                resource.source_count != 4) {
                reason = "plan_buffer_ref";
                return false;
            }
            if (!BindableSources(resource, 4, reason)) {
                return false;
            }
            ++buffers;
            break;
        case Kind::Image:
            if (resource.dwords != 8) {
                reason = "plan_dwords";
                return false;
            }
            if (!BindableSources(resource, 8, reason)) {
                return false;
            }
            // A storage image (written or atomically updated) has its own descriptor kind and
            // sampled type; FillComputeSpecializations resolves the T#'s concrete format. A
            // store mixed with a sampled use of the same slot has no single descriptor and
            // stays on the old path.
            if ((resource.usage & GcnV2::Plan::UsageStore) != 0 &&
                (resource.usage & (GcnV2::Plan::UsageSample | GcnV2::Plan::UsageGather)) != 0) {
                reason = "plan_storage_image";
                return false;
            }
            if ((resource.usage & GcnV2::Plan::UsageGatherLevelZero) != 0) {
                reason = "plan_gather_lz";
                return false;
            }
            ++images;
            break;
        case Kind::Sampler:
            if (resource.dwords != 4) {
                reason = "plan_dwords";
                return false;
            }
            if (!BindableSources(resource, 4, reason)) {
                return false;
            }
            ++images;
            break;
        }
    }
    if (buffers > Shader::NUM_BUFFERS) {
        reason = "plan_buffers";
        return false;
    }
    if (images > Shader::NUM_IMAGES) {
        reason = "plan_images";
        return false;
    }
    reason.clear();
    return true;
}

std::vector<ShaderV2::DescriptorBinding> BuildDescriptors(const GcnV2::Plan::Plan& plan,
                                                          u64 paged_mask) {
    using Kind = GcnV2::Plan::ResourceKind;
    std::vector<ShaderV2::DescriptorBinding> out;
    out.reserve(plan.resources.size() + (paged_mask != 0 ? 1 : 0));
    // The paged mask counts the plan's Buffer/GDS slots in plan order, as spirv_generate.cpp
    // does when it maps the mask onto plan slots.
    u32 ordinal = 0;
    // PushData::buf_offsets counts buffers, not plan slots (the draw binder and the module do
    // the same); compute counts from 0 like the PS.
    u32 buffer_ordinal = 0;
    for (const auto& resource : plan.resources) {
        const bool ordinal_kind =
            resource.kind == Kind::Buffer || resource.kind == Kind::Gds;
        const bool paged =
            ordinal_kind && ordinal < 64 && (paged_mask & (u64{1} << ordinal)) != 0;
        if (ordinal_kind) {
            ++ordinal;
        }
        const u32 this_buffer = resource.kind == Kind::Buffer ? buffer_ordinal++ : 0;
        if (resource.kind == Kind::Shared) {
            continue; // Workgroup storage
        }
        ShaderV2::DescriptorBinding descriptor{};
        descriptor.binding = resource.slot;
        descriptor.dwords = u8(resource.dwords);
        descriptor.usage = u16(resource.usage);
        descriptor.sampler_edits = resource.sampler_edits;
        switch (resource.kind) {
        case Kind::Constant:
            descriptor.kind = ShaderV2::DescriptorKind::Constants;
            descriptor.source[0] = resource.root;
            descriptor.immediate[0] = resource.offset;
            break;
        case Kind::Buffer:
            descriptor.kind = ShaderV2::DescriptorKind::StorageBuffer;
            // The module adds PushData::buf_offsets[ordinal] (spirv_memory.cpp
            // NodeBufferOffset); the index is this buffer's dense ordinal among the plan's
            // Buffer resources, the same one the module's BufferOrdinal reads.
            descriptor.offset_index =
                Shader::AbiV2::BufferOffsetIndex(Shader::AbiV2::StageSlotCompute, this_buffer);
            // BB_LAYER_MEMORY: this slot is bound as its 32-byte PagedRecord and the module
            // reads through the BDA page table.
            descriptor.paged = paged;
            break;
        case Kind::Gds:
            descriptor.kind = ShaderV2::DescriptorKind::GdsBuffer;
            break;
        case Kind::Image:
            // A written or atomically updated image is a storage image; the module's declared
            // format and sampled type come from FillComputeSpecializations, and the binder
            // binds the guest T# view in eGeneral.
            descriptor.kind = GcnV2::Spirv::IsStorageImageUsage(resource)
                                  ? ShaderV2::DescriptorKind::StorageImage
                                  : ShaderV2::DescriptorKind::SampledImage;
            break;
        case Kind::Sampler:
            descriptor.kind = ShaderV2::DescriptorKind::Sampler;
            break;
        case Kind::Shared:
            continue;
        }
        if (resource.kind == Kind::Buffer || resource.kind == Kind::Image ||
            resource.kind == Kind::Sampler) {
            SetDescriptorSources(resource, descriptor);
        }
        out.push_back(descriptor);
    }
    if (paged_mask != 0) {
        // One page table for every paged slot of the dispatch, at its reserved binding.
        ShaderV2::DescriptorBinding table{};
        table.kind = ShaderV2::DescriptorKind::BdaPageTable;
        table.binding = Shader::AbiV2::BdaPageTableBinding;
        out.push_back(table);
    }
    return out;
}

/// Where one Plan descriptor's dwords come from, as BuildDescriptors writes them: flat
/// user-data indices, immediate bits, or a guest table pointer plus byte offset.
ShaderV2::DescriptorBinding SourceBinding(const GcnV2::Plan::Resource& resource) {
    ShaderV2::DescriptorBinding binding{};
    binding.dwords = u8(resource.dwords);
    SetDescriptorSources(resource, binding);
    return binding;
}

/// The 32-bit texel format the module can declare for a storage image. SPIR-V needs a concrete
/// format for image atomics and for a read-write storage image (the device does not request
/// shaderStorageImageReadWithoutFormat); only one-channel 32-bit T#s map onto an R32 format.
GcnV2::Spirv::ImageFormatClass ImageFormatClassOf(const Gcn::Image& sharp) {
    if (sharp.GetDataFmt() != Gcn::DataFormat::Format32) {
        return GcnV2::Spirv::ImageFormatClass::Unknown;
    }
    switch (Gcn::GetNumberClass(sharp.GetNumberFmt())) {
    case Gcn::NumberClass::Uint:
        return GcnV2::Spirv::ImageFormatClass::R32Uint;
    case Gcn::NumberClass::Sint:
        return GcnV2::Spirv::ImageFormatClass::R32Sint;
    default:
        return GcnV2::Spirv::ImageFormatClass::R32Float;
    }
}

/// The compute module's per-slot image/sampler specializations, resolved from the plan's own
/// descriptors at dispatch time (the same dwords the binder reads): the T#'s view type and
/// sampled class, a storage image's concrete format, and the S# force bits the old frontend
/// folds into the program. A slot whose sharp is unreadable binds a null descriptor later, as
/// in the graphics stages, so it is skipped here.
bool FillComputeSpecializations(const Shader::Info& info, const GcnV2::Plan::Plan& plan,
                                GcnV2::Spirv::ComputeInfo& compute, bool write_without_format,
                                std::string& reason) {
    using Kind = GcnV2::Plan::ResourceKind;
    compute.images.clear();
    compute.samplers.clear();
    const auto user_data = info.FlatUserData();
    bool force_degamma = false;
    // Samplers first: an S# FORCE_DEGAMMA makes every image of the stage skip a view the host
    // already decodes (the old frontend's `img.GetNumberFmt() != Srgb`).
    for (const auto& resource : plan.resources) {
        if (resource.kind != Kind::Sampler || resource.dwords < 4) {
            continue;
        }
        std::array<u32, 8> dwords{};
        if (!V2BindTables::Resolve(SourceBinding(resource), user_data, dwords)) {
            continue;
        }
        Gcn::Sampler sharp{};
        std::memcpy(&sharp, dwords.data(), std::min(sizeof(sharp), size_t(resource.dwords) * 4));
        if (!sharp) {
            continue; // the null descriptor the binder binds for a missing slot
        }
        const bool unnormalized = sharp.force_unnormalized != 0;
        const bool degamma = sharp.force_degamma != 0;
        if (!unnormalized && !degamma) {
            continue;
        }
        compute.samplers.push_back({resource.slot, unnormalized, degamma});
        force_degamma |= degamma;
    }
    std::sort(compute.samplers.begin(), compute.samplers.end(),
              [](const GcnV2::Spirv::SamplerSpecialization& left,
                 const GcnV2::Spirv::SamplerSpecialization& right) { return left.slot < right.slot; });
    for (const auto& resource : plan.resources) {
        if (resource.kind != Kind::Image || resource.dwords < 8) {
            continue;
        }
        std::array<u32, 8> dwords{};
        if (!V2BindTables::Resolve(SourceBinding(resource), user_data, dwords)) {
            continue;
        }
        Gcn::Image sharp{};
        std::memcpy(&sharp, dwords.data(), sizeof(sharp));
        if (!sharp || !sharp.Valid()) {
            continue;
        }
        if (sharp.IsMsaa()) {
            // The module declares a single-sampled image; v2 has no MSAA sample path.
            reason = "image_msaa";
            return false;
        }
        if (sharp.GetNumberConversion() != Gcn::NumberConversion::None) {
            reason = "image_format";
            return false;
        }
        GcnV2::Spirv::ImageSpecialization spec{};
        spec.slot = resource.slot;
        const bool arrayed = (resource.usage & GcnV2::Plan::UsageArray) != 0;
        switch (sharp.GetViewType(arrayed)) {
        case Gcn::ImageType::Color1D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
            break;
        case Gcn::ImageType::Color1DArray:
            spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
            spec.arrayed = true;
            break;
        case Gcn::ImageType::Color2D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
            break;
        case Gcn::ImageType::Color2DArray:
            spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
            spec.arrayed = true;
            break;
        case Gcn::ImageType::Color3D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim3D;
            break;
        case Gcn::ImageType::Color2DMsaa:
        case Gcn::ImageType::Color2DMsaaArray:
            reason = "image_msaa";
            return false;
        default:
            reason = "image_dim";
            return false;
        }
        spec.cube = sharp.IsCube();
        switch (Gcn::GetNumberClass(sharp.GetNumberFmt())) {
        case Gcn::NumberClass::Uint:
            spec.sample = GcnV2::Spirv::ImageSampleClass::UInt;
            break;
        case Gcn::NumberClass::Sint:
            spec.sample = GcnV2::Spirv::ImageSampleClass::SInt;
            break;
        default:
            spec.sample = GcnV2::Spirv::ImageSampleClass::Float;
            break;
        }
        spec.is_srgb = force_degamma && sharp.GetNumberFmt() == Gcn::NumberFormat::Srgb;
        if (GcnV2::Spirv::IsStorageImageUsage(resource)) {
            // The view carries no swizzle for storage use: the module applies the T#'s selects.
            spec.storage_swizzle = GcnV2::Spirv::PackStorageSwizzle(sharp.DstSelect());
            const bool atomic = (resource.usage & GcnV2::Plan::UsageAtomic) != 0;
            const bool read = (resource.usage & GcnV2::Plan::UsageLoad) != 0;
            const bool write = (resource.usage & GcnV2::Plan::UsageStore) != 0;
            if (sharp.GetDataFmt() == Gcn::DataFormat::FormatInvalid ||
                Gcn::IsBlockCoded(sharp.GetDataFmt())) {
                reason = "plan_storage_image_fmt";
                return false;
            }
            // A read or atomic storage image needs the concrete format; it is also what the
            // texel pointer takes. Only integer 32-bit formats have a lowered atomic today.
            if (atomic || (read && write)) {
                spec.format = ImageFormatClassOf(sharp);
                if (spec.format == GcnV2::Spirv::ImageFormatClass::Unknown ||
                    (atomic && spec.format == GcnV2::Spirv::ImageFormatClass::R32Float)) {
                    reason = "plan_storage_image_fmt";
                    return false;
                }
            } else if (write && !write_without_format) {
                // Write-only, format-less: the module needs the device capability.
                reason = "plan_storage_image";
                return false;
            }
        }
        // A plain 2-D float sampled view is the ABI default; a storage image's format, an
        // integer texel type and a non-2-D view are module content and must be listed.
        if (spec.dim != GcnV2::Spirv::ImageDim::Dim2D || spec.cube ||
            spec.sample != GcnV2::Spirv::ImageSampleClass::Float ||
            spec.format != GcnV2::Spirv::ImageFormatClass::Unknown || spec.storage_swizzle != 0) {
            compute.images.push_back(spec);
        }
    }
    reason.clear();
    return true;
}

/// BB_LAYER_MEMORY: the plan Buffer/GDS slots (in plan order, the order spirv_generate.cpp
/// maps the mask with) whose V# spans paged guest memory on this dispatch.
u64 ComputePagedMask(const Shader::Info& info, const GcnV2::Plan::Plan& plan) {
    using Kind = GcnV2::Plan::ResourceKind;
    if (!VideoCore::BufferCache::LayerPagedActive()) {
        return 0;
    }
    const auto user_data = info.FlatUserData();
    u64 mask = 0;
    u32 ordinal = 0;
    for (const auto& resource : plan.resources) {
        if (resource.kind != Kind::Buffer && resource.kind != Kind::Gds) {
            continue;
        }
        bool paged = false;
        if (resource.kind == Kind::Buffer && resource.dwords == 4) {
            std::array<u32, 8> dwords{};
            if (V2BindTables::Resolve(SourceBinding(resource), user_data, dwords)) {
                Gcn::Buffer sharp{};
                std::memcpy(&sharp, dwords.data(), sizeof(sharp));
                paged = Shader::IsPagedBuffer(true, sharp, false, info.pgm_hash);
            }
        }
        if (paged && ordinal < 64) {
            mask |= u64{1} << ordinal;
        }
        ++ordinal;
    }
    return mask;
}

/// The plan of one program (a program-only structure: Plan::BuildPlan reads no draw state).
/// Computing it needs a translation pass, so it is cached by program hash and the per-dispatch
/// values (paged mask, T#/S# specializations) are derived from it each time.
struct CachedPlan {
    bool ok = false;
    std::string reason;
    std::string detail;
    GcnV2::Plan::Plan plan;
};

u32 EffectiveComputeSubgroupSize(const Instance& instance, u64 pgm_hash,
                                 std::span<const u32> code) {
    if (ShaderV2::AutoWave32Enabled() && instance.CanAutoComputeWave32(pgm_hash)) {
        bool req_w64 = true;
        {
            std::scoped_lock lock{CacheMutex()};
            static std::unordered_map<u64, bool> requires_wave64_cache;
            const auto it = requires_wave64_cache.find(pgm_hash);
            if (it != requires_wave64_cache.end()) {
                req_w64 = it->second;
            } else {
                GcnV2::Plan::Plan plan;
                std::string reason;
                std::string detail;
                if (!code.empty()) {
                    (void)GcnV2::BuildProgramPlan(code, plan, reason, detail,
                                                  GcnV2::Spirv::Stage::Compute, &req_w64);
                }
                requires_wave64_cache.emplace(pgm_hash, req_w64);
            }
        }
        if (!req_w64) {
            return 32u;
        }
    }
    return instance.ComputeSubgroupSize(pgm_hash);
}

std::shared_ptr<const CachedPlan> DiscoverPlan(const Shader::Info& info,
                                               std::span<const u32> code,
                                               u32 subgroup_size,
                                               const GcnV2::Spirv::ComputeInfo& base,
                                               const GcnV2::Plan::BufferFormatFetcher& fetch) {
    {
        std::scoped_lock lock{CacheMutex()};
        static std::unordered_map<u64, std::shared_ptr<const CachedPlan>> plans;
        if (const auto it = plans.find(info.pgm_hash); it != plans.end()) {
            return it->second;
        }
        GcnV2::Translation translation =
            GcnV2::Translate(code, GcnV2::Spirv::Stage::Compute, nullptr,
                             subgroup_size, &base,
                             ShaderV2::UserDataBindingFragment, &fetch, nullptr, nullptr,
                             nullptr, 0, false, true, nullptr, nullptr, false, false, false,
                             nullptr, info.pgm_hash);
        auto entry = std::make_shared<CachedPlan>();
        entry->ok = translation.ok;
        entry->reason = translation.reason.empty() ? "translate" : translation.reason;
        entry->detail = translation.detail;
        if (translation.ok) {
            entry->plan = std::move(translation.plan);
        }
        plans.emplace(info.pgm_hash, entry);
        return entry;
    }
}

/// A refusal is counted once per (program, compute state), not once per dispatch.
void Attach(PipelineSelection& selection, ModuleEntry& entry, u64& compute_key) {    constexpr u32 stage = u32(Shader::SwStage::Compute);
    ++entry.dispatches;
    if (!entry.ok) {
        return;
    }
    selection.modules[0] = entry.module;
    selection.v2_descriptors[stage] = &entry.descriptors;
    compute_key = HashCombine(compute_key, ComputeSalt ^ entry.state);
    State().bound.fetch_add(1, std::memory_order_relaxed);
}

void MaybePrintRates() {
    Stats& s = State();
    if ((s.rate_calls.fetch_add(1, std::memory_order_relaxed) & 63u) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock{s.mutex};
    if (now - s.rate_time < std::chrono::seconds(10)) {
        return;
    }
    s.rate_time = now;
    PrintSummaryLocked();
}

} // namespace

namespace ShaderV2Compute {

void TryStage(PipelineSelection& selection, const Gcn::ComputeProgram& cs,
              std::span<const u32> code, const Instance& instance,
              const Shader::Profile& profile, u64& compute_key) {
    constexpr u32 stage = u32(Shader::SwStage::Compute);
    selection.v2_descriptors[stage] = nullptr;
    // BB_SHADER_V2=on (and BB_SHADER_V2_COMPUTE not =0) takes every game's dispatches now; the
    // per-game profile flag no longer gates v2 compute.
    if (!ShaderV2::Enabled() || !ShaderV2::ComputeEnabled() || code.empty()) {
        return;
    }
    const Shader::Info* info = selection.infos[0];
    if (info == nullptr) {
        return;
    }
    State().seen.fetch_add(1, std::memory_order_relaxed);
    if (!ShaderV2::Allowed(info->pgm_hash)) {
        return;
    }

    GcnV2::Spirv::ComputeInfo compute{};
    compute.num_thread = {u32(cs.num_thread_x.full), u32(cs.num_thread_y.full),
                          u32(cs.num_thread_z.full)};
    compute.tgid_enable = {cs.IsTgidEnabled(0), cs.IsTgidEnabled(1), cs.IsTgidEnabled(2)};
    compute.user_data_dwords = cs.settings.num_user_regs;
    compute.lds_size = cs.SharedMemSize();
    compute.sparse_page_shift = profile.sparse_page_shift;
    compute.bda_pagetable_binding = Shader::AbiV2::BdaPageTableBinding;
    compute.is_buffer_copy_shader =
        profile.buffer_copy_shader_hash != 0 &&
        info->pgm_hash == profile.buffer_copy_shader_hash;
    // The dispatch's GCN FP modes are module state: the old backend declares them from
    // COMPUTE_PGM_RSRC1/RSRC2 and the device's float-controls support, and the driver sets the
    // wave's FP mode from the module. A v2 module without them runs in whatever mode was left
    // behind, which an iterative particle simulation turns into different data.
    compute.float_modes =
        ShaderV2::MakeFloatModes(cs.settings.fp_denorm_mode32, cs.settings.fp_denorm_mode64,
                                 cs.settings.fp_round_mode32, cs.settings.fp_round_mode64,
                                 profile, info->uses_fp16, info->uses_fp64);
    const GcnV2::Plan::BufferFormatFetcher fetch =
        [info](const GcnV2::Plan::Resource& resource, Gcn::Buffer& sharp) {
            return FetchBufferFormat(*info, resource, sharp);
        };
    const u32 subgroup_size = EffectiveComputeSubgroupSize(instance, info->pgm_hash, code);
    // The paged mask and the image/sampler types are per dispatch, but both are derived from the
    // program's plan: cached once per program, resolved here from this dispatch's V#/T#/S# words.
    std::string discovery_reason;
    std::string discovery_detail;
    u64 paged_mask = 0;
    if (!info->images.empty() || PagedBuffer(*info)) {
        const std::shared_ptr<const CachedPlan> plan =
            DiscoverPlan(*info, code, subgroup_size, compute, fetch);
        if (plan->ok) {
            paged_mask = ComputePagedMask(*info, plan->plan);
            compute.paged_buffer_mask = paged_mask;
            if (!FillComputeSpecializations(*info, plan->plan, compute,
                                            instance.IsStorageImageWriteWithoutFormatEnabled(),
                                            discovery_reason)) {
                discovery_detail = discovery_reason;
            }
        } else {
            discovery_reason = plan->reason;
            discovery_detail = plan->detail;
        }
    }
    u64 state = HashCombine(u64(compute.user_data_dwords), u64(subgroup_size));
    for (u32 i = 0; i < 3; ++i) {
        state = HashCombine(state, u64(compute.num_thread[i]) |
                                       (u64(compute.tgid_enable[i]) << 32));
    }
    state = HashCombine(state, u64(compute.lds_size));
    state = HashCombine(state, ShaderV2::FloatModesHash(compute.float_modes));
    const std::optional<u64> formats = FormatSalt(*info);
    if (formats) {
        state = HashCombine(state, *formats);
    }
    // FetchBufferFormat also lowers formatted V#s read from a constant table: the salt above sees
    // the words flattened for this dispatch, and this keys the table's live words as well.
    state = HashCombine(state, ShaderV2::TableFormatsState(*info, code));
    // The module declares the images' dimensions, sampled types and storage-image formats; a
    // dispatch whose T#s differ must not reuse another's module (the cache hit path performs no
    // other format check).
    for (const auto& image : compute.images) {
        state = HashCombine(state, u64(image.slot) | (u64(u32(image.dim)) << 8) |
                                       (u64(image.arrayed) << 12) | (u64(image.cube) << 13) |
                                       (u64(u32(image.sample)) << 14) |
                                       (u64(u32(image.format)) << 16) |
                                       (u64(image.is_srgb) << 20) |
                                       (u64(image.storage_swizzle) << 24));
    }
    for (const auto& sampler : compute.samplers) {
        state = HashCombine(state, u64(sampler.slot) | (u64(sampler.force_unnormalized) << 32) |
                                       (u64(sampler.force_degamma) << 33));
    }
    state = HashCombine(state, compute.paged_buffer_mask);
    state = HashCombine(state, u64(compute.sparse_page_shift) |
                                   (u64(compute.is_buffer_copy_shader) << 32));
    const u64 key = HashCombine(info->pgm_hash, state);
    bool cached = false;
    {
        std::scoped_lock lock{CacheMutex()};
        const auto found = Cache().find(key);
        if (found != Cache().end()) {
            Attach(selection, found->second, compute_key);
            cached = true;
        }
    }
    if (cached) {
        // Outside the module cache: the rate summary takes State's lock and then reads the cache
        // under CacheMutex (the PrintProgramsLocked order), and that must not be entered twice.
        MaybePrintRates();
        return;
    }

    ModuleEntry entry;
    entry.state = state;
    entry.pgm = info->pgm_hash;
    std::string reason;
    const u32 threads = compute.num_thread[0] * compute.num_thread[1] * compute.num_thread[2];
    const u32 wave_scratch_bytes = subgroup_size == 32
        ? (((threads + 63) & ~63u) + (threads > 32 ? (threads + 63) / 64 : 0)) * 4 : 0;
    // inFAMOUS cs cfe61c5c was held here after the 2026-11-04 verify found its v2 module zeroing
    // the written values. The 2026-11-09 verify on the bridge reports 0 differing bytes for both
    // dispatches (32 and 56 bytes), so the built-in deny list no longer names it. An explicit
    // BB_SHADER_V2_DENY and the per-dispatch/translate refusals below still apply.
    if (!formats) {
        // A formatted V# the old frontend cannot read cannot be part of the module key.
        reason = "format_unknown";
    } else if (!discovery_reason.empty()) {
        reason = discovery_reason;
        entry.detail = discovery_detail;
    } else if (compute.lds_size + wave_scratch_bytes >
               instance.GetPhysicalDevice().getProperties().limits.maxComputeSharedMemorySize) {
        reason = "compute_lds";
    }
    GcnV2::Translation translation;
    if (reason.empty()) {
        translation = GcnV2::Translate(code, GcnV2::Spirv::Stage::Compute, nullptr,
                                       subgroup_size, &compute,
                                       ShaderV2::UserDataBindingFragment, &fetch, nullptr,
                                       nullptr, nullptr, 0, false, true, nullptr, nullptr,
                                       false, false, false, nullptr, info->pgm_hash);
        if (!translation.ok) {
            reason = translation.reason.empty() ? "translate" : translation.reason;
            entry.detail = translation.detail;
        }
    }
    if (reason.empty() && !BindableComputePlan(translation.plan, compute, reason)) {
        // reason set
    }
    if (reason.empty()) {
        std::string validation;
        if (!GcnV2::ValidateModule(translation.spirv, validation)) {
            std::printf("V2 compute: program %016llx: invalid module: %s\n",
                        static_cast<unsigned long long>(info->pgm_hash), validation.c_str());
            reason = "invalid";
        }
    }
    const vk::Device device = instance.GetDevice();
    // BB_SHADER_V2_SPIRV_DUMP=<dir>: the compute binder makes its module itself, so the draw
    // path's dump in pipeline_compile.cpp does not see it. Keep every resource specialization.
    static const char* spirv_dump_dir = bb_env("BB_SHADER_V2_SPIRV_DUMP");
    if ((reason.empty() || reason == "invalid") && spirv_dump_dir != nullptr && !translation.spirv.empty()) {
        const std::string path =
            fmt::format("{}/v2_{:016x}_{}_{:016x}.spv", spirv_dump_dir,
                        u64(info->pgm_hash), u32(Shader::SwStage::Compute), state);
        if (FILE* file = std::fopen(path.c_str(), "wb")) {
            std::fwrite(translation.spirv.data(), sizeof(u32), translation.spirv.size(), file);
            std::fclose(file);
        }
        // The GCN program beside it (llvm-mc --disassemble -arch=amdgcn -mcpu=bonaire). The
        // state is in the name as in the .spv above, so every specialization's dump is kept.
        const std::string gcn_path =
            fmt::format("{}/v2_{:016x}_{}_{:016x}.gcn", spirv_dump_dir, u64(info->pgm_hash),
                        u32(Shader::SwStage::Compute), state);
        if (FILE* file = std::fopen(gcn_path.c_str(), "wb")) {
            std::fwrite(code.data(), sizeof(u32), code.size(), file);
            std::fclose(file);
        }
    }
    if (reason.empty()) {
        entry.module = CompileSPV(translation.spirv, device);
        entry.descriptors = BuildDescriptors(translation.plan, compute.paged_buffer_mask);
        entry.ok = true;
        const bool auto_wave32 = ShaderV2::AutoWave32Enabled() &&
                                 instance.CanAutoComputeWave32(info->pgm_hash) &&
                                 subgroup_size == 32 &&
                                 instance.ComputeSubgroupSize(info->pgm_hash) != 32;
        ShaderV2::NoteComputeModuleSubgroupSize(key, info->pgm_hash, subgroup_size, auto_wave32);
        SetObjectName(device, entry.module,
                      fmt::format("cs_{:016x}_v2", info->pgm_hash));
        std::printf("V2 compute: program %016llx %ux%ux%u translated (%zu words, %zu "
                    "descriptors)\n",
                    static_cast<unsigned long long>(info->pgm_hash), compute.num_thread[0],
                    compute.num_thread[1], compute.num_thread[2], translation.spirv.size(),
                    entry.descriptors.size());
    } else {
        entry.reason = reason;
        std::printf("V2 compute off: program %016llx %ux%ux%u: %s%s%s\n",
                    static_cast<unsigned long long>(info->pgm_hash), compute.num_thread[0],
                    compute.num_thread[1], compute.num_thread[2], reason.c_str(),
                    entry.detail.empty() ? "" : ": ", entry.detail.c_str());
    }
    {
        std::scoped_lock lock{CacheMutex()};
        if (!entry.ok) {
            NoteReasonLocked(entry.reason);
        }
        auto [it, inserted] = Cache().emplace(key, std::move(entry));
        Attach(selection, it->second, compute_key);
    }
    MaybePrintRates();
}

void PrintSummary() {
    if (!ShaderV2::Enabled()) {
        return;
    }
    std::scoped_lock lock{State().mutex};
    PrintSummaryLocked();
}

} // namespace ShaderV2Compute

void Rasterizer::BindV2GdsBuffer(const ShaderV2::DescriptorBinding& resource,
                                 u32& set_write_index, DrawBindingContext& ctx) {
    auto& set_writes = ctx.set_writes;
    auto& buffer_infos = ctx.buffer_infos;
    // The whole 64 KiB window at byte offset 0: append/consume index it
    // from M0 without a V# base.
    const auto* gds = buffer_cache.GetGdsBuffer();
    buffer_infos.emplace_back(gds->Handle(), 0, gds->SizeBytes());
    ctx.needs_barrier |= runtime.IsBufferAccessed(gds, 0, gds->SizeBytes());
    ctx.bound_buffers.emplace_back(gds, 0, gds->SizeBytes(), true, 0);
    set_writes[set_write_index++] = vk::WriteDescriptorSet{
        .dstBinding = resource.binding,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &buffer_infos.back(),
    };
}

void Rasterizer::BindV2ComputeBuffer(const Shader::Info& stage, std::span<const u32> flat,
                                     const ShaderV2::DescriptorBinding& resource,
                                     u32& set_write_index, DrawBindingContext& ctx) {
    auto& set_writes = ctx.set_writes;
    auto& buffer_infos = ctx.buffer_infos;
    // GCN in-buffer offsets are relative to the sharp's base. A Vulkan descriptor must start at
    // StorageMinAlignment, so an unaligned cache offset is bound aligned down and the remainder
    // goes through PushData::buf_offsets, exactly as the old BindGuestBuffer and the v2 draw
    // binder (v2_bind_buffer.cpp) do; the module adds it back (spirv_memory.cpp
    // NodeBufferOffset).
    std::array<u32, 8> sharp_dwords{};
    bool readable = true;
    if (resource.table_mask != 0) {
        // A V# in a guest constant table: read the dwords through the user-data pointer, the
        // way the old path's SRT walker read them (the draw binder resolves the same words).
        readable = V2BindTables::Resolve(resource, flat, sharp_dwords);
    } else {
        for (u32 i = 0; i < resource.dwords; ++i) {
            if (resource.source[i] == ShaderV2::DescriptorBinding::FlatNone) {
                sharp_dwords[i] = resource.immediate[i];
            } else if (resource.source[i] < flat.size()) {
                sharp_dwords[i] = flat[resource.source[i]];
            } else {
                readable = false;
            }
        }
    }
    Gcn::Buffer sharp{};
    std::memcpy(&sharp, sharp_dwords.data(), sizeof(sharp));
    const bool writable_on = ShaderV2::VsharpWritableOn();
    const bool fmt_null_on = ShaderV2::VsharpFmtNullOn();
    const u32 write_mask =
        u32(GcnV2::Plan::UsageWrite | GcnV2::Plan::UsageAtomic) |
        (writable_on ? u32(GcnV2::Plan::UsageStore) : 0u);
    const bool written = (resource.usage & write_mask) != 0;
    const bool is_texel = (resource.usage & u32(GcnV2::Plan::UsageFormatted)) != 0;
    const bool count_classes = writable_on || fmt_null_on;
    // BB_COPY_SKIP_SAME: the old BindBuffers binds the filtered control list in place of the
    // game's buffer 0. The module addresses entries from the descriptor's base, so the same
    // override keeps the two passes on the same list (the V# words it reads for the stride and
    // the record count still describe the same 12-byte entries). Compare the sharp, not the
    // slot: only that buffer is the control list.
    const Gcn::Buffer control_sharp =
        !stage.buffers.empty() && !stage.buffers[0].IsSpecial()
            ? stage.buffers[0].GetSharp(stage)
            : Gcn::Buffer::Null();
    if (copy_control.buffer != nullptr &&
        std::memcmp(&sharp, &control_sharp, sizeof(sharp)) == 0) {
        // The control list binds at its own offset, so its push-block byte is zero; the array
        // holds one byte per buffer of the dispatch (dense ordinal), not per plan slot.
        if (resource.offset_index < Shader::NUM_BUFFERS) {
            ctx.push_data.AddOffset(resource.offset_index, 0);
        }
        buffer_infos.emplace_back(copy_control.buffer->Handle(), copy_control.offset,
                                  copy_control.size);
        set_writes[set_write_index++] = vk::WriteDescriptorSet{
            .dstBinding = resource.binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &buffer_infos.back(),
        };
        return;
    }
    const VideoCore::Buffer* bound = nullptr;
    u64 bound_offset = 0;
    u64 bound_size = 0;
    const VAddr base = sharp.base_address;
    // BB_LAYER_MEMORY: the module of this state reads the slot through the page table, so bind
    // the buffer cache's 32-byte PagedRecord instead of an obtained range. The record carries
    // the guest base/size, the trash page and the guest-mirror table start the module follows.
    if (resource.paged && readable && base != 0 && sharp.GetSize() != 0) {
        const u64 guest_size = memory->ClampRangeSize(base, sharp.GetSize());
        const auto [record, record_offset] =
            buffer_cache.LayerPagedRecord(base, guest_size, written);
        if (record != nullptr) {
            if (resource.offset_index < Shader::NUM_BUFFERS) {
                // The record's base is the exact V# base, as the old paged binder writes.
                ctx.push_data.AddOffset(resource.offset_index, 0);
            }
            buffer_infos.emplace_back(record->Handle(), record_offset, 32);
            ctx.bound_buffers.emplace_back(nullptr, 0, 0, written);
            if (written) {
                texture_cache.InvalidateMemoryFromGPU(base, guest_size);
            }
            ctx.needs_barrier |=
                written || runtime.PagedReadNeedsBarrier(base, guest_size);
            set_writes[set_write_index++] = vk::WriteDescriptorSet{
                .dstBinding = resource.binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buffer_infos.back(),
            };
            return;
        }
    }
    u64 bound_adjust = 0;
    u64 guest_offset = 0;
    u64 guest_size = 0;
    if (readable && base != 0 && sharp.GetSize() != 0) {
        guest_size = memory->ClampRangeSize(base, sharp.GetSize());
        if (guest_size != 0) {
            if (written && writable_on) {
                std::tie(bound, bound_offset) =
                    VsharpBind::BindWritableInPlace(buffer_cache, base, guest_size, is_texel);
            } else if (is_texel && !written && fmt_null_on) {
                const VideoCore::Buffer* resolved_buf = nullptr;
                u64 resolved_off = 0;
                if (VsharpInPlace::Resolve(buffer_cache, base, guest_size, false,
                                           instance.StorageMinAlignment(), &resolved_buf,
                                           &resolved_off)) {
                    bound = resolved_buf;
                    bound_offset = resolved_off;
                    std::pair<const VideoCore::Buffer*, u64> vram_copy{};
                    VsharpBind::SyncFormattedInPlace(buffer_cache, bound, bound_offset, base,
                                                     u32(guest_size), &vram_copy);
                    if (vram_copy.first != nullptr) {
                        bound = vram_copy.first;
                        bound_offset = vram_copy.second;
                    }
                } else {
                    std::tie(bound, bound_offset) =
                        buffer_cache.ObtainBuffer(base, u32(guest_size), false, true);
                }
            } else {
                std::tie(bound, bound_offset) =
                    buffer_cache.ObtainBuffer(base, u32(guest_size), written, false);
            }
            if (count_classes) {
                auto& stream_buf = buffer_cache.GetStreamBuffer();
                if (written) {
                    const bool in_place =
                        bound != nullptr && bound->is_chunk_buffer &&
                        !VideoCore::BufferCache::LayerMirrored(base, guest_size);
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Writable, in_place,
                                                    bound != nullptr && !in_place);
                } else if (is_texel) {
                    const bool is_stream = bound == nullptr || bound == &stream_buf;
                    const bool in_place =
                        !is_stream && bound->is_chunk_buffer &&
                        !VideoCore::BufferCache::LayerMirrored(base, guest_size);
                    VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Formatted, in_place,
                                                    !is_stream && !in_place);
                }
            }
            guest_offset = bound_offset;
            const u64 alignment = instance.StorageMinAlignment();
            const u64 offset_aligned = Common::AlignDown(bound_offset, alignment);
            bound_adjust = bound_offset - offset_aligned;
            // PushData::buf_offsets holds one byte per buffer of the dispatch, indexed by the
            // buffer's dense ordinal (the module's BufferOrdinal); the compute gate caps the
            // count at NUM_BUFFERS. The guard defends a malformed record.
            const bool offset_fits = resource.offset_index < Shader::NUM_BUFFERS;
            if (bound == nullptr || bound_adjust >= 256 || (bound_adjust != 0 && !offset_fits)) {
                // PushData::buf_offsets holds one byte per buffer of the dispatch; a descriptor
                // further below its range than the byte can say cannot be expressed.
                bound = nullptr;
            } else {
                // The module reads this slot's byte from the same stage split index the draw
                // binder uses (Shader::AbiV2::BufferOffsetIndex; compute counts from 0 like the
                // PS).
                if (bound_adjust != 0) {
                    static std::atomic<u32> told{0};
                    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
                        std::printf("V2 buffer: %#llx+%llu bound %llu below (adjust %llu)\n",
                                    (unsigned long long)base, (unsigned long long)guest_size,
                                    (unsigned long long)offset_aligned,
                                    (unsigned long long)bound_adjust);
                    }
                }
                if (offset_fits) {
                    ctx.push_data.AddOffset(resource.offset_index, u32(bound_adjust));
                }
                bound_offset = offset_aligned;
                bound_size =
                    std::min<u64>(guest_size + bound_adjust, bound->SizeBytes() - bound_offset);
            }
        }
    }
    const bool null_vsharp = !readable || base == 0 || sharp.GetSize() == 0 || guest_size == 0;
    const bool bind_set0_null = null_vsharp && VsharpBind::CanBindSet0Null(instance);
    if (bound == nullptr) {
        if (null_vsharp && count_classes) {
            VsharpInPlace::NoteClassOutcome(VsharpInPlace::ClassKind::Null, bind_set0_null);
        }
        if (bind_set0_null) {
            buffer_infos.emplace_back(VK_NULL_HANDLE, 0, vk::DeviceSize(VK_WHOLE_SIZE));
        } else {
            // No sharp (or an unusable offset): a zero dword keeps the
            // descriptor valid; the old path binds what the sharp names.
            static constexpr u32 zero = 0;
            auto& stream = buffer_cache.GetStreamBuffer();
            const u64 zero_offset =
                stream.Copy(&zero, sizeof(zero), instance.StorageMinAlignment());
            buffer_infos.emplace_back(stream.Handle(), zero_offset, sizeof(zero));
        }
    } else {
        buffer_infos.emplace_back(bound->Handle(), bound_offset, bound_size);
        // The guest range, not the aligned descriptor: the old BindGuestBuffer records the same
        // pair, and the access trace is what orders the previous GPU writes before this
        // dispatch (the v2 draw binder does this too).
        ctx.bound_buffers.emplace_back(bound, guest_offset, u32(guest_size), written, base);
        ctx.needs_barrier |= runtime.IsBufferAccessed(bound, guest_offset, guest_size, written);
        if (written) {
            texture_cache.InvalidateMemoryFromGPU(base, guest_size);
        }
    }
    set_writes[set_write_index++] = vk::WriteDescriptorSet{
        .dstBinding = resource.binding,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &buffer_infos.back(),
    };
}

} // namespace Vulkan
