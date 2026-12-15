// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/gpl_state_cache.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <system_error>
#include <utility>

#include <xxhash.h>

#include "bbgpu/v2_translator_hash.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "render/pipeline_store.h"
#include "render/shader_v2_input.h"
#include "shader/profile.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Vulkan::ShaderV2 {

namespace {

constexpr u32 GplStatesMagic = 0x534C5047u; // "GPLS"
constexpr u32 GplStatesFormatVersion = 1u;

#pragma pack(push, 1)
struct GplStatesHeader {
    u32 magic = GplStatesMagic;
    u32 version = GplStatesFormatVersion;
    u32 v2_module_version = 0;
    u32 reserved = 0;
    u64 translator_hash = 0;
    u64 ready_flags = 0;
    u64 game_scan_fingerprint = 0;
    u32 entry_count = 0;
    u32 payload_crc_reserved = 0;
};
#pragma pack(pop)
static_assert(sizeof(GplStatesHeader) == 48);

void WriteComputeInfo(Serialization::Writer& writer, const GcnV2::Spirv::ComputeInfo& in) {
    for (const u32 v : in.num_thread) {
        writer.Write(v);
    }
    u32 tgid_bits = 0;
    for (size_t i = 0; i < in.tgid_enable.size(); ++i) {
        tgid_bits |= u32(in.tgid_enable[i]) << i;
    }
    writer.Write(tgid_bits);
    writer.Write(in.user_data_dwords);
    writer.Write(in.lds_size);
    writer.Write(PipelineStore::PackFloatModeFlags(in.float_modes));
    PipelineStore::WriteImageSpecializations(writer, in.images);
    PipelineStore::WriteSamplerSpecializations(writer, in.samplers);
    writer.Write(in.paged_buffer_mask);
    writer.Write(in.sparse_page_shift);
    writer.Write(in.bda_pagetable_binding);
    writer.Write(u32(in.is_buffer_copy_shader));
}

void ReadComputeInfo(Serialization::Reader& reader, GcnV2::Spirv::ComputeInfo& out) {
    for (u32& v : out.num_thread) {
        reader.Read(v);
    }
    u32 tgid_bits = 0;
    reader.Read(tgid_bits);
    for (size_t i = 0; i < out.tgid_enable.size(); ++i) {
        out.tgid_enable[i] = (tgid_bits & (1u << i)) != 0;
    }
    reader.Read(out.user_data_dwords);
    reader.Read(out.lds_size);
    u32 float_flags = 0;
    reader.Read(float_flags);
    PipelineStore::UnpackFloatModeFlags(float_flags, out.float_modes);
    PipelineStore::ReadImageSpecializations(reader, out.images);
    PipelineStore::ReadSamplerSpecializations(reader, out.samplers);
    reader.Read(out.paged_buffer_mask);
    reader.Read(out.sparse_page_shift);
    reader.Read(out.bda_pagetable_binding);
    u32 is_copy = 0;
    reader.Read(is_copy);
    out.is_buffer_copy_shader = is_copy != 0;
}

void WriteEntry(Serialization::Writer& writer, const GplStageStateEntry& entry) {
    writer.Write(entry.pgm_hash);
    writer.Write(entry.sw_stage);
    writer.Write(entry.hw_stage);
    const u16 kind_flags = u16(entry.has_vertex ? 1u : 0u) |
                           u16(entry.has_fragment ? 2u : 0u) |
                           u16(entry.has_compute ? 4u : 0u) |
                           u16(entry.has_color_spec_constants ? 8u : 0u);
    writer.Write(kind_flags);
    writer.Write(entry.subgroup_size);
    writer.Write(entry.stage_state_hash);
    writer.Write(PipelineStore::PackFloatModeFlags(entry.float_modes));
    if (entry.has_vertex) {
        PipelineStore::WriteVertexStageInfo(writer, entry.vertex);
    }
    if (entry.has_fragment) {
        PipelineStore::WriteFragmentStageInfo(writer, entry.fragment);
    }
    if (entry.has_compute) {
        WriteComputeInfo(writer, entry.compute);
    }
    if (entry.has_color_spec_constants) {
        for (const u32 val : entry.color_spec_constants) {
            writer.Write(val);
        }
    }
}

void ReadEntry(Serialization::Reader& reader, GplStageStateEntry& out) {
    u16 kind_flags = 0;
    u32 float_flags = 0;
    reader.Read(out.pgm_hash);
    reader.Read(out.sw_stage);
    reader.Read(out.hw_stage);
    reader.Read(kind_flags);
    reader.Read(out.subgroup_size);
    reader.Read(out.stage_state_hash);
    reader.Read(float_flags);
    PipelineStore::UnpackFloatModeFlags(float_flags, out.float_modes);
    out.has_vertex = (kind_flags & 1u) != 0;
    out.has_fragment = (kind_flags & 2u) != 0;
    out.has_compute = (kind_flags & 4u) != 0;
    out.has_color_spec_constants = (kind_flags & 8u) != 0;
    if (out.has_vertex) {
        PipelineStore::ReadVertexStageInfo(reader, out.vertex);
    }
    if (out.has_fragment) {
        PipelineStore::ReadFragmentStageInfo(reader, out.fragment);
    }
    if (out.has_compute) {
        ReadComputeInfo(reader, out.compute);
    }
    if (out.has_color_spec_constants) {
        for (u32& val : out.color_spec_constants) {
            reader.Read(val);
        }
    }
}

} // namespace

u64 ComputeGameDirStamp(const std::filesystem::path& game_dir) {
    std::error_code ec;
    if (game_dir.empty() || !std::filesystem::is_directory(game_dir, ec)) {
        return 0;
    }

    struct TopEntry {
        std::string name;
        u64 kind = 0;
        u64 size = 0;
        s64 mtime_ns = 0;
    };
    std::vector<TopEntry> entries;
    for (const auto& de : std::filesystem::directory_iterator(game_dir, ec)) {
        if (ec) {
            break;
        }
        TopEntry te;
        te.name = de.path().filename().string();
        std::error_code item_ec;
        if (de.is_regular_file(item_ec)) {
            te.kind = 1;
            const u64 sz = de.file_size(item_ec);
            te.size = item_ec ? 0 : sz;
        } else if (de.is_directory(item_ec)) {
            te.kind = 2;
        }
        item_ec.clear();
        const auto mtime = de.last_write_time(item_ec);
        if (!item_ec) {
            te.mtime_ns = static_cast<s64>(mtime.time_since_epoch().count());
        }
        entries.push_back(std::move(te));
    }

    std::sort(entries.begin(), entries.end(),
              [](const TopEntry& a, const TopEntry& b) { return a.name < b.name; });

    std::vector<u64> words;
    words.reserve(entries.size() * 4 + 12);
    words.push_back(static_cast<u64>(entries.size()));

    for (const char* eboot_name : {"eboot.bin", "eboot.elf"}) {
        const auto eboot_path = game_dir / eboot_name;
        std::error_code eb_ec;
        if (std::filesystem::is_regular_file(eboot_path, eb_ec)) {
            const u64 sz = std::filesystem::file_size(eboot_path, eb_ec);
            const u64 eboot_sz = eb_ec ? 0 : sz;
            eb_ec.clear();
            const auto mtime = std::filesystem::last_write_time(eboot_path, eb_ec);
            const s64 eboot_mt =
                eb_ec ? 0 : static_cast<s64>(mtime.time_since_epoch().count());
            words.push_back(XXH3_64bits(eboot_name, std::strlen(eboot_name)));
            words.push_back(eboot_sz);
            words.push_back(static_cast<u64>(eboot_mt));
        }
    }

    u64 total_size = 0;
    for (const auto& te : entries) {
        total_size += te.size;
        words.push_back(XXH3_64bits(te.name.data(), te.name.size()));
        words.push_back(te.kind);
        words.push_back(te.size);
        words.push_back(static_cast<u64>(te.mtime_ns));
    }
    words.push_back(total_size);

    const u64 h = XXH3_64bits(words.data(), words.size() * sizeof(u64));
    return h == 0 ? 1ULL : h;
}

u64 ComputeGplStateReadyFlags(const GcnV2::Spirv::ReadyInfo& ready,
                              const Shader::Profile* profile) noexcept {
    u64 flags = 0;
    flags |= u64(ready.allow_images) << 0;
    flags |= u64(ready.flat_only) << 1;
    flags |= u64(ready.index_only) << 2;
    flags |= u64(ready.slim_6mrt) << 3;
    flags |= u64(ready.flat_roots) << 4;
    flags |= u64(ready.tsharp_index) << 5;
    flags |= u64(ready.allow_formatted) << 6;
    flags |= u64(ready.typed_hw) << 7;
    flags |= u64(ready.typed_spec) << 8;
    flags |= u64(ready.typed_fast) << 9;
    flags |= u64(ready.srt_direct) << 10;
    flags |= u64(ready.page_cache) << 11;
    flags |= u64(ready.one_walk) << 12;
    flags |= u64(ready.multistage) << 13;
    flags |= u64(ready.gpu_flat_prep) << 14;
    flags |= u64(ready.nested_srt) << 15;
    if (profile != nullptr) {
        flags |= u64(profile->needs_buffer_offsets) << 16;
        flags |= u64(profile->supports_amd_shader_explicit_vertex_parameter) << 17;
        flags |= u64(profile->supports_fragment_shader_barycentric) << 18;
    }
    return flags;
}

GplStateCacheKey MakeDefaultGplStateCacheKey(const GcnV2::Spirv::ReadyInfo& ready,
                                             const Shader::Profile* profile,
                                             u64 game_scan_fingerprint) noexcept {
    return GplStateCacheKey{
        .v2_module_version = PipelineStore::ShaderV2ModuleVersion,
        .translator_hash = BB_V2_TRANSLATOR_HASH,
        .ready_flags = ComputeGplStateReadyFlags(ready, profile),
        .game_scan_fingerprint = game_scan_fingerprint,
    };
}

GplStateCache& GplStateCache::Global() {
    static GplStateCache instance;
    return instance;
}

std::filesystem::path GplStateCache::DefaultPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           std::filesystem::path{Common::ElfInfo::Instance().GameSerial()} / "gpl_states.bin";
}

size_t GplStateCache::DedupKeyHash::operator()(const DedupKey& k) const noexcept {
    return static_cast<size_t>(XXH3_64bits(&k, sizeof(k)));
}

GplStateCache::DedupKey GplStateCache::MakeDedupKey(const GplStageStateEntry& entry) noexcept {
    u64 spec_hash = 0;
    if (entry.has_color_spec_constants) {
        spec_hash = XXH3_64bits(entry.color_spec_constants.data(),
                                entry.color_spec_constants.size() * sizeof(u32));
    }
    return DedupKey{
        .pgm_hash = entry.pgm_hash,
        .stage_state_hash = entry.stage_state_hash,
        .color_spec_hash = spec_hash,
        .subgroup_size = entry.subgroup_size,
        .sw_stage = entry.sw_stage,
        .hw_stage = entry.hw_stage,
        .has_color_spec = entry.has_color_spec_constants,
    };
}

bool GplStateCache::Load(const std::filesystem::path& path, const GplStateCacheKey& expected_key) {
    std::lock_guard lock{mutex_};
    entries_.clear();
    seen_.clear();
    generation_ = 0;
    dirty_ = false;

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return false;
    }

    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
    if (!file.IsOpen()) {
        return false;
    }
    const u64 file_size = file.GetSize();
    if (file_size < sizeof(GplStatesHeader) || file_size > (256ull << 20)) {
        LOG_WARNING(Render, "gpl_states.bin: invalid size {} bytes, invalidating", file_size);
        return false;
    }

    std::vector<u8> bytes(static_cast<size_t>(file_size));
    if (file.Read(bytes) != bytes.size()) {
        LOG_WARNING(Render, "gpl_states.bin: short read, invalidating");
        return false;
    }

    GplStatesHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.magic != GplStatesMagic || header.version != GplStatesFormatVersion) {
        LOG_INFO(Render, "gpl_states.bin: format mismatch (magic={:#x}, ver={}), invalidating",
                 header.magic, header.version);
        return false;
    }
    if (header.v2_module_version != expected_key.v2_module_version ||
        header.translator_hash != expected_key.translator_hash ||
        header.ready_flags != expected_key.ready_flags) {
        LOG_INFO(Render,
                 "gpl_states.bin: compiler/ready version changed (v2 {}!={}, hash {:#x}!={:#x}, "
                 "ready {:#x}!={:#x}), invalidating",
                 header.v2_module_version, expected_key.v2_module_version, header.translator_hash,
                 expected_key.translator_hash, header.ready_flags, expected_key.ready_flags);
        return false;
    }
    if (expected_key.game_scan_fingerprint != 0 && header.game_scan_fingerprint != 0 &&
        header.game_scan_fingerprint != expected_key.game_scan_fingerprint) {
        LOG_INFO(Render, "gpl_states.bin: game scan fingerprint changed, invalidating");
        return false;
    }

    std::vector<u8> payload(bytes.begin() + sizeof(GplStatesHeader), bytes.end());
    Serialization::Archive ar{std::move(payload)};
    Serialization::Reader reader{ar};

    try {
        entries_.reserve(header.entry_count);
        for (u32 i = 0; i < header.entry_count; ++i) {
            GplStageStateEntry entry{};
            ReadEntry(reader, entry);
            const DedupKey dk = MakeDedupKey(entry);
            if (seen_.insert(dk).second) {
                entries_.push_back(std::move(entry));
            }
        }
    } catch (const std::exception& e) {
        LOG_WARNING(Render, "gpl_states.bin: corrupt payload ({}), invalidating", e.what());
        entries_.clear();
        seen_.clear();
        return false;
    }

    return true;
}

bool GplStateCache::Save(const std::filesystem::path& path, const GplStateCacheKey& key) const {
    std::lock_guard save_lock{save_mutex_};
    std::vector<GplStageStateEntry> snapshot;
    {
        std::lock_guard lock{mutex_};
        snapshot = entries_;
    }

    Serialization::Archive ar;
    Serialization::Writer writer{ar};
    for (const auto& entry : snapshot) {
        WriteEntry(writer, entry);
    }
    const std::vector<u8> payload = ar.TakeOff();

    GplStatesHeader header{};
    header.magic = GplStatesMagic;
    header.version = GplStatesFormatVersion;
    header.v2_module_version = key.v2_module_version;
    header.translator_hash = key.translator_hash;
    header.ready_flags = key.ready_flags;
    header.game_scan_fingerprint = key.game_scan_fingerprint;
    header.entry_count = static_cast<u32>(snapshot.size());

    std::error_code ec;
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            LOG_WARNING(Render, "gpl_states.bin: failed to create directory {}: {}",
                        parent.string(), ec.message());
            return false;
        }
    }

#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const std::filesystem::path tmp_path{
        fmt::format("{}.tmp.{}", path.string(), pid)};

    {
        Common::FS::IOFile file{tmp_path, Common::FS::FileAccessMode::Write};
        if (!file.IsOpen()) {
            LOG_WARNING(Render, "gpl_states.bin: failed to open {} for write",
                        tmp_path.string());
            return false;
        }
        if (file.WriteRaw<GplStatesHeader>(&header, 1) != 1 ||
            (!payload.empty() && file.Write(payload) != payload.size())) {
            file.Close();
            std::filesystem::remove(tmp_path, ec);
            LOG_WARNING(Render, "gpl_states.bin: write failed for {}", tmp_path.string());
            return false;
        }
        file.Close();
    }

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        LOG_WARNING(Render, "gpl_states.bin: atomic rename to {} failed: {}", path.string(),
                    ec.message());
        return false;
    }
    return true;
}

bool GplStateCache::SaveIfDirty(const std::filesystem::path& path, const GplStateCacheKey& key) {
    u64 snap_gen = 0;
    {
        std::lock_guard lock{mutex_};
        if (!dirty_) {
            return true;
        }
        snap_gen = generation_;
    }
    if (!Save(path, key)) {
        return false;
    }
    std::lock_guard lock{mutex_};
    if (generation_ == snap_gen) {
        dirty_ = false;
    }
    return true;
}

bool GplStateCache::RecordStageState(GplStageStateEntry entry) {
    const DedupKey dk = MakeDedupKey(entry);
    std::lock_guard lock{mutex_};
    if (!seen_.insert(dk).second) {
        return false;
    }
    entries_.push_back(std::move(entry));
    ++generation_;
    dirty_ = true;
    return true;
}

std::vector<GplStageStateEntry> GplStateCache::EntriesForProgram(u64 pgm_hash, u8 hw_stage) const {
    std::vector<GplStageStateEntry> out;
    std::lock_guard lock{mutex_};
    for (const auto& entry : entries_) {
        if (entry.pgm_hash == pgm_hash && entry.hw_stage == hw_stage) {
            out.push_back(entry);
        }
    }
    return out;
}

std::vector<GplStageStateEntry> GplStateCache::AllEntries() const {
    std::lock_guard lock{mutex_};
    return entries_;
}

size_t GplStateCache::Count() const {
    std::lock_guard lock{mutex_};
    return entries_.size();
}

bool GplStateCache::IsDirty() const {
    std::lock_guard lock{mutex_};
    return dirty_;
}

void GplStateCache::Clear() {
    std::lock_guard lock{mutex_};
    entries_.clear();
    seen_.clear();
    generation_ = 0;
    dirty_ = false;
}

} // namespace Vulkan::ShaderV2
