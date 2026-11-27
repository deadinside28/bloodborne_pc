// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "common/types.h"
#include "vulkan/vk_common.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

class Instance;
class Scheduler;

/// Per-pass BDA uniform buffer holding the current scene pass's NDC sub-pixel jitter
/// (vec2<f32> at offset 0). V2 scene vertex shaders (Scene3D / Skybox, !clip_disabled)
/// load this offset by replayable device address and add `ndc * gl_Position.w` to
/// `gl_Position.xy` strictly after object motion captures the unjittered clip position.
class V2JitterShader {
public:
    [[nodiscard]] static bool Enabled() noexcept;
    [[nodiscard]] static u64 BufferAddress() noexcept;

    explicit V2JitterShader(const Instance& instance);
    ~V2JitterShader();

    V2JitterShader(const V2JitterShader&) = delete;
    V2JitterShader& operator=(const V2JitterShader&) = delete;

    /// Converts a viewport pixel offset `(px, py)` into the equivalent NDC clip-space shift.
    [[nodiscard]] static std::array<float, 2> ComputeNdcJitter(
        std::array<float, 2> pixel_jitter, float xscale, float yscale,
        std::array<float, 2> target_scale) noexcept;

    /// Updates the uniform buffer before a new render pass begins when `ndc_jitter` differs
    /// from the last recorded value (or unconditionally when `force_write` is true on a worker).
    void UpdatePassJitter(Scheduler& scheduler, std::array<float, 2> ndc_jitter, bool force_write);

    /// Invalidates the per-recording-thread deduplication cache after worker/stream handoffs.
    void InvalidateCache() noexcept {
        cached_valid_ = false;
    }

private:
    bool CreateUniformBuffer();

    const Instance& instance_;
    vk::Buffer buffer_{};
    VmaAllocation allocation_{};
    VkDeviceMemory memory_{};
    u64 address_ = 0;
    std::array<float, 2> cached_ndc_{};
    bool cached_valid_ = false;
};

} // namespace Vulkan
