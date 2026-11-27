// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_EMULATE_NV_LIMITS, the "as on NVIDIA" mode on an AMD GPU. NVIDIA hardware is not
// available to the project, so the port's NVIDIA-only branches are exercised here: the driver
// identity, alignments and format features of BB_IMITATE_NVIDIA, its memory path, the 32-lane
// subgroup every NVIDIA GPU has, and no VK_AMD_* extensions (VK_AMD_device_coherent_memory is
// kept, see below). What the AMD driver cannot do (force
// 32 lanes in the vertex-class stages) stays as it is and is printed; see docs/ENVIRONMENT.md.
#pragma once

#include <string_view>

namespace Vulkan::NvEmulation {

/// BB_EMULATE_NV_LIMITS=1 is NVIDIA's Pascal profile: the port's barycentric extension
/// (VK_KHR_fragment_shader_barycentric) is missing too, as on a GTX 1060, so the shader paths
/// for a host without any fragment barycentrics are the ones exercised. `=turing` is the
/// Turing-and-later profile: VK_KHR_fragment_shader_barycentric is kept, the AMD-only
/// VK_AMD_shader_explicit_vertex_parameter is not, which is what RADV (and Intel) give, so the
/// KHR manual-interpolation branch runs on this GPU.
enum class LimitsMode : unsigned char {
    Off,
    Pascal,
    Turing,
};

/// The mode BB_EMULATE_NV_LIMITS selects (the variable is read once). Turing also turns
/// BB_IMITATE_NVIDIA on, like Pascal does.
[[nodiscard]] LimitsMode Mode();

/// Whether the emulation is on (BB_EMULATE_NV_LIMITS=1 or =turing). It turns BB_IMITATE_NVIDIA
/// on, overriding a contrary value with a line in the log: the driver ID, the alignments, the
/// missing format features and the guest-memory path are that mode's.
[[nodiscard]] bool Enabled();

/// Whether VK_KHR_fragment_shader_barycentric survives the emulation: only in the Turing mode.
/// A real Pascal card does not have it; a Turing card does.
[[nodiscard]] bool BarycentricsKept();

/// Whether the emulation hides this device extension: every VK_AMD_* one (VK_AMD_buffer_marker,
/// VK_AMD_shader_ballot, ... are absent on NVIDIA's driver). VK_AMD_device_coherent_memory is
/// kept: BB_IMITATE_NVIDIA turns BB_GUEST_UNCACHED on, and the guest-memory chunk types it asks
/// for are how AMD's dma-buf reads are made to cost what NVIDIA's host-memory reads cost. It is
/// not a shader capability and no renderer path branches on it.
[[nodiscard]] bool ExtensionMissing(std::string_view name);

} // namespace Vulkan::NvEmulation
