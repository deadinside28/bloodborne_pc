// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: unified, game-agnostic startup shader scanner and parallel GPL precompiler.
// Uses BbShaderScan to discover all GCN OrbShdr programs in the game's files, warms
// V2FrontEndCache across worker threads (BB_IMPORT_THREADS), synthesizes canonical StageInfo
// via v2_stage_synth + loads observed states from gpl_states.bin, and compiles standalone
// PreRaster (VS) / FragmentShader (PS) GPL libraries and CS SPIR-V modules into driver.pcache.
#pragma once

#include <atomic>
#include <filesystem>
#include <optional>

#include "common/types.h"
#include "shader/v2/spirv/spirv.h"
#include "vulkan/vk_common.h"

namespace Shader {
struct Profile;
} // namespace Shader

namespace Vulkan {
class GplManager;
} // namespace Vulkan

namespace Vulkan::ShaderV2 {

struct PrecompileOptions {
    /// Game root directory to scan. If empty, resolved via ResolveGameDirectory().
    std::filesystem::path game_dir;
    /// Path to `gpl_states.bin`. If empty, uses GplStateCache::DefaultPath().
    std::filesystem::path gpl_states_path;
    /// Path to `gpl_spirv_cache.bin`. If empty, uses GplSpirvCache::DefaultPath().
    std::filesystem::path gpl_spirv_cache_path;
    /// Optional cooperative cancellation flag checked on every loop iteration.
    std::atomic<bool>* stop_requested = nullptr;
    /// Target GPU shader profile (required for StageInfo synthesis and ReadyInfo).
    const Shader::Profile* profile = nullptr;
    /// Optional runtime ReadyInfo. When unset, falls back to MakeCanonicalReadyInfo(*profile).
    std::optional<GcnV2::Spirv::ReadyInfo> ready_info;
    /// Optional GPL manager. When non-null and supported, VS/PS GPL libraries are compiled.
    GplManager* gpl_manager = nullptr;
    /// Optional Vulkan device, pipeline layout (V2Ready::PipelineLayout()), and driver cache.
    vk::Device device{};
    vk::PipelineLayout ready_layout{};
    vk::PipelineCache pipeline_cache{};
    /// Maximum number of unique programs to process (0 = use BB_SHADER_PRECOMPILE_MAX or unlimited).
    u32 max_programs = 0;
    /// Worker thread count (0 = use BB_IMPORT_THREADS or min(hw_concurrency - 1, 12)).
    u32 num_threads = 0;
    /// When true, synthesizes StageInfo and compiles SPIR-V (+ GPL libraries if available).
    bool compile_spirv = true;
    /// When true, loads `gpl_states.bin` and compiles any additional observed stage states.
    bool load_gpl_states = true;
    /// When true, uses `gpl_spirv_cache.bin` for fast warm starts and saves it on cold starts.
    bool use_spirv_cache = true;
};

/// RunStartupPrecompile's progress (the startup screen reads it, any thread): entries done of
/// `total` (programs scanned, or cached stages on a warm start; 0 until they are counted).
struct PrecompileProgress {
    std::atomic<u64> done{0};
    std::atomic<u64> total{0};
};

struct PrecompileStats {
    bool ran = false;
    bool cache_hit = false;
    bool stopped = false;
    u64 programs_scanned = 0;
    u64 frontend_warmed = 0;
    u64 ready_eligible = 0;
    u64 spirv_compiled = 0;
    u64 spirv_cache_loaded = 0;
    u64 pre_raster_compiled = 0;
    u64 fragment_shader_compiled = 0;
    u64 compute_compiled = 0;
    u64 gpl_states_loaded = 0;
    u64 gpl_states_compiled = 0;
    u64 failed_programs = 0;
    u64 game_scan_fingerprint = 0;
    double wall_ms = 0.0;
};

class ShaderScanner {
public:
    /// Game-agnostic resolution of the current game's directory:
    /// 1) BB_SHADER_GAME_DIR (if set and exists)
    /// 2) /proc/self/cmdline (--app0 or eboot.bin parent directory)
    [[nodiscard]] static std::filesystem::path ResolveGameDirectory();

    /// Worker thread count from BB_IMPORT_THREADS, defaulting to clamp(hw_concurrency - 1, 1, 12).
    [[nodiscard]] static u32 WorkerThreadCount();

    /// Fast O(1) check whether a valid `gpl_spirv_cache.bin` exists for `options`.
    [[nodiscard]] static bool HasValidWarmCache(const PrecompileOptions& options);

    /// Runs the full startup scan, V2FrontEndCache warmup, canonical + gpl_states.bin
    /// StageInfo compilation, and GPL library precompilation.
    [[nodiscard]] static PrecompileStats RunStartupPrecompile(const PrecompileOptions& options);

    /// The latest RunStartupPrecompile's progress.
    [[nodiscard]] static PrecompileProgress& Progress();
};

} // namespace Vulkan::ShaderV2
