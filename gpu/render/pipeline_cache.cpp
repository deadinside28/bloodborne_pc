// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: program and pipeline selection (see pipeline_cache.h).

#include <algorithm>
#include "shim/bb_env.h"
#include <atomic>
#include <bit>
#include <chrono>
#include <xxhash.h>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <fstream>
#include <thread>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "bbport_sections.h"
#include "bbport_toggles.h"
#include "buffers/buffer_cache.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "render/compile_log.h"
#include "render/gpl_state_cache.h"
#include "render/pipeline_gpl.h"
#include "render/shader_scanner.h"
#include "render/v2_ready.h"
#include "render/v2_stage_synth.h"
#include "upscale/upscaler_hints.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "cp/command_processor.h"
#include "game_profile.h"
#include "gcn/decoder.h"
#include "bbport_free_check.h"
#include "render/gcn_to_vk.h"
#include "render/blob_store.h"
#include "render/driver_pcache.h"
#include "render/pipeline_cache.h"
#include "bbport_settings.h"
#include "render/pipeline_store.h"
#include "render/scheduler.h"
#include "render/shader_capture.h"
#include "render/vk_draw_prep.h"
#include "shader/info.h"
#include "shader/runtime_info.h"
#include "upscale/motion_history.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"
#include "render/pipeline_cache_internal.h"

namespace Vulkan {

// Shader/pipeline compile time on the GPU thread, reported by BB_FRAME_STATS.
std::atomic<u64> g_bb_compile_ns;
std::atomic<u32> g_bb_compiles;
/// For the overlay's "Compiling shaders" line: pipelines made in the background (the cache's
/// preload and imported recipes), queued and done, and whether recipes are being imported.
std::atomic<u32> g_bb_background_pipelines_total, g_bb_background_pipelines_done;
/// Every compile so far (g_bb_compiles is taken by the frame statistics every few seconds).
std::atomic<u32> g_bb_compiles_total;
std::atomic<bool> g_bb_shader_import_active;

namespace {

constexpr u32 SpirvVersion1_6 = 0x00010600U;

constexpr std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
};

Shader::Profile MakeProfile(const Instance& bine_instance, u32 bine_sparsePageShift) {
    const auto& bine_vk12 = bine_instance.GetVk12Properties();
    const auto bine_driver = bine_instance.GetDriverID();
    const bool bine_nvidia = bine_driver == vk::DriverId::eNvidiaProprietary;
    Shader::Profile bine_profile{
        .max_viewport_width = bine_instance.GetMaxViewportWidth(),
        .max_viewport_height = bine_instance.GetMaxViewportHeight(),
        .max_shared_memory_size = bine_instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = bine_instance.SubgroupSize(),
        .sparse_page_shift = bine_sparsePageShift,
        .support_int8 = bine_instance.IsShaderInt8Supported(),
        .support_int16 = bine_instance.IsShaderInt16Supported(),
        .support_int64 = bine_instance.IsShaderInt64Supported(),
        .support_float16 = bine_instance.IsShaderFloat16Supported(),
        .support_float64 = bine_instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            bine_vk12.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            bine_vk12.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(bine_vk12.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(bine_vk12.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(bine_vk12.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(bine_vk12.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(bine_vk12.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(bine_vk12.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(bine_vk12.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(bine_vk12.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(bine_vk12.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(bine_vk12.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(bine_vk12.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(bine_vk12.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = bine_instance.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = bine_instance.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = bine_instance.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            bine_instance.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = bine_instance.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = bine_instance.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = bine_instance.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            bine_instance.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            bine_instance.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = bine_instance.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = bine_instance.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = bine_instance.IsFragmentShaderBarycentricSupported() && bine_nvidia,
        // Older NVIDIA (Pascal) has no barycentrics; BB_INTERP_INT_FIX=0/1 overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* bine_env = bb_env("BB_INTERP_INT_FIX")) {
                return bine_env[0] == '1';
            }
            return !bine_instance.IsFragmentShaderBarycentricSupported() && bine_nvidia;
        }(),
        .needs_lds_barriers = bine_nvidia || bine_driver == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = bine_instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = bine_driver == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = bine_nvidia,
        .supports_shader_stencil_export = bine_instance.IsShaderStencilExportSupported(),
        // BB_GCN_NAN=1: the PS4 GPU's NaN and infinity rules in translated shaders (off: the
        // IEEE/undefined translations this port started with).
        .gcn_nan = bb_env_on("BB_GCN_NAN") != 0,
        // BB_LAYER_MEMORY: buffers over nearly all memory go through the page table.
        .paged_buffers = VideoCore::BufferCache::LayerPagedActive(),
        // The game's buffer copy shader, from its profile (games/).
        .buffer_copy_shader_hash = (Shader::paged_crossing_exclude =
                                        bb_env_off("BB_PAGED_COPY_CROSSING")
                                            ? Game::BufferCopyShader()
                                            : 0,
                                    Game::BufferCopyShader()),
        // BB_V2_TABLE_DRAW_ID: a table module reads gl_DrawID; without the feature the modules
        // keep the push-constant row.
        .supports_shader_draw_parameters = bine_instance.SupportsShaderDrawParameters(),
        .stage_subgroup_sizes = {
            bine_instance.SubgroupSize(vk::ShaderStageFlagBits::eFragment),
            bine_instance.SubgroupSize(vk::ShaderStageFlagBits::eTessellationControl),
            bine_instance.SubgroupSize(vk::ShaderStageFlagBits::eTessellationEvaluation),
            bine_instance.SubgroupSize(vk::ShaderStageFlagBits::eVertex),
            bine_instance.SubgroupSize(vk::ShaderStageFlagBits::eGeometry),
            bine_instance.SubgroupSize(vk::ShaderStageFlagBits::eCompute),
        },
    };
    // BB_V2_INTERP (diagnostic, for isolating a fragment defect from the 32-lane path):
    // `khr` forces the KHR barycentrics and the hand-written per-vertex interpolation (the
    // emulated Turing profile), `khr-host` keeps KHR but lets the host interpolate (the manual
    // path off), `amd` forces AMD's explicit vertex parameters. Unset or empty: the profile above.
    if (const char* bine_interp = bb_env("BB_V2_INTERP");
        bine_interp != nullptr && bine_interp[0] != '\0') {
        const std::string_view bine_mode{bine_interp};
        const bool bine_amd = bine_mode == "amd";
        const bool bine_khr = bine_mode == "khr" || bine_mode == "khr-host";
        const bool bine_manual = bine_mode == "khr";
        bine_profile.supports_amd_shader_explicit_vertex_parameter = bine_amd;
        bine_profile.supports_fragment_shader_barycentric = bine_khr;
        bine_profile.needs_manual_interpolation = bine_manual;
        bine_profile.needs_integer_interpolation_fix = false;
        if (bine_amd && !bine_instance.IsAmdShaderExplicitVertexParameterSupported()) {
            std::printf("GPU: BB_V2_INTERP=amd, but the device has no enabled "
                        "VK_AMD_shader_explicit_vertex_parameter: its modules will not validate\n");
        }
        if (bine_khr && !bine_instance.IsFragmentShaderBarycentricSupported()) {
            std::printf("GPU: BB_V2_INTERP=%s, but the device has no enabled "
                        "VK_KHR_fragment_shader_barycentric: its modules will not validate\n",
                        bine_interp);
        }
        if (!bine_amd && !bine_khr) {
            std::printf("GPU: BB_V2_INTERP=%s is not khr, khr-host or amd: forcing the "
                        "no-barycentrics interface\n",
                        bine_interp);
        }
        std::printf("GPU: BB_V2_INTERP=%s override: AMD explicit vertex parameter %d, KHR "
                    "barycentrics %d, manual interpolation %d\n",
                    bine_interp, bine_amd ? 1 : 0, bine_khr ? 1 : 0, bine_manual ? 1 : 0);
    }
    // BB_V2_CLIP_EMULATION (diagnostic): 0/1 forces the emulated clip-distance varying on or off.
    // Off leaves the built-in clip/cull-distance interface to the host: a device that has it
    // (AMD) keeps working, one without it rejects the module.
    if (const char* bine_clip = bb_env("BB_V2_CLIP_EMULATION");
        bine_clip != nullptr && bine_clip[0] != '\0') {
        bine_profile.needs_clip_distance_emulation = bb_env_on("BB_V2_CLIP_EMULATION") != 0;
        std::printf("GPU: BB_V2_CLIP_EMULATION=%d override\n",
                    bine_profile.needs_clip_distance_emulation ? 1 : 0);
    }
    constexpr std::array<vk::ShaderStageFlagBits, 6> bine_vk_stages{
        vk::ShaderStageFlagBits::eFragment,
        vk::ShaderStageFlagBits::eTessellationControl,
        vk::ShaderStageFlagBits::eTessellationEvaluation,
        vk::ShaderStageFlagBits::eVertex,
        vk::ShaderStageFlagBits::eGeometry,
        vk::ShaderStageFlagBits::eCompute,
    };
    u32 bine_auto_wave32_mask = 0;
    for (u32 s = 0; s < bine_vk_stages.size(); ++s) {
        if (bine_instance.CanAutoWave32(bine_vk_stages[s])) {
            bine_auto_wave32_mask |= 1u << s;
        }
    }
    ShaderV2::SetAutoWave32Stages(bine_auto_wave32_mask);
    if (ShaderV2::AutoWave32Enabled()) {
        std::printf("GPU: BB_V2_AUTO_WAVE32=1: eligible stage mask %#x (fragment %d, compute %d)\n",
                    bine_auto_wave32_mask,
                    (bine_auto_wave32_mask & (1u << u32(Shader::SwStage::Fragment))) != 0 ? 1 : 0,
                    (bine_auto_wave32_mask & (1u << u32(Shader::SwStage::Compute))) != 0 ? 1 : 0);
    }
    return bine_profile;
}

} // namespace

PipelineCache::PipelineCache(const Instance& bine_instance, Scheduler& bine_scheduler,
                             BbCp::CommandProcessor* bine_liverpool, u32 bine_sparsePageShift)
    : instance{bine_instance}, scheduler{bine_scheduler}, liverpool{bine_liverpool},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes},
      profile{MakeProfile(bine_instance, bine_sparsePageShift)} {
    if (const char* bine_wave = bb_env("BB_V2_WAVE"); bine_wave != nullptr && bine_wave[0] != '\0') {
        // The diagnostic's effect per stage: ForcedWaveSize silently keeps the profile's size
        // where the driver cannot force the requested one (RADV vertex-class stages).
        std::printf("GPU: effective subgroup sizes: fragment %u, tess control %u, tess eval %u, "
                    "vertex %u, geometry %u, compute %u\n",
                    profile.SubgroupSize(u32(Shader::SwStage::Fragment)),
                    profile.SubgroupSize(u32(Shader::SwStage::TessellationControl)),
                    profile.SubgroupSize(u32(Shader::SwStage::TessellationEval)),
                    profile.SubgroupSize(u32(Shader::SwStage::Vertex)),
                    profile.SubgroupSize(u32(Shader::SwStage::Geometry)),
                    profile.SubgroupSize(u32(Shader::SwStage::Compute)));
    }
    sel.regs = &liverpool->regs;
    if (RegsState::Mode() != 0) {
        select_regs = std::make_unique<RegsState>(liverpool->regs);
        remembered_headers = std::make_unique<RememberedHeader[]>(RememberedHeaderSlots);
        remembered_entries = std::make_unique<RememberedEntry[]>(RememberedEntrySlots);
    }
    pipeline_cache = DriverPcache::Create(instance);
    if (DriverPcache::Enabled()) {
        driver_pcache = std::make_unique<DriverPcache::Saver>(instance, *pipeline_cache);
    }
    if (GplManager::IsEnabledByEnv() && instance.IsGraphicsPipelineLibrarySupported()) {
        gpl_manager = std::make_unique<GplManager>(instance);
    }
}

std::atomic<u64> PipelineCache::fetch_shader_skips{0};

PipelineCache::~PipelineCache() {
    StopGplBackgroundTasks();
    if (gpl_manager) {
        gpl_manager->Shutdown();
    }
    if (preload_compiler) {
        preload_compiler->Discard(); // a closing game does not wait for the rest
    }
    if (const u64 bine_skips = fetch_shader_skips.load(); bine_skips != 0) {
        std::printf("Pipeline: %llu draw(s) skipped: their fetch shader does not decode\n",
                    static_cast<unsigned long long>(bine_skips));
    }
    ShaderV2::PrintAutoWave32Summary("destroy");
}

void PipelineCache::DrainGplRetired(u64 current_frame) {
    if (gpl_manager) {
        gpl_manager->DrainRetired(current_frame);
    }
}

void PipelineCache::StopGplBackgroundTasks() {
    gpl_precompile_stop.store(true, std::memory_order_release);
    if (gpl_precompile_thread.joinable()) {
        gpl_precompile_thread.join();
    }
    if (gpl_flusher_thread.joinable()) {
        gpl_flusher_thread.request_stop();
        gpl_flusher_wake.notify_all();
        gpl_flusher_thread.join();
    }
}

namespace {

GcnV2::Spirv::ReadyInfo BuildRuntimeReadyInfo(const Shader::Profile& profile) {
    return GcnV2::Spirv::ReadyInfo{
        .page_shift = profile.sparse_page_shift,
        .allow_images = ShaderV2::ReadyImagesWanted(),
        .verify = ShaderV2::ReadyVerifyWanted(),
        .page_cache = ShaderV2::ReadyPageCacheWanted(),
        .one_walk = ShaderV2::ReadyOneWalkWanted(),
        .srt_direct = ShaderV2::ReadySrtDirectWanted(),
        .typed_fast = ShaderV2::ReadyTypedFastWanted(),
        .typed_spec = ShaderV2::ReadyTypedSpecWanted(),
        .typed_hw = ShaderV2::ReadyTypedHwWanted() && V2Ready::FlatRootsUsable(),
        .cost = ShaderV2::ReadyCostMode(),
        .tsharp_index = V2Ready::IndexUsable(),
        .flat_roots = V2Ready::FlatRootsUsable(),
        .uniform_reads = ShaderV2::ReadyUniformReadsWanted(),
        .uniform_index = ShaderV2::ReadyUniformIndexWanted(),
        .lazy_sharp = ShaderV2::ReadyLazySharpWanted() && V2Ready::IndexUsable(),
        .index_prologue = ShaderV2::ReadyIndexPrologueWanted() && V2Ready::FlatRootsUsable(),
        .index_only = ShaderV2::ReadyIndexOnlyWanted() && V2Ready::IndexUsable() &&
                      !ShaderV2::ReadyVerifyWanted(),
        .flat_cache = ShaderV2::ReadyFlatCacheWanted() && V2Ready::FlatRootsUsable(),
        .slim_6mrt = ShaderV2::ReadySlim6MrtWanted() && V2Ready::FlatRootsUsable() &&
                     !ShaderV2::ReadyVerifyWanted(),
        .lane_ops = ShaderV2::ReadyLaneOpsWanted(),
        .scene_mip_bias = false,
        .smart_mip_bias = UpscalerHints::SmartMipBias(),
        .allow_motion = ShaderV2::ReadyMotionWanted(),
        .multistage = false,
        .gpu_flat_prep = V2Ready::GpuFlatPrepUsable(),
        .motion_param_from_row =
            V2Ready::GpuFlatPrepUsable() && ShaderV2::ReadyMotionParamFromRowWanted(),
        .allow_formatted = ShaderV2::ReadyFormattedWanted(),
        .uniform_flat = ShaderV2::ReadyUniformFlatWanted() && V2Ready::FlatRootsUsable(),
        .flat_only = ShaderV2::ReadyFlatOnlyWanted() && V2Ready::FlatRootsUsable(),
        .bda_const = ShaderV2::ReadyBdaConstWanted(),
        .typed_lazy_window = ShaderV2::ReadyTypedLazyWindowWanted(),
        .nested_srt = ShaderV2::ReadyNestedSrtWanted() && V2Ready::FlatRootsUsable(),
    };
}

} // namespace

void PipelineCache::StartGplStateFlusher() {
    if (gpl_flusher_thread.joinable()) {
        return;
    }
    gpl_flusher_thread = std::jthread([this](std::stop_token stop) {
        Common::SetCurrentThreadName("bb:GplStateFlush");
        const std::filesystem::path states_path = ShaderV2::GplStateCache::DefaultPath();
        const auto ready_info = BuildRuntimeReadyInfo(profile);
        const auto key =
            ShaderV2::MakeDefaultGplStateCacheKey(ready_info, &profile, gpl_scan_fingerprint);
        std::unique_lock lock{gpl_flusher_mutex};
        while (!stop.stop_requested()) {
            if (gpl_flusher_wake.wait_for(lock, stop, std::chrono::seconds(5),
                                          [] { return false; }) ||
                stop.stop_requested()) {
                break;
            }
            if (ShaderV2::GplStateCache::Global().IsDirty()) {
                lock.unlock();
                ShaderV2::GplStateCache::Global().SaveIfDirty(states_path, key);
                lock.lock();
            }
        }
    });
}

void PipelineCache::RunStartupGplPrecompile() {
    if (!GplManager::IsEnabledByEnv() || !gpl_manager || !gpl_manager->IsSupported() ||
        !V2Ready::Available()) {
        return;
    }
    const std::filesystem::path game_dir = ShaderV2::ShaderScanner::ResolveGameDirectory();
    gpl_scan_fingerprint = ShaderV2::ComputeGameDirStamp(game_dir);

    ShaderV2::PrecompileOptions opts{};
    opts.game_dir = game_dir;
    opts.profile = &profile;
    opts.ready_info = BuildRuntimeReadyInfo(profile);
    opts.gpl_manager = gpl_manager.get();
    opts.device = instance.GetDevice();
    opts.ready_layout = V2Ready::PipelineLayout();
    opts.pipeline_cache = *pipeline_cache;

    const bool force_sync = !bb_env_off("BB_SHADER_PRECOMPILE_SYNC");
    const bool warm_hit = ShaderV2::ShaderScanner::HasValidWarmCache(opts);

    if (warm_hit || force_sync) {
        const ShaderV2::PrecompileStats stats =
            ShaderV2::ShaderScanner::RunStartupPrecompile(opts);
        if (stats.ran) {
            gpl_scan_fingerprint = stats.game_scan_fingerprint;
            if (driver_pcache) {
                driver_pcache->SaveNow();
            }
        }
    } else {
        const u32 hw = std::thread::hardware_concurrency();
        opts.num_threads = std::min<u32>(std::max<u32>(1u, hw / 2u), 4u);
        opts.stop_requested = &gpl_precompile_stop;
        gpl_precompile_stop.store(false, std::memory_order_release);
        std::printf("ShaderScanner: cold start, running asynchronously on %u thread(s) "
                    "(BB_SHADER_PRECOMPILE_SYNC=0)\n",
                    opts.num_threads);
        gpl_precompile_thread = std::jthread([this, opts]() {
            Common::SetCurrentThreadName("bb:GplPrecompile");
            const ShaderV2::PrecompileStats stats =
                ShaderV2::ShaderScanner::RunStartupPrecompile(opts);
            if (!gpl_precompile_stop.load(std::memory_order_acquire) && stats.ran) {
                if (driver_pcache) {
                    driver_pcache->SaveNow();
                }
                const auto ready_info = opts.ready_info.value_or(
                    ShaderV2::MakeCanonicalReadyInfo(profile));
                ShaderV2::GplStateCache::Global().SaveIfDirty(
                    ShaderV2::GplStateCache::DefaultPath(),
                    ShaderV2::MakeDefaultGplStateCacheKey(ready_info, &profile,
                                                          gpl_scan_fingerprint));
            }
        });
    }
    StartGplStateFlusher();
}

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& bine_workerSel) {
    bine_workerSel.indirect = false;
    // The workers run the v2 pair gate too (TryV2Stages without compiling), so their key carries
    // v2_stages when the modules are there.
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (bine_workerSel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(bine_workerSel) && !bine_workerSel.worker->failed;
}

const Pipeline::Deferral* PipelineCache::Deferral() {
    static const bool bine_enabled = !bb_env_off("BB_DEFERRED_PIPELINES");
    if (!bine_enabled) {
        return nullptr;
    }
    if (!deferred_compiler) {
        // Two: the driver's compiles share the process's one malloc arena (main(): M_ARENA_MAX 1)
        // with the shader translation on the GPU command thread. inFAMOUS, a cold start (PC,
        // 16 threads): 8 workers made the translations 5.6x slower (3.5 s of them), 2 workers
        // 2.5x; the GPU command thread spent 1.0 s compiling where it had spent 3.0 s.
        const char* bine_env = bb_env("BB_DEFERRED_PIPELINE_THREADS");
        const u32 bine_threads = std::max(bine_env && *bine_env ? u32(std::strtoul(bine_env, nullptr, 10)) : 2u, 1u);
        deferred_compiler = std::make_unique<PipelineCompiler>(bine_threads);
        deferral.submit = [this](std::function<void()> bine_job) {
            deferred_compiler->Submit(std::move(bine_job));
        };
        std::printf("GPU: new pipelines compile on %u threads, the draws recorded once they are "
                    "ready (BB_DEFERRED_PIPELINES=0: on the GPU command thread)\n",
                    bine_threads);
    }
    return &deferral;
}

PipelineCompiler& PipelineCache::Compiler() {
    if (!compiler) {
        const char* bine_env = bb_env("BB_ASYNC_PIPELINE_THREADS");
        const u32 bine_threads =
            std::max(bine_env && *bine_env ? u32(std::strtoul(bine_env, nullptr, 10))
                                 : std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u),
                     1u);
        compiler = std::make_unique<PipelineCompiler>(bine_threads);
        std::printf("GPU: new pipelines of passes drawn every frame compile on %u threads "
                    "(BB_ASYNC_PIPELINES=0: on the GPU thread, the game waits)\n",
                    bine_threads);
    }
    return *compiler;
}

std::string PipelineCache::GetShaderName(HwStage bine_stage, u64 bine_hash, std::optional<size_t> bine_perm) {
    if (bine_perm) {
        return fmt::format("{}_{:#018x}_{}", bine_stage, bine_hash, *bine_perm);
    }
    return fmt::format("{}_{:#018x}", bine_stage, bine_hash);
}

void PipelineCache::DumpShader(std::span<const u32> bine_code, u64 bine_hash, HwStage bine_stage,
                               size_t bine_permIdx, std::string_view bine_ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }
    using namespace Common::FS;
    const auto bine_dumpDir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(bine_dumpDir)) {
        std::filesystem::create_directories(bine_dumpDir);
    }
    const auto bine_filename = fmt::format("{}.{}", GetShaderName(bine_stage, bine_hash, bine_permIdx), bine_ext);
    const auto bine_file = IOFile{bine_dumpDir / bine_filename, FileAccessMode::Create};
    bine_file.WriteSpan(bine_code);
}

} // namespace Vulkan
