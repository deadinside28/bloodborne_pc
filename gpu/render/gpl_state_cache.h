// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: compact self-learning disk cache of observed per-stage GPL states
// (`user/cache/<serial>/gpl_states.bin`). Stores individual VS / PS / CS StageInfo descriptors
// without (VS, PS) pairs or manual shader_recipes.bin, and invalidates cleanly on v2/Ready
// version changes.
#pragma once

#include <array>
#include <filesystem>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/spirv/spirv.h"

namespace Shader {
struct Profile;
} // namespace Shader

namespace Vulkan::ShaderV2 {

/// Single observed stage state entry stored in `gpl_states.bin` (no (VS, PS) pairing).
struct GplStageStateEntry {
    u64 pgm_hash = 0;
    u8 sw_stage = 0;
    u8 hw_stage = 0;
    u32 subgroup_size = 64;
    u64 stage_state_hash = 0;
    GcnV2::Spirv::FloatModes float_modes{};
    bool has_vertex = false;
    bool has_fragment = false;
    bool has_compute = false;
    bool has_color_spec_constants = false;
    GcnV2::Spirv::VertexStageInfo vertex{};
    GcnV2::Spirv::FragmentStageInfo fragment{};
    GcnV2::Spirv::ComputeInfo compute{};
    std::array<u32, Shader::AbiV2::SpecConstantCount> color_spec_constants{};
};

/// Compatibility key validated against the `gpl_states.bin` file header.
struct GplStateCacheKey {
    u32 v2_module_version = 0;
    u64 translator_hash = 0;
    u64 ready_flags = 0;
    u64 game_scan_fingerprint = 0; ///< 0 skips fingerprint comparison
};

/// Computes a fast (< 5 ms) deterministic stamp of `game_dir` from eboot.bin/eboot.elf and
/// top-level directory entry metadata (count, sizes, mtimes) without reading large archives.
[[nodiscard]] u64 ComputeGameDirStamp(const std::filesystem::path& game_dir);

/// Computes a deterministic Ready-configuration bitmask/hash for `gpl_states.bin` invalidation.
[[nodiscard]] u64 ComputeGplStateReadyFlags(const GcnV2::Spirv::ReadyInfo& ready,
                                            const Shader::Profile* profile = nullptr) noexcept;

/// Builds a `GplStateCacheKey` using the current build's v2 version, translator hash, and
/// Ready flags.
[[nodiscard]] GplStateCacheKey MakeDefaultGplStateCacheKey(const GcnV2::Spirv::ReadyInfo& ready,
                                                           const Shader::Profile* profile = nullptr,
                                                           u64 game_scan_fingerprint = 0) noexcept;

/// Thread-safe, deduplicating, atomic-write cache of per-stage `GplStageStateEntry` records.
class GplStateCache {
public:
    GplStateCache() = default;

    /// Global process-wide cache shared between startup precompilation and runtime misses.
    [[nodiscard]] static GplStateCache& Global();

    /// Default path: `user/cache/<serial>/gpl_states.bin`.
    [[nodiscard]] static std::filesystem::path DefaultPath();

    /// Loads `gpl_states.bin` from `path`. If the file is missing, corrupt, or its header does
    /// not match `expected_key`, clears entries and returns false without throwing.
    bool Load(const std::filesystem::path& path, const GplStateCacheKey& expected_key);

    /// Atomically writes all recorded entries to `path` (write temp + rename).
    bool Save(const std::filesystem::path& path, const GplStateCacheKey& key) const;

    /// Atomically saves to `path` only if new entries were recorded since the last Load/Save.
    bool SaveIfDirty(const std::filesystem::path& path, const GplStateCacheKey& key);

    /// Thread-safe insertion of a stage state (level 3 self-learning on runtime miss).
    /// Returns true if the entry was new, false if already present.
    bool RecordStageState(GplStageStateEntry entry);

    /// Returns all recorded entries matching `(pgm_hash, hw_stage)`.
    [[nodiscard]] std::vector<GplStageStateEntry> EntriesForProgram(u64 pgm_hash,
                                                                    u8 hw_stage) const;

    /// Returns a snapshot of all recorded entries.
    [[nodiscard]] std::vector<GplStageStateEntry> AllEntries() const;

    [[nodiscard]] size_t Count() const;
    [[nodiscard]] bool IsDirty() const;
    void Clear();

private:
    struct DedupKey {
        u64 pgm_hash = 0;
        u64 stage_state_hash = 0;
        u64 color_spec_hash = 0;
        u32 subgroup_size = 0;
        u8 sw_stage = 0;
        u8 hw_stage = 0;
        bool has_color_spec = false;

        bool operator==(const DedupKey&) const noexcept = default;
    };

    struct DedupKeyHash {
        size_t operator()(const DedupKey& k) const noexcept;
    };

    [[nodiscard]] static DedupKey MakeDedupKey(const GplStageStateEntry& entry) noexcept;

    mutable std::mutex mutex_;
    mutable std::mutex save_mutex_;
    std::vector<GplStageStateEntry> entries_;
    std::unordered_set<DedupKey, DedupKeyHash> seen_;
    u64 generation_ = 0;
    bool dirty_ = false;
};

} // namespace Vulkan::ShaderV2
