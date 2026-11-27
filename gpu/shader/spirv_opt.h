// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport shader translator: BB_SHADER_OPT=1 runs SPIRV-Tools' -O passes over the translated
// module before it is compiled and cached (the A/B experiment of docs/SHADER_ABI_V2.ru.md step 0).
// A module the optimizer rejects or that is not valid afterwards stays as the translator made it.
#pragma once

#include <string>
#include <vector>

#include "common/types.h"

namespace Shader::SpirvOpt {

/// BB_SHADER_OPT=1 and the build has SPIRV-Tools (Linux builds from shell.nix).
[[nodiscard]] bool Enabled();

/// The module as-is on failure (the caller keeps it); `error` says why. `program` and
/// `permutation` name it for Failures() (0: unnamed, from a generated or unrecorded module).
bool Optimize(std::vector<u32>& spv, std::string* error, u64 program = 0,
              u64 permutation = 0);

/// The modules the optimizer left unchanged (invalid input/output, optimizer failure), for the
/// statistics run's sidecar list.
struct Failure {
    u64 program;
    u64 permutation;
    std::string reason;
};
std::vector<Failure> Failures();

/// The module (program hash, permutation hash) this process optimized successfully.
[[nodiscard]] bool WasOptimized(u64 program, u64 permutation);

/// Counters over the process (printed by the rebuild and the probe).
struct Counters {
    u64 optimized = 0;
    u64 failed = 0;      ///< the optimizer itself failed
    u64 invalid = 0;     ///< input or output did not pass spirv-val
    u64 nanoseconds = 0; ///< wall time of the successful Optimize calls (optimizer + validation)
};
Counters GetCounters();

} // namespace Shader::SpirvOpt
