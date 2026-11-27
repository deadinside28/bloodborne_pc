// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>

#include "render/pipeline_cache.h"
#include "render/shader_v2.h"
#include "shader/abi_v2/ready.h"

namespace Vulkan {

inline void ResetV2Selection(PipelineSelection& selection) {
    selection.graphics_key.v2_stages = 0;
    selection.v2_descriptors.fill(nullptr);
    selection.v2_motion.fill(nullptr);
    selection.v2_upscale.fill({});
    selection.v2_backing = {};
    selection.v2_mod_push = false;
    selection.v2_table_draw_id = false;
    selection.v2_elided_tcs_factors = 0;
    selection.v2_mod_params = {};
    selection.v2_ready_stage_states.fill(0);
    selection.v2_ready_gate_states.fill(0);
    selection.v2_ready_root_masks.fill(0);
    selection.v2_ready_cpu_root_masks.fill(0);
    selection.v2_ready_const_only_root_masks.fill(0);
    selection.v2_ready_root_bytes = {};
    selection.v2_ready_force_degamma.fill(false);
    selection.v2_ready_has_images = false;
    selection.v2_ready_scene_mip_bias = false;
    selection.ready_refusal = ShaderV2::ReadyRefusal::NotV2;
    selection.ready_refusal_stage = 0xFF;
    selection.ready_refusal_detail = 0;
}

inline void RecordReadyAttemptRefusal(PipelineSelection& selection, bool motion, bool indirect,
                                      bool has_injection) {
    if (motion && !ShaderV2::ReadyMotionWanted()) {
        selection.ready_refusal = ShaderV2::ReadyRefusal::Motion;
    } else if (indirect) {
        selection.ready_refusal = ShaderV2::ReadyRefusal::Indirect;
    } else if (has_injection) {
        selection.ready_refusal = ShaderV2::ReadyRefusal::Injection;
    } else {
        selection.ready_refusal = ShaderV2::ReadyRefusal::RowTessellation;
    }
    selection.ready_refusal_stage = u32(Shader::SwStage::Vertex);
}

inline void RecordReadyModuleRefusal(PipelineSelection& selection, Shader::SwStage stage,
                                     ShaderV2::ReadyRefusal refusal, u64 module_key) {
    selection.ready_refusal = refusal;
    selection.ready_refusal_stage = u32(stage);
    selection.ready_refusal_detail =
        u8(ShaderV2::ReadyResourceDetailOf(ShaderV2::ModuleRefusal(module_key)));
}

inline void BindV2StageModule(PipelineSelection& selection, u32 slot, const V2ProgramModule& mod,
                              u64 mod_key, u64 old_hash, bool ready, bool copy_nested_srts) {
    selection.modules[slot] = mod.module;
    selection.graphics_key.stage_hashes[slot] = mod_key;
    selection.v2_backing[slot] = old_hash;
    selection.v2_descriptors[slot] = &mod.descriptors;
    selection.v2_motion[slot] = &mod.motion;
    selection.v2_upscale[slot] = mod.upscale;
    if (ready) {
        selection.v2_ready_stage_states[slot] = mod.stage_state;
        selection.v2_ready_root_masks[slot] = mod.ready_root_mask;
        selection.v2_ready_cpu_root_masks[slot] = mod.ready_cpu_root_mask;
        selection.v2_ready_const_only_root_masks[slot] = mod.ready_const_only_root_mask;
        selection.v2_ready_root_bytes[slot] = mod.ready_root_bytes;
        if (copy_nested_srts) {
            selection.v2_ready_nested_srts[slot] = mod.ready_nested_srts;
        }
        selection.v2_ready_force_degamma[slot] = mod.ready_force_degamma;
        selection.v2_ready_has_images |= !mod.ready_resources.empty();
    }
}

struct ChosenStagePublishItem {
    u32 stage = 0;
    const V2ProgramModule* mod = nullptr;
    u64 state = 0;
    u64 pgm_addr = 0;
    bool pulled = false;
};

inline void PublishChosenV2Stages(const PipelineSelection&, bool, u32,
                                  std::span<const ChosenStagePublishItem>, bool, bool, bool) {}

} // namespace Vulkan
