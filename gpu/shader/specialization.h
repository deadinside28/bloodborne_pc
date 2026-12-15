// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport shader translator: what a compiled shader depends on beyond its program and runtime
// info: the bound resources' types and formats, vertex input types and divisors. The key of
// shader permutations (a module is recompiled when it differs).
#pragma once

#include <algorithm>
#include <bitset>
#include <optional>

#include <boost/container/small_vector.hpp>

#include "common/types.h"
#include "gcn/xmacro.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/backend/bindings.h"
#include "shader/draw_sharps.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shader/profile.h"

// One line per field keeps the layout reviewable; BB_X_DECL leaves a member without an
// initializer as written, BB_X_FIELD declares a bitfield.
#define BB_SPEC_VS_ATTRIB_FIELDS(X)                                                               \
    X(u32, divisor, {}) X(::Gcn::NumberClass, num_class, {}) X(::Gcn::CompMapping, dst_select, {})
#define BB_SPEC_BUFFER_BITS(X)                                                                    \
    X(u32, stride, 14) X(u32, is_formatted, 1) X(u32, swizzle_enable, 1) X(u32, data_format, 6)   \
    X(u32, num_format, 4) X(u32, index_stride, 2) X(u32, element_size, 2) X(u32, paged, 1)
#define BB_SPEC_BUFFER_FIELDS(X)                                                                  \
    X(::Gcn::CompMapping, dst_select, {}) X(::Gcn::NumberConversion, num_conversion, {})
#define BB_SPEC_IMAGE_FIELDS(X)                                                                   \
    X(::Gcn::ImageType, type, = ::Gcn::ImageType::Color2D) X(bool, is_integer, = false)           \
    X(bool, is_storage, = false) X(bool, is_cube, = false) X(bool, is_srgb, = false)              \
    X(::Gcn::CompMapping, dst_select, {}) X(::Gcn::NumberConversion, num_conversion, {})          \
    X(u32, num_bindings, = 0)
#define BB_SPEC_FMASK_FIELDS(X) X(u32, width, ) X(u32, height, )
#define BB_SPEC_SAMPLER_BITS(X) X(u8, force_unnormalized, 1) X(u8, force_degamma, 1)
#define BB_SPEC_STAGE_FIELDS(X)                                                                   \
    X(const Info*, info, {}) X(RuntimeInfo, runtime_info, {})                                     \
    X(std::bitset<MaxStageResources>, bitset, {})                                                 \
    X(std::optional<Gcn::FetchShaderData>, fetch_shader_data, {})                                 \
    X(VsAttribSpecs, vs_attribs, ) X(BufferSpecs, buffers, ) X(ImageSpecs, images, )              \
    X(FMaskSpecs, fmasks, ) X(SamplerSpecs, samplers, ) X(Backend::Bindings, start, {})

namespace Shader {

struct VsAttribSpecialization {
    BB_SPEC_VS_ATTRIB_FIELDS(BB_X_DECL)

    bool operator==(const VsAttribSpecialization& rhs) const = default;
};

struct BufferSpecialization {
    BB_SPEC_BUFFER_BITS(BB_X_FIELD)
    BB_SPEC_BUFFER_FIELDS(BB_X_DECL)

    bool operator==(const BufferSpecialization& rhs) const {
        if (stride != rhs.stride || is_formatted != rhs.is_formatted || paged != rhs.paged ||
            swizzle_enable != rhs.swizzle_enable) {
            return false;
        }
        if (is_formatted && (data_format != rhs.data_format || num_format != rhs.num_format ||
                             !(dst_select == rhs.dst_select) ||
                             !(num_conversion == rhs.num_conversion))) {
            return false;
        }
        if (swizzle_enable && (index_stride != rhs.index_stride ||
                               element_size != rhs.element_size)) {
            return false;
        }
        return true;
    }
};

struct ImageSpecialization {
    BB_SPEC_IMAGE_FIELDS(BB_X_DECL)

    bool operator==(const ImageSpecialization& rhs) const = default;
};

struct FMaskSpecialization {
    BB_SPEC_FMASK_FIELDS(BB_X_DECL)

    bool operator==(const FMaskSpecialization& rhs) const = default;
};

struct SamplerSpecialization {
    BB_SPEC_SAMPLER_BITS(BB_X_FIELD)

    bool operator==(const SamplerSpecialization& rhs) const = default;
};

using VsAttribSpecs = boost::container::small_vector<VsAttribSpecialization, 32>;
using BufferSpecs = boost::container::small_vector<BufferSpecialization, 16>;
using ImageSpecs = boost::container::small_vector<ImageSpecialization, 16>;
using FMaskSpecs = boost::container::small_vector<FMaskSpecialization, 8>;
using SamplerSpecs = boost::container::small_vector<SamplerSpecialization, 16>;

/// The specialization of one stage. Separate from the runtime info: the resource layout is
/// known only once the module has been compiled.
struct StageSpecialization {
    static constexpr size_t MaxStageResources = 128;

    BB_SPEC_STAGE_FIELDS(BB_X_DECL)

    StageSpecialization() = default;
    StageSpecialization(const Info& program, RuntimeInfo runtime, const Profile& profile,
                        Backend::Bindings start_bindings)
        : info{&program}, runtime_info{runtime}, start{start_bindings} {
        fetch_shader_data = Gcn::ParseFetchShader(program);
        if (program.sw_stage == SwStage::Vertex && fetch_shader_data) {
            // Vertex input number types (Vulkan requires matching shader types).
            ForEachSharp(vs_attribs, fetch_shader_data->attributes,
                         [this](auto& entry, const auto& attr, ::Gcn::Buffer vsharp) {
                             FillVsAttrib(entry, attr, vsharp, runtime_info);
                         });
        }
        u32 slot{};
        ForEachSharp(slot, buffers, info->buffers,
                     [this, &profile](auto& entry, const auto& desc, ::Gcn::Buffer vsharp) {
                         FillBuffer(entry, desc, vsharp, profile, info->pgm_hash);
                     });
        ForEachSharp(slot, images, info->images,
                     [this](auto& entry, const auto& desc, ::Gcn::Image tsharp) {
                         FillImage(entry, desc, tsharp, *info);
                     });
        ForEachSharp(slot, fmasks, info->fmasks,
                     [](auto& entry, const auto& desc, ::Gcn::Image tsharp) {
                         FillFmask(entry, tsharp);
                     });
        ForEachSharp(slot, samplers, info->samplers,
                     [](auto& entry, const auto& desc, ::Gcn::Sampler ssharp) {
                         FillSampler(entry, ssharp);
                     });

        NormalizeSrgb();
        AbiV2::NormalizeRuntimeInfo(runtime_info);

        // Runtime info found by the tessellation passes.
        const auto stage = info->sw_stage;
        if (stage == SwStage::TessellationControl || stage == SwStage::TessellationEval) {
            TessellationDataConstantBuffer constants{};
            info->ReadTessConstantBuffer(constants);
            runtime_info.InitFromTessConstants(constants);
        }
    }

    /// bbport: an image's sRGB number format changes the code only where a sampler forces degamma
    /// (resource_patching_pass: the degamma is skipped for sRGB images, the view decodes them);
    /// without one it is not part of the specialization. Bloodborne: 259 of its 732 extra
    /// permutations differed in it alone.
    [[nodiscard]] bool SrgbMatters() const {
        for (const auto& entry : samplers) {
            if (entry.force_degamma) {
                return true;
            }
        }
        return false;
    }
    void NormalizeSrgb() {
        if (!SrgbMatters()) {
            for (auto& picture : images) {
                picture.is_srgb = false;
            }
        }
    }

    // bbport: each resource's part of the specialization (the constructor and Matches).
    static void FillVsAttrib(VsAttribSpecialization& out, const auto& desc, ::Gcn::Buffer vsharp,
                             const RuntimeInfo& runtime) {
        using InstanceType = Shader::Gcn::VertexAttribute::InstanceIdType;
        if (const auto divisor_rate = desc.GetStepRate(); divisor_rate != InstanceType::None) {
            out.divisor = divisor_rate == InstanceType::OverStepRate0
                              ? runtime.sw.vs.step_rate_0
                              : (divisor_rate == InstanceType::OverStepRate1
                                     ? runtime.sw.vs.step_rate_1
                                     : 1);
        }
        out.num_class = ::Gcn::GetNumberClass(vsharp.GetNumberFmt());
        out.dst_select = vsharp.DstSelect();
    }
    static void FillBuffer(BufferSpecialization& out, const auto& desc, ::Gcn::Buffer vsharp,
                           const Profile& profile, u64 pgm_hash) {
        out.stride = vsharp.GetStride();
        out.paged = IsPagedBuffer(profile.paged_buffers, vsharp, desc.is_formatted, pgm_hash);
        out.is_formatted = desc.is_formatted;
        out.swizzle_enable = vsharp.swizzle_enable;
        if (out.is_formatted) {
            out.num_format = static_cast<u32>(vsharp.GetNumberFmt());
            out.data_format = static_cast<u32>(vsharp.GetDataFmt());
            out.dst_select = vsharp.DstSelect();
            out.num_conversion = vsharp.GetNumberConversion();
        }
        if (out.swizzle_enable) {
            out.element_size = vsharp.element_size;
            out.index_stride = vsharp.index_stride;
        }
    }
    static void FillImage(ImageSpecialization& out, const auto& desc, ::Gcn::Image tsharp,
                          const Info& program) {
        out.type = tsharp.GetViewType(desc.is_array);
        out.is_cube = tsharp.IsCube();
        out.is_integer = ::Gcn::IsInteger(tsharp.GetNumberFmt());
        out.is_storage = desc.is_written;
        out.num_conversion = tsharp.GetNumberConversion();
        out.num_bindings = desc.NumBindings(program);
        if (out.is_storage) {
            out.dst_select = tsharp.DstSelect();
        } else {
            out.is_srgb = tsharp.GetNumberFmt() == ::Gcn::NumberFormat::Srgb;
        }
    }
    static void FillFmask(FMaskSpecialization& out, ::Gcn::Image tsharp) {
        out.height = tsharp.height;
        out.width = tsharp.width;
    }
    static void FillSampler(SamplerSpecialization& out, ::Gcn::Sampler ssharp) {
        out.force_degamma = ssharp.force_degamma;
        out.force_unnormalized = ssharp.force_unnormalized;
    }

    /// bbport: whether `*this == StageSpecialization(info_, rt, profile_, start_)`, without
    /// building the right side (no copies; the first difference ends it): building and comparing
    /// it was ~11 % of the GPU command thread on the Steam Deck. `fetch`: the info's parsed fetch
    /// shader (Gcn::ParseFetchShaderRef), null without one. `capture`: keep the V#s resolved
    /// here for the ring copies and vertex-stream notes (DrawSharps). Not for tessellation
    /// stages (their runtime info comes from a constant buffer).
    [[nodiscard]] bool Matches(const Info& program, const RuntimeInfo& runtime,
                               const Profile& profile, Backend::Bindings start_bindings,
                               const Gcn::FetchShaderData* fetch_shader,
                               DrawSharps* snapshot = nullptr) const {
        if (!Valid()) {
            return false;
        }
        DrawSharps::StageSharps* sharp_buffers = nullptr;
        DrawSharps::StageSharps* sharp_attribs = nullptr;
        if (snapshot) {
            sharp_buffers = &snapshot->Buffers(program);
            if (program.sw_stage == SwStage::Vertex && fetch_shader) {
                sharp_attribs = &snapshot->vertex_attributes;
            }
        }
        size_t attrib_count = 0;
        if (program.sw_stage == SwStage::Vertex && fetch_shader) {
            for (const auto& attr : fetch_shader->attributes) {
                VsAttribSpecialization entry{};
                const auto vsharp = attr.GetSharp(program);
                // Every slot, including a null V#: the snapshot is reused by index and a slot
                // left out would keep the previous draw's sharp.
                if (sharp_attribs && attrib_count < sharp_attribs->sharps.size()) {
                    sharp_attribs->sharps[attrib_count] = vsharp;
                }
                if (vsharp) {
                    FillVsAttrib(entry, attr, vsharp, runtime);
                }
                if (attrib_count >= vs_attribs.size() || !(vs_attribs[attrib_count] == entry)) {
                    return false;
                }
                ++attrib_count;
            }
        }
        if (attrib_count != vs_attribs.size() ||
            !AbiV2::RuntimeInfoEquals(runtime_info, runtime) ||
            fetch_shader_data.has_value() != (fetch_shader != nullptr) ||
            (fetch_shader && !(*fetch_shader_data == *fetch_shader))) {
            return false;
        }
        if (sharp_attribs) {
            sharp_attribs->info = &program;
            sharp_attribs->count = static_cast<u32>(attrib_count);
            sharp_attribs->valid = true;
        }
        if (fmasks.size() != program.fmasks.size() ||
            buffers.size() != program.buffers.size() || images.size() != program.images.size() ||
            samplers.size() != program.samplers.size()) {
            return false;
        }
        bool any_fmask_bound = false; // the other side's bitset is not empty
        for (size_t i = 0; i < fmasks.size(); ++i) {
            FMaskSpecialization entry{};
            if (const auto tsharp = program.fmasks[i].GetSharp(program)) {
                FillFmask(entry, tsharp);
                any_fmask_bound = true;
            }
            if (!(fmasks[i] == entry)) {
                return false;
            }
        }
        // The engine's own buffers (flat buffer, page table, fault buffer, clip planes) carry no
        // sharp and so are not in `bitset`, but bind from `start`; user data slots do too. Only a
        // stage with no resources at all can be reused whatever its start bindings. Based on
        // yharnam-pc@17edac0 by Edouard Durand, GPL-2.0-or-later.
        if (!any_fmask_bound && bitset.none() && buffers.empty() && images.empty() &&
            samplers.empty() && fmasks.empty() && info->ud_mask.NumRegs() == 0 &&
            program.ud_mask.NumRegs() == 0) {
            return true;
        }
        if (start != start_bindings) {
            return false;
        }
        for (size_t i = 0; i < buffers.size(); ++i) {
            const auto& desc = program.buffers[i];
            const auto vsharp = desc.GetSharp(program);
            if (sharp_buffers) {
                sharp_buffers->sharps[i] = vsharp;
            }
            if (vsharp) {
                BufferSpecialization entry{};
                FillBuffer(entry, desc, vsharp, profile, program.pgm_hash);
                if (buffers[i] != entry) {
                    return false;
                }
            }
        }
        // The samplers must match below: without degamma here, there is none there either.
        const bool srgb_matters = SrgbMatters();
        for (size_t i = 0; i < images.size(); ++i) {
            const auto& desc = program.images[i];
            if (const auto tsharp = desc.GetSharp(program)) {
                ImageSpecialization entry{};
                FillImage(entry, desc, tsharp, program);
                if (!srgb_matters) {
                    entry.is_srgb = images[i].is_srgb;
                }
                if (images[i] != entry) {
                    return false;
                }
            }
        }
        for (size_t i = 0; i < samplers.size(); ++i) {
            SamplerSpecialization entry{};
            if (const auto ssharp = program.samplers[i].GetSharp(program)) {
                FillSampler(entry, ssharp);
            }
            if (samplers[i] != entry) {
                return false;
            }
        }
        if (sharp_buffers) {
            sharp_buffers->info = &program;
            sharp_buffers->count = static_cast<u32>(buffers.size());
            sharp_buffers->valid = true;
        }
        return true;
    }

    template <typename SpecList, typename DescList, typename Apply>
    void ForEachSharp(SpecList& specs, DescList& descriptors, Apply&& apply) {
        for (const auto& descriptor : descriptors) {
            auto& entry = specs.emplace_back();
            const auto bound_sharp = descriptor.GetSharp(*info);
            if (!bound_sharp) {
                continue;
            }
            apply(entry, descriptor, bound_sharp);
        }
    }

    template <typename SpecList, typename DescList, typename Apply>
    void ForEachSharp(u32& slot, SpecList& specs, DescList& descriptors, Apply&& apply) {
        for (const auto& descriptor : descriptors) {
            auto& entry = specs.emplace_back();
            const auto bound_sharp = descriptor.GetSharp(*info);
            if (!bound_sharp) {
                ++slot;
                continue;
            }
            bitset.set(slot);
            ++slot;
            apply(entry, descriptor, bound_sharp);
        }
    }

    [[nodiscard]] bool Valid() const {
        return info != nullptr;
    }

    bool operator==(const StageSpecialization& rhs) const {
        if (!Valid() || !rhs.Valid() || buffers.size() != rhs.buffers.size() ||
            images.size() != rhs.images.size() || samplers.size() != rhs.samplers.size() ||
            fmasks.size() != rhs.fmasks.size()) {
            return false;
        }

        if (vs_attribs != rhs.vs_attribs || fmasks != rhs.fmasks ||
            fetch_shader_data != rhs.fetch_shader_data ||
            !AbiV2::RuntimeInfoEquals(runtime_info, rhs.runtime_info)) {
            return false;
        }

        // Without resources the start bindings (which follow the other stages) do not matter;
        // the other side's engine buffers still bind from its start, and user data slots are
        // counted from it too. Based on yharnam-pc@17edac0 by Edouard Durand, GPL-2.0-or-later.
        if (bitset.none() && rhs.bitset.none() && buffers.empty() && images.empty() &&
            samplers.empty() && fmasks.empty() && info->ud_mask.NumRegs() == 0 &&
            rhs.info->ud_mask.NumRegs() == 0) {
            return true;
        }

        if (start != rhs.start) {
            return false;
        }

        u32 slot{};
        for (size_t i = 0; i < buffers.size(); ++i) {
            const bool bound = rhs.bitset[slot++];
            if (bound && !(buffers[i] == rhs.buffers[i])) {
                return false;
            }
        }
        for (size_t i = 0; i < images.size(); ++i) {
            const bool bound = rhs.bitset[slot++];
            if (bound && !(images[i] == rhs.images[i])) {
                return false;
            }
        }

        return std::ranges::equal(samplers, rhs.samplers);
    }

    void Serialize(Serialization::Archive& archive) const;
    bool Deserialize(Serialization::Archive& archive);
};

} // namespace Shader
