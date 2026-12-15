// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: the FP execution modes a v2 module declares. The old backend's SetupFloatMode
// builds them from the stage's GCN denorm/round registers and the device's float-controls
// support; both v2 binders (graphics and compute) go through here, so the modules mean the same
// thing.
#pragma once

#include "gcn/regs_shader.h"
#include "shader/profile.h"
#include "shader/v2/spirv/spirv.h"

namespace Vulkan::ShaderV2 {

/// The modes of one stage: `denorm_mode16_64` is the register field GCN applies to both fp16 and
/// fp64 (COMPUTE_PGM_RSRC2/SPI_SHADER_PGM_RSRC1's FP_DENORM_MODE64), `uses_fp16`/`uses_fp64`
/// are the program's Info flags (the same ones the old backend reads).
[[nodiscard]] GcnV2::Spirv::FloatModes MakeFloatModes(
    ::Gcn::FpDenormMode denorm_mode32, ::Gcn::FpDenormMode denorm_mode16_64,
    ::Gcn::FpRoundMode round_mode32, ::Gcn::FpRoundMode round_mode16_64,
    const Shader::Profile& profile, bool uses_fp16, bool uses_fp64);

/// The modes are module content: a module key must mix them in so a program compiled under one
/// mode is never handed to a draw with another.
[[nodiscard]] u64 FloatModesHash(const GcnV2::Spirv::FloatModes& modes) noexcept;

} // namespace Vulkan::ShaderV2
