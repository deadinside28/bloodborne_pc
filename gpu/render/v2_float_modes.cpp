// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_float_modes.h"

#include <iterator>

namespace Vulkan::ShaderV2 {

GcnV2::Spirv::FloatModes MakeFloatModes(::Gcn::FpDenormMode denorm_mode32,
                                        ::Gcn::FpDenormMode denorm_mode16_64,
                                        ::Gcn::FpRoundMode round_mode32,
                                        ::Gcn::FpRoundMode round_mode16_64,
                                        const Shader::Profile& profile, bool uses_fp16,
                                        bool uses_fp64) {
    using enum ::Gcn::FpDenormMode;
    using enum ::Gcn::FpRoundMode;
    GcnV2::Spirv::FloatModes modes;
    // The old backend declares no preserve mode for fp32: SPIR-V's default is preserve, and GCN's
    // remaining fp32 modes (in-flush/out-allow) have no execution mode.
    modes.denorm_flush32 =
        denorm_mode32 == InOutFlush && profile.support_fp32_denorm_flush;
    modes.round_to_zero32 = round_mode32 == ToZero && profile.support_fp32_round_to_zero;
    // The fp16/fp64 modes are independent only on a device that says so; otherwise they must
    // agree with fp32's, and the old backend skips them when they do not.
    if ((uses_fp16 || uses_fp64) &&
        (denorm_mode16_64 == denorm_mode32 || profile.supports_denorm_behavior_independence)) {
        if (denorm_mode16_64 == InOutFlush) {
            modes.denorm_flush16 = profile.support_fp16_denorm_flush;
            modes.denorm_flush64 = profile.support_fp64_denorm_flush;
        } else if (denorm_mode16_64 == InOutAllow) {
            modes.denorm_preserve16 = profile.support_fp16_denorm_preserve;
            modes.denorm_preserve64 = profile.support_fp64_denorm_preserve;
        }
    }
    if ((uses_fp16 || uses_fp64) &&
        (round_mode16_64 == round_mode32 || profile.supports_rounding_mode_independence) &&
        round_mode16_64 == ToZero) {
        // The old backend declares the width only when the program uses that type (the denorm
        // modes above are declared as the register pair does, both widths together).
        modes.round_to_zero16 = uses_fp16 && profile.support_fp16_round_to_zero;
        modes.round_to_zero64 = uses_fp64 && profile.support_fp64_round_to_zero;
    }
    // The old backend declares this for every module of a device that supports it, and for the
    // used widths only (there is no point in telling the driver about an unused type).
    modes.signed_zero_inf_nan16 =
        uses_fp16 && profile.support_fp16_signed_zero_inf_nan_preserve;
    modes.signed_zero_inf_nan32 = profile.support_fp32_signed_zero_inf_nan_preserve;
    modes.signed_zero_inf_nan64 =
        uses_fp64 && profile.support_fp64_signed_zero_inf_nan_preserve;
    return modes;
}

u64 FloatModesHash(const GcnV2::Spirv::FloatModes& modes) noexcept {
    const bool bits[] = {
        modes.denorm_flush32,   modes.denorm_flush16,     modes.denorm_flush64,
        modes.denorm_preserve16, modes.denorm_preserve64, modes.round_to_zero32,
        modes.round_to_zero16,   modes.round_to_zero64,   modes.signed_zero_inf_nan16,
        modes.signed_zero_inf_nan32, modes.signed_zero_inf_nan64,
    };
    u64 hash = 0;
    for (u32 i = 0; i < std::size(bits); ++i) {
        hash |= u64(bits[i]) << i;
    }
    return hash;
}

} // namespace Vulkan::ShaderV2
