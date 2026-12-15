// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/shader_stats.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include "common/elf_info.h"
#include "common/hash.h"
#include "common/path_util.h"
#include "cp/command_processor.h"
#include "gcn/decoder.h"
#include "games/game_profile.h"
#include "render/pipeline_cache.h"
#include "render/pipeline_store.h"
#include "render/shader_rebuild.h"
#include "render/shader_capture.h"
#include "render/scheduler.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "shader/spirv_opt.h"
#include "shim/bb_env.h"
#include "vulkan/instance.h"

namespace BbShaderStats {

namespace {

std::atomic<bool> available{false};
std::atomic<u64> rows{0};
std::atomic<u64> ok_rows{0};
std::atomic<bool> csv_failed{false};

/// The original PS4 program's code size and register allocation, from the .in records of the
/// cache: shadPS4's GCN decoder advances by each instruction's real length (4 or 8 bytes).
struct GcnOriginal {
    u32 instructions = 0;
    u32 vgprs = 0;
    s32 sgprs = -1; ///< PGM_RSRC1's SGPRS is not kept in the .in record
};
std::map<std::pair<u64, u64>, GcnOriginal> gcn_originals;

const GcnOriginal* FindGcn(const Stage& stage) {
    const auto found = gcn_originals.find({stage.program, stage.permutation});
    return found == gcn_originals.end() ? nullptr : &found->second;
}


std::mutex csv_mutex;
std::ofstream csv;
bool csv_tried = false;

constexpr const char* CsvHeader =
    "label,opt,module_opt,stage,program,permutation,pipeline,gcn_instructions,gcn_vgprs,gcn_sgprs,"
    "executable,subgroup_size,instructions,vgprs,sgprs,"
    "spilled_vgprs,spilled_sgprs,scratch,lds,subgroups_per_simd,code_size,latency,"
    "inverse_throughput,valu,salu,vmem,smem,branches,copies,driver_hash,status,all_stats";

const char* StageName(u32 sw_stage) {
    static constexpr const char* names[] = {"fragment", "tess-control", "tess-eval",
                                            "vertex", "geometry", "compute"};
    return sw_stage < std::size(names) ? names[sw_stage] : "unknown";
}

vk::ShaderStageFlags StageBit(u32 sw_stage) {
    switch (static_cast<Shader::SwStage>(sw_stage)) {
    case Shader::SwStage::Fragment:
        return vk::ShaderStageFlagBits::eFragment;
    case Shader::SwStage::TessellationControl:
        return vk::ShaderStageFlagBits::eTessellationControl;
    case Shader::SwStage::TessellationEval:
        return vk::ShaderStageFlagBits::eTessellationEvaluation;
    case Shader::SwStage::Vertex:
        return vk::ShaderStageFlagBits::eVertex;
    case Shader::SwStage::Geometry:
        return vk::ShaderStageFlagBits::eGeometry;
    case Shader::SwStage::Compute:
        return vk::ShaderStageFlagBits::eCompute;
    case Shader::SwStage::NumLogicalStages:
        break;
    }
    return {};
}

std::string CsvSafe(std::string text) {
    for (char& c : text) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return text;
}

std::string StatValue(const vk::PipelineExecutableStatisticKHR& statistic) {
    switch (statistic.format) {
    case vk::PipelineExecutableStatisticFormatKHR::eBool32:
        return fmt::format("{}", statistic.value.b32);
    case vk::PipelineExecutableStatisticFormatKHR::eFloat64:
        return fmt::format("{}", statistic.value.f64);
    case vk::PipelineExecutableStatisticFormatKHR::eInt64:
        return fmt::format("{}", statistic.value.i64);
    case vk::PipelineExecutableStatisticFormatKHR::eUint64:
        return fmt::format("{}", statistic.value.u64);
    }
    return {};
}

std::optional<u64> FindU64(std::span<const vk::PipelineExecutableStatisticKHR> statistics,
                           const char* name) {
    for (const auto& statistic : statistics) {
        if (!statistic.name || std::strcmp(statistic.name, name) != 0) {
            continue;
        }
        switch (statistic.format) {
        case vk::PipelineExecutableStatisticFormatKHR::eUint64:
            return statistic.value.u64;
        case vk::PipelineExecutableStatisticFormatKHR::eInt64:
            return u64(statistic.value.i64);
        case vk::PipelineExecutableStatisticFormatKHR::eBool32:
            return statistic.value.b32;
        case vk::PipelineExecutableStatisticFormatKHR::eFloat64:
            return u64(statistic.value.f64);
        }
    }
    return std::nullopt;
}

u64 U64(std::span<const vk::PipelineExecutableStatisticKHR> statistics, const char* name) {
    return FindU64(statistics, name).value_or(0);
}

void EnsureOpenLocked() {
    if (csv_tried) {
        return;
    }
    csv_tried = true;
    const char* path = bb_env("BB_SHADER_STATS");
    if (!path || !*path) {
        return;
    }
    csv.open(path, std::ios::out | std::ios::trunc);
    if (!csv) {
        std::fprintf(stderr, "Shader stats: cannot write %s\n", path);
        csv_failed.store(true, std::memory_order_relaxed);
        return;
    }
    csv << CsvHeader << '\n';
}

void WriteRow(const char* label, const Stage& stage, const char* executable, u32 subgroup_size,
              std::span<const vk::PipelineExecutableStatisticKHR> statistics, const char* status) {
    std::string all;
    for (const auto& statistic : statistics) {
        all += fmt::format("{}={}|", statistic.name ? statistic.name : "", StatValue(statistic));
    }
    const bool opt = Shader::SpirvOpt::Enabled();
    const bool module_opt = Shader::SpirvOpt::WasOptimized(stage.program, stage.permutation);
    const GcnOriginal* gcn = FindGcn(stage);
    csv << CsvSafe(label ? label : "") << ',' << (opt ? 1 : 0) << ',' << (module_opt ? 1 : 0)
        << ',' << StageName(stage.sw_stage)
        << ',' << fmt::format("{:#018x}", stage.program) << ','
        << fmt::format("{:#018x}", stage.permutation) << ','
        << fmt::format("{:#018x}", stage.pipeline) << ','
        << (gcn ? s64(gcn->instructions) : s64{-1}) << ','
        << (gcn ? s64(gcn->vgprs) : s64{-1}) << ',' << (gcn ? gcn->sgprs : -1) << ','
        << CsvSafe(executable ? executable : "")
        << ',' << subgroup_size << ',' << U64(statistics, "Instructions") << ','
        << U64(statistics, "VGPRs") << ',' << U64(statistics, "SGPRs") << ','
        << U64(statistics, "Spilled VGPRs") << ',' << U64(statistics, "Spilled SGPRs") << ','
        << U64(statistics, "Scratch size") << ',' << U64(statistics, "LDS size") << ','
        << U64(statistics, "Subgroups per SIMD") << ',' << U64(statistics, "Code size") << ','
        << U64(statistics, "Latency") << ',' << U64(statistics, "Inverse Throughput") << ','
        << U64(statistics, "VALU") << ',' << U64(statistics, "SALU") << ','
        << U64(statistics, "VMEM") << ',' << U64(statistics, "SMEM") << ','
        << U64(statistics, "Branches") << ',' << U64(statistics, "Copies") << ','
        << U64(statistics, "Driver pipeline hash") << ',' << status << ',' << CsvSafe(all) << '\n';
    csv.flush();
    if (!csv) {
        csv_failed.store(true, std::memory_order_relaxed);
    }
    ++rows;
    if (status && std::strcmp(status, "ok") == 0) {
        ++ok_rows;
    }
}

} // namespace

bool Enabled() {
    static const bool enabled = [] {
        const char* value = bb_env("BB_SHADER_STATS");
        return value && *value;
    }();
    return enabled;
}

bool Available() {
    return available.load(std::memory_order_relaxed);
}

void SetAvailable(bool on) {
    available.store(on, std::memory_order_relaxed);
}

vk::PipelineCreateFlags PipelineFlags() {
    if (!Enabled() || !Available()) {
        return {};
    }
    return vk::PipelineCreateFlagBits::eCaptureStatisticsKHR;
}

void Capture(vk::Device device, vk::Pipeline pipeline, std::span<const Stage> stages) {
    if (!Enabled() || !Available() || stages.empty()) {
        return;
    }
    std::scoped_lock lock{csv_mutex};
    EnsureOpenLocked();
    if (!csv) {
        return;
    }
    const char* label = bb_env("BB_SHADER_STATS_LABEL");
    const vk::PipelineInfoKHR info{.sType = vk::StructureType::ePipelineInfoKHR,
                                   .pipeline = pipeline};
    const auto properties = device.getPipelineExecutablePropertiesKHR(info);
    if (properties.result != vk::Result::eSuccess) {
        std::fprintf(stderr, "Shader stats: executable properties failed: %s\n",
                     vk::to_string(properties.result).c_str());
        return;
    }
    for (const Stage& stage : stages) {
        const vk::ShaderStageFlags bit = StageBit(stage.sw_stage);
        const vk::PipelineExecutablePropertiesKHR* found = nullptr;
        for (const auto& property : properties.value) {
            if (bit && property.stages & bit) {
                found = &property;
                break;
            }
        }
        if (!found) {
            WriteRow(label, stage, "", 0, {}, "missing");
            continue;
        }
        const vk::PipelineExecutableInfoKHR executable{
            .sType = vk::StructureType::ePipelineExecutableInfoKHR,
            .pipeline = pipeline,
            .executableIndex = u32(found - properties.value.data())};
        const auto statistics = device.getPipelineExecutableStatisticsKHR(executable);
        if (statistics.result != vk::Result::eSuccess) {
            WriteRow(label, stage, found->name, found->subgroupSize, {}, "query-failed");
            continue;
        }
        WriteRow(label, stage, found->name, found->subgroupSize, statistics.value, "ok");
    }
}

u64 RowsWritten() {
    return rows.load(std::memory_order_relaxed);
}

#ifndef _WIN32
namespace {

namespace {
void PrintProfileDiff(const Shader::Profile& cached, const Shader::Profile& current) {
    std::fprintf(stderr,
                 "Shader stats: the cache's profile differs from this build's "
                 "(sparse_page_shift %u/%u, paged_buffers %u/%u, buffer_copy_shader %#llx/%#llx); "
                 "WarmUp may rebuild the copy\n",
                 cached.sparse_page_shift, current.sparse_page_shift, cached.paged_buffers,
                 current.paged_buffers, (unsigned long long)cached.buffer_copy_shader_hash,
                 (unsigned long long)current.buffer_copy_shader_hash);
}
} // namespace

namespace fs = std::filesystem;

std::vector<u8> ReadAll(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void LoadGcnOriginals(const fs::path& dir) {
    std::error_code ec;
    u32 loaded = 0, failed = 0;
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (entry.path().extension() != ".in") {
            continue;
        }
        BbShaderCapture::Input input;
        auto bytes = ReadAll(entry.path());
        if (!BbShaderCapture::ReadInput(bytes, input, true) || input.code.empty()) {
            ++failed;
            continue;
        }
        const u32* pc = input.code.data();
        const u32* end = pc + input.code.size();
        u32 instructions = 0;
        while (pc < end) {
            const u32* before = pc;
            GcnIsa::Decode(pc);
            if (pc <= before) {
                break;
            }
            ++instructions;
        }
        const u64 permutation = HashCombine(input.pgm_hash, u64(input.perm_idx));
        gcn_originals[{input.pgm_hash, permutation}] = {
            .instructions = instructions,
            .vgprs = input.runtime_info.props.num_allocated_vgprs,
        };
        ++loaded;
    }
    std::printf("Shader stats: GCN originals: %u loaded, %u without code\n", loaded, failed);
}

bool WriteAll(const fs::path& path, std::span<const u8> bytes) {
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return bool(file);
}

bool IsWithin(const fs::path& child, const fs::path& parent) {
    std::error_code ec;
    auto c = fs::weakly_canonical(fs::absolute(child), ec);
    if (ec) {
        c = fs::absolute(child).lexically_normal();
    }
    auto p = fs::weakly_canonical(fs::absolute(parent), ec);
    if (ec) {
        p = fs::absolute(parent).lexically_normal();
    }
    auto ci = c.begin();
    for (auto pi = p.begin(); pi != p.end(); ++pi, ++ci) {
        if (ci == c.end() || *ci != *pi) {
            return false;
        }
    }
    return true;
}

u32 CountExtension(const fs::path& dir, const char* extension) {
    u32 count = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (entry.path().extension() == extension) {
            ++count;
        }
    }
    return count;
}

fs::path ResolveCache(const fs::path& path) {
    std::error_code ec;
    if (fs::exists(path / "profile.bin", ec)) {
        return path;
    }
    std::vector<fs::path> found;
    for (const auto& entry : fs::directory_iterator{path, ec}) {
        if (entry.is_directory(ec) && fs::exists(entry.path() / "profile.bin", ec)) {
            found.push_back(entry.path());
        }
    }
    return found.size() == 1 ? found.front() : fs::path{};
}

/// BB_SHADER_OPT's version in the profile header: WarmUp compares it with the process's.
bool PatchProfileVersion(const fs::path& path) {
    auto header = ReadAll(path);
    constexpr size_t HeaderSize = 4 * sizeof(u32) + sizeof(Shader::Profile);
    u32 magic = 0;
    if (header.size() == HeaderSize) {
        std::memcpy(&magic, header.data(), sizeof(magic));
    }
    if (header.size() != HeaderSize || magic != 0x42425043u) {
        return false;
    }
    const u32 version = Vulkan::PipelineStore::CurrentShaderBinaryVersion();
    std::memcpy(header.data() + sizeof(u32), &version, sizeof(version));
    return WriteAll(path, header);
}

/// Metadata the rebuild left at the old version (no .in record): its SPIR-V is the original, not an
/// optimized one. Mark it current so WarmUp loads it as the base module rather than silently
/// dropping the pipeline from the statistics.
u32 MarkUnoptimizedMeta(const fs::path& dir) {
    const u32 version = Vulkan::PipelineStore::CurrentShaderBinaryVersion();
    u32 patched = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (entry.path().extension() != ".meta") {
            continue;
        }
        auto bytes = ReadAll(entry.path());
        u32 meta_version = 0, binary_version = 0;
        if (bytes.size() >= 8) {
            std::memcpy(&meta_version, bytes.data(), sizeof(meta_version));
            std::memcpy(&binary_version, bytes.data() + 4, sizeof(binary_version));
        }
        // Only the normal version's entries when the optimized version is wanted: the older
        // layouts are dropped rather than guessed. With BB_GCN_NAN they were translated with the
        // other rules as well, so they are not the base modules this rebuild would optimize.
        if (meta_version != Vulkan::PipelineStore::ShaderMetaVersion ||
            version == Vulkan::PipelineStore::ShaderBinaryVersion || bb_env_on("BB_GCN_NAN") ||
            binary_version != Vulkan::PipelineStore::ShaderBinaryVersion) {
            continue;
        }
        std::memcpy(bytes.data() + 4, &version, sizeof(version));
        if (WriteAll(entry.path(), bytes)) {
            ++patched;
        }
    }
    return patched;
}

/// The motion buffer addresses a session stored with its vertex shaders: WarmUp keeps those
/// permutations only at the same addresses. The statistics need no buffer, just the values.
void SetMotionAddresses(const fs::path& dir) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (entry.path().extension() != ".meta") {
            continue;
        }
        auto bytes = ReadAll(entry.path());
        if (bytes.size() < 40) {
            continue;
        }
        u32 version = 0;
        u64 params = 0, positions = 0;
        std::memcpy(&version, bytes.data(), sizeof(version));
        std::memcpy(&params, bytes.data() + 24, sizeof(params));
        std::memcpy(&positions, bytes.data() + 32, sizeof(positions));
        if (version == Vulkan::PipelineStore::ShaderMetaVersion && params && positions) {
            Shader::MotionVectors::params_address = params;
            Shader::MotionVectors::positions_address = positions;
            return;
        }
    }
}

} // namespace

int Run(const char* cache_dir, const char* out_csv) {
    if (!cache_dir || !out_csv) {
        std::fprintf(stderr, "shader-stats: cache directory and output file are required\n");
        return 1;
    }
    const fs::path input = ResolveCache(cache_dir);
    if (input.empty()) {
        std::fprintf(stderr, "shader-stats: no profile.bin in %s (pass the game's cache folder)\n",
                     cache_dir);
        return 1;
    }
    if (IsWithin(out_csv, input)) {
        std::fprintf(stderr, "shader-stats: the output CSV must be outside the cache directory "
                             "(%s)\n", input.string().c_str());
        return 1;
    }
    {
        std::ofstream clear{out_csv, std::ios::trunc};
        if (!clear) {
            std::fprintf(stderr, "shader-stats: cannot write the output CSV %s\n", out_csv);
            return 1;
        }
    }

    const fs::path temp = fs::temp_directory_path() /
                          fmt::format("bb-shader-stats-{}",
                                      std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    fs::create_directories(temp, ec);
    if (ec) {
        std::fprintf(stderr, "shader-stats: cannot create %s: %s\n", temp.string().c_str(),
                     ec.message().c_str());
        return 1;
    }
    const auto cleanup = [&] {
        if (!bb_env_on("BB_SHADER_STATS_KEEP")) {
            fs::remove_all(temp, ec);
        } else {
            std::printf("Shader stats: cache copy kept at %s\n", temp.string().c_str());
        }
    };
    for (const auto& entry : fs::directory_iterator{input, ec}) {
        if (entry.is_regular_file(ec)) {
            fs::copy_file(entry.path(), temp / entry.path().filename(),
                          fs::copy_options::overwrite_existing, ec);
            if (ec) {
                std::fprintf(stderr, "shader-stats: cannot copy %s: %s\n",
                             entry.path().string().c_str(), ec.message().c_str());
                cleanup();
                return 1;
            }
        }
    }
    const auto fail = [&](const char* message) {
        std::fprintf(stderr, "shader-stats: %s\n", message);
        cleanup();
        return 1;
    };

    constexpr size_t HeaderSize = 4 * sizeof(u32) + sizeof(Shader::Profile);
    auto header = ReadAll(temp / "profile.bin");
    if (header.size() != HeaderSize) {
        return fail("profile.bin is unreadable");
    }
    u32 cached_binary_version = 0;
    std::memcpy(&cached_binary_version, header.data() + sizeof(u32), sizeof(cached_binary_version));

    // The copy is rebuilt and opened with the cache's profile, like BB_LAYER_MEMORY below: the
    // version bit records which NaN/Inf rules the modules used, so the rebuild, the header check
    // and the metadata check must all see those rules rather than this process's environment.
    setenv("BB_GCN_NAN",
           (cached_binary_version & Vulkan::PipelineStore::ShaderBinaryVersionGcnNanBit) ? "1"
                                                                                         : "0",
           1);

    if (bb_env_on("BB_SHADER_OPT") && !Shader::SpirvOpt::Enabled()) {
        return fail("BB_SHADER_OPT=1 but this build has no SPIRV-Tools (see shell.nix and CMake)");
    }
    const bool optimize = Shader::SpirvOpt::Enabled();
    if (optimize || cached_binary_version != Vulkan::PipelineStore::CurrentShaderBinaryVersion()) {
        if (CountExtension(temp, ".in") == 0) {
            return fail("the cache has an older version and no .in records to rebuild it");
        }
        std::printf("Shader stats: rebuilding the copy (%s)\n",
                    optimize ? "SPIRV-Tools -O" : "an older cache version");
        int rebuilt = 0;
#ifndef _WIN32
        if (optimize) {
            rebuilt = BbShaderRebuild::RebuildOne(temp);
        } else {
            // An older cache: the translator runs in a child, as at the game's start (a compiler
            // assertion ends only it). The optimized run stays here: its counters and failure
            // list are the report.
            const pid_t child = fork();
            if (child == 0) {
                std::fflush(nullptr);
                _exit(BbShaderRebuild::RebuildOne(temp));
            }
            int status = 0;
            if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
                return fail("the translator child process failed");
            }
            rebuilt = WEXITSTATUS(status);
        }
#else
        rebuilt = BbShaderRebuild::RebuildOne(temp);
#endif
        if (rebuilt != 0) {
            std::printf("Shader stats: rebuild stopped at a write failure, using what was written\n");
        }
        const u32 unoptimized = MarkUnoptimizedMeta(temp);
        if (unoptimized) {
            std::printf("Shader stats: %u metadata entries without an input record stay "
                        "unoptimized\n", unoptimized);
        }
        if (!PatchProfileVersion(temp / "profile.bin")) {
            return fail("cannot mark the rebuilt cache (profile.bin)");
        }
        header = ReadAll(temp / "profile.bin");
    }

    const auto failures = Shader::SpirvOpt::Failures();
    const fs::path invalid_path = std::string{out_csv} + ".invalid.txt";
    if (failures.empty()) {
        fs::remove(invalid_path, ec);
    } else {
        std::ofstream sidecar{invalid_path, std::ios::trunc};
        for (const auto& failure : failures) {
            sidecar << fmt::format("{:#018x} {:#018x} {}\n", failure.program,
                                   failure.permutation, CsvSafe(failure.reason));
        }
        std::printf("Shader stats: %zu modules kept as the translator made them -> %s\n",
                    failures.size(), invalid_path.string().c_str());
    }

    if (header.size() != HeaderSize) {
        return fail("profile.bin is unreadable after the rebuild");
    }
    Shader::Profile profile{};
    std::memcpy(&profile, header.data() + 4 * sizeof(u32), sizeof(profile));
    SetMotionAddresses(temp);
    LoadGcnOriginals(temp);

    // The temporary folder is the cache of a fake game whose serial is its name: BlobStore opens
    // <parent>/<name>, and no path of the user's real cache is touched. The game profile (paged
    // buffers, its copy shader) is part of Shader::Profile: select the one the cache was made for.
    fs::path serial_path = input.filename();
    if (serial_path.empty()) {
        serial_path = input.parent_path().filename();
    }
    const std::string serial = serial_path.string();
    Common::FS::SetUserPath(Common::FS::PathType::CacheDir, temp.parent_path());
    Common::ElfInfo::Instance().Set(temp.filename().string(), "shader-stats", 0, 0);
    Game::Select(serial.c_str());
    setenv("BB_SHADER_STATS", out_csv, 1);
    setenv("BB_PRELOAD_BACKGROUND", "0", 1);
    setenv("BB_SHADER_STATS_LABEL", serial.c_str(), 1);

    // The layer's memory module is part of Profile (paged_buffers); the cache was written with
    // the module the game chose, so select the same one before anything reads the setting.
    setenv("BB_LAYER_MEMORY", profile.paged_buffers ? "1" : "0", 1);
    const char* gpu = bb_env("BB_GPU_ID");
    const s32 device_index = gpu && *gpu ? s32(std::strtol(gpu, nullptr, 10)) : -1;
    Vulkan::Instance instance{device_index, false};
    std::printf("Shader stats: %s, cache %s, opt %s\n",
                instance.GetProperties().deviceName.data(), input.string().c_str(),
                Shader::SpirvOpt::Enabled() ? "on" : "off");
    BbCp::CommandProcessor liverpool;
    Vulkan::Scheduler scheduler{instance, false};
    Vulkan::PipelineCache pipeline_cache{instance, scheduler, &liverpool,
                                         profile.sparse_page_shift};
    if (pipeline_cache.GetProfile() != profile) {
        PrintProfileDiff(profile, pipeline_cache.GetProfile());
    }
    pipeline_cache.PreloadForStats();
    pipeline_cache.Sync();

    const auto opt = Shader::SpirvOpt::GetCounters();
    std::printf("Shader stats: %llu rows, SPIRV-Tools %llu optimized, %llu failed, %llu invalid, "
                "%.1f ms total, %.2f ms/module\n",
                (unsigned long long)RowsWritten(), (unsigned long long)opt.optimized,
                (unsigned long long)opt.failed, (unsigned long long)opt.invalid,
                double(opt.nanoseconds) / 1e6,
                opt.optimized ? double(opt.nanoseconds) / 1e6 / double(opt.optimized) : 0.0);
    const bool ok = ok_rows.load(std::memory_order_relaxed) > 0 &&
                    !csv_failed.load(std::memory_order_relaxed);
    if (!ok) {
        std::fprintf(stderr, "shader-stats: no pipeline statistics (extension unavailable, cache "
                             "incompatible, or the CSV could not be written)\n");
    }
    cleanup();
    return ok ? 0 : 1;
}
#else
int Run(const char* cache_dir, const char* out_csv) {
    std::fprintf(stderr, "shader-stats: Linux only (VK_KHR_pipeline_executable_properties)\n");
    return 1;
}
#endif

} // namespace BbShaderStats

extern "C" int bbgpu_shader_stats(const char* cache_dir, const char* out_csv) {
    return BbShaderStats::Run(cache_dir, out_csv);
}
