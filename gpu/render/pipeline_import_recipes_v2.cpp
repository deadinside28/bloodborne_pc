// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/pipeline_cache.h"
#include "render/pipeline_cache_internal.h"
#include "render/pipeline_store.h"
#include "render/blob_store.h"
#include "common/hash.h"
#include "common/serdes.h"
#include <fstream>
#include <cstdlib>

namespace Vulkan {
void PipelineCache::MergeImportedRecipeMeta(ShaderImport& state, const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    std::vector<u8> bytes{std::istreambuf_iterator<char>{file}, {}};
    const auto saved = sel;
    const u64 source_hash = std::strtoull(path.stem().string().c_str(), nullptr, 16);
    state.remap[source_hash] = 0;
    try {
        Serialization::Archive ar{std::vector<u8>{bytes}};
        Serialization::Reader reader{ar};
        u32 version = 0, binary = 0;
        u64 hash = 0, index = 0, params = 0, positions = 0;
        reader.Read(version); reader.Read(binary); reader.Read(hash); reader.Read(index);
        reader.Read(params); reader.Read(positions);
        Shader::Info info{};
        Shader::StageSpecialization spec{};
        spec.info = &info;
        spec.Deserialize(ar);
        info.Deserialize(ar);
        if (version != PipelineStore::ShaderMetaVersion ||
            binary != PipelineStore::CurrentShaderBinaryVersion() ||
            hash != source_hash || hash != HashCombine(info.pgm_hash, index) || index > 65535) {
            throw Serialization::CorruptData{"recipe metadata identity"};
        }
        std::unique_lock lock{programs_mutex};
        if (program_cache.contains(info.pgm_hash)) {
            const auto adopted = AdoptImportedPermutation(std::move(bytes), {}, {}, true);
            state.remap[hash] = adopted ? HashCombine(info.pgm_hash, u64(*adopted)) : 0;
        } else {
            Serialization::Archive input{std::move(bytes)};
            if (!LoadPipelineStage(input, 0, nullptr, false)) {
                state.remap[hash] = 0;
            } else {
                PipelineStore::SaveShaderMeta(info, spec, hash, index);
                state.remap[hash] = hash;
            }
        }
    } catch (const std::exception&) {
        // A dependent pipeline also checks its backing metadata before it can be queued.
    }
    sel = saved;
    std::error_code ec;
    std::filesystem::remove(path, ec);
}
} // namespace Vulkan
