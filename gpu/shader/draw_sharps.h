// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the V#s of the draw being selected. The pipeline selection compares a stage's
// specialization against the draw's resources (StageSpecialization::Matches) and so resolves
// every buffer's and vertex attribute's V# from the flattened user data; the constant ring's
// copies (CollectRingBindings) and the vertex-stream notes (PostDraw) then read the same ones
// again. With BB_VSHARP_SNAPSHOT the selection's reads fill this per-thread snapshot and
// those two use it instead (the Steam Deck takes the remembered selection for 97 % of the
// draws, so nothing else has resolved them).
#pragma once

#include <array>
#include <memory>

#include "shim/bb_env.h"
#include "shader/info.h"

namespace Shader {

struct DrawSharps {
    struct StageSharps {
        const Info* info = nullptr; ///< the stage whose user data these were read from
        u32 count = 0;
        bool valid = false;
        std::array<::Gcn::Buffer, NUM_BUFFERS> sharps{};
    };

    std::array<StageSharps, static_cast<size_t>(SwStage::NumLogicalStages)> stages{};
    /// The vertex stage's fetch-shader attributes (their V#s are read from its user data too).
    StageSharps vertex_attributes{};

    void Reset() noexcept {
        for (auto& stage : stages) {
            stage.info = nullptr;
            stage.count = 0;
            stage.valid = false;
        }
        vertex_attributes.info = nullptr;
        vertex_attributes.count = 0;
        vertex_attributes.valid = false;
    }

    StageSharps& Buffers(const Info& info) noexcept {
        return stages[static_cast<size_t>(info.sw_stage)];
    }

    /// The stage's buffer V#s, if they were resolved for this draw from this very info.
    [[nodiscard]] const StageSharps* Buffers(const Info& info) const noexcept {
        const auto& stage = stages[static_cast<size_t>(info.sw_stage)];
        return stage.valid && stage.info == &info && stage.count == info.buffers.size() ? &stage
                                                                                         : nullptr;
    }

    [[nodiscard]] const StageSharps* Attributes(const Info& vertex) const noexcept {
        return vertex_attributes.valid && vertex_attributes.info == &vertex ? &vertex_attributes
                                                                            : nullptr;
    }
};

/// BB_VSHARP_SNAPSHOT (default on): use the selection's V#s instead of resolving them again.
inline bool DrawSharpsEnabled() {
    static const bool on = !bb_env_off("BB_VSHARP_SNAPSHOT");
    return on;
}

/// The snapshot of the selection running on this thread: graphics and compute selection may run
/// on different threads, and the snapshot belongs to the selection that the same thread packs.
/// It is allocated on first use: static TLS belongs to the guest thread's small stack area and
/// the snapshot is several KiB (then a guest thread started with too little TLS memory).
inline DrawSharps& CurrentDrawSharps() {
    static thread_local std::unique_ptr<DrawSharps> sharps;
    if (!sharps) {
        sharps = std::make_unique<DrawSharps>();
    }
    return *sharps;
}

} // namespace Shader
