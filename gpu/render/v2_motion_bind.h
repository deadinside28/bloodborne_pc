// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the identity of an instance's world matrix for the object motion
// history (BB_V2_INSTANCE_MOTION). The CPU rebuilds the game's TRS matrices every frame, so the
// last bits of a static matrix change with the algebra order (1-3 ULP, +-0.0); quantizing the
// components keeps the hash stable while a real move (>= ~2 mm) still changes it
// (BB_V2_INSTANCE_QUANTIZE). Pure functions without Vulkan: tests/test_v2_universal_motion.cpp.
#pragma once

#include <cstdint>

namespace Vulkan::V2Motion {

/// Bytes of the 3x4 world matrix an instance record starts with (12 floats).
inline constexpr uint32_t InstanceMatrixBytes = 48;

/// BB_V2_INSTANCE_QUANTIZE (default on): the instance hashes are quantized. =0 keeps the raw
/// XXH3 of the matrix bytes, for comparison.
[[nodiscard]] bool InstanceQuantizeEnabled() noexcept;

/// The hash of one instance's world matrix (`matrix`, `bytes` readable, at least 48: the three
/// rows [R|t] of a 3x4; a 64-byte 4x4 record is accepted but only its 3x4 rows are hashed when
/// quantized, since the last row of an affine matrix carries no object identity). With
/// `quantize`, translation components
/// are rounded to 1/1024 and the 3x3 basis to 1/4096, and -0.0 is +0.0; a non-finite or
/// out-of-range component falls back to the raw bytes (no undefined rounding). Without it the
/// bytes are hashed as before.
[[nodiscard]] uint64_t HashInstanceMatrix(const void* matrix, uint32_t bytes,
                                          bool quantize) noexcept;

} // namespace Vulkan::V2Motion
