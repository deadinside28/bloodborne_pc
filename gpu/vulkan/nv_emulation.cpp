// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "vulkan/nv_emulation.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "shim/bb_env.h"

namespace Vulkan::NvEmulation {

LimitsMode Mode() {
    static const LimitsMode mode = [] {
        const char* const bine_value = bb_env("BB_EMULATE_NV_LIMITS");
        LimitsMode selected = LimitsMode::Off;
        if (bine_value != nullptr && std::strcmp(bine_value, "turing") == 0) {
            selected = LimitsMode::Turing;
        } else if (bb_env_on("BB_EMULATE_NV_LIMITS")) {
            selected = LimitsMode::Pascal;
        }
        if (selected == LimitsMode::Off) {
            return selected;
        }
        // Read before ImitateNvidia() in Instance::ReadProperties, so its one-shot initialisation
        // sees the variable and takes NVIDIA's driver ID, alignments and memory path. The flag is
        // documented as BB_IMITATE_NVIDIA plus NVIDIA's limits, so an explicit contrary value is
        // overridden: otherwise the 32-lane mode would run without the NVIDIA driver ID.
        const char* const bine_imitate = bb_env("BB_IMITATE_NVIDIA");
        if (bine_imitate != nullptr && bine_imitate[0] == '0') {
            std::printf("GPU: BB_EMULATE_NV_LIMITS=%s overrides BB_IMITATE_NVIDIA=%s\n",
                        bine_value, bine_imitate);
        }
        setenv("BB_IMITATE_NVIDIA", "1", 1);
        return selected;
    }();
    return mode;
}

bool Enabled() {
    return Mode() != LimitsMode::Off;
}

bool BarycentricsKept() {
    return Mode() == LimitsMode::Turing;
}

bool ExtensionMissing(std::string_view name) {
    constexpr std::string_view Kept = "VK_AMD_device_coherent_memory";
    return name.starts_with("VK_AMD_") && name != Kept;
}

} // namespace Vulkan::NvEmulation
