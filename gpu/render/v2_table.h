// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport renderer, per-draw table (BB_V2_TABLE=1): one host-visible stream buffer holds rows of
// AbiV2::TableRowBytes. A row starts with the draw's Shader::PushData block and continues with
// the V# buffer device addresses and sizes in dense plan order. The push constant is the row
// index, so a draw no longer needs the push block nor a descriptor write per V#; the shader
// bounds checks every table load against its entry's size.
#pragma once

#include <span>

#include "common/types.h"
#include "shader/abi_v2/bindings.h"
#include "vulkan/vk_common.h"

namespace Shader {
struct PushData;
}

namespace VideoCore {
class BufferCache;
}

namespace Vulkan {

class Instance;
class Scheduler;

namespace V2Table {

/// BB_V2_TABLE=1 requested the mode (device support is the second gate).
[[nodiscard]] bool Requested();
/// Creates the set-2 layout and descriptor set over the BufferCache stream buffer. False (and
/// Available() stays false) when the mode is off or the device has no buffer device address.
/// `scheduler` dates a row reused later in the ring lap (StreamBuffer::Touch), so a wrap still
/// waits for the submission that read it.
[[nodiscard]] bool Initialize(const Instance& instance, VideoCore::BufferCache& buffer_cache,
                              Scheduler& scheduler);
[[nodiscard]] bool Available();
[[nodiscard]] vk::DescriptorSetLayout Layout();
[[nodiscard]] vk::DescriptorSet Set();

/// One row's V# entries: the address is the exact guest/ring start (no sub-alignment left for
/// the shader), the size the range the module may read.
struct Entry {
    u64 address = 0;
    u32 size = 0;
    u32 pad = 0;
};
static_assert(sizeof(Entry) == ::Shader::AbiV2::TableEntryDwords * sizeof(u32));

/// Copies `push` and `entries` into a fresh row and returns its index. A row whose entries are
/// missing (a stage with fewer buffers) is zeroed: its address 0 and size 0 make the shader read
/// zero, not a fault. A row repeated within the same ring lap returns the first row's index.
[[nodiscard]] u32 WriteRow(const Shader::PushData& push, std::span<const Entry> entries);

} // namespace V2Table
} // namespace Vulkan
