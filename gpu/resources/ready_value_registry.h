// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_READY_VALUE_REGISTRY — the by-value T#/S# registry's one switch. "shadow" runs the
// registry beside the existing command-processor scan and compares the two derivations; off
// (the default) makes every registry entry point return after a cached-bool check, so the scan
// does no table work and its decisions cannot change.
#pragma once

#include "common/types.h"

namespace BbResources::ReadyValues {

enum class RegistryMode : u8 {
    Off = 0,
    Shadow,
};

[[nodiscard]] RegistryMode Mode() noexcept;

[[nodiscard]] inline bool ShadowEnabled() noexcept {
    return Mode() == RegistryMode::Shadow;
}

/// Render-target registration in the command processor is part of the shadow run.
[[nodiscard]] inline bool TargetsWanted() noexcept {
    return Mode() != RegistryMode::Off;
}

} // namespace BbResources::ReadyValues
