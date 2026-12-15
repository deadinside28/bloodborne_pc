// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: render-side V# binding helpers extracted from BufferCache and Rasterizer (null V#
// buffer, formatted in-place sync, writable in-place bind/bookkeeping, set-0 robustness gate,
// and exact TCS hull-factor elision accounting).
#pragma once

#include <span>
#include <utility>

#include "common/types.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

namespace Shader {
struct Info;
} // namespace Shader

namespace VideoCore {
class BufferCache;
struct Buffer;
} // namespace VideoCore

namespace Vulkan {
class Instance;
class Pipeline;
namespace ShaderV2 {
struct DescriptorBinding;
} // namespace ShaderV2
} // namespace Vulkan

namespace Vulkan::VsharpBind {

/// True on the calling thread while BindWritableInPlace is resolving a writable v2 V# (separate
/// from BufferCache::force_writes_in_place so the native copy shader keeps its baseline path).
[[nodiscard]] bool IsVsharpWriteInPlace() noexcept;

/// True when set-0 StorageBuffer slots may bind VK_NULL_HANDLE for null/zero-size V#s (requires
/// BB_V2_VSHARP_FMT_NULL=1 and robustBufferAccess2 + nullDescriptor).
[[nodiscard]] bool CanBindSet0Null(const Instance& instance);

/// Shared 64-byte zeroed device-addressable buffer for null/zero-size V# table entries.
[[nodiscard]] const VideoCore::Buffer* NullVsharpBuffer(const Instance& instance);

/// Releases the shared NullVsharpBuffer owned by `instance` before VMA allocator destruction.
void ReleaseNullVsharp(const Instance* instance);

/// Synchronizes HTile or tiled VRAM image aliases before reading a formatted V# in place.
bool SyncFormattedInPlace(VideoCore::BufferCache& cache, const VideoCore::Buffer* buffer, u64 offset,
                          VAddr address, u32 size,
                          std::pair<const VideoCore::Buffer*, u64>* vram_copy = nullptr);

/// Bookkeeping for a writable V# bound directly in place via RingDirect (drops shadows, marks
/// dynamic/write-tick/free-check, and suppresses stale VRAM promotion).
void OnWritableInPlaceBind(VideoCore::BufferCache& cache, VAddr address, u64 size);

/// Binds a writable V# on Stage B with force_writes_in_place=true and vsharp_write_in_place=true
/// (demoting any VRAM mirror and keeping guest memory blocks in place).
[[nodiscard]] std::pair<const VideoCore::Buffer*, u64> BindWritableInPlace(
    VideoCore::BufferCache& cache, VAddr address, u64 size, bool is_texel);

/// Predicate for a store-only Hull (TCS) tess-factor V# whose stores lower directly to
/// gl_TessLevelOuter/Inner with no BufferVar reads, atomics, formatted ops, or StorageBuffer.
[[nodiscard]] bool IsElidedHullFactorResource(const GcnV2::Plan::Resource& resource,
                                              GcnV2::Spirv::Stage stage) noexcept;

/// Whether a v2 pipeline stage needs StorageBuffer descriptors / v2_storage_buffer_stages bit.
[[nodiscard]] bool StageNeedsStorageBuffers(
    std::span<const ShaderV2::DescriptorBinding> stage_descriptors, const Shader::Info& stage_info,
    bool vsharp_writable_on);

/// Records per-draw TCS factor elision statistics from the pipeline's compiled v2 count.
void NoteDrawBind(const Pipeline& pipeline);

} // namespace Vulkan::VsharpBind
