// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: the object-motion attachments of a graphics pipeline key. Split from
// pipeline_store.h so the pure checks can be tested without the Vulkan pipeline headers.
#pragma once

#include <span>

#include "common/types.h"
#include "shader/runtime_info.h"

namespace Gcn {
union Regs;
} // namespace Gcn

namespace Vulkan::PipelineStore {

/// PipelineCache::MotionPossible as a pure function of the register file: the draw may carry a
/// motion attachment only in a G-buffer pass (five or more bound targets, one-sample depth), with
/// a vertex-only stage and no FSR 1 (spatial upscaling reads no vectors). The recorder asks the
/// same question per draw to pick the directory's motion key bit.
[[nodiscard]] bool MotionPossibleFromRegs(const Gcn::Regs& regs) noexcept;

/// A pipeline key with the object-motion attachment must pair a fragment stage compiled with the
/// motion inputs (locations 30/31) and a vertex stage compiled with the motion outputs. A key from
/// before the vertex stage knew about motion (or a damaged merge) can pair them otherwise
/// (VUID-RuntimeSpirv-OpEntryPoint-08743). `nullptr` stands for an absent stage.
[[nodiscard]] bool MotionStagesConsistent(u32 key_motion,
                                          const Shader::RuntimeInfo* fragment,
                                          const Shader::RuntimeInfo* vertex);

/// Clears the color formats of the attachments between the targets the fragment stage exports and
/// the motion attachment. They are bound in the game's registers but not written: their targets
/// are left null in the render pass, so the pipeline must declare no format for them
/// (VUID-vkCmdDrawIndexed-dynamicRenderingUnusedAttachments-08912).
void ClearMotionGapFormats(u32 mrt_mask, bool motion,
                           std::span<Shader::PsColorBuffer> color_buffers);

} // namespace Vulkan::PipelineStore
