// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The attachment formats and sample counts of a graphics pipeline, derived from the
// GraphicsPipelineKey alone: the pipeline's VkPipelineRenderingCreateInfo and a secondary command
// buffer's VkCommandBufferInheritanceRenderingInfo must name exactly the same formats, and the
// inference phase (BB_VK_GAME_SECONDARIES) cannot ask the texture cache for them.
#pragma once

#include <algorithm>
#include <array>
#include <span>

#include "common/logging/log.h"
#include "common/types.h"
#include "gcn/regs_targets.h"
#include "render/gcn_to_vk.h"
#include "render/pipeline.h"
#include "shader/ir/attribute.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
struct RenderState;

/// Storage the rendering structures point at; fill one, then hand it to the create/begin call.
/// Copying it invalidates the pointers, so it stays where it was filled (the copy hooks rebind
/// the AMD chain to the copy's own sample array).
struct PipelineRenderingFormats {
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats{};
    std::array<vk::SampleCountFlagBits, Gcn::NUM_COLOR_BUFFERS> color_samples{};
    vk::AttachmentSampleCountInfoAMD sample_counts{};
    vk::SampleCountFlagBits rasterization_samples{vk::SampleCountFlagBits::e1};
    u32 num_color_attachments = 0;
    /// The device can express per-attachment samples: the AMD chain is in the pNext of both
    /// structures (the pipeline's info always had it only then).
    bool mixed_depth_samples = false;
    vk::Format depth_format{vk::Format::eUndefined};
    vk::Format stencil_format{vk::Format::eUndefined};

    PipelineRenderingFormats() = default;
    PipelineRenderingFormats(const PipelineRenderingFormats& other) {
        *this = other;
    }
    /// The sample-chain pointer names the source's array; a copy must name its own
    /// (BB_VK_GAME_SECONDARIES copies a pass's formats into its recording thread's storage).
    PipelineRenderingFormats& operator=(const PipelineRenderingFormats& other) {
        if (this == &other) {
            return *this;
        }
        color_formats = other.color_formats;
        color_samples = other.color_samples;
        sample_counts = other.sample_counts;
        rasterization_samples = other.rasterization_samples;
        num_color_attachments = other.num_color_attachments;
        mixed_depth_samples = other.mixed_depth_samples;
        depth_format = other.depth_format;
        stencil_format = other.stencil_format;
        sample_counts.pColorAttachmentSamples = color_samples.data();
        return *this;
    }

    /// The pipeline's rendering info (pNext chain included; use while `this` is alive).
    [[nodiscard]] vk::PipelineRenderingCreateInfo PipelineCreateInfo() const noexcept;
    /// The dynamic rendering inheritance info of a secondary command buffer (flags are the
    /// caller's: they must equal the VkRenderingInfo flags without the secondary contents bit).
    [[nodiscard]] vk::CommandBufferInheritanceRenderingInfo
    InheritanceRenderingInfo(vk::RenderingFlags flags) const noexcept;
};

/// Fills `out` from the key's target registers: the same formats, sample counts and AMD mixed
/// sample chain the pipeline itself is created with. Templated so a test can pass a stand-in for
/// the device queries; the port calls the Instance overload below.
template <typename InstanceLike>
void FillPipelineRenderingFormatsImpl(const InstanceLike& instance, const GraphicsPipelineKey& key,
                                      PipelineRenderingFormats& out) {
    const auto depth_vk_format = GcnToVk::DepthFormat(key.z_format, key.stencil_format);
    const auto depth_format = instance.GetSupportedFormat(
        depth_vk_format, vk::FormatFeatureFlagBits2::eDepthStencilAttachment);
    out.num_color_attachments = key.num_color_attachments;
    for (u32 i = 0; i < key.num_color_attachments; ++i) {
        const auto& color = key.color_buffers[i];
        const auto format = instance.GetSupportedFormat(
            GcnToVk::SurfaceFormat(color.data_format, color.num_format),
            vk::FormatFeatureFlagBits2::eColorAttachment);
        if (!instance.IsFormatSupported(format, vk::FormatFeatureFlagBits2::eColorAttachment)) {
            LOG_WARNING(Render_Vulkan, "color buffer format {} does not support COLOR_ATTACHMENT_BIT",
                        vk::to_string(format));
        }
        out.color_formats[i] = format;
    }
    std::ranges::transform(key.color_samples, out.color_samples.begin(), [&instance](u8 samples) {
        return samples ? GcnToVk::NumSamples(samples, instance.GetColorSampleCounts())
                       : vk::SampleCountFlagBits::e1;
    });
    out.sample_counts = vk::AttachmentSampleCountInfoAMD{};
    out.sample_counts.colorAttachmentCount = key.num_color_attachments;
    out.sample_counts.pColorAttachmentSamples = out.color_samples.data();
    out.sample_counts.depthStencilAttachmentSamples =
        GcnToVk::NumSamples(key.depth_samples, instance.GetDepthSampleCounts());
    out.mixed_depth_samples = instance.IsMixedDepthSamplesSupported();
    const auto sample_counts = instance.GetColorSampleCounts() & instance.GetDepthSampleCounts();
    out.rasterization_samples = GcnToVk::NumSamples(key.num_samples, sample_counts);
    out.depth_format = key.z_format != Gcn::DepthBuffer::ZFormat::Invalid ? depth_format
                                                                        : vk::Format::eUndefined;
    out.stencil_format = key.stencil_format != Gcn::DepthBuffer::StencilFormat::Invalid
                             ? depth_format
                             : vk::Format::eUndefined;
}

/// The port's overload: the real device answers the format/sample queries.
void FillPipelineRenderingFormats(const Instance& instance, const GraphicsPipelineKey& key,
                                  PipelineRenderingFormats& out);

/// Masks filled formats by what the primary's rendering instance actually has: a colour slot
/// without a view and a missing depth or stencil name no format, and the rasterization sample
/// count follows only the attachments that remain. A secondary's inheritance info must repeat
/// exactly those (VUID-vkCmdExecuteCommands-pDepthAttachment-06774/-pStencilAttachment-06775,
/// -colorAttachmentCount/pColorAttachmentFormats).
void MaskInheritanceRenderingFormats(std::span<const bool> color_present, bool has_depth,
                                     bool has_stencil, PipelineRenderingFormats& out);

/// Whether a secondary's inheritance info, masked to the primary's live instance, still describes
/// the pipeline its key was created with: the same colour count and formats, depth and stencil,
/// and sample count. Also refuses when the live instance has a colour slot the key never named or
/// a depth/stencil the key never had: the inheritance cannot describe it (06019 for the colour
/// count), and the draw's pipeline was not created for it. False: replay the pass inline.
[[nodiscard]] bool InheritanceFormatsFit(const PipelineRenderingFormats& masked,
                                         const PipelineRenderingFormats& key_formats,
                                         u32 live_color_attachments, bool live_has_depth,
                                         bool live_has_stencil) noexcept;

/// The inheritance formats of a secondary that continues the pass whose live state is `state`
/// (the primary's state after its opening draw began the pass). False: the live instance lacks
/// an attachment the pipeline was created with, so the pass may not run in a secondary (the
/// inheritance would either not describe the primary, 06774/06775, or not the pipeline). `out` is
/// still filled with the masked formats.
[[nodiscard]] bool FillInheritanceRenderingFormats(const Instance& instance,
                                                   const GraphicsPipelineKey& key,
                                                   const RenderState& state,
                                                   PipelineRenderingFormats& out);

/// Whether two keys name the same rendering pass instance: the attachment formats, sample counts
/// and per-attachment samples a secondary's inheritance info repeats exactly
/// (VUID-vkCmdExecuteCommands-pCommandBuffers-06019). Every draw of one secondary pass must
/// answer true against the pass's first draw.
[[nodiscard]] inline bool SameRenderingFormats(const GraphicsPipelineKey& a,
                                               const GraphicsPipelineKey& b) noexcept {
    if (a.num_color_attachments != b.num_color_attachments || a.z_format != b.z_format ||
        a.stencil_format != b.stencil_format || a.num_samples != b.num_samples ||
        a.depth_samples != b.depth_samples || a.color_samples != b.color_samples) {
        return false;
    }
    for (u32 i = 0; i < a.num_color_attachments; ++i) {
        if (a.color_buffers[i].data_format != b.color_buffers[i].data_format ||
            a.color_buffers[i].num_format != b.color_buffers[i].num_format) {
            return false;
        }
    }
    return true;
}

} // namespace Vulkan
