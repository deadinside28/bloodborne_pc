// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/pipeline_rendering_formats.h"

#include <algorithm>

#include "common/logging/log.h"
#include "render/gcn_to_vk.h"
#include "render/pipeline.h"
#include "render/scheduler.h"
#include "vulkan/instance.h"

namespace Vulkan {

vk::PipelineRenderingCreateInfo PipelineRenderingFormats::PipelineCreateInfo() const noexcept {
    vk::PipelineRenderingCreateInfo info{};
    info.pNext = mixed_depth_samples ? &sample_counts : nullptr;
    info.colorAttachmentCount = num_color_attachments;
    info.pColorAttachmentFormats = color_formats.data();
    info.depthAttachmentFormat = depth_format;
    info.stencilAttachmentFormat = stencil_format;
    return info;
}

vk::CommandBufferInheritanceRenderingInfo
PipelineRenderingFormats::InheritanceRenderingInfo(vk::RenderingFlags flags) const noexcept {
    vk::CommandBufferInheritanceRenderingInfo info{};
    info.pNext = mixed_depth_samples ? &sample_counts : nullptr;
    info.flags = flags;
    info.colorAttachmentCount = num_color_attachments;
    info.pColorAttachmentFormats = color_formats.data();
    info.depthAttachmentFormat = depth_format;
    info.stencilAttachmentFormat = stencil_format;
    info.rasterizationSamples = rasterization_samples;
    return info;
}

void FillPipelineRenderingFormats(const Instance& instance, const GraphicsPipelineKey& key,
                                  PipelineRenderingFormats& out) {
    FillPipelineRenderingFormatsImpl(instance, key, out);
}

void MaskInheritanceRenderingFormats(std::span<const bool> color_present, const bool has_depth,
                                     const bool has_stencil, PipelineRenderingFormats& out) {
    // The primary's instance has the last word: a slot it left without a view, and a depth or
    // stencil it does not use, must be VK_FORMAT_UNDEFINED in the secondary's inheritance info.
    vk::SampleCountFlagBits samples = vk::SampleCountFlagBits::e1;
    for (u32 i = 0; i < out.num_color_attachments; ++i) {
        const bool present = i < color_present.size() && color_present[i];
        if (!present) {
            out.color_formats[i] = vk::Format::eUndefined;
            continue;
        }
        if (static_cast<u32>(out.color_samples[i]) > static_cast<u32>(samples)) {
            samples = out.color_samples[i];
        }
    }
    if (!has_depth) {
        out.depth_format = vk::Format::eUndefined;
    }
    if (!has_stencil) {
        out.stencil_format = vk::Format::eUndefined;
    }
    if (has_depth || has_stencil) {
        if (static_cast<u32>(out.sample_counts.depthStencilAttachmentSamples) >
            static_cast<u32>(samples)) {
            samples = out.sample_counts.depthStencilAttachmentSamples;
        }
    }
    out.rasterization_samples = samples;
}

bool InheritanceFormatsFit(const PipelineRenderingFormats& masked,
                           const PipelineRenderingFormats& key_formats,
                           const u32 live_color_attachments, const bool live_has_depth,
                           const bool live_has_stencil) noexcept {
    if (live_color_attachments != key_formats.num_color_attachments) {
        return false; // the live instance's VkRenderingInfo has another attachment count (06019)
    }
    if ((live_has_depth && key_formats.depth_format == vk::Format::eUndefined) ||
        (live_has_stencil && key_formats.stencil_format == vk::Format::eUndefined)) {
        return false; // the key's pipeline was not created for the live depth/stencil
    }
    if (masked.depth_format != key_formats.depth_format ||
        masked.stencil_format != key_formats.stencil_format ||
        masked.rasterization_samples != key_formats.rasterization_samples) {
        return false;
    }
    for (u32 i = 0; i < key_formats.num_color_attachments; ++i) {
        if (masked.color_formats[i] != key_formats.color_formats[i]) {
            return false;
        }
    }
    return true;
}

bool FillInheritanceRenderingFormats(const Instance& instance, const GraphicsPipelineKey& key,
                                     const RenderState& state, PipelineRenderingFormats& out) {
    FillPipelineRenderingFormats(instance, key, out);
    const PipelineRenderingFormats key_formats = out;
    std::array<bool, Gcn::NUM_COLOR_BUFFERS> color_present{};
    for (u32 i = 0; i < color_present.size(); ++i) {
        color_present[i] =
            i < state.num_color_attachments && bool(state.color_attachments[i].image_view);
    }
    MaskInheritanceRenderingFormats(color_present, state.depth_stencil_attachment.has_depth != 0,
                                    state.depth_stencil_attachment.has_stencil != 0, out);
    // A pipeline was created for the key's rendering info, and a draw may use it only inside a
    // pass instance with exactly those formats. When the primary's instance does not have one of
    // them (its depth is not attached, a colour slot is empty), the pass cannot be captured: the
    // inheritance would either lie (06774/06775) or break the draw's pipeline compatibility.
    return InheritanceFormatsFit(out, key_formats, state.num_color_attachments,
                                 state.depth_stencil_attachment.has_depth != 0,
                                 state.depth_stencil_attachment.has_stencil != 0);
}

} // namespace Vulkan
