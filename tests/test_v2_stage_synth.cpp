// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Tests V2FrontEndCache (insert, hit, stage/subgroup isolation, multi-threading, LRU eviction)
// and game-agnostic canonical StageInfo synthesis (v2_stage_synth) + SPIR-V validation on
// synthetic VS, VS+FetchShader, PS (VINTRP + MRT + FragCoord), and CS GCN programs.

#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "gcn/formats.h"
#include "render/v2_frontend_cache.h"
#include "render/v2_stage_synth.h"
#include "shader/abi_v2/spec_constants.h"
#include "shader/profile.h"
#include "shader/v2/spirv/spirv.h"

#ifdef BB_HAVE_SPIRV_TOOLS
#include <spirv-tools/libspirv.h>
#endif

namespace {

int failures = 0;

void Expect(bool cond, std::string_view what) {
    if (!cond) {
        std::printf("FAIL: %s\n", std::string(what).c_str());
        ++failures;
    }
}

void ExpectEq(u64 got, u64 want, std::string_view what) {
    if (got != want) {
        std::printf("FAIL: %s: got %llu, want %llu\n", std::string(what).c_str(),
                    (unsigned long long)got, (unsigned long long)want);
        ++failures;
    }
}

bool ValidateSpirv(const std::vector<u32>& words, std::string_view label) {
    if (words.size() < 5 || words[0] != 0x07230203u) {
        std::printf("FAIL: %s: invalid SPIR-V magic/size (%zu words)\n",
                    std::string(label).c_str(), words.size());
        ++failures;
        return false;
    }
#ifdef BB_HAVE_SPIRV_TOOLS
    spv_context ctx = spvContextCreate(SPV_ENV_VULKAN_1_3);
    if (!ctx) {
        return false;
    }
    spv_diagnostic diag = nullptr;
    spv_const_binary_t bin{words.data(), words.size()};
    const spv_result_t rc = spvValidate(ctx, &bin, &diag);
    if (rc != SPV_SUCCESS) {
        std::printf("FAIL: %s spirv-val: %s\n", std::string(label).c_str(),
                    (diag && diag->error) ? diag->error : "unknown");
        ++failures;
    }
    if (diag) {
        spvDiagnosticDestroy(diag);
    }
    spvContextDestroy(ctx);
    return rc == SPV_SUCCESS;
#else
    (void)label;
    return true;
#endif
}

Shader::Profile MakeTestProfile() {
    Shader::Profile p{};
    p.max_viewport_width = 1920;
    p.max_viewport_height = 1080;
    p.max_shared_memory_size = 65536;
    p.subgroup_size = 64;
    p.sparse_page_shift = 12;
    p.supported_spirv = 0x00010500;
    p.support_int8 = true;
    p.support_int16 = true;
    p.support_int64 = true;
    p.support_float16 = true;
    p.supports_amd_shader_explicit_vertex_parameter = true;
    p.supports_fragment_shader_barycentric = true;
    p.supports_shader_draw_parameters = true;
    return p;
}

constexpr u32 kEndPgm = 0xBF810000u;

// Fullscreen VS: v_mov_b32 v0, 1.0f; exp pos0, v0, v0, v0, v0 done; s_endpgm
const std::array<u32, 4> kFullscreenVsCode{
    0x7E0002F2u, // V_MOV_B32 v0, 1.0f
    0xF80008CFu, // EXP POS0, en=0xF, done=1
    0x00000000u, // v0, v0, v0, v0
    kEndPgm,
};

// Fetch VS: s_swappc_b64 s[2:3], s[0:1]; v_mul_f32 v4, v4, v4; v_lshlrev_b32 v8, 2, v8;
//           v_add_f32/v_mov_b32 v0, v4; exp pos0, v0, v0, v0, v0 done; s_endpgm
const std::array<u32, 7> kFetchVsCode{
    0xBE822100u, // S_SWAPPC_B64 s[2:3], s[0:1]
    0x0A080904u, // V_MUL_F32 v4, v4, v4
    0x34101082u, // V_LSHLREV_B32 v8, 2, v8
    0x7E000304u, // V_MOV_B32 v0, v4
    0xF80008CFu, // EXP POS0, en=0xF, done=1
    0x00000000u, // v0, v0, v0, v0
    kEndPgm,
};

// PS with VINTRP + FragCoord (v2 float) + MRT0:
// v_interp_p1_f32 v4, v0, attr0.x
// v_interp_p2_f32 v4, v1, attr0.x
// v_mul_f32 v4, v4, v2 (reads v2 = FragCoord.x after v0,v1 barycentrics)
// exp mrt0, v4, v4, v4, v4 done
// s_endpgm
const std::array<u32, 6> kFragmentPsCode{
    0xC8100000u, // V_INTERP_P1_F32 v4, v0, attr0.x
    0xC8110001u, // V_INTERP_P2_F32 v4, v1, attr0.x
    0x0A080504u, // V_MUL_F32 v4, v4, v2
    0xF800080Fu, // EXP MRT0, en=0xF, done=1
    0x04040404u, // v4, v4, v4, v4
    kEndPgm,
};

// PS with flat VINTRP (attr0 smooth, attr1 flat via MOV):
const std::array<u32, 6> kFragmentFlatPsCode{
    0xC8080000u, // V_INTERP_P1_F32 v2, v0, attr0.x
    0xC8090001u, // V_INTERP_P2_F32 v2, v1, attr0.x
    0xC80E0400u, // V_INTERP_MOV_F32 v3, p0, attr1.x
    0xF800080Fu, // EXP MRT0, en=0xF, done=1
    0x02030203u, // v3, v2, v3, v2
    kEndPgm,
};

// CS with LDS write:
// v_mov_b32 v0, 0
// v_mov_b32 v1, 1.0f
// ds_write_b32 v0, v1
// s_endpgm
const std::array<u32, 5> kComputeCsCode{
    0x7E000280u, // V_MOV_B32 v0, 0
    0x7E0202F2u, // V_MOV_B32 v1, 1.0f
    0xD8340000u, // DS_WRITE_B32
    0x00000100u, // addr=v0, data0=v1
    kEndPgm,
};

void TestFrontEndCache() {
    using namespace Vulkan::ShaderV2;
    V2FrontEndCache cache(1024, 64ull * 1024ull * 1024ull);

    // 1. Miss then hit
    Expect(cache.Find(0x1111ull, GcnV2::Spirv::Stage::Fragment, 64) == nullptr,
           "Find before insert is null");
    auto e1 = cache.GetOrBuild(0x1111ull, GcnV2::Spirv::Stage::Fragment, 64, kFragmentPsCode);
    Expect(e1 != nullptr && e1->front != nullptr && e1->front->ok, "GetOrBuild PS succeeds");
    ExpectEq(cache.Stats().misses, 1, "misses == 1");
    ExpectEq(cache.Stats().hits, 0, "hits == 0");

    auto e1_hit = cache.GetOrBuild(0x1111ull, GcnV2::Spirv::Stage::Fragment, 64, kFragmentPsCode);
    Expect(e1_hit == e1, "GetOrBuild hit returns same shared_ptr");
    ExpectEq(cache.Stats().hits, 1, "hits == 1");

    auto e1_find = cache.Find(0x1111ull, GcnV2::Spirv::Stage::Fragment, 64);
    Expect(e1_find == e1, "Find hit returns same shared_ptr");
    ExpectEq(cache.Stats().hits, 2, "hits == 2");

    // 2. Key isolation by (code_hash, stage, subgroup_size)
    auto e_sg32 = cache.GetOrBuild(0x1111ull, GcnV2::Spirv::Stage::Fragment, 32, kFragmentPsCode);
    auto e_vs = cache.GetOrBuild(0x1111ull, GcnV2::Spirv::Stage::Vertex, 64, kFullscreenVsCode);
    Expect(e_sg32 != e1, "subgroup_size 32 is distinct entry");
    Expect(e_vs != e1, "Vertex stage is distinct entry");
    ExpectEq(cache.Stats().entries, 3, "3 distinct entries");

    // 3. Multithreaded concurrent GetOrBuild
    constexpr int kThreads = 8;
    std::vector<std::thread> threads;
    std::atomic<int> bad{0};
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 32; ++iter) {
                const u64 h = 0x2000ull + u64((t + iter) % 4);
                auto ptr = cache.GetOrBuild(h, GcnV2::Spirv::Stage::Vertex, 64, kFullscreenVsCode);
                if (!ptr || !ptr->front || !ptr->front->ok) {
                    bad.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    ExpectEq(bad.load(), 0, "multithreaded GetOrBuild had 0 failures");

    // 4. LRU eviction under tight limit (16 shards -> 1 entry per shard when max_entries == 16)
    V2FrontEndCache small_cache(16, 64ull * 1024ull * 1024ull);
    for (u64 i = 1; i <= 64; ++i) {
        (void)small_cache.GetOrBuild(i, GcnV2::Spirv::Stage::Vertex, 64, kFullscreenVsCode);
    }
    const auto st = small_cache.Stats();
    Expect(st.entries <= 16, "LRU cache respects max_entries bound");
    Expect(st.evictions > 0, "LRU cache recorded evictions");
}

void TestStageSynth() {
    using namespace Vulkan::ShaderV2;
    const Shader::Profile profile = MakeTestProfile();
    const GcnV2::Spirv::ReadyInfo ready = MakeCanonicalReadyInfo(profile);

    // 1. IdentityColorSpecConstants
    const auto spec0 = IdentityColorSpecConstants();
    const auto spec1 = IdentityColorSpecConstants();
    Expect(spec0 == spec1, "IdentityColorSpecConstants deterministic");
    ExpectEq(spec0[Shader::AbiV2::ColorExportFormatSpecId(0)],
             u64(Gcn::ShaderExportFormat::ABGR_32), "MRT0 export format is ABGR_32");

    // 2. Fullscreen VS (no fetch shader)
    {
        auto fe = V2FrontEndCache::Global().GetOrBuild(0xAAA1ull, GcnV2::Spirv::Stage::Vertex, 64,
                                                        kFullscreenVsCode);
        Expect(fe && fe->front && fe->front->ok, "Fullscreen VS FrontEnd ok");
        Expect(!fe->has_fetch_shader, "Fullscreen VS has no fetch shader");
        const auto compiled = TryCompileCanonicalStageSpirv(*fe, profile, ready);
        Expect(compiled.ok, "Fullscreen VS canonical compile ok");
        Expect(compiled.vertex_info.has_value() && compiled.vertex_info->attributes.empty(),
               "Fullscreen VS has 0 vertex attributes");
        ValidateSpirv(compiled.spirv, "FullscreenVS");
    }

    // 3. VS with S_SWAPPC_B64 (Float + Uint attributes)
    {
        auto fe = V2FrontEndCache::Global().GetOrBuild(0xAAA2ull, GcnV2::Spirv::Stage::Vertex, 64,
                                                        kFetchVsCode);
        Expect(fe && fe->front && fe->front->ok, "Fetch VS FrontEnd ok");
        Expect(fe->has_fetch_shader, "Fetch VS detected S_SWAPPC_B64");
        const auto compiled = TryCompileCanonicalStageSpirv(*fe, profile, ready);
        Expect(compiled.ok, "Fetch VS canonical compile ok");
        Expect(compiled.vertex_info.has_value(), "Fetch VS has vertex_info");
        if (compiled.vertex_info) {
            ExpectEq(compiled.vertex_info->attributes.size(), 2, "Fetch VS synthesized 2 attrs");
            if (compiled.vertex_info->attributes.size() == 2) {
                ExpectEq(compiled.vertex_info->attributes[0].dest_vgpr, 4, "attr0 dest_vgpr == 4");
                Expect(compiled.vertex_info->attributes[0].number_format ==
                           Gcn::NumberFormat::Float,
                       "attr0 classified as Float");
                ExpectEq(compiled.vertex_info->attributes[1].dest_vgpr, 8, "attr1 dest_vgpr == 8");
                Expect(compiled.vertex_info->attributes[1].number_format ==
                           Gcn::NumberFormat::Uint,
                       "attr1 classified as Uint");
            }
        }
        ValidateSpirv(compiled.spirv, "FetchVS");
    }

    // 4. PS with VINTRP + FragCoord + MRT0
    {
        auto fe = V2FrontEndCache::Global().GetOrBuild(0xBBB1ull, GcnV2::Spirv::Stage::Fragment,
                                                        64, kFragmentPsCode);
        Expect(fe && fe->front && fe->front->ok, "Fragment PS FrontEnd ok");
        ExpectEq(fe->mrt_mask, 1u, "Fragment PS mrt_mask == 1");
        const auto compiled = TryCompileCanonicalStageSpirv(*fe, profile, ready);
        Expect(compiled.ok, "Fragment PS canonical compile ok");
        Expect(compiled.fragment_info.has_value(), "Fragment PS has fragment_info");
        if (compiled.fragment_info) {
            Expect(compiled.fragment_info->persp_center, "PS persp_center synthesized");
            Expect(compiled.fragment_info->pos_x && compiled.fragment_info->en_pos_x,
                   "PS pos_x synthesized from v2 float read");
            ExpectEq(compiled.fragment_info->num_inputs, 1, "PS num_inputs == 1");
            ExpectEq(compiled.fragment_info->inputs[0].location, 0, "PS input[0].location == 0");
            Expect(!compiled.fragment_info->inputs[0].is_flat, "PS input[0] smooth");
        }
        ValidateSpirv(compiled.spirv, "FragmentPS");
    }

    // 5. PS with flat VINTRP (MOV)
    {
        auto fe = V2FrontEndCache::Global().GetOrBuild(0xBBB2ull, GcnV2::Spirv::Stage::Fragment,
                                                        64, kFragmentFlatPsCode);
        Expect(fe && fe->front && fe->front->ok, "Fragment Flat PS FrontEnd ok");
        const auto compiled = TryCompileCanonicalStageSpirv(*fe, profile, ready);
        Expect(compiled.ok, "Fragment Flat PS canonical compile ok");
        if (compiled.fragment_info) {
            ExpectEq(compiled.fragment_info->num_inputs, 2, "Flat PS num_inputs == 2");
            Expect(!compiled.fragment_info->inputs[0].is_flat, "Flat PS input[0] smooth");
            Expect(compiled.fragment_info->inputs[1].is_flat, "Flat PS input[1] is_flat");
        }
        ValidateSpirv(compiled.spirv, "FragmentFlatPS");
    }

    // 6. CS with LDS
    {
        auto fe = V2FrontEndCache::Global().GetOrBuild(0xCCC1ull, GcnV2::Spirv::Stage::Compute, 64,
                                                        kComputeCsCode);
        Expect(fe && fe->front && fe->front->ok, "Compute CS FrontEnd ok");
        const auto compiled = TryCompileCanonicalStageSpirv(*fe, profile, ready);
        Expect(compiled.ok, "Compute CS canonical compile ok");
        Expect(compiled.compute_info.has_value(), "Compute CS has compute_info");
        if (compiled.compute_info) {
            ExpectEq(compiled.compute_info->num_thread[0], 64, "CS num_thread[0] == 64");
            Expect(compiled.compute_info->lds_size >= 256, "CS lds_size >= 256");
        }
        ValidateSpirv(compiled.spirv, "ComputeCS");
    }
}

} // namespace

int main() {
    TestFrontEndCache();
    TestStageSynth();
    if (failures != 0) {
        std::printf("FAILED: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("PASS: v2-stage-synth-test\n");
    return 0;
}
