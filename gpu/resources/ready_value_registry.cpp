// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: BB_READY_VALUE_REGISTRY=shadow selects the by-value registry's shadow mode.
#include "resources/ready_value_registry.h"

#include <cstring>

#include "shim/bb_env.h"

namespace BbResources::ReadyValues {

RegistryMode Mode() noexcept {
    static const RegistryMode mode = [] {
        const char* value = bb_env("BB_READY_VALUE_REGISTRY");
        if (value == nullptr || value[0] == '\0' || std::strcmp(value, "0") == 0 ||
            std::strcmp(value, "off") == 0) {
            return RegistryMode::Off;
        }
        return RegistryMode::Shadow;
    }();
    return mode;
}

} // namespace BbResources::ReadyValues
