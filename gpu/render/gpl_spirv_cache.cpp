// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/gpl_spirv_cache.h"

#include <cstring>
#include <system_error>
#include <unordered_set>

#include <fmt/format.h>
#include <xxhash.h>

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Vulkan::ShaderV2 {

namespace {

constexpr u32 GplSpirvMagic = 0x56505347u; // "GSPV"
constexpr u32 GplSpirvFormatVersion = 1u;

#pragma pack(push, 1)
struct GplSpirvHeader {
    u32 magic = GplSpirvMagic;
    u32 version = GplSpirvFormatVersion;
    u32 v2_module_version = 0;
    u32 reserved = 0;
    u64 translator_hash = 0;
    u64 ready_flags = 0;
    u64 game_dir_stamp = 0;
    u32 entry_count = 0;
    u32 reserved2 = 0;
};

struct GplSpirvRecordHeader {
    u8 stage = 0;
    u8 sample_shading_enable = 0;
    u8 has_spec_constants = 0;
    u8 reserved = 0;
    u32 subgroup_size = 64;
    u64 pgm_hash = 0;
    u64 stage_state_hash = 0;
    u32 spirv_bytes = 0;
    u32 spec_count = 0;
};
#pragma pack(pop)
static_assert(sizeof(GplSpirvHeader) == 48);
static_assert(sizeof(GplSpirvRecordHeader) == 32);

bool HeaderMatches(const GplSpirvHeader& header, const GplStateCacheKey& expected_key) noexcept {
    if (header.magic != GplSpirvMagic || header.version != GplSpirvFormatVersion) {
        return false;
    }
    if (header.v2_module_version != expected_key.v2_module_version ||
        header.translator_hash != expected_key.translator_hash ||
        header.ready_flags != expected_key.ready_flags) {
        return false;
    }
    if (expected_key.game_scan_fingerprint != 0 &&
        header.game_dir_stamp != expected_key.game_scan_fingerprint) {
        return false;
    }
    return true;
}

struct SpirvDedupKey {
    u64 pgm_hash = 0;
    u64 stage_state_hash = 0;
    u64 spec_hash = 0;
    u32 subgroup_size = 0;
    u8 stage = 0;
    u8 sample_shading_enable = 0;
    u8 has_spec_constants = 0;

    bool operator==(const SpirvDedupKey&) const noexcept = default;
};

struct SpirvDedupKeyHash {
    size_t operator()(const SpirvDedupKey& k) const noexcept {
        return static_cast<size_t>(XXH3_64bits(&k, sizeof(k)));
    }
};

SpirvDedupKey MakeSpirvDedupKey(const GplSpirvCacheEntry& e) noexcept {
    u64 spec_hash = 0;
    if (e.has_spec_constants) {
        spec_hash = XXH3_64bits(e.spec_values.data(), e.spec_values.size() * sizeof(u32));
    }
    return SpirvDedupKey{
        .pgm_hash = e.pgm_hash,
        .stage_state_hash = e.stage_state_hash,
        .spec_hash = spec_hash,
        .subgroup_size = e.subgroup_size,
        .stage = e.stage,
        .sample_shading_enable = u8(e.sample_shading_enable ? 1 : 0),
        .has_spec_constants = u8(e.has_spec_constants ? 1 : 0),
    };
}

} // namespace

std::filesystem::path GplSpirvCache::DefaultPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           std::filesystem::path{Common::ElfInfo::Instance().GameSerial()} /
           "gpl_spirv_cache.bin";
}

bool GplSpirvCache::IsHeaderValid(const std::filesystem::path& path,
                                  const GplStateCacheKey& expected_key) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return false;
    }
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
    if (!file.IsOpen() || file.GetSize() < sizeof(GplSpirvHeader)) {
        return false;
    }
    GplSpirvHeader header{};
    if (file.ReadRaw<GplSpirvHeader>(&header, 1) != 1) {
        return false;
    }
    return HeaderMatches(header, expected_key);
}

bool GplSpirvCache::Load(const std::filesystem::path& path, const GplStateCacheKey& expected_key,
                         std::vector<GplSpirvCacheEntry>& out_entries) {
    out_entries.clear();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return false;
    }
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
    if (!file.IsOpen()) {
        return false;
    }
    const u64 file_size = file.GetSize();
    if (file_size < sizeof(GplSpirvHeader) || file_size > (512ull << 20)) {
        LOG_WARNING(Render, "gpl_spirv_cache.bin: invalid size {} bytes, invalidating", file_size);
        return false;
    }

    std::vector<u8> bytes(static_cast<size_t>(file_size));
    if (file.Read(bytes) != bytes.size()) {
        LOG_WARNING(Render, "gpl_spirv_cache.bin: short read, invalidating");
        return false;
    }

    GplSpirvHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (!HeaderMatches(header, expected_key)) {
        LOG_INFO(Render, "gpl_spirv_cache.bin: header mismatch, invalidating");
        return false;
    }

    size_t offset = sizeof(GplSpirvHeader);
    out_entries.reserve(header.entry_count);
    for (u32 i = 0; i < header.entry_count; ++i) {
        if (offset + sizeof(GplSpirvRecordHeader) > bytes.size()) {
            LOG_WARNING(Render, "gpl_spirv_cache.bin: truncated record header, invalidating");
            out_entries.clear();
            return false;
        }
        GplSpirvRecordHeader rec{};
        std::memcpy(&rec, bytes.data() + offset, sizeof(rec));
        offset += sizeof(GplSpirvRecordHeader);

        if ((rec.stage != GplSpirvCacheEntry::StageFragment &&
             rec.stage != GplSpirvCacheEntry::StageVertex) ||
            rec.spirv_bytes == 0 || (rec.spirv_bytes % sizeof(u32)) != 0 ||
            rec.spec_count > Shader::AbiV2::SpecConstantCount) {
            LOG_WARNING(Render, "gpl_spirv_cache.bin: invalid record metadata, invalidating");
            out_entries.clear();
            return false;
        }

        const size_t spec_bytes = static_cast<size_t>(rec.spec_count) * sizeof(u32);
        if (offset + spec_bytes + rec.spirv_bytes > bytes.size()) {
            LOG_WARNING(Render, "gpl_spirv_cache.bin: truncated record payload, invalidating");
            out_entries.clear();
            return false;
        }

        GplSpirvCacheEntry entry{};
        entry.stage = rec.stage;
        entry.sample_shading_enable = rec.sample_shading_enable != 0;
        entry.has_spec_constants = rec.has_spec_constants != 0;
        entry.subgroup_size = rec.subgroup_size;
        entry.pgm_hash = rec.pgm_hash;
        entry.stage_state_hash = rec.stage_state_hash;
        if (rec.spec_count > 0) {
            std::memcpy(entry.spec_values.data(), bytes.data() + offset, spec_bytes);
            offset += spec_bytes;
        }
        entry.spirv.resize(rec.spirv_bytes / sizeof(u32));
        std::memcpy(entry.spirv.data(), bytes.data() + offset, rec.spirv_bytes);
        offset += rec.spirv_bytes;
        out_entries.push_back(std::move(entry));
    }

    return true;
}

bool GplSpirvCache::Save(const std::filesystem::path& path, const GplStateCacheKey& key,
                         const std::vector<GplSpirvCacheEntry>& entries) {
    std::vector<const GplSpirvCacheEntry*> unique;
    unique.reserve(entries.size());
    std::unordered_set<SpirvDedupKey, SpirvDedupKeyHash> seen;
    seen.reserve(entries.size());
    size_t total_payload_bytes = 0;

    for (const auto& e : entries) {
        if (e.spirv.empty()) {
            continue;
        }
        if (seen.insert(MakeSpirvDedupKey(e)).second) {
            unique.push_back(&e);
            const size_t spec_count =
                e.has_spec_constants ? Shader::AbiV2::SpecConstantCount : 0u;
            total_payload_bytes += sizeof(GplSpirvRecordHeader) +
                                   spec_count * sizeof(u32) +
                                   e.spirv.size() * sizeof(u32);
        }
    }

    std::vector<u8> buffer(sizeof(GplSpirvHeader) + total_payload_bytes);
    GplSpirvHeader header{};
    header.magic = GplSpirvMagic;
    header.version = GplSpirvFormatVersion;
    header.v2_module_version = key.v2_module_version;
    header.translator_hash = key.translator_hash;
    header.ready_flags = key.ready_flags;
    header.game_dir_stamp = key.game_scan_fingerprint;
    header.entry_count = static_cast<u32>(unique.size());
    std::memcpy(buffer.data(), &header, sizeof(header));

    size_t offset = sizeof(GplSpirvHeader);
    for (const GplSpirvCacheEntry* e : unique) {
        const u32 spec_count = e->has_spec_constants ? Shader::AbiV2::SpecConstantCount : 0u;
        const u32 spirv_bytes = static_cast<u32>(e->spirv.size() * sizeof(u32));
        GplSpirvRecordHeader rec{};
        rec.stage = e->stage;
        rec.sample_shading_enable = e->sample_shading_enable ? 1u : 0u;
        rec.has_spec_constants = e->has_spec_constants ? 1u : 0u;
        rec.subgroup_size = e->subgroup_size;
        rec.pgm_hash = e->pgm_hash;
        rec.stage_state_hash = e->stage_state_hash;
        rec.spirv_bytes = spirv_bytes;
        rec.spec_count = spec_count;
        std::memcpy(buffer.data() + offset, &rec, sizeof(rec));
        offset += sizeof(rec);
        if (spec_count > 0) {
            const size_t spec_bytes = static_cast<size_t>(spec_count) * sizeof(u32);
            std::memcpy(buffer.data() + offset, e->spec_values.data(), spec_bytes);
            offset += spec_bytes;
        }
        std::memcpy(buffer.data() + offset, e->spirv.data(), spirv_bytes);
        offset += spirv_bytes;
    }

    std::error_code ec;
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            LOG_WARNING(Render, "gpl_spirv_cache.bin: failed to create directory {}: {}",
                        parent.string(), ec.message());
            return false;
        }
    }

#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const std::filesystem::path tmp_path{fmt::format("{}.tmp.{}", path.string(), pid)};
    {
        Common::FS::IOFile file{tmp_path, Common::FS::FileAccessMode::Write};
        if (!file.IsOpen()) {
            LOG_WARNING(Render, "gpl_spirv_cache.bin: failed to open {} for write",
                        tmp_path.string());
            return false;
        }
        if (file.Write(buffer) != buffer.size()) {
            file.Close();
            std::filesystem::remove(tmp_path, ec);
            LOG_WARNING(Render, "gpl_spirv_cache.bin: write failed for {}", tmp_path.string());
            return false;
        }
        file.Close();
    }

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        LOG_WARNING(Render, "gpl_spirv_cache.bin: atomic rename to {} failed: {}", path.string(),
                    ec.message());
        return false;
    }
    return true;
}

} // namespace Vulkan::ShaderV2
