// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, runtime binder: the image and sampler variants of one plan slot. The
// old path's BindTextures reads the T#/S# from the flattened user data, applies the rewrites
// the frontend recognized (sampler edits, cube), builds the view with ImageViewInfo and binds
// the sampler with the draw's bias. The v2 ABI binds the same objects, so the variant rules
// live here instead of inside the descriptor loop.
#pragma once

#include "common/types.h"
#include "gcn/sharps.h"

namespace Vulkan::V2BindImage {

/// An S# and the LOD bias to bind it with.
struct SamplerChoice {
    Gcn::Sampler sharp{};
    float extra_lod_bias = 0.0f;
};

/// The S# a v2 plan slot is bound with. `usage` and `sampler_edits` are the plan slot's
/// (GcnV2::Plan::Usage bits and SamplerEdit bits the shader made). A gather level zero slot
/// gets the point-filtered clone the four-sample lowering needs
/// (Plan::GatherLevelZeroSampler). The extra LOD bias the upscaler adds to scene textures is
/// kept off depth-compare samplers (the old path's BindSamplers does the same) and off the
/// gather clone, whose explicit LOD 0 must stay exact.
///
/// `surface_uv` is the descriptor's flag (every sample of the S# takes interpolated surface UVs):
/// a screen buffer, a LUT or a shadow map sampled through the same draw does not get the bias,
/// which would blur it instead of restoring detail.
[[nodiscard]] SamplerChoice PrepareSampler(u32 usage, u32 sampler_edits, Gcn::Sampler sharp,
                                           bool depth, float extra_lod_bias,
                                           bool surface_uv = true);

/// The view and layout a resolved guest image slot binds, after checking button-prompt
/// replacements and the active upscaler's UI/display redirect (the same precedence as the old
/// path's BindTextures). `overridden` says a host image took the guest image's place for this
/// draw, so the stage's descriptor-set skip memo must not replay it.
template <typename View, typename Layout>
struct SampledImageChoice {
    View view{};
    Layout layout{};
    bool overridden = false;
};

/// Resolves which view and layout one v2 image slot binds. Storage images always keep their guest
/// view; sampled images take a button-prompt atlas/icon view first (skipping `transit_guest`, as
/// BindTextures does), otherwise run `transit_guest` on the guest image and let the active
/// upscaler redirect a display-pass UI texture (`inf_redirect` before `upscaler_redirect`).
template <typename View, typename Layout, typename AtlasFn, typename IconFn, typename TransitFn,
          typename InfRedirectFn, typename UpscalerRedirectFn>
[[nodiscard]] SampledImageChoice<View, Layout> ResolveImageSlot(
    bool storage, bool prompts_active, u8 prompt_atlas, u8 prompt_icon, Layout prompt_layout,
    AtlasFn&& atlas_fn, IconFn&& icon_fn, TransitFn&& transit_guest, InfRedirectFn&& inf_redirect,
    UpscalerRedirectFn&& upscaler_redirect) {
    if (!storage && prompts_active) {
        if (prompt_atlas != 0) {
            if (View atlas = atlas_fn(); static_cast<bool>(atlas)) {
                return {atlas, prompt_layout, true};
            }
        }
        if (prompt_icon != 0) {
            if (View icon = icon_fn(); static_cast<bool>(icon)) {
                return {icon, prompt_layout, true};
            }
        }
    }
    auto [view, layout] = transit_guest();
    if (!storage) {
        if (inf_redirect(view, layout) || upscaler_redirect(view, layout)) {
            return {view, layout, true};
        }
    }
    return {view, layout, false};
}

/// Whether a memoized sampled-image slot may be replayed by V2SetSkip without running
/// BindV2Descriptors again (mirrors Rasterizer::TextureSetReusable). Even if the previous draw
/// bound the plain guest image (`!overridden`), a draw where prompts or an upscaler UI/display
/// redirect are now active must take the full bind path so the replacement view and its barrier
/// are recorded.
[[nodiscard]] constexpr bool StageImageReusable(bool cache_reusable, bool overridden,
                                                bool prompts_active, u8 prompt_atlas,
                                                u8 prompt_icon, bool upscaler_redirects,
                                                bool inf_redirects) noexcept {
    if (!cache_reusable || overridden) {
        return false;
    }
    if (prompts_active && (prompt_atlas != 0 || prompt_icon != 0)) {
        return false;
    }
    return !upscaler_redirects && !inf_redirects;
}

} // namespace Vulkan::V2BindImage
