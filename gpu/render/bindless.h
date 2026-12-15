// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport renderer, bindless (BB_V2_BINDLESS=1): the global set-1 sampled-image and sampler
// arrays. A view gets one slot per (view, layout): a layout change takes another element and
// writes its descriptor with the new layout instead of rewriting an element an in-flight
// command buffer may still name with the old one. A slot keeps its view until the view is
// destroyed, then it is retired at the current submission tick, its descriptor is cleared at
// once and its index is reused only once the GPU passed that tick. The allocation rules live in
// bindless_index_pool.h, without Vulkan.
#pragma once

#include "common/types.h"
#include "render/bindless_index_pool.h"
#include "shader/abi_v2/bindless.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

namespace Bindless {

/// BB_V2_BINDLESS=1: the mode is requested (the device support is a second gate).
[[nodiscard]] bool Requested();

/// Creates the set-1 layout, pool and descriptor set. False (and Available() stays false) when
/// the device lacks descriptor indexing, update-after-bind or the array limits. Called once by
/// the rasterizer before any v2 pipeline is compiled.
[[nodiscard]] bool Initialize(const Instance& instance);
[[nodiscard]] bool Available();
[[nodiscard]] vk::DescriptorSetLayout Layout();
[[nodiscard]] vk::DescriptorSet Set();

/// The slot of the view in `layout`, from the array of `kind`. 0 is the null element of every
/// array (a null image view and a plain fallback sampler), so an unreadable T#/S# still has a
/// valid index. `created` says a descriptor was written: a new view or another layout of one
/// already sampled. InvalidIndex when the array is full (the caller pushes 0).
[[nodiscard]] u32 AcquireImage(Shader::AbiV2::BindlessImageKind kind, u64 view_id,
                               vk::ImageView view, vk::ImageLayout layout, bool* created);
/// Host-owned replacement views (upscaler UI redirect, button prompts) have no TextureCache
/// ImageViewId: key them in a separate id range and retire them via ReleaseExternalView.
[[nodiscard]] u32 AcquireExternalImage(Shader::AbiV2::BindlessImageKind kind, vk::ImageView view,
                                       vk::ImageLayout layout, bool* created);
[[nodiscard]] u32 AcquireSampler(u64 key, vk::Sampler sampler);
/// The view/sampler is going away: retire its slots at the current tick and clear their
/// descriptors now (a destroyed handle must not stay in the set).
void ReleaseView(u64 view_id);
void ReleaseExternalView(vk::ImageView view);
void ReleaseSampler(vk::Sampler sampler);
/// Monotonic counter bumped whenever any view or sampler is released/evicted, allowing per-thread
/// memos to reuse acquired bindless indices and cached samplers without locking.
[[nodiscard]] u64 ReleaseEpoch() noexcept;
/// The submission tick the commands recorded now will signal, and the newest tick the GPU is
/// known to have reached (retired slots are reused between them).
void NotifyTick(u64 tick);
void NotifyGpuTick(u64 tick);
/// BB_BINDLESS_READY_TICK (on by default, =0 disables): Ready draws also keep the retire tick
/// current (RecordReadyBindings and PublishReadyResources call NotifyTick), and a view released
/// after the GPU finished its last submission keeps its descriptor until Collect clears it past
/// that tick.
[[nodiscard]] bool ReadyTickWanted();
/// Reads the timeline's progress and frees the slots the GPU passed (the presenter calls this
/// once per frame; the read is the semaphore's throttled one).
void PollGpu(Scheduler& scheduler);

} // namespace Bindless
} // namespace Vulkan
