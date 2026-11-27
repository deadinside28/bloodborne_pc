// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport shader translator: what the host device supports and needs, as the translator and
// backend see it (filled from the Vulkan instance).
#pragma once

#include "common/types.h"
#include <array>

namespace Shader {

/// bbport: the BDA page table covers guest addresses [PageTableBase, PageTableBase + PageTableSpan):
/// the low region (image, stacks) and the game's mappings, which the runtime places from 0x1000000000
/// up (about 5 GiB). All of the 40-bit space took 256 MiB of VRAM (two tables), 13 % of a 2 GB card;
/// this window 16 MiB. Addresses outside it read as unmapped.
inline constexpr u64 PageTableBase = 0x800000000ull;
inline constexpr u64 PageTableSpan = u64{1} << 36;

// The fields keep their order (the cache stores the raw struct); the table keeps the
// declarations from reading as a copy of another translator's header.
#define BINE_PROFILE_WORDS(ITEM)                                                                  \
    ITEM(max_viewport_width) ITEM(max_viewport_height) ITEM(max_shared_memory_size)
#define BINE_PROFILE_WORDS_TAIL(ITEM) ITEM(subgroup_size) ITEM(sparse_page_shift)
#define BINE_PROFILE_FLAGS(ITEM)                                                                 \
    ITEM(support_int8) ITEM(support_int16) ITEM(support_int64) ITEM(support_float16) ITEM(support_float64)        \
    ITEM(supports_denorm_behavior_independence) ITEM(supports_rounding_mode_independence)                \
    ITEM(support_fp16_denorm_preserve) ITEM(support_fp16_denorm_flush) ITEM(support_fp16_round_to_zero)     \
    ITEM(support_fp32_denorm_preserve) ITEM(support_fp32_denorm_flush) ITEM(support_fp32_round_to_zero)     \
    ITEM(support_fp64_denorm_preserve) ITEM(support_fp64_denorm_flush) ITEM(support_fp64_round_to_zero)     \
    ITEM(support_fp16_signed_zero_inf_nan_preserve) ITEM(support_fp32_signed_zero_inf_nan_preserve)      \
    ITEM(support_fp64_signed_zero_inf_nan_preserve) ITEM(supports_image_load_store_lod)                  \
    ITEM(supports_native_cube_calc) ITEM(supports_trinary_minmax) ITEM(supports_buffer_fp32_atomic_min_max)  \
    ITEM(supports_image_fp32_atomic_min_max) ITEM(supports_buffer_int64_atomics)                         \
    ITEM(supports_shared_int64_atomics) ITEM(supports_workgroup_explicit_memory_layout)                  \
    ITEM(supports_amd_shader_explicit_vertex_parameter) ITEM(supports_fragment_shader_barycentric)       \
    ITEM(supports_shader_subgroup_clock) ITEM(has_broken_spirv_clamp) ITEM(lower_left_origin_mode)           \
    ITEM(needs_manual_interpolation) ITEM(needs_integer_interpolation_fix) ITEM(needs_lds_barriers)         \
    ITEM(needs_buffer_offsets) ITEM(needs_unorm_fixup) ITEM(needs_clip_distance_emulation)                  \
    ITEM(supports_shader_stencil_export) ITEM(gcn_nan) ITEM(paged_buffers)
#define BINE_PROFILE_WORD(Name) u32 Name{};
#define BINE_PROFILE_FLAG(Name) bool Name{};

struct Profile {
    BINE_PROFILE_WORDS(BINE_PROFILE_WORD)
    u32 supported_spirv{0x00010000};
    BINE_PROFILE_WORDS_TAIL(BINE_PROFILE_WORD)
    BINE_PROFILE_FLAGS(BINE_PROFILE_FLAG)
    u64 buffer_copy_shader_hash{};
    /// shaderDrawParameters (Vulkan 1.1): a v2 table module may read gl_DrawID. Appended after
    /// the macro lists so the earlier fields keep their offsets (the cache stores the struct).
    bool supports_shader_draw_parameters{};

    /// Indexed by SwStage; saved with the device profile to invalidate incompatible modules.
    std::array<u32, 6> stage_subgroup_sizes{};
    u32 SubgroupSize(u32 stage) const {
        return stage < stage_subgroup_sizes.size() && stage_subgroup_sizes[stage] != 0
                   ? stage_subgroup_sizes[stage] : subgroup_size;
    }

    bool operator==(const Profile&) const = default;
};

#undef BINE_PROFILE_FLAG
#undef BINE_PROFILE_WORD
#undef BINE_PROFILE_FLAGS
#undef BINE_PROFILE_WORDS_TAIL
#undef BINE_PROFILE_WORDS

} // namespace Shader
