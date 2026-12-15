// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, render slice: the shader metadata the renderer reads (Shader::Info) built
// from the v2 front end instead of the legacy translator. PipelineCache keeps one Info per
// program: the draw gate (ShaderV2::PairCompatible, StageImagesCompatible), the pipeline key
// (mrt_mask, depth) and the user-data push block all read it, and today it only exists because
// Shader::TranslateProgram (v1) filled it. This module is the v2-native replacement: decode, IR
// and the resource plan are run here, the plan's V#/T#/S# slots become the resource lists with
// the same flat-user-data sharp locations v1 uses, and the exports, inputs and feature flags are
// collected from the IR.
#pragma once

#include <span>

#include "common/types.h"

namespace Shader {
struct Info;
struct Profile;
struct RuntimeInfo;
} // namespace Shader

namespace Vulkan {

/// Populates `Shader::Info` metadata directly from `GcnV2` analysis + `ParseFetchShader` /
/// `ParseCopyShader` without invoking the legacy v1 `Shader::TranslateProgram`.
/// Returns false only if `code` fails `GcnV2` decode/IR build (`info.translation_failed = true`).
[[nodiscard]] bool PopulateInfoFromV2(Shader::Info& info, std::span<const u32> code,
                                      const Shader::RuntimeInfo& runtime_info,
                                      const Shader::Profile& profile);

} // namespace Vulkan
