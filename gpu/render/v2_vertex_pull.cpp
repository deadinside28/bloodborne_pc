// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/v2_vertex_pull.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "render/multi_draw.h"
#include "render/pipeline.h"
#include "render/scheduler.h"
#include "render/shader_v2.h"
#include "render/v2_bind_tables.h"
#include "render/v2_ready.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/info.h"
#include "shim/bb_env.h"

namespace Vulkan::V2VertexPull {

namespace {
/// The formats spirv_vertex_pull.cpp decodes (raw V# fields, before any Vulkan remap).
bool Decodable(u32 dfmt, u32 nfmt) {
    switch (dfmt) {
    case 1: case 2: case 3: case 4: case 5: case 6: case 9:
    case 10: case 11: case 12: case 13: case 14:
        break;
    default:
        return false;
    }
    if (nfmt <= 6) {
        return true; // SNORM_NZ (6) is lowered by spirv_ready_typed.cpp too
    }
    if (nfmt != 7) {
        return false; // sRGB and the rest keep the vertex input path
    }
    // Float data: 32-bit, half, the packed small floats, and the 8-bit "float" passed as uint
    // (RemapNumberFormat). 8_8, 8_8_8_8 and 2_10_10_10 have no float form.
    return dfmt != 3 && dfmt != 10 && dfmt != 9;
}

VAddr TablePointer(std::span<const u32> ud, u32 sgpr_base) {
    return u64(ud[sgpr_base]) | (u64(ud[sgpr_base + 1] & 0xFFFFu) << 32);
}

/// BB_GAME_VK_DIRECT=1/on/true/verify: the recorder's secondaries bind pulled pipelines only
/// (a fixed-function vertex input would make the draw ineligible), so the switch follows it.
bool GameVkDirectRequested() {
    static const bool on = [] {
        const char* value = bb_env("BB_GAME_VK_DIRECT");
        return value != nullptr &&
               (std::strcmp(value, "1") == 0 || std::strcmp(value, "on") == 0 ||
                std::strcmp(value, "true") == 0 || std::strcmp(value, "verify") == 0);
    }();
    return on;
}

/// BB_GAME_VK_DIRECT=verify: the ordinary walk draws in place of the recorded spans, and the
/// comparison needs those spans to exist, so the walk has to select the catalog's form.
bool GameVkDirectVerify() {
    static const bool on = [] {
        const char* value = bb_env("BB_GAME_VK_DIRECT");
        return value != nullptr && std::strcmp(value, "verify") == 0;
    }();
    return on;
}

bool GameVkDirectHwVfetch() {
    static const bool on = !bb_env_off("BB_GAME_VK_DIRECT_HW_VFETCH");
    return on;
}

/// Each guest range the pulled module of `pipeline` reads for this user data; stops at the
/// first `visit` returning false. False also when a range cannot be bounded.
bool ForEachRange(const Pipeline& pipeline, std::span<const u32> vs_ud,
                  const std::function<bool(VAddr, u64)>& visit);
} // namespace

namespace {
/// The selections a catalog twin runs are nested only by construction, never recursively.
thread_local u32 catalog_scope_depth = 0;

bool ExplicitPull() {
    static const bool on = bb_env_on("BB_V2_READY_VERTEX_PULL");
    return on;
}
} // namespace

bool CatalogWanted() {
    static const bool on = [] {
        if (!ShaderV2::ReadyWanted()) {
            return false;
        }
        return ExplicitPull();
    }();
    return on;
}

bool Wanted() {
    if (ExplicitPull()) {
        return true;
    }
    return CatalogWanted() && catalog_scope_depth != 0;
}

CatalogScope::CatalogScope() noexcept {
    ++catalog_scope_depth;
}

CatalogScope::~CatalogScope() noexcept {
    --catalog_scope_depth;
}

bool CanPull(const Shader::Info& vs, const Shader::Gcn::FetchShaderData& fetch,
             bool motion_vectors) noexcept {
    static const bool report = bb_env_on("BB_GAME_VK_DIRECT_REPORT");
    static std::atomic<u32> printed{0};
    const auto refuse = [&](const char* why) {
        if (report && printed.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::printf("Game VK direct report: vertex pull refused (%s): program %#llx, "
                        "%zu attributes\n",
                        why, (unsigned long long)vs.pgm_hash, fetch.attributes.size());
        }
        return false;
    };
    if (!Wanted()) {
        return false;
    }
    if (motion_vectors && !ShaderV2::ReadyMotionWanted()) {
        return refuse("motion");
    }
    if (fetch.attributes.empty()) {
        return refuse("no_attributes");
    }
    for (const auto& attrib : fetch.attributes) {
        if (attrib.sgpr_base >= 15) {
            return refuse("sgpr_base");
        }
        if (attrib.instance_data > 3) {
            return refuse("instance_data");
        }
        const auto sharp = attrib.GetSharp(vs);
        if (!Decodable(u32(sharp.data_format), u32(sharp.num_format))) {
            return refuse("format");
        }
    }
    return true;
}

void PulledFormat(const Shader::Info& vs, const Shader::Gcn::VertexAttribute& attrib,
                  u8& data_format, u8& num_format) noexcept {
    data_format = attrib.data_format;
    num_format = attrib.num_format;
    if (data_format != 0 || !ShaderV2::ReadyTypedPullWanted()) {
        // A typed fetch names its format itself; without BB_V2_READY_TYPED_PULL the module is
        // shared across vertex formats and reads the format from the V# at run time (the old
        // module shape and key).
        return;
    }
    // A BUFFER_LOAD_FORMAT_* fetch leaves dfmt/nfmt to the V#. TYPED_SPEC folds that format into
    // the pulled decoder, so the stage hash must name it: this is the pulled counterpart of a
    // formatted V# reaching the stage key through BufferFormatsState. CanPull has already
    // refused a V# format Decodable rejects; one the typed decoder still refuses keeps the
    // generic decoder, with this format named by the stage state all the same.
    const ::Gcn::Buffer sharp = attrib.GetSharp(vs);
    data_format = u8(sharp.data_format);
    num_format = u8(sharp.num_format);
}

bool MakePulled(const Shader::Info& vs, const GcnV2::Spirv::VertexStageInfo& in,
                GcnV2::Spirv::VertexStageInfo& out) {
    if (!vs.has_fetch_shader) {
        return false;
    }
    const Shader::Gcn::FetchShaderData* fetch = Shader::Gcn::ParseFetchShaderRef(vs);
    if (fetch == nullptr || !CanPull(vs, *fetch, in.motion_vectors)) {
        return false;
    }
    out = in;
    out.attributes.clear();
    out.pulled.clear();
    // BB_V2_READY_PULL_DST_SEL: the fetch shader applies the V#'s DST_SEL; folding it into the
    // pulled stage state (and its hash) turns the runtime select chain into constants.
    const bool static_dst = ShaderV2::ReadyPullDstSelWanted();
    for (const auto& attrib : fetch->attributes) {
        u8 data_format{};
        u8 num_format{};
        PulledFormat(vs, attrib, data_format, num_format);
        GcnV2::Spirv::PulledVertexAttribute pulled{
            .dest_vgpr = attrib.dest_vgpr,
            .sgpr_base = attrib.sgpr_base,
            .dword_offset = attrib.dword_offset,
            .inst_offset = attrib.inst_offset,
            .instance_data = attrib.instance_data,
            .data_format = data_format,
            .num_format = num_format,
        };
        if (static_dst) {
            // The raw 3-bit fields the runtime decoder reads; DstSelect()'s remap is the old
            // path's value transform, not this select chain.
            const auto sharp = attrib.GetSharp(vs);
            pulled.dst_sel = u16(u32(sharp.dst_sel_x) | (u32(sharp.dst_sel_y) << 3) |
                                 (u32(sharp.dst_sel_z) << 6) | (u32(sharp.dst_sel_w) << 9));
            pulled.static_dst_sel = true;
        }
        out.pulled.push_back(pulled);
    }
    return true;
}

bool NoteReads(const Pipeline& pipeline, std::span<const u32> vs_ud,
               const std::function<void(VAddr, u64)>& note, bool include_non_pulled) {
    if ((!pipeline.VertexPulled() && !include_non_pulled) || pipeline.IsCompute()) {
        return true;
    }
    if (!static_cast<const GraphicsPipeline&>(pipeline).GetFetchShader().has_value()) {
        return true;
    }
    return ForEachRange(pipeline, vs_ud, [&](VAddr base, u64 bytes) {
        note(base, bytes);
        return true;
    });
}

bool DataBacked(const Pipeline& pipeline, std::span<const u32> vs_ud) {
    if (!pipeline.VertexPulled() || pipeline.IsCompute()) {
        return true;
    }
    // As StageInlineBuffersBacked for a storage V#: the module reads the data through the
    // guest page table, so every range must be mapped there, or the draw takes the old path.
    return ForEachRange(pipeline, vs_ud, [](VAddr base, u64 bytes) {
        return V2Ready::IsReadyRangeBacked(base, bytes);
    });
}

namespace {
bool ForEachRange(const Pipeline& pipeline, std::span<const u32> vs_ud,
                  const std::function<bool(VAddr, u64)>& visit) {
    const auto& fetch = static_cast<const GraphicsPipeline&>(pipeline).GetFetchShader();
    if (!fetch.has_value()) {
        return false;
    }
    for (const auto& attrib : fetch->attributes) {
        if (u32(attrib.sgpr_base) + 1 >= vs_ud.size()) {
            return false;
        }
        const VAddr table = TablePointer(vs_ud, attrib.sgpr_base);
        if (table == 0) {
            continue; // the module reads the zero page
        }
        std::array<u32, 4> words{};
        V2BindTables::Snapshot(table + u64(attrib.dword_offset) * 4, 16, words);
        const VAddr base = u64(words[0]) | (u64(words[1] & 0xFFu) << 32);
        const u64 stride = (words[1] >> 16) & 0x3FFFu;
        const u64 size = stride == 0 ? u64(words[2]) : u64(words[2]) * stride;
        if (base == 0 || words[2] == 0) {
            continue;
        }
        // The last element may be wider than the stride; 16 bytes is the widest format.
        const u64 span = u64(attrib.inst_offset) + size + 16;
        if (span > (256ull << 20)) {
            return false;
        }
        if (!visit(base, span)) {
            return false;
        }
    }
    return true;
}
} // namespace

void EnsureVertexInput(Scheduler& scheduler, bool dynamic_input) {
    if (!dynamic_input) {
        return;
    }
    auto& state = scheduler.GetMultiDrawState();
    const u64 cb_ep = scheduler.CommandBufferEpoch();
    if (state.vi_cb_epoch == cb_ep) {
        return;
    }
    state.vi_cb_epoch = cb_ep;
    state.vi_num_bindings = 0;
    state.vi_num_attrs = 0;
    scheduler.Record([](vk::CommandBuffer cmdbuf) { cmdbuf.setVertexInputEXT({}, {}); });
}

} // namespace Vulkan::V2VertexPull

namespace Vulkan::V2VertexPull {
void NoteDraw() {
    static u64 draws = 0; // the recording thread only
    if ((++draws & 0xFFFFu) == 0) {
        std::printf("V2 vertex pull: %llu draws recorded pulled\n", (unsigned long long)draws);
    }
}
} // namespace Vulkan::V2VertexPull
