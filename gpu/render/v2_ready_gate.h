// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <string>
#include <vector>
#include "common/types.h"

namespace GcnV2::Ir { struct Program; }
namespace Vulkan::ShaderV2 { struct ReadyNestedSrtSpan; }

namespace Vulkan::V2Ready {
/// `flat_only`: the flat-read form of this module (BB_V2_READY_FLAT_ONLY, or the pulled module's
/// BB_V2_READY_PULL_FLAT_ONLY). The caller passes the form the module will be compiled with.
[[nodiscard]] u64 StageState(u64 state, u32 page_shift, bool allow_images, bool verify,
                             bool scene_mip_bias = false, bool multistage = false,
                             bool flat_only = false);
/// The initial live subset requires bounded, direct UD roots or proven library SRTs.
bool RootSpans(const GcnV2::Ir::Program& program, u16& mask,
               std::array<u32, 16>& bytes, std::string& reason,
               std::vector<ShaderV2::ReadyNestedSrtSpan>* nested_spans = nullptr,
               bool allow_nested = false);
}
