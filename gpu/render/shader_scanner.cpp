// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/shader_scanner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/hash.h"
#include "common/logging/log.h"
#include "render/gpl_spirv_cache.h"
#include "render/gpl_state_cache.h"
#include "render/pipeline_gpl.h"
#include "render/shader_scan.h"
#include "render/shader_v2.h"
#include "render/v2_float_modes.h"
#include "render/v2_frontend_cache.h"
#include "render/v2_ready_gate.h"
#include "render/v2_stage_synth.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/info.h"
#include "shader/profile.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/spirv/spirv.h"
#include "shim/bb_env.h"

namespace Vulkan::ShaderV2 {

namespace {

u64 SplitMix64(u64 x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

std::optional<GcnV2::Spirv::Stage> MapOrbShdrStage(u32 orb_type) noexcept {
    switch (orb_type) {
    case 0:
        return GcnV2::Spirv::Stage::Fragment;
    case 1:
        return GcnV2::Spirv::Stage::Vertex;
    case 2:
        return GcnV2::Spirv::Stage::Export;
    case 3:
        return GcnV2::Spirv::Stage::Local;
    case 4:
        return GcnV2::Spirv::Stage::Compute;
    case 5:
        return GcnV2::Spirv::Stage::Geometry;
    case 7:
        return GcnV2::Spirv::Stage::Hull;
    case 8:
        return GcnV2::Spirv::Stage::Domain;
    default:
        return std::nullopt;
    }
}

Shader::SwStage SwStageOf(GcnV2::Spirv::Stage stage) noexcept {
    switch (stage) {
    case GcnV2::Spirv::Stage::Fragment:
        return Shader::SwStage::Fragment;
    case GcnV2::Spirv::Stage::Compute:
        return Shader::SwStage::Compute;
    case GcnV2::Spirv::Stage::Geometry:
        return Shader::SwStage::Geometry;
    case GcnV2::Spirv::Stage::Hull:
        return Shader::SwStage::TessellationControl;
    case GcnV2::Spirv::Stage::Domain:
        return Shader::SwStage::TessellationEval;
    case GcnV2::Spirv::Stage::Vertex:
    case GcnV2::Spirv::Stage::Export:
    case GcnV2::Spirv::Stage::Local:
    default:
        return Shader::SwStage::Vertex;
    }
}

u32 ReadPrecompileMaxEnv() noexcept {
    const char* env = bb_env("BB_SHADER_PRECOMPILE_MAX");
    if (env == nullptr || env[0] == '\0') {
        return 0;
    }
    char* end = nullptr;
    const unsigned long val = std::strtoul(env, &end, 10);
    if (end == env || *end != '\0') {
        return 0;
    }
    return static_cast<u32>(val);
}

struct ScannedProgram {
    u64 hash = 0;
    u32 orb_type = 0;
    GcnV2::Spirv::Stage stage = GcnV2::Spirv::Stage::Fragment;
    std::vector<u32> code;
};

struct ScanCollector {
    std::mutex mutex;
    std::vector<ScannedProgram> programs;
    std::atomic<u64> fingerprint{0};
};

void CollectProgramVisitor(void* context, const BbShaderScan::Program& program,
                           std::span<const u8> code_bytes) {
    auto* collector = static_cast<ScanCollector*>(context);
    const auto stage = MapOrbShdrStage(program.type);
    if (!stage.has_value() || code_bytes.size() < sizeof(u32)) {
        return;
    }

    const u64 item_fp = SplitMix64(program.hash ^ (u64(program.type) << 56) ^
                                   (u64(program.length) << 32));
    collector->fingerprint.fetch_xor(item_fp, std::memory_order_relaxed);

    const size_t word_count = code_bytes.size() / sizeof(u32);
    std::vector<u32> words(word_count);
    std::memcpy(words.data(), code_bytes.data(), word_count * sizeof(u32));

    std::lock_guard lock{collector->mutex};
    collector->programs.push_back(ScannedProgram{
        .hash = program.hash,
        .orb_type = program.type,
        .stage = *stage,
        .code = std::move(words),
    });
}

u32 ComputeEntryUserDataMask(const GcnV2::FrontEnd& front) noexcept {
    u32 ud_mask = 0;
    for (const auto& val : front.ir.values) {
        if (val.kind == GcnV2::Ir::ValueKind::Entry && val.var != GcnV2::Ir::NoVar) {
            const auto vr = GcnV2::Ir::VariableOf(val.var);
            if (vr.kind == GcnV2::Ir::VarKind::Sgpr && vr.index < 16u) {
                ud_mask |= 1u << vr.index;
            }
        }
    }
    return ud_mask;
}

u64 ComputeCanonicalReadyStageStateHash(u64 pgm_hash, GcnV2::Spirv::Stage stage,
                                        u64 base_stage_hash, u32 subgroup_size,
                                        const Shader::Profile& profile,
                                        const GcnV2::Spirv::ReadyInfo& ready_info) {
    u64 state = base_stage_hash;
    state ^= profile.needs_buffer_offsets ? (1ull << 63) : 0;
    state = HashCombine(state, FloatModesHash(GcnV2::Spirv::FloatModes{}));
    state = HashCombine(state, u64(0)); // BufferFormatsState (0 when no formatted buffers)
    state = HashCombine(state, u64(0)); // TableFormatsState (0 when no table formatted buffers)
    if (stage == GcnV2::Spirv::Stage::Fragment) {
        state = BindlessStageStateForFragment(pgm_hash, state);
    }
    state = HashCombine(state, u64(subgroup_size));
    return V2Ready::StageState(state, ready_info.page_shift, ready_info.allow_images,
                               ready_info.verify, ready_info.scene_mip_bias,
                               ready_info.multistage, ready_info.flat_only);
}

bool CompileGplStageLibrary(const PrecompileOptions& opts, u64 pgm_hash,
                            GcnV2::Spirv::Stage stage, u64 stage_state_hash, u32 subgroup_size,
                            bool sample_shading_enable,
                            const std::array<u32, Shader::AbiV2::SpecConstantCount>* spec_values,
                            std::span<const u32> spirv) {
    if (opts.gpl_manager == nullptr || !opts.gpl_manager->IsSupported() || !opts.device ||
        !opts.ready_layout || spirv.empty()) {
        return false;
    }
    if (stage != GcnV2::Spirv::Stage::Vertex && stage != GcnV2::Spirv::Stage::Fragment) {
        return false;
    }

    auto [mod_res, shader_mod] = opts.device.createShaderModuleUnique({
        .codeSize = spirv.size() * sizeof(u32),
        .pCode = spirv.data(),
    });
    if (mod_res != vk::Result::eSuccess || !shader_mod) {
        return false;
    }

    if (stage == GcnV2::Spirv::Stage::Vertex) {
        const u64 vs_hash = StageHash(pgm_hash, u32(Shader::SwStage::Vertex), stage_state_hash);
        const GplPreRasterKey key{
            .vs_hash = vs_hash,
            .layout = opts.ready_layout,
        };
        const GplPreRasterDesc desc{
            .vs_module = *shader_mod,
            .vs_subgroup_size = subgroup_size != 0u ? std::optional<u32>{subgroup_size}
                                                   : std::nullopt,
        };
        return bool(opts.gpl_manager->GetOrCreatePreRaster(key, desc, opts.pipeline_cache));
    }

    const auto default_specs = IdentityColorSpecConstants();
    const auto& active_specs = spec_values != nullptr ? *spec_values : default_specs;
    const u64 fs_hash = StageHash(pgm_hash, u32(Shader::SwStage::Fragment), stage_state_hash);
    const GplFragmentShaderKey key{
        .fs_hash = fs_hash,
        .color_spec_hash = GplManager::HashColorSpecConstants(active_specs),
        .layout = opts.ready_layout,
        .rasterization_samples = vk::SampleCountFlagBits::e1,
        .sample_shading_enable = sample_shading_enable,
        .has_spec_constants = true,
    };
    const GplFragmentShaderDesc desc{
        .fs_module = *shader_mod,
        .fs_subgroup_size = subgroup_size != 0u ? std::optional<u32>{subgroup_size} : std::nullopt,
        .spec_values = active_specs,
    };
    return bool(opts.gpl_manager->GetOrCreateFragmentShader(key, desc, opts.pipeline_cache));
}

bool StopRequested(const PrecompileOptions& opts) noexcept {
    return opts.stop_requested != nullptr &&
           opts.stop_requested->load(std::memory_order_acquire);
}

GplSpirvCacheEntry MakeSpirvCacheEntry(
    u8 stage, u64 pgm_hash, u64 stage_state_hash, u32 subgroup_size, bool sample_shading_enable,
    const std::array<u32, Shader::AbiV2::SpecConstantCount>* spec_values,
    std::span<const u32> spirv) {
    GplSpirvCacheEntry entry{};
    entry.stage = stage;
    entry.sample_shading_enable = sample_shading_enable;
    entry.has_spec_constants = spec_values != nullptr;
    entry.pgm_hash = pgm_hash;
    entry.stage_state_hash = stage_state_hash;
    entry.subgroup_size = subgroup_size;
    if (spec_values != nullptr) {
        entry.spec_values = *spec_values;
    }
    entry.spirv.assign(spirv.begin(), spirv.end());
    return entry;
}

} // namespace

std::filesystem::path ShaderScanner::ResolveGameDirectory() {
    std::error_code ec;
    if (const char* env = bb_env("BB_SHADER_GAME_DIR"); env != nullptr && env[0] != '\0') {
        std::filesystem::path p{env};
        if (std::filesystem::is_directory(p, ec)) {
            return p;
        }
    }
#ifndef _WIN32
    std::ifstream cmdline{"/proc/self/cmdline", std::ios::binary};
    if (cmdline) {
        std::string raw((std::istreambuf_iterator<char>(cmdline)),
                        std::istreambuf_iterator<char>());
        std::vector<std::string> args;
        size_t pos = 0;
        while (pos < raw.size()) {
            const size_t nul = raw.find('\0', pos);
            const size_t end = (nul == std::string::npos) ? raw.size() : nul;
            if (end > pos) {
                args.emplace_back(raw.data() + pos, end - pos);
            }
            pos = end + 1;
        }
        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i] == "--app0" && i + 1 < args.size()) {
                std::filesystem::path p{args[i + 1]};
                if (std::filesystem::is_directory(p, ec)) {
                    return p;
                }
            }
            if (args[i].ends_with("eboot.bin") || args[i].ends_with("eboot.elf")) {
                std::filesystem::path parent = std::filesystem::path{args[i]}.parent_path();
                if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
                    return parent;
                }
            }
        }
    }
#endif
    return {};
}

u32 ShaderScanner::WorkerThreadCount() {
    if (const char* env = bb_env("BB_IMPORT_THREADS"); env != nullptr && env[0] != '\0') {
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(env, &end, 10);
        if (end != env && *end == '\0' && parsed >= 1) {
            return std::clamp(static_cast<u32>(parsed), 1u, 16u);
        }
    }
    const u32 hw = std::thread::hardware_concurrency();
    const u32 def = hw > 1u ? (hw - 1u) : 1u;
    return std::clamp(def, 1u, 12u);
}

bool ShaderScanner::HasValidWarmCache(const PrecompileOptions& options) {
    if (!options.use_spirv_cache) {
        return false;
    }
    const std::filesystem::path game_dir =
        options.game_dir.empty() ? ResolveGameDirectory() : options.game_dir;
    std::error_code ec;
    if (game_dir.empty() || !std::filesystem::is_directory(game_dir, ec)) {
        return false;
    }
    const u64 game_dir_stamp = ComputeGameDirStamp(game_dir);
    const Shader::Profile fallback_profile{};
    const Shader::Profile& profile =
        options.profile != nullptr ? *options.profile : fallback_profile;
    const GcnV2::Spirv::ReadyInfo ready_info =
        options.ready_info.value_or(MakeCanonicalReadyInfo(profile));
    const GplStateCacheKey cache_key =
        MakeDefaultGplStateCacheKey(ready_info, &profile, game_dir_stamp);
    const std::filesystem::path spirv_cache_path = options.gpl_spirv_cache_path.empty()
                                                       ? GplSpirvCache::DefaultPath()
                                                       : options.gpl_spirv_cache_path;
    return GplSpirvCache::IsHeaderValid(spirv_cache_path, cache_key);
}

PrecompileProgress& ShaderScanner::Progress() {
    static PrecompileProgress progress;
    return progress;
}

PrecompileStats ShaderScanner::RunStartupPrecompile(const PrecompileOptions& options) {
    PrecompileStats stats{};
    const auto t_start = std::chrono::steady_clock::now();
    PrecompileProgress& progress = Progress();
    progress.total.store(0, std::memory_order_relaxed);
    progress.done.store(0, std::memory_order_relaxed);

    if (StopRequested(options)) {
        stats.stopped = true;
        return stats;
    }

    std::filesystem::path game_dir =
        options.game_dir.empty() ? ResolveGameDirectory() : options.game_dir;
    std::error_code ec;
    if (game_dir.empty() || !std::filesystem::is_directory(game_dir, ec)) {
        return stats;
    }

    const u64 game_dir_stamp = ComputeGameDirStamp(game_dir);
    stats.game_scan_fingerprint = game_dir_stamp;

    const Shader::Profile fallback_profile{};
    const Shader::Profile& profile =
        options.profile != nullptr ? *options.profile : fallback_profile;
    const GcnV2::Spirv::ReadyInfo ready_info =
        options.ready_info.value_or(MakeCanonicalReadyInfo(profile));
    const GplStateCacheKey cache_key =
        MakeDefaultGplStateCacheKey(ready_info, &profile, game_dir_stamp);

    // Load previously observed per-stage states from gpl_states.bin.
    std::unordered_map<u64, std::vector<GplStageStateEntry>> extra_by_program;
    if (options.load_gpl_states) {
        const std::filesystem::path states_path =
            options.gpl_states_path.empty() ? GplStateCache::DefaultPath() : options.gpl_states_path;
        if (GplStateCache::Global().Load(states_path, cache_key)) {
            auto loaded = GplStateCache::Global().AllEntries();
            stats.gpl_states_loaded = loaded.size();
            for (auto& entry : loaded) {
                extra_by_program[entry.pgm_hash].push_back(std::move(entry));
            }
        }
    }

    const u32 max_programs =
        options.max_programs != 0 ? options.max_programs : ReadPrecompileMaxEnv();
    const std::filesystem::path spirv_cache_path = options.gpl_spirv_cache_path.empty()
                                                       ? GplSpirvCache::DefaultPath()
                                                       : options.gpl_spirv_cache_path;

    // Warm start: load precompiled SPIR-V from gpl_spirv_cache.bin without ScanGame/V2FrontEnd.
    std::vector<GplSpirvCacheEntry> cached_spirv;
    if (options.use_spirv_cache && max_programs == 0 &&
        GplSpirvCache::Load(spirv_cache_path, cache_key, cached_spirv)) {
        stats.ran = true;
        stats.cache_hit = true;
        stats.spirv_cache_loaded = cached_spirv.size();

        if (!cached_spirv.empty() && options.compile_spirv) {
            const u32 num_threads = std::min<u32>(
                options.num_threads != 0 ? options.num_threads : WorkerThreadCount(),
                static_cast<u32>(cached_spirv.size()));
            std::atomic<size_t> next_index{0};
            std::atomic<u64> pre_raster_compiled{0};
            std::atomic<u64> fragment_shader_compiled{0};
            std::atomic<bool> stopped{false};
            // A new driver build has none of these in its own cache: each is a full compile then
            // (5,671 took 26 minutes on an Arc B390 after a Mesa update); the startup screen
            // counts them.
            progress.total.store(cached_spirv.size(), std::memory_order_relaxed);

            auto warm_worker = [&] {
                for (;;) {
                    if (StopRequested(options)) {
                        stopped.store(true, std::memory_order_relaxed);
                        break;
                    }
                    const size_t idx = next_index.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= cached_spirv.size()) {
                        break;
                    }
                    const GplSpirvCacheEntry& e = cached_spirv[idx];
                    const auto stage = (e.stage == GplSpirvCacheEntry::StageVertex)
                                           ? GcnV2::Spirv::Stage::Vertex
                                           : GcnV2::Spirv::Stage::Fragment;
                    const auto* spec_ptr = e.has_spec_constants ? &e.spec_values : nullptr;
                    if (CompileGplStageLibrary(options, e.pgm_hash, stage, e.stage_state_hash,
                                               e.subgroup_size, e.sample_shading_enable, spec_ptr,
                                               e.spirv)) {
                        if (stage == GcnV2::Spirv::Stage::Vertex) {
                            pre_raster_compiled.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            fragment_shader_compiled.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    progress.done.fetch_add(1, std::memory_order_relaxed);
                }
            };

            std::vector<std::thread> pool;
            pool.reserve(num_threads > 0 ? num_threads - 1 : 0);
            for (u32 t = 1; t < num_threads; ++t) {
                pool.emplace_back(warm_worker);
            }
            warm_worker();
            for (auto& t : pool) {
                t.join();
            }

            stats.pre_raster_compiled = pre_raster_compiled.load(std::memory_order_relaxed);
            stats.fragment_shader_compiled =
                fragment_shader_compiled.load(std::memory_order_relaxed);
            stats.stopped = stopped.load(std::memory_order_relaxed);
        }

        stats.wall_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start)
                .count();
        LOG_INFO(Render,
                 "ShaderScanner: cache_hit=1, loaded {} entries from gpl_spirv_cache.bin "
                 "(VS PreRaster: {}, PS Fragment: {}), gpl_states.bin loaded {} in {:.1f} ms",
                 stats.spirv_cache_loaded, stats.pre_raster_compiled,
                 stats.fragment_shader_compiled, stats.gpl_states_loaded, stats.wall_ms);
        std::printf(
            "ShaderScanner: cache_hit=1, loaded %llu entries from gpl_spirv_cache.bin "
            "(VS PreRaster: %llu, PS Fragment: %llu), gpl_states.bin loaded %llu in %.1f ms\n",
            static_cast<unsigned long long>(stats.spirv_cache_loaded),
            static_cast<unsigned long long>(stats.pre_raster_compiled),
            static_cast<unsigned long long>(stats.fragment_shader_compiled),
            static_cast<unsigned long long>(stats.gpl_states_loaded), stats.wall_ms);
        return stats;
    }

    ScanCollector collector;
    const std::string game_dir_str = game_dir.string();
    if (BbShaderScan::ScanGame(game_dir_str.c_str(), nullptr, CollectProgramVisitor, &collector) !=
        0) {
        return stats;
    }

    stats.ran = true;

    // Deterministic ordering and optional BB_SHADER_PRECOMPILE_MAX cap.
    std::sort(collector.programs.begin(), collector.programs.end(),
              [](const ScannedProgram& a, const ScannedProgram& b) {
                  return a.hash < b.hash;
              });
    if (max_programs != 0 && collector.programs.size() > max_programs) {
        collector.programs.resize(max_programs);
    }
    stats.programs_scanned = collector.programs.size();
    progress.total.store(collector.programs.size(), std::memory_order_relaxed);

    if (collector.programs.empty() || StopRequested(options)) {
        stats.stopped = StopRequested(options);
        stats.wall_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start)
                .count();
        return stats;
    }

    const u32 num_threads =
        std::min<u32>(options.num_threads != 0 ? options.num_threads : WorkerThreadCount(),
                      static_cast<u32>(collector.programs.size()));

    std::atomic<size_t> next_index{0};
    std::atomic<u64> frontend_warmed{0};
    std::atomic<u64> ready_eligible{0};
    std::atomic<u64> spirv_compiled{0};
    std::atomic<u64> pre_raster_compiled{0};
    std::atomic<u64> fragment_shader_compiled{0};
    std::atomic<u64> compute_compiled{0};
    std::atomic<u64> gpl_states_compiled{0};
    std::atomic<u64> failed_programs{0};
    std::atomic<u64> processed_programs{0};
    std::atomic<u64> frontend_ns_total{0};
    std::atomic<u64> spirv_ns_total{0};
    std::atomic<u64> gpl_ns_total{0};
    std::atomic<u64> stage_vs{0}, stage_ps{0}, stage_cs{0}, stage_other{0};
    std::atomic<bool> stopped{false};
    std::mutex refusal_mutex;
    std::unordered_map<std::string, u64> refusal_counts;
    std::mutex progress_mutex;
    auto last_progress = t_start;
    std::mutex spirv_collect_mutex;
    std::vector<GplSpirvCacheEntry> collected_spirv;

    auto maybe_print_progress = [&](u64 done) {
        progress.done.fetch_add(1, std::memory_order_relaxed); // once per program, as `done`
        const auto now = std::chrono::steady_clock::now();
        std::unique_lock lock{progress_mutex, std::try_to_lock};
        if (!lock.owns_lock()) {
            return;
        }
        if (std::chrono::duration<double, std::milli>(now - last_progress).count() >= 2000.0) {
            last_progress = now;
            const double pct =
                collector.programs.empty()
                    ? 100.0
                    : (100.0 * static_cast<double>(done) / static_cast<double>(collector.programs.size()));
            std::printf("ShaderScanner: precompiling %llu / %zu (%.0f%%) "
                        "[SPIR-V: %llu, VS: %llu, PS: %llu, CS: %llu]\n",
                        static_cast<unsigned long long>(done), collector.programs.size(), pct,
                        static_cast<unsigned long long>(spirv_compiled.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(pre_raster_compiled.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(fragment_shader_compiled.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(compute_compiled.load(std::memory_order_relaxed)));
            std::fflush(stdout);
        }
    };

    auto worker = [&] {
        std::vector<GplSpirvCacheEntry> local_spirv;
        std::unordered_map<std::string, u64> local_refusals;
        for (;;) {
            if (StopRequested(options)) {
                stopped.store(true, std::memory_order_relaxed);
                break;
            }
            const size_t idx = next_index.fetch_add(1, std::memory_order_relaxed);
            if (idx >= collector.programs.size()) {
                break;
            }
            const ScannedProgram& prog = collector.programs[idx];
            if (prog.stage == GcnV2::Spirv::Stage::Vertex) {
                stage_vs.fetch_add(1, std::memory_order_relaxed);
            } else if (prog.stage == GcnV2::Spirv::Stage::Fragment) {
                stage_ps.fetch_add(1, std::memory_order_relaxed);
            } else if (prog.stage == GcnV2::Spirv::Stage::Compute) {
                stage_cs.fetch_add(1, std::memory_order_relaxed);
            } else {
                stage_other.fetch_add(1, std::memory_order_relaxed);
            }
            const auto t_fe0 = std::chrono::steady_clock::now();
            auto cached =
                V2FrontEndCache::Global().GetOrBuild(prog.hash, prog.stage, 0u, prog.code);
            frontend_ns_total.fetch_add(
                static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - t_fe0)
                                     .count()),
                std::memory_order_relaxed);
            if (!cached || !cached->front || !cached->front->ok) {
                failed_programs.fetch_add(1, std::memory_order_relaxed);
                const std::string r =
                    (cached && cached->front && !cached->front->reason.empty())
                        ? cached->front->reason
                        : std::string("frontend_failed");
                const std::string d =
                    (cached && cached->front) ? cached->front->detail : std::string{};
                std::string k = r;
                if (!d.empty()) {
                    k += ": ";
                    k += d.size() > 64 ? d.substr(0, 64) : d;
                }
                ++local_refusals[k];
                const u64 done = processed_programs.fetch_add(1, std::memory_order_relaxed) + 1;
                maybe_print_progress(done);
                continue;
            }
            frontend_warmed.fetch_add(1, std::memory_order_relaxed);
            if (cached->ready_roots_ok || prog.stage == GcnV2::Spirv::Stage::Compute) {
                ready_eligible.fetch_add(1, std::memory_order_relaxed);
            }

            if (!options.compile_spirv) {
                const u64 done = processed_programs.fetch_add(1, std::memory_order_relaxed) + 1;
                maybe_print_progress(done);
                continue;
            }

            // 1. Canonical StageInfo synthesis + SPIR-V + GPL library compilation.
            if (prog.stage == GcnV2::Spirv::Stage::Vertex ||
                prog.stage == GcnV2::Spirv::Stage::Fragment ||
                prog.stage == GcnV2::Spirv::Stage::Compute) {
                const auto t_spv0 = std::chrono::steady_clock::now();
                const CanonicalStageCompileResult res =
                    TryCompileCanonicalStageSpirv(*cached, profile, ready_info);
                spirv_ns_total.fetch_add(
                    static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - t_spv0)
                                         .count()),
                    std::memory_order_relaxed);
                if (res.ok && !res.spirv.empty()) {
                    spirv_compiled.fetch_add(1, std::memory_order_relaxed);
                    if (prog.stage == GcnV2::Spirv::Stage::Vertex && res.vertex_info.has_value()) {
                        const u64 sh = ComputeCanonicalReadyStageStateHash(
                            prog.hash, prog.stage, VertexStageHash(*res.vertex_info),
                            res.subgroup_size, profile, ready_info);
                        const auto t_gpl0 = std::chrono::steady_clock::now();
                        const bool gpl_ok = CompileGplStageLibrary(
                            options, prog.hash, prog.stage, sh, res.subgroup_size, false, nullptr,
                            res.spirv);
                        gpl_ns_total.fetch_add(
                            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - t_gpl0)
                                                 .count()),
                            std::memory_order_relaxed);
                        if (gpl_ok) {
                            pre_raster_compiled.fetch_add(1, std::memory_order_relaxed);
                            if (options.use_spirv_cache) {
                                local_spirv.push_back(MakeSpirvCacheEntry(
                                    GplSpirvCacheEntry::StageVertex, prog.hash, sh,
                                    res.subgroup_size, false, nullptr, res.spirv));
                            }
                        }
                    } else if (prog.stage == GcnV2::Spirv::Stage::Fragment &&
                               res.fragment_info.has_value()) {
                        const u64 sh = ComputeCanonicalReadyStageStateHash(
                            prog.hash, prog.stage, FragmentStageHash(*res.fragment_info),
                            res.subgroup_size, profile, ready_info);
                        const bool sample_shading =
                            res.fragment_info->persp_sample || res.fragment_info->linear_sample;
                        const auto t_gpl0 = std::chrono::steady_clock::now();
                        const bool gpl_ok = CompileGplStageLibrary(
                            options, prog.hash, prog.stage, sh, res.subgroup_size, sample_shading,
                            nullptr, res.spirv);
                        gpl_ns_total.fetch_add(
                            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - t_gpl0)
                                                 .count()),
                            std::memory_order_relaxed);
                        if (gpl_ok) {
                            fragment_shader_compiled.fetch_add(1, std::memory_order_relaxed);
                            if (options.use_spirv_cache) {
                                local_spirv.push_back(MakeSpirvCacheEntry(
                                    GplSpirvCacheEntry::StageFragment, prog.hash, sh,
                                    res.subgroup_size, sample_shading, nullptr, res.spirv));
                            }
                        }
                    } else if (prog.stage == GcnV2::Spirv::Stage::Compute) {
                        compute_compiled.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    std::string k = res.reason.empty() ? std::string("compile_failed") : res.reason;
                    if (!res.detail.empty()) {
                        k += ": ";
                        k += res.detail.size() > 64 ? res.detail.substr(0, 64) : res.detail;
                    }
                    ++local_refusals[k];
                }
            } else {
                ++local_refusals["skipped_non_vs_ps_cs_stage"];
            }

            // 2. Additional observed stage states loaded from gpl_states.bin.
            const auto extra_it = extra_by_program.find(prog.hash);
            if (extra_it != extra_by_program.end()) {
                const u32 ud_mask = ComputeEntryUserDataMask(*cached->front);
                for (const GplStageStateEntry& entry : extra_it->second) {
                    if (StopRequested(options)) {
                        stopped.store(true, std::memory_order_relaxed);
                        break;
                    }
                    if (entry.hw_stage != static_cast<u8>(prog.orb_type) &&
                        entry.sw_stage != static_cast<u8>(SwStageOf(prog.stage))) {
                        continue;
                    }
                    GcnV2::TranslateOptions tr_opts{};
                    tr_opts.subgroup_size = entry.subgroup_size;
                    tr_opts.user_data_binding = GcnV2::Spirv::IsVertexClass(prog.stage)
                                                    ? Vulkan::ShaderV2::UserDataBindingVertex
                                                    : Vulkan::ShaderV2::UserDataBindingFragment;
                    tr_opts.user_data_vertex = GcnV2::Spirv::IsVertexClass(prog.stage);
                    tr_opts.buffer_offsets = profile.needs_buffer_offsets;
                    tr_opts.program_hash = prog.hash;
                    tr_opts.user_data_mask = ud_mask;
                    tr_opts.float_modes = &entry.float_modes;
                    tr_opts.ready =
                        (prog.stage == GcnV2::Spirv::Stage::Compute) ? nullptr : &ready_info;

                    if (entry.has_vertex && GcnV2::Spirv::IsVertexClass(prog.stage)) {
                        tr_opts.vertex = &entry.vertex;
                        tr_opts.exports = &entry.vertex.exports;
                    } else if (entry.has_fragment &&
                               prog.stage == GcnV2::Spirv::Stage::Fragment) {
                        tr_opts.fragment = &entry.fragment;
                        tr_opts.bindless = ready_info.allow_images;
                    } else if (entry.has_compute &&
                               prog.stage == GcnV2::Spirv::Stage::Compute) {
                        tr_opts.compute = &entry.compute;
                        tr_opts.ready = nullptr;
                    } else {
                        continue;
                    }

                    const GcnV2::Translation tr =
                        GcnV2::Translate(*cached->front, prog.stage, tr_opts);
                    if (tr.ok && !tr.spirv.empty()) {
                        gpl_states_compiled.fetch_add(1, std::memory_order_relaxed);
                        if (prog.stage == GcnV2::Spirv::Stage::Vertex && entry.has_vertex) {
                            if (CompileGplStageLibrary(options, prog.hash, prog.stage,
                                                       entry.stage_state_hash, entry.subgroup_size,
                                                       false, nullptr, tr.spirv)) {
                                pre_raster_compiled.fetch_add(1, std::memory_order_relaxed);
                                if (options.use_spirv_cache) {
                                    local_spirv.push_back(MakeSpirvCacheEntry(
                                        GplSpirvCacheEntry::StageVertex, prog.hash,
                                        entry.stage_state_hash, entry.subgroup_size, false, nullptr,
                                        tr.spirv));
                                }
                            }
                        } else if (prog.stage == GcnV2::Spirv::Stage::Fragment &&
                                   entry.has_fragment) {
                            const auto* spec_ptr = entry.has_color_spec_constants
                                                       ? &entry.color_spec_constants
                                                       : nullptr;
                            const bool sample_shading =
                                entry.fragment.persp_sample || entry.fragment.linear_sample;
                            if (CompileGplStageLibrary(options, prog.hash, prog.stage,
                                                       entry.stage_state_hash, entry.subgroup_size,
                                                       sample_shading, spec_ptr, tr.spirv)) {
                                fragment_shader_compiled.fetch_add(1, std::memory_order_relaxed);
                                if (options.use_spirv_cache) {
                                    local_spirv.push_back(MakeSpirvCacheEntry(
                                        GplSpirvCacheEntry::StageFragment, prog.hash,
                                        entry.stage_state_hash, entry.subgroup_size, sample_shading,
                                        spec_ptr, tr.spirv));
                                }
                            }
                        } else if (prog.stage == GcnV2::Spirv::Stage::Compute) {
                            compute_compiled.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
            const u64 done = processed_programs.fetch_add(1, std::memory_order_relaxed) + 1;
            maybe_print_progress(done);
        }
        if (!local_refusals.empty()) {
            std::lock_guard lock{refusal_mutex};
            for (const auto& [k, v] : local_refusals) {
                refusal_counts[k] += v;
            }
        }
        if (!local_spirv.empty()) {
            std::lock_guard lock{spirv_collect_mutex};
            collected_spirv.insert(collected_spirv.end(),
                                   std::make_move_iterator(local_spirv.begin()),
                                   std::make_move_iterator(local_spirv.end()));
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(num_threads > 0 ? num_threads - 1 : 0);
    for (u32 t = 1; t < num_threads; ++t) {
        pool.emplace_back(worker);
    }
    worker();
    for (auto& t : pool) {
        t.join();
    }

    stats.frontend_warmed = frontend_warmed.load(std::memory_order_relaxed);
    stats.ready_eligible = ready_eligible.load(std::memory_order_relaxed);
    stats.spirv_compiled = spirv_compiled.load(std::memory_order_relaxed);
    stats.pre_raster_compiled = pre_raster_compiled.load(std::memory_order_relaxed);
    stats.fragment_shader_compiled = fragment_shader_compiled.load(std::memory_order_relaxed);
    stats.compute_compiled = compute_compiled.load(std::memory_order_relaxed);
    stats.gpl_states_compiled = gpl_states_compiled.load(std::memory_order_relaxed);
    stats.failed_programs = failed_programs.load(std::memory_order_relaxed);
    stats.stopped = stopped.load(std::memory_order_relaxed);

    u64 spirv_saved = 0;
    if (!stats.stopped && options.use_spirv_cache && max_programs == 0 &&
        !collected_spirv.empty()) {
        if (GplSpirvCache::Save(spirv_cache_path, cache_key, collected_spirv)) {
            spirv_saved = collected_spirv.size();
        }
    }

    stats.wall_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start)
            .count();

    LOG_INFO(Render,
             "ShaderScanner: cache_hit=0, {} programs scanned, {} FrontEnd warmed ({} Ready-eligible), "
             "{} SPIR-V compiled (VS PreRaster: {}, PS Fragment: {}, CS: {}), "
             "gpl_states.bin loaded {} (compiled {}), gpl_spirv_cache saved {} in {:.1f} ms{}",
             stats.programs_scanned, stats.frontend_warmed, stats.ready_eligible,
             stats.spirv_compiled, stats.pre_raster_compiled, stats.fragment_shader_compiled,
             stats.compute_compiled, stats.gpl_states_loaded, stats.gpl_states_compiled,
             spirv_saved, stats.wall_ms, stats.stopped ? " [stopped]" : "");
    std::printf("ShaderScanner: cache_hit=0, %zu programs scanned, %llu FrontEnd warmed (%llu Ready-eligible), "
                "%llu SPIR-V compiled (VS PreRaster: %llu, PS Fragment: %llu, CS: %llu), "
                "gpl_states.bin loaded %llu (compiled %llu), gpl_spirv_cache saved %llu in %.1f ms%s\n",
                stats.programs_scanned, static_cast<unsigned long long>(stats.frontend_warmed),
                static_cast<unsigned long long>(stats.ready_eligible),
                static_cast<unsigned long long>(stats.spirv_compiled),
                static_cast<unsigned long long>(stats.pre_raster_compiled),
                static_cast<unsigned long long>(stats.fragment_shader_compiled),
                static_cast<unsigned long long>(stats.compute_compiled),
                static_cast<unsigned long long>(stats.gpl_states_loaded),
                static_cast<unsigned long long>(stats.gpl_states_compiled),
                static_cast<unsigned long long>(spirv_saved), stats.wall_ms,
                stats.stopped ? " [stopped]" : "");
    std::printf("ShaderScanner: stages scanned (VS: %llu, PS: %llu, CS: %llu, other: %llu), "
                "cpu_ms (FrontEnd: %.1f, SPIR-V: %.1f, GPL: %.1f, threads: %u)\n",
                static_cast<unsigned long long>(stage_vs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(stage_ps.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(stage_cs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(stage_other.load(std::memory_order_relaxed)),
                static_cast<double>(frontend_ns_total.load(std::memory_order_relaxed)) / 1e6,
                static_cast<double>(spirv_ns_total.load(std::memory_order_relaxed)) / 1e6,
                static_cast<double>(gpl_ns_total.load(std::memory_order_relaxed)) / 1e6,
                num_threads);
    if (!refusal_counts.empty()) {
        std::vector<std::pair<std::string, u64>> sorted(refusal_counts.begin(),
                                                        refusal_counts.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        const size_t limit = std::min<size_t>(sorted.size(), 15);
        std::printf("ShaderScanner: top %zu canonical refusal reasons:\n", limit);
        for (size_t i = 0; i < limit; ++i) {
            std::printf("  %6llu  %s\n", static_cast<unsigned long long>(sorted[i].second),
                        sorted[i].first.c_str());
        }
    }
    std::fflush(stdout);

    return stats;
}

} // namespace Vulkan::ShaderV2
