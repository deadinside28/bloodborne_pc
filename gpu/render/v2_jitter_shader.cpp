// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "render/v2_jitter_shader.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

#include "common/path_util.h"
#include "render/scheduler.h"
#include "shim/bb_env.h"
#include "vulkan/instance.h"

namespace Vulkan {
namespace {

constexpr vk::DeviceSize JitterBufferSize = 64;

std::atomic<u64> s_buffer_address{0};

struct ReplayAddressRecord {
    u32 magic = 0x534a3256u; // "V2JS"
    u32 vendor = 0;
    u32 device = 0;
    u32 driver = 0;
    std::array<u8, VK_UUID_SIZE> cache_uuid{};
    u64 size = 0;
    u64 buffer = 0;
    u64 memory = 0;
};

std::filesystem::path ReplayPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "v2_jitter_shader_address.bin";
}

ReplayAddressRecord ReplayIdentity(const Instance& instance) {
    const auto& p = instance.GetProperties();
    ReplayAddressRecord r{};
    r.vendor = p.vendorID;
    r.device = p.deviceID;
    r.driver = p.driverVersion;
    std::memcpy(r.cache_uuid.data(), p.pipelineCacheUUID.data(), VK_UUID_SIZE);
    r.size = JitterBufferSize;
    return r;
}

bool CreateVmaBuffer(const Instance& instance, vk::Buffer& buffer, VmaAllocation& allocation,
                     u64& address) {
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = JitterBufferSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkBuffer raw{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &raw, &allocation,
                        nullptr) != VK_SUCCESS) {
        return false;
    }
    buffer = raw;
    address = instance.GetDevice().getBufferAddress({.buffer = buffer});
    return address != 0;
}

bool CreateReplayBuffer(const Instance& instance, vk::Buffer& buffer, VkDeviceMemory& memory,
                        u64& address, u64& buffer_address, u64& memory_address) {
    const VkDevice device = instance.GetDevice();
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool replay = attempt == 0 && buffer_address != 0 && memory_address != 0;
        if (attempt == 1 && !(buffer_address != 0 && memory_address != 0)) {
            break;
        }
        if (attempt == 1) {
            buffer_address = 0;
            memory_address = 0;
        }
        const VkBufferOpaqueCaptureAddressCreateInfo buffer_replay{
            .sType = VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO,
            .opaqueCaptureAddress = buffer_address,
        };
        const VkBufferCreateInfo buffer_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = replay ? &buffer_replay : nullptr,
            .flags = VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT,
            .size = JitterBufferSize,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        };
        VkBuffer raw{};
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateBuffer(device, &buffer_ci, nullptr, &raw) !=
            VK_SUCCESS) {
            continue;
        }
        VkMemoryRequirements req{};
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetBufferMemoryRequirements(device, raw, &req);
        const auto& props = instance.GetMemoryProperties();
        constexpr VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        u32 type = UINT32_MAX;
        for (u32 i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i) {
            if ((req.memoryTypeBits & (1u << i)) &&
                (VkMemoryPropertyFlags(props.memoryTypes[i].propertyFlags) & want) == want) {
                type = i;
            }
        }
        if (type == UINT32_MAX) {
            VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyBuffer(device, raw, nullptr);
            return false;
        }
        const VkMemoryOpaqueCaptureAddressAllocateInfo memory_replay{
            .sType = VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO,
            .opaqueCaptureAddress = memory_address,
        };
        const VkMemoryAllocateFlagsInfo flags{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .pNext = replay ? &memory_replay : nullptr,
            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT |
                     VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT,
        };
        const VkMemoryAllocateInfo alloc{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &flags,
            .allocationSize = req.size,
            .memoryTypeIndex = type,
        };
        VkDeviceMemory mem{};
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory(device, &alloc, nullptr, &mem) !=
            VK_SUCCESS) {
            VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyBuffer(device, raw, nullptr);
            continue;
        }
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkBindBufferMemory(device, raw, mem, 0) != VK_SUCCESS) {
            VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyBuffer(device, raw, nullptr);
            VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, mem, nullptr);
            continue;
        }
        const VkBufferDeviceAddressInfo info{
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = raw,
        };
        const VkDeviceMemoryOpaqueCaptureAddressInfo mem_info{
            .sType = VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO,
            .memory = mem,
        };
        buffer = raw;
        memory = mem;
        address = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetBufferDeviceAddress(device, &info);
        buffer_address =
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetBufferOpaqueCaptureAddress(device, &info);
        memory_address =
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceMemoryOpaqueCaptureAddress(device, &mem_info);
        return address != 0;
    }
    return false;
}

} // namespace

bool V2JitterShader::Enabled() noexcept {
    static const bool on = bb_env_on("BB_V2_JITTER_SHADER") != 0;
    return on;
}

u64 V2JitterShader::BufferAddress() noexcept {
    return s_buffer_address.load(std::memory_order_acquire);
}

V2JitterShader::V2JitterShader(const Instance& instance) : instance_{instance} {
    if (!Enabled()) {
        return;
    }
    if (!instance_.SupportsBufferDeviceAddress()) {
        std::printf("V2 jitter shader: VK_KHR_buffer_device_address unsupported, off\n");
        return;
    }
    if (!CreateUniformBuffer()) {
        std::printf("V2 jitter shader: buffer creation failed, off\n");
        return;
    }
    s_buffer_address.store(address_, std::memory_order_release);
}

V2JitterShader::~V2JitterShader() {
    if (address_ != 0 && s_buffer_address.load(std::memory_order_relaxed) == address_) {
        s_buffer_address.store(0, std::memory_order_release);
    }
    const VkDevice device = instance_.GetDevice();
    if (memory_) {
        VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyBuffer(device, buffer_, nullptr);
        VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, memory_, nullptr);
    } else if (buffer_) {
        vmaDestroyBuffer(instance_.GetAllocator(), buffer_, allocation_);
    }
}

bool V2JitterShader::CreateUniformBuffer() {
    if (!instance_.HasBufferAddressReplay()) {
        return CreateVmaBuffer(instance_, buffer_, allocation_, address_);
    }
    const ReplayAddressRecord identity = ReplayIdentity(instance_);
    ReplayAddressRecord saved{};
    if (std::FILE* file = std::fopen(ReplayPath().string().c_str(), "rb")) {
        if (std::fread(&saved, sizeof(saved), 1, file) != 1) {
            saved = {};
        }
        std::fclose(file);
    }
    const bool usable =
        std::memcmp(&saved, &identity, offsetof(ReplayAddressRecord, buffer)) == 0;
    ReplayAddressRecord now = identity;
    if (usable) {
        now.buffer = saved.buffer;
        now.memory = saved.memory;
    }
    if (!CreateReplayBuffer(instance_, buffer_, memory_, address_, now.buffer, now.memory)) {
        return CreateVmaBuffer(instance_, buffer_, allocation_, address_);
    }
    const bool same = usable && now.buffer == saved.buffer && now.memory == saved.memory;
    if (!same) {
        std::error_code ec;
        std::filesystem::create_directories(ReplayPath().parent_path(), ec);
        if (std::FILE* file = std::fopen(ReplayPath().string().c_str(), "wb")) {
            std::fwrite(&now, sizeof(now), 1, file);
            std::fclose(file);
        }
    }
    std::printf("V2 jitter shader: BDA %#llx (%s)\n", (unsigned long long)address_,
                same ? "replayed from last session" : "new");
    return true;
}

std::array<float, 2> V2JitterShader::ComputeNdcJitter(std::array<float, 2> pixel_jitter,
                                                      float xscale, float yscale,
                                                      std::array<float, 2> target_scale) noexcept {
    if (pixel_jitter[0] == 0.0f && pixel_jitter[1] == 0.0f) {
        return {};
    }
    const float sx = xscale * target_scale[0];
    const float sy = yscale * target_scale[1];
    if (sx == 0.0f || sy == 0.0f) {
        return {};
    }
    return {pixel_jitter[0] / sx, pixel_jitter[1] / sy};
}

void V2JitterShader::UpdatePassJitter(Scheduler& scheduler, std::array<float, 2> ndc_jitter,
                                      bool force_write) {
    if (!buffer_ || address_ == 0) {
        return;
    }
    if (!force_write && cached_valid_ && cached_ndc_ == ndc_jitter) {
        return;
    }
    scheduler.EndRendering();
    scheduler.Record([buf = buffer_, ndc = ndc_jitter](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 pre{
            .srcStageMask = vk::PipelineStageFlagBits2::eVertexShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &pre});
        cmdbuf.updateBuffer(buf, 0, sizeof(ndc), ndc.data());
        const vk::MemoryBarrier2 post{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &post});
    });
    // The buffer now holds ndc_jitter whichever path wrote it. Record that even for a forced
    // write: otherwise the next deduplicated call on this thread could see a stale cached value
    // that happens to equal the new one and skip a write the buffer needs (the direct flush
    // writes the pass's value between inline pass starts).
    cached_ndc_ = ndc_jitter;
    cached_valid_ = true;
}

} // namespace Vulkan
