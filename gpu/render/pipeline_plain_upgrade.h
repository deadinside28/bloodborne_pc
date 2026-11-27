// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// BB_V2_READY_PLAIN_UPGRADE: a cached plain selection re-asks the Ready admission when a Ready
// variant for one of its stages was published after the selection was remembered. Without it a
// plain pipeline chosen while the scan had no admission for its stages keeps drawing on the old
// path for the rest of the session (the 3a-2 record admits ~99 % of those draws).
#pragma once
#include "common/types.h"
#include "render/shader_v2.h"
#include "shim/bb_env.h"

namespace Vulkan {

struct Program;
class GraphicsPipeline;

/// BB_V2_READY_PLAIN_UPGRADE=1 (read once; default off). False costs one cached-bool check per
/// remembered draw and no publication lookup.
inline bool PlainUpgradeWanted() {
    static const bool wanted = bb_env_on("BB_V2_READY_PLAIN_UPGRADE") != 0;
    return wanted;
}

/// The publication generation of a remembered selection's two stages, packed (vertex high,
/// fragment low). A new Ready variant published for a stage changes its half; the value lives in
/// the Program, so the draw-time check reads two hot fields.
[[nodiscard]] u64 ReadyPublishGeneration(const Program* vertex, const Program* fragment);

/// True when a Ready variant was published since `seen` was taken. Then `seen` names the current
/// generation, so the caller runs the full selection once and the next hit is cheap again.
bool PlainUpgradeDue(u64& seen, u64 current);

/// True when a per-draw admission probe should run for this plain variant: the draw holds an
/// admission slot and it is not the one the last probe ran on (`asked` is updated, so the same
/// slot is never asked twice; a refused slot is memoized the same as an open one).
bool PlainUpgradeAdmissionDue(u64& asked, u64 slot_seq);

/// True when this draw's own admission slot already names every v2 stage of a plain pipeline that
/// carries the gnm_unadmitted refusal: the full selection can then take the cached Ready variant
/// and its gate passes. This is the per-draw half of the upgrade (the publication generation
/// above catches the other order: a Ready variant published after the plain pipeline was
/// remembered); the probe does not count as an admission refusal. The gate states are the ones
/// the variant remembered (V2Ready::StageState), so a plain hit only compares them.
[[nodiscard]] bool PlainUpgradeAdmissionOpen(
    const GraphicsPipeline& pipeline, u64 vs_gate_state, u64 ps_gate_state,
    ShaderV2::ReadyRefusal refusal = ShaderV2::ReadyRefusal::Unknown);

} // namespace Vulkan
