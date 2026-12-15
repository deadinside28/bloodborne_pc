// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/pipeline_plain_upgrade.h"

#include <atomic>

#include "render/pipeline.h"
#include "render/pipeline_cache.h"
#include "render/shader_v2.h"
#include "shader/info.h"

namespace Vulkan {

u64 ReadyPublishGeneration(const Program* vertex, const Program* fragment) {
    const u64 vs = vertex != nullptr
        ? vertex->ready_publish_gen.load(std::memory_order_relaxed) : 0;
    const u64 ps = fragment != nullptr
        ? fragment->ready_publish_gen.load(std::memory_order_relaxed) : 0;
    return (vs << 32) | ps;
}

bool PlainUpgradeDue(u64& seen, u64 current) {
    if (seen == current) {
        return false;
    }
    seen = current;
    return true;
}

bool PlainUpgradeAdmissionDue(u64& asked, u64 slot_seq) {
    if (slot_seq == 0 || slot_seq == asked) {
        return false;
    }
    asked = slot_seq;
    return true;
}

bool PlainUpgradeAdmissionOpen(const GraphicsPipeline& pipeline, u64 vs_gate_state,
                               u64 ps_gate_state, ShaderV2::ReadyRefusal refusal) {
    // Only the admission refusal can be lifted by this draw's slot: a module or memory refusal
    // has no Ready variant to take, and the draw-time gates are asked by the full selection.
    // A warm-cache plain pipeline starts with Unknown until its refusal is recorded, so the
    // remembered selection's own refusal takes precedence when known.
    const ShaderV2::ReadyRefusal effective =
        refusal != ShaderV2::ReadyRefusal::Unknown ? refusal : pipeline.ReadyRefusal();
    if (pipeline.UsesReady() || effective != ShaderV2::ReadyRefusal::GateGnm) {
        return false;
    }
    // The draw-time gate asks admission only of the stages with Ready resources (sampled images
    // or samplers); an image-less stage is not in the scan's admitted set unless the optional
    // image-less mode published it, so requiring its admission would keep this trigger closed
    // for every image-less vertex stage. A stage without a state (the module found none) is
    // skipped as well.
    bool probed = false;
    for (const auto* stage : pipeline.GetStages()) {
        if (stage == nullptr) {
            continue;
        }
        const u32 sw_stage = u32(stage->sw_stage);
        const u64 state = sw_stage == u32(Shader::SwStage::Vertex)      ? vs_gate_state
                        : sw_stage == u32(Shader::SwStage::Fragment)    ? ps_gate_state
                                                                       : 0;
        if (state == 0 || !pipeline.StageHasReadyResources(sw_stage)) {
            continue;
        }
        probed = true;
    }
    return probed;
}

void PipelineCache::NoteReadyStagePublished(u64 pgm_hash, u32 sw_stage) {
    // The publication runs on the draw thread that owns program_cache (a Ready module compiled
    // by a draw-preparation worker is never published: ReadyModule skips the publish for it).
    const auto found = program_cache.find(pgm_hash);
    if (found == program_cache.end()) {
        return;
    }
    Program& program = *found->second;
    if (u32(program.info.sw_stage) != sw_stage) {
        return;
    }
    program.ready_publish_gen.fetch_add(1, std::memory_order_relaxed);
}

} // namespace Vulkan
