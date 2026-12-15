// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: render-side V# binding helpers (see v2_vsharp_bind.h).
#include "render/v2_vsharp_bind.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

#include "buffers/buffer.h"
#include "buffers/buffer_cache.h"
#include "render/pipeline.h"
#include "render/shader_v2.h"
#include "render/v2_vsharp_inplace.h"
#include "shader/info.h"
#include "vulkan/instance.h"

namespace Vulkan::VsharpBind {
namespace {

thread_local bool vsharp_write_in_place = false;

struct BoolScopeGuard {
    bool& target;
    bool prev;
    explicit BoolScopeGuard(bool& slot, bool value) noexcept : target{slot}, prev{slot} {
        target = value;
    }
    ~BoolScopeGuard() {
        target = prev;
    }
    BoolScopeGuard(const BoolScopeGuard&) = delete;
    BoolScopeGuard& operator=(const BoolScopeGuard&) = delete;
};

std::mutex null_vsharp_mutex;
std::unique_ptr<VideoCore::Buffer> null_vsharp_storage;
std::atomic<VideoCore::Buffer*> null_vsharp_ptr{nullptr};
std::atomic<const Instance*> null_vsharp_owner{nullptr};

} // namespace

bool IsVsharpWriteInPlace() noexcept {
    return vsharp_write_in_place;
}

bool CanBindSet0Null(const Instance&) {
    return false;
}

const VideoCore::Buffer* NullVsharpBuffer(const Instance& instance) {
    if (null_vsharp_owner.load(std::memory_order_acquire) == &instance) {
        if (const auto* cached = null_vsharp_ptr.load(std::memory_order_acquire);
            cached != nullptr) {
            return cached;
        }
    }
    std::scoped_lock lk{null_vsharp_mutex};
    if (null_vsharp_storage && null_vsharp_owner.load(std::memory_order_relaxed) == &instance) {
        return null_vsharp_storage.get();
    }
    auto buffer = std::make_unique<VideoCore::Buffer>(
        instance, 0, 64, VideoCore::MemoryType::Stream, "bbport null vsharp");
    std::fill(buffer->mapped_data.begin(), buffer->mapped_data.end(), u8{0});
    buffer->Flush(0, buffer->mapped_data.size());
    null_vsharp_owner.store(&instance, std::memory_order_relaxed);
    null_vsharp_storage = std::move(buffer);
    null_vsharp_ptr.store(null_vsharp_storage.get(), std::memory_order_release);
    return null_vsharp_storage.get();
}

void ReleaseNullVsharp(const Instance* instance) {
    std::scoped_lock lk{null_vsharp_mutex};
    if (null_vsharp_owner.load(std::memory_order_relaxed) == instance) {
        null_vsharp_ptr.store(nullptr, std::memory_order_release);
        null_vsharp_owner.store(nullptr, std::memory_order_relaxed);
        null_vsharp_storage.reset();
    }
}

bool SyncFormattedInPlace(VideoCore::BufferCache& cache, const VideoCore::Buffer* buffer, u64 offset,
                          VAddr address, u32 size,
                          std::pair<const VideoCore::Buffer*, u64>* vram_copy) {
    return cache.SyncFormattedMemoryFromImage(buffer, offset, address, size, vram_copy);
}

void OnWritableInPlaceBind(VideoCore::BufferCache&, VAddr, u64) {}

std::pair<const VideoCore::Buffer*, u64> BindWritableInPlace(VideoCore::BufferCache& cache,
                                                             VAddr address, u64 size,
                                                             bool is_texel) {
    if (size == 0 || size > 0xFFFFFFFFull) {
        return {nullptr, 0};
    }
    const BoolScopeGuard force_guard{cache.force_writes_in_place, true};
    const BoolScopeGuard vsharp_guard{vsharp_write_in_place, true};
    return cache.ObtainBuffer(address, static_cast<u32>(size), true, is_texel);
}

bool IsElidedHullFactorResource(const GcnV2::Plan::Resource& resource,
                                GcnV2::Spirv::Stage stage) noexcept {
    return stage == GcnV2::Spirv::Stage::Hull &&
           resource.kind == GcnV2::Plan::ResourceKind::Buffer &&
           (resource.usage & (GcnV2::Plan::UsageLoad | GcnV2::Plan::UsageRead |
                              GcnV2::Plan::UsageAtomic | GcnV2::Plan::UsageFormatted)) == 0;
}

bool StageNeedsStorageBuffers(std::span<const ShaderV2::DescriptorBinding> stage_descriptors,
                              const Shader::Info& stage_info, bool vsharp_writable_on) {
    if (std::ranges::any_of(stage_descriptors, [](const auto& descriptor) {
            return descriptor.kind == ShaderV2::DescriptorKind::StorageBuffer;
        })) {
        return true;
    }
    if (vsharp_writable_on) {
        return false;
    }
    return std::ranges::any_of(stage_info.buffers, [](const auto& desc) {
        return !desc.IsSpecial() && desc.is_written;
    });
}

void NoteDrawBind(const Pipeline& pipeline) {
    if (const u32 elided = pipeline.V2ElidedTcsFactors(); elided != 0) {
        VsharpInPlace::NoteTcsFactorElided(elided);
    }
}

} // namespace Vulkan::VsharpBind
