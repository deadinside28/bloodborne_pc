// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: render targets (CB/DB) of the draw being decoded, by base address. The command
// processor calls NoteDrawTargets once per changed register package; readers (admission workers)
// only look addresses up. Registration grows without evicting; a changed extent/format of the
// same address bumps the entry's generation.
#pragma once

#include <array>

#include "common/types.h"

namespace BbResources::ReadyValues {

struct DrawTargetDesc {
    u64 base = 0;
    u32 width = 0;
    u32 height = 0;
    u32 depth = 0;
    u32 format = 0;
    u8 kind = 0; ///< 0: color, 1: depth, 2: stencil
    u8 index = 0;

    [[nodiscard]] bool operator==(const DrawTargetDesc&) const = default;
};

struct DrawTargets {
    u32 count = 0;
    std::array<DrawTargetDesc, 9> targets{}; ///< 8 color buffers + depth
};

struct TargetInfo {
    u64 base = 0;
    u32 width = 0;
    u32 height = 0;
    u32 depth = 0;
    u32 format = 0;
    u8 kind = 0;
    u8 index = 0;
    u64 generation = 0;
};

/// Inserts or updates the targets. Returns true when the registry changed (a new address or a
/// new extent/format), so the caller can count register-package changes. Single writer: only the
/// command processor's decode thread calls this; FindTarget runs on the admission workers and the
/// table's per-stripe locks cover that reader. Do not call it from a second thread.
bool NoteDrawTargets(const DrawTargets& targets) noexcept;

[[nodiscard]] bool FindTarget(u64 base, TargetInfo& out) noexcept;
[[nodiscard]] u64 TargetGeneration() noexcept;
[[nodiscard]] u32 TargetCount() noexcept;
void ResetTargetsForUnitTest() noexcept;

} // namespace BbResources::ReadyValues
