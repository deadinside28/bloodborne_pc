// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: getting a draw's pipeline: prepared by the workers, found in the cache, or
// compiled (on this thread or in the background, with the compile time measured), and the shader
// modules. Split out of pipeline_cache.cpp (2026-10-26).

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
#include "render/pipeline_cache.h"
#include "bbport_settings.h"
#include "render/pipeline_store.h"
#include "render/scheduler.h"
#include "render/shader_capture.h"
#include "render/shader_v2.h"
#include "render/v2_ready.h"
#include "render/v2_vertex_pull.h"
#include "render/v2_ready_cpu.h"
#include "render/v2_float_modes.h"
#include "render/vk_draw_prep.h"
#include "shader/backend/spirv/emit_spirv.h"
#include "shader/info.h"
#include "shader/runtime_info.h"
#include "shader/spirv_opt.h"
#include "shader/v2/inject.h"
#include "shader/v2/spirv/spirv.h"
#include "upscale/motion_history.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"
#include "render/pipeline_cache_internal.h"

namespace Vulkan {

namespace {
void AddCompileTime(std::chrono::steady_clock::time_point start) {
    g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count());
}

/// BB_COMPILE_TRACE=1: every shader and pipeline compiled during the session is printed.
bool CompileTrace() {
    static const bool on = bb_env_on("BB_COMPILE_TRACE");
    return on;
}

struct CompileTimer {
    BbCompileLog::Kind kind;
    u64 hash;
    u8 stage = 0;
    u16 permutation = 0;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
        AddCompileTime(start);
        if (CompileTrace()) {
            static constexpr const char* kinds[] = {"shader", "graphics", "compute", "background"};
            const u32 k = u32(kind);
            std::printf("Compile time: %s %#llx %.2f ms\n", k < 4 ? kinds[k] : "other",
                        (unsigned long long)hash,
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - start)
                            .count());
        }
        BbCompileLog::Record(kind, hash, start, stage, permutation);
        ++g_bb_compiles;
        g_bb_compiles_total.fetch_add(1, std::memory_order_relaxed);
    }
};

/// The render target a draw goes to: its first color buffer written, else its depth buffer,
/// else 0.
u64 DrawTarget(const Gcn::Regs& regs) {
    if (regs.color_control.mode != Gcn::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < Gcn::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) {
                return regs.color_buffers[cb].Address();
            }
        }
    }
    return regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0;
}

/// The pair gate's answer is written into the draw's admission slot for the draw pool's join
/// (the step 3 oracle); with both flags off this is one cached-bool branch per draw and nothing
/// else — the Ready path, the admission and the key shadow's fold-time record do not read it.
bool PairOracleWanted() {
    static const bool on =
        false;
    return on;
}
} // namespace

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared) {
    BB_SECTION(APrepared);
    if (prepared.state.load(std::memory_order_acquire) != PreparedDraw::Ready ||
        prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.num_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        if (pgm && pgm->Address<u32*>() && program_write_sync) {
            program_write_sync(pgm->template Address<VAddr>(), 256);
        }
        if (!pgm || !pgm->Address<u32*>() || !Gcn::DirectBinaryInfo(pgm->Address<u32*>())) {
            return nullptr; // not a program: the regular path skips the draw
        }
        const auto params = Gcn::GetParams(*pgm);
        if (params.hash != stage.hash) {
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.program)->info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        if (info.pgm_base != stage.pgm_base || info.flattened_ud_buf.size() != stage.flat_size ||
            std::memcmp(info.flattened_ud_buf.data(), stage.flat,
                        stage.flat_size * sizeof(u32)) != 0) {
            return nullptr;
        }
    }
    const auto it = graphics_pipelines.find(prepared.key);
    return it != graphics_pipelines.end() ? it->second.get() : nullptr;
}

const GraphicsPipeline* PipelineCache::FindGraphicsPipeline(const GraphicsPipelineKey& key,
                                                            bool* busy) const {
    if (busy != nullptr) {
        *busy = false;
    }
    // try_to_lock, not shared_lock: the producer (the libGnm fold) must not wait for a compile
    // that holds the map exclusively; a busy lock is a fallback for that draw.
    const std::shared_lock lock{graphics_mutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        if (busy != nullptr) {
            *busy = true;
        }
        return nullptr;
    }
    const auto it = graphics_pipelines.find(key);
    return it != graphics_pipelines.end() ? it->second.get() : nullptr;
}

void PipelineCache::NoteDrawTarget(const Gcn::Regs& regs) {
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 target = DrawTarget(regs);
    if (target == 0 || (target == last_target && frame == last_target_frame)) {
        return;
    }
    last_target = target;
    last_target_frame = frame;
    auto& streak = target_streaks[target];
    if (streak.last_frame != frame) {
        streak.frames = streak.last_frame + 1 == frame ? streak.frames + 1 : 1;
        streak.last_frame = frame;
    }
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared,
                                                           bool indirect) {
    V2Ready::DrawPhases::Phase ph_select{V2Ready::Active(), V2Ready::PhA_Select};
    const GraphicsPipeline* pipeline = GetGraphicsPipelineImpl(params, prepared, indirect);
    ph_select.End();
    V2Ready::DrawPhases::Phase ph_fallback{V2Ready::Active(), V2Ready::PhA_Fallback};
    if (pipeline != nullptr && pipeline->UsesReady() && pipeline->NonReadyFallback() == nullptr) {
        EnsureNonReadyFallback(pipeline, params, indirect);
    }
    return pipeline;
}

const GraphicsPipeline* PipelineCache::CatalogTwin(const GraphicsPipeline* plain) {
    if (plain == nullptr || !plain->UsesReady() || plain->VertexPulled() ||
        !plain->GetFetchShader().has_value()) {
        // Already the catalog's form: a pulled pipeline, one without vertex attributes (the
        // publication's own no-vertex-input rule), or a non-Ready draw.
        return plain;
    }
    {
        const std::lock_guard lock{catalog_twins_mutex};
        if (const auto it = catalog_twins.find(plain); it != catalog_twins.end()) {
            return it->second;
        }
    }
    const GraphicsPipeline* twin = nullptr;
    {
        // The drawing selection already ran in this draw: a full selection inside the scope
        // builds (or finds) the pulled variant of the same key. The memo's plain variant cannot
        // answer it (the form check in TryRememberedSelection misses once), and no non-Ready
        // fallback is needed: this pipeline is only published, never drawn. The nested selection
        // rewrites `sel`; the gate states are what a following memo hit reads, so keep this
        // draw's.
        const auto gate_states = sel.v2_ready_gate_states;
        {
            V2VertexPull::CatalogScope scope;
            // skip_memo: a remembered plain variant would answer at once (with its one-shot
            // probe spent) and the translator would never be asked again, so the twin would be
            // given up on after a transient admission refusal.
            twin = GetGraphicsPipelineImpl({}, nullptr, false, true);
        }
        sel.v2_ready_gate_states = gate_states;
    }
    // The selection can refuse transiently: a pulled module published by this very selection
    // is admitted by a later scan, so the first draws of a pipeline miss on purpose. Retry those
    // instead of hiding the catalog entry for the session (skip_memo above makes every attempt a
    // real selection, so the admission is asked again). A refusal that cannot change (the fetch's
    // formats or SGPR use) is cached at once, and a transient one is given up after a budget so a
    // permanently refused admission costs a bounded number of selections.
    bool static_refusal = false;
    if (twin == nullptr || !twin->UsesReady() || !twin->VertexPulled()) {
        V2VertexPull::CatalogScope scope;
        static_refusal = !V2VertexPull::CanPull(plain->GetStage(Shader::SwStage::Vertex),
                                               *plain->GetFetchShader(),
                                               plain->GetGraphicsKey().motion_vectors != 0);
    }
    const std::lock_guard lock{catalog_twins_mutex};
    if (twin != nullptr && twin->UsesReady() && twin->VertexPulled()) {
        catalog_twins.emplace(plain, twin);
        catalog_twin_attempts.erase(plain);
        return twin;
    }
    if (static_refusal) {
        catalog_twins.emplace(plain, plain);
        catalog_twin_attempts.erase(plain);
        return plain;
    }
    if (++catalog_twin_attempts[plain] >= 64) {
        catalog_twin_attempts.erase(plain);
        return nullptr;
    }
    // No twin yet: publish nothing. A plain Ready pipeline with a fetch shader is not eligible
    // for the catalog anyway, and an ineligible directory entry is permanent (NotePublishPipeline
    // skips a static refusal on every later draw), so publishing it here would hide the twin
    // built by a later retry for the rest of the session.
    return nullptr;
}

void PipelineCache::EnsureNonReadyFallback(const GraphicsPipeline* pipeline,
                                           const DrawIndirectParams& params, bool indirect) {
    if (suppress_ready_ || pipeline == nullptr || !pipeline->UsesReady() ||
        pipeline->NonReadyFallback() != nullptr) {
        return;
    }
    const PreparedDraw* saved_used_prepared = used_prepared;
    struct SuppressGuard {
        bool& flag;
        const PreparedDraw*& used;
        const PreparedDraw* saved;
        ~SuppressGuard() {
            flag = false;
            used = saved;
        }
    } guard{suppress_ready_, used_prepared, saved_used_prepared};
    suppress_ready_ = true;
    const GraphicsPipeline* fallback = GetGraphicsPipelineImpl(params, nullptr, indirect);
    pipeline->SetNonReadyFallback(fallback);
}

const GraphicsPipeline* PipelineCache::GateReadySelection(const GraphicsPipeline* pipeline,
                                                          const DrawIndirectParams& params,
                                                          bool indirect) {
    if (pipeline == nullptr) {
        return pipeline;
    }
    // A draw that does not draw a Ready pipeline (the selection built a plain pair, or none):
    // publish that answer too, so the record does not fall back to the admission's Ready guess.
    // The fallback twin's own gating (EnsureNonReadyFallback) is not this draw's answer.
    if (!pipeline->UsesReady()) {
        if (!suppress_ready_ && PairOracleWanted()) {
            PublishPairReady(false);
        }
        return pipeline;
    }
    std::string_view reason;
    if (V2Ready::PipelineAllowed(*pipeline, &reason)) {
        if (PairOracleWanted()) {
            PublishPairReady(true);
        }
        return pipeline;
    }
    // The draw takes the non-Ready twin. The answer lands in this draw's admission slot, so the
    // pool reads it next to the stages stage B draws (no last-variant memo).
    if (PairOracleWanted()) {
        PublishPairReady(false);
    }
    // BB_V2_READY_TRACE_UNADMITTED (diagnostic, default off): this cached pipeline would have
    // drawn the current draw on the Ready path without the draw-time gate.
    static const bool trace_refusal = bb_env_on("BB_V2_READY_TRACE_UNADMITTED");
    if (trace_refusal) {
        static std::atomic<u32> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 20000) {
            std::printf("V2 trace cached-ready-gate: reason=%.*s", int(reason.size()),
                        reason.data());
            for (const auto* stage : pipeline->GetStages()) {
                if (stage == nullptr) {
                    continue;
                }
                std::printf(" stage=%u pgm=%016llx state=%016llx res=%u", u32(stage->sw_stage),
                            static_cast<unsigned long long>(stage->pgm_hash),
                            static_cast<unsigned long long>(
                                pipeline->ReadyStageState(u32(stage->sw_stage))),
                            u32(pipeline->StageHasReadyResources(u32(stage->sw_stage))));
            }
            std::printf("\n");
        }
    }
    // The draw this pipeline was compiled for admitted its resources; this one need not have.
    // Its non-Ready twin draws the same state through the old path.
    if (pipeline->NonReadyFallback() == nullptr) {
        EnsureNonReadyFallback(pipeline, params, indirect);
    }
    if (const GraphicsPipeline* fallback = pipeline->NonReadyFallback()) {
        return fallback;
    }
    return pipeline;
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipelineImpl(const DrawIndirectParams params,
                                                               const PreparedDraw* prepared,
                                                               bool indirect, bool skip_memo) {
    BB_SECTION(APipeline);
    if (!suppress_ready_ && Shader::DrawSharpsEnabled()) {
        Shader::CurrentDrawSharps().Reset();
    }
    if (!suppress_ready_) {
        PollShaderImport();
    }
    used_prepared = nullptr;
    sel.indirect = indirect;
    if (!suppress_ready_) {
        NoteDrawTarget(liverpool->regs);
    }
    const auto stage_mode = liverpool->regs.stage_enable.raw;
    const bool ready_handles_stage_mode =
        stage_mode == Gcn::ShaderStageEnable::VgtStages::Vs ||
        (ShaderV2::ReadyGeomTessWanted() &&
         (stage_mode == Gcn::ShaderStageEnable::VgtStages::LsHs ||
          stage_mode == Gcn::ShaderStageEnable::VgtStages::EsGs));
    if (!suppress_ready_ && prepared && (!V2Ready::Available() || !ready_handles_stage_mode)) {
        // The workers apply the same v2 pair gate to the modules they can see, so their key
        // carries v2_stages when the pipeline it names was built that way. When BB_V2_READY is
        // enabled on Vs draws we let TryRememberedSelection / full selection handle Ready
        // publication and upgrades first, and reattach `used_prepared` below for non-Ready hits.
        if (const auto* pipeline = TryPreparedPipeline(*prepared)) {
            const GraphicsPipeline* gated = GateReadySelection(pipeline, params, indirect);
            if (gated != pipeline) {
                return gated;
            }
            used_prepared = prepared;
            return pipeline;
        }
    }
    // BB_GAME_ASYNC: the caller holds the slot of this packet (ScopedDraw around this call), so
    // the stages' flat user data comes from the thread that built the draw (a miss falls back to
    // the live SRT walk). The prepared path above compares the live walk with the worker's copy.
    // The previous draw's selection while it holds (pipeline_select_fast.cpp); BB_PIPELINE_MEMO=2
    // makes the full one too and compares. A catalog twin's retry skips the memo: a remembered
    // variant of the other form would answer at once and the full selection would never ask the
    // translator again.
    const bool remember = select_regs && !indirect && !skip_memo;
    sel.draw_indirect_params = params;
    const GraphicsPipeline* fast = remember ? TryRememberedSelection() : nullptr;
    // BB_PIPELINE_DRAW_MEMO=2: the memo's result is checked against the full selection below.
    const bool check = RegsState::Mode() == 2 || DrawMemoMode() == 2;
    if (fast && !check) {
        if (!suppress_ready_ && prepared && !fast->UsesReady()) {
            if (const auto* prep_pipe = TryPreparedPipeline(*prepared); prep_pipe == fast) {
                used_prepared = prepared;
            }
        }
        return fast;
    }
    sel.draw_indirect_params = params;
    if (!RefreshGraphicsKey(sel)) {
        if (fast) {
            ++remembered_mismatches;
            if (check && remembered_mismatches < 16) {
                std::printf("Pipeline selection check: remembered %p, full selection failed\n",
                            (const void*)fast);
            }
        }
        return nullptr;
    }
    if (const auto found = graphics_pipelines.find(sel.graphics_key);
        found != graphics_pipelines.end()) {
        if (fast && fast != found->second.get() && remembered_mismatches++ < 16) {
            std::printf("Pipeline selection check: remembered %p, full selection %p\n",
                        (const void*)fast, (const void*)found->second.get());
        }
        if (!suppress_ready_ && !found->second->UsesReady() &&
            sel.ready_refusal != ShaderV2::ReadyRefusal::Unknown) {
            found->second->SetReadyRefusal(sel.ready_refusal, sel.ready_refusal_stage);
        }
        // A shared pipeline names the draw's stages, not the images/samplers the CP admitted
        // for this draw: a cache hit must pass the same draw-time gate as a remembered one.
        // Remember first: building the non-Ready twin recurses into the selection and rewrites
        // the per-call selection state this memo entry is built from.
        if (remember && !suppress_ready_) {
            RememberSelection(found->second.get());
        }
        return GateReadySelection(found->second.get(), params, indirect);
    }
    if (fast && check && remembered_mismatches++ < 16) {
        // The memo's state named a pipeline; the full selection names a key no pipeline was made
        // for (the memo's key missed something that is in the pipeline key).
        std::printf("Pipeline selection check: remembered %p, full selection has no pipeline for "
                    "the key\n", (const void*)fast);
    }
    const bool skippable = AsyncSkippable(sel, indirect);
    if (const auto pending = pending_graphics.find(sel.graphics_key);
        pending != pending_graphics.end()) {
        const std::shared_ptr<PendingPipeline> job = pending->second;
        // An imported pipeline still in the compiler's queue: created here, now.
        if (job->make && !job->started.exchange(true)) {
            const auto start = std::chrono::steady_clock::now();
            std::unique_ptr<GraphicsPipeline> made;
            try {
                made = job->make();
            } catch (const std::exception&) {
                // compiled the usual way below
            }
            AddCompileTime(start);
            std::scoped_lock lk{job->mutex};
            job->pipeline = std::move(made);
            job->done = true;
        }
        {
            std::unique_lock lk{job->mutex};
            if (!job->done) {
                if (skippable) {
                    ++async_skipped;
                    return nullptr; // drawn from the frame its pipeline is ready
                }
                // A pass that is not drawn every frame needs it now: the wait is compile time.
                const auto start = std::chrono::steady_clock::now();
                job->cv.wait(lk, [&] { return job->done; });
                AddCompileTime(start);
                ++async_waited;
            }
        }
        pending_graphics.erase(sel.graphics_key);
        // An imported pipeline the driver rejected is compiled the usual way below.
        if (job->pipeline || !job->saved) {
            if (!suppress_ready_ && job->pipeline && !job->pipeline->UsesReady() &&
                sel.ready_refusal != ShaderV2::ReadyRefusal::Unknown) {
                job->pipeline->SetReadyRefusal(sel.ready_refusal, sel.ready_refusal_stage);
            }
            const GraphicsPipeline* finished = FinishPipeline(sel.graphics_key, *job);
            if (finished && remember && !suppress_ready_) {
                RememberSelection(finished);
            }
            return GateReadySelection(finished, params, indirect);
        }
    }
    if (skippable) {
        return CompileInBackground(sel);
    }

    const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
    LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
    if (CompileTrace()) std::printf("Compile: graphics pipeline %#llx\n", (unsigned long long)pipeline_hash);
    if (bb_env_on("BB_CACHE_TRACE") != 0) {
        std::printf("Cache trace: graphics key %#llx stages %#llx %#llx %#llx %#llx %#llx motion "
                    "%u mrt %#x\n",
                    (unsigned long long)pipeline_hash,
                    (unsigned long long)sel.graphics_key.stage_hashes[0],
                    (unsigned long long)sel.graphics_key.stage_hashes[1],
                    (unsigned long long)sel.graphics_key.stage_hashes[2],
                    (unsigned long long)sel.graphics_key.stage_hashes[3],
                    (unsigned long long)sel.graphics_key.stage_hashes[4],
                    sel.graphics_key.motion_vectors, sel.graphics_key.mrt_mask);
    }
    CompileTimer timer{BbCompileLog::Kind::Graphics, pipeline_hash};
    GraphicsPipeline::SerializationSupport sdata{};
    // The old permutations behind the v2 stages: the preload restores their Program::info.
    sdata.v2_backing = sel.v2_backing;
    // Deferred: saved once the driver has finished (the serialization data comes from it).
    const auto* deferred = Deferral();
    auto compiled = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
        sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false, deferred,
        [key = sel.graphics_key, pipeline_hash,
         backing = sel.v2_backing](const GraphicsPipeline::SerializationSupport& data) {
            if ((key.v2_stages & Shader::AbiV2::ReadyStageBit) != 0) {
                return;
            }
            auto copy = data;
            copy.v2_backing = backing;
            PipelineStore::SaveGraphics(key, pipeline_hash, copy);
        },
        sel.v2_descriptors, sel.v2_motion, sel.v2_mod_push, sel.v2_mod_params, sel.v2_upscale,
        sel.v2_table_draw_id, sel.v2_elided_tcs_factors, sel.v2_ready_stage_states,
        sel.v2_ready_has_images, sel.v2_ready_root_masks, sel.v2_ready_root_bytes,
        sel.v2_ready_force_degamma, sel.ready_refusal, sel.ready_refusal_stage,
        sel.ready_refusal_detail, sel.v2_ready_scene_mip_bias, sel.v2_ready_cpu_root_masks,
        sel.v2_ready_const_only_root_masks, sel.v2_ready_nested_srts, gpl_manager.get(),
        sel.v2_ready_module_stage_states);
    if (!compiled->Deferred() && (sel.graphics_key.v2_stages & Shader::AbiV2::ReadyStageBit) == 0) {
        PipelineStore::SaveGraphics(sel.graphics_key, pipeline_hash, sdata);
    }
    // Heap-owned: the gate below may build the non-Ready twin, which inserts into this map. The
    // map's lock is released before the gate runs (it recurses into GetGraphicsPipeline).
    const GraphicsPipeline* made = nullptr;
    {
        std::unique_lock lk{graphics_mutex};
        auto& slot = graphics_pipelines[sel.graphics_key];
        slot = std::move(compiled);
        made = slot.get();
    }
    if (remember && !suppress_ready_) {
        RememberSelection(made);
    }
    sel.fetch_shader.reset();
    return GateReadySelection(made, params, indirect);
}

void PipelineCache::QueuePreloaded(std::vector<PreloadJob>& jobs) {
    if (!preload_compiler) {
        // One thread is left to the game.
        const u32 threads = std::clamp(std::thread::hardware_concurrency(), 2u, 9u) - 1;
        preload_compiler = std::make_unique<PipelineCompiler>(threads);
    }
    preload_start = std::chrono::steady_clock::now();
    for (auto& [key, make] : jobs) {
        if (graphics_pipelines.contains(key) || pending_graphics.contains(key)) {
            continue;
        }
        auto job = std::make_shared<PendingPipeline>();
        job->saved = true;
        job->make = std::move(make);
        pending_graphics.emplace(key, job);
        ++preload_total;
        g_bb_background_pipelines_total.fetch_add(1, std::memory_order_relaxed);
        preload_compiler->Submit([this, job] {
            SCOPE_EXIT {
                g_bb_background_pipelines_done.fetch_add(1, std::memory_order_relaxed);
            };
            if (!job->started.exchange(true)) {
                std::unique_ptr<GraphicsPipeline> pipeline;
                try {
                    pipeline = job->make();
                } catch (const std::exception&) {
                    // compiled again when the game asks for it
                }
                std::scoped_lock lk{job->mutex};
                job->pipeline = std::move(pipeline);
                job->done = true;
                job->cv.notify_all();
            }
            if (preload_done.fetch_add(1) + 1 == preload_total) {
                std::printf("Pipeline cache: %u preloaded pipelines created in the background in "
                            "%.0f ms\n",
                            preload_total,
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - preload_start)
                                .count());
            }
        });
    }
}

const GraphicsPipeline* PipelineCache::CompileInBackground(const PipelineSelection& selection) {
    auto job = std::make_shared<PendingPipeline>();
    pending_graphics.emplace(selection.graphics_key, job);
    ++async_started;
    ++g_bb_compiles;
    g_bb_compiles_total.fetch_add(1, std::memory_order_relaxed);
    Compiler().Submit([this, job, key = selection.graphics_key, infos = selection.infos,
                      runtime_infos = selection.runtime_infos, fetch = selection.fetch_shader,
                      modules = selection.modules,
                      v2_descriptors = selection.v2_descriptors,
                      v2_motion = selection.v2_motion,
                      v2_upscale = selection.v2_upscale,
                      v2_backing = selection.v2_backing,
                      mod_push = selection.v2_mod_push,
                      mod_params = selection.v2_mod_params,
                      table_draw_id = selection.v2_table_draw_id,
                      ready_stage_states = selection.v2_ready_stage_states,
                      ready_has_images = selection.v2_ready_has_images,
                      ready_scene_mip_bias = selection.v2_ready_scene_mip_bias,
                      ready_root_masks = selection.v2_ready_root_masks,
                      ready_cpu_root_masks = selection.v2_ready_cpu_root_masks,
                      ready_const_only_root_masks = selection.v2_ready_const_only_root_masks,
                      ready_root_bytes = selection.v2_ready_root_bytes,
                      ready_nested_srts = selection.v2_ready_nested_srts,
                      ready_module_stage_states = selection.v2_ready_module_stage_states,
                      ready_force_degamma = selection.v2_ready_force_degamma,
                      ready_refusal = selection.ready_refusal,
                      ready_refusal_stage = selection.ready_refusal_stage,
                      ready_refusal_detail = selection.ready_refusal_detail,
                      elided_tcs_factors = selection.v2_elided_tcs_factors]() mutable {
        const auto start = std::chrono::steady_clock::now();
        GraphicsPipeline::SerializationSupport sdata{};
        sdata.v2_backing = v2_backing;
        auto pipeline = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, key, *pipeline_cache, infos, runtime_infos,
            fetch, modules, sdata, false, nullptr, nullptr, v2_descriptors, v2_motion, mod_push,
            mod_params, v2_upscale, table_draw_id, elided_tcs_factors, ready_stage_states,
            ready_has_images, ready_root_masks, ready_root_bytes, ready_force_degamma,
            ready_refusal, ready_refusal_stage, ready_refusal_detail, ready_scene_mip_bias,
            ready_cpu_root_masks, ready_const_only_root_masks, std::move(ready_nested_srts),
            gpl_manager.get(), ready_module_stage_states);
        BbCompileLog::Record(BbCompileLog::Kind::Background, std::hash<GraphicsPipelineKey>{}(key),
                             start);
        std::scoped_lock lk{job->mutex};
        job->pipeline = std::move(pipeline);
        job->sdata = std::move(sdata);
        job->done = true;
        job->cv.notify_all();
    });
    sel.fetch_shader.reset();
    return nullptr;
}

const GraphicsPipeline* PipelineCache::FinishPipeline(const GraphicsPipelineKey& key,
                                                      PendingPipeline& job) {
    if (!job.saved && (key.v2_stages & Shader::AbiV2::ReadyStageBit) == 0) {
        PipelineStore::SaveGraphics(key, std::hash<GraphicsPipelineKey>{}(key), job.sdata);
    }
    const GraphicsPipeline* made = nullptr;
    {
        std::unique_lock lk{graphics_mutex};
        auto& slot = graphics_pipelines[key];
        slot = std::move(job.pipeline);
        made = slot.get();
    }
    return made;
}

bool PipelineCache::AsyncSkippable(const PipelineSelection& selection, bool indirect) {
    // Only a pass drawn every frame may go without a draw for a frame or two (its render target
    // drawn to in each of the last frames, below). A one-time render compiles at once, as during
    // loading screens (a frame of fewer than 300 draws before this one). The pipeline must not
    // depend on the draw's vertex buffers (VK_EXT_vertex_input_dynamic_state). A size rule (the
    // scene's, the output's) missed most passes: many set a 16384 scissor.
    static const bool enabled = !bb_env_off("BB_ASYNC_PIPELINES");
    static const bool sync_depth_only = !bb_env_off("BB_SYNC_DEPTH_ONLY_PIPELINES");
    if (suppress_ready_ || !enabled || !instance.IsVertexInputDynamicState() || !selection.regs ||
        (selection.graphics_key.v2_stages & Shader::AbiV2::ReadyStageBit) != 0 ||
        (sync_depth_only && selection.graphics_key.mrt_mask == 0)) {
        return false;
    }
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 draws = BbStats::draws.load(std::memory_order_relaxed);
    if (frame != stats_frame) {
        last_frame_draws = draws - frame_start_draws;
        frame_start_draws = draws;
        stats_frame = frame;
        const u32 second = BbStats::coarse_second.load(std::memory_order_relaxed);
        if (async_started != 0 && second - stats_printed >= 5) {
            stats_printed = second;
            std::printf("GPU: %llu pipelines compiled in the background, %llu draws went without "
                        "theirs meanwhile, %llu waited for one\n",
                        (unsigned long long)async_started, (unsigned long long)async_skipped,
                        (unsigned long long)async_waited);
            async_started = async_skipped = async_waited = 0;
        }
    }
    if (last_frame_draws < 300) {
        return false;
    }
    // A full-screen pass (one triangle or quad: lighting, fog, post-processing) waits for its
    // pipeline: going without one for a frame left whole frames grey. So does an indirect draw
    // (its size unknown here). What may go without is geometry, which shows a frame later.
    constexpr u32 FullScreenIndices = 12;
    if (indirect || selection.regs->num_indices <= FullScreenIndices) {
        return false;
    }
    // A pass drawn every frame: its render target drawn to in each of the last 8 frames (the
    // scene, the output, shadow maps, half-size and depth-only passes alike). A one-time render
    // (a face baked for a character, a texture made once) goes to a target new or used now and
    // then: compiled at once.
    constexpr u32 PerFrameStreak = 8;
    const u64 target = DrawTarget(*selection.regs);
    const auto streak = target_streaks.find(target);
    return target != 0 && streak != target_streaks.end() && streak->second.frames >= PerFrameStreak;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    if (Shader::DrawSharpsEnabled()) {
        Shader::CurrentDrawSharps().Reset();
    }
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}",
                 std::hash<ComputePipelineKey>{}(compute_key));
        if (CompileTrace()) std::printf("Compile: compute pipeline %#llx\n", (unsigned long long)std::hash<ComputePipelineKey>{}(compute_key));
        CompileTimer timer{BbCompileLog::Kind::Compute, std::hash<ComputePipelineKey>{}(compute_key)};
        ComputePipeline::SerializationSupport sdata{};
        const auto* v2_descriptors = sel.v2_descriptors[u32(Shader::SwStage::Compute)];
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *sel.infos[0],
                                                       sel.modules[0], sdata, false, Deferral(),
                                                       v2_descriptors);
        // v2 modules live in memory only (like the draw ones): a stored pipeline would be rebuilt
        // from the driver cache with the backend's layout and no v2 module.
        if (v2_descriptors == nullptr) {
            PipelineStore::SaveCompute(compute_key, sdata);
        }
    }
    return it->second.get();
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              std::span<const u32> code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    if (CompileTrace()) {
        std::printf("Compile: shader %#llx stage %u permutation %zu%s\n",
                    (unsigned long long)info.pgm_hash, u32(info.hw_stage), perm_idx,
                    runtime_info.hw_stage == Shader::HwStage::Vertex &&
                            runtime_info.hw.vs.motion_vectors
                        ? " (motion)"
                        : "");
    }
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer{BbCompileLog::Kind::Shader, info.pgm_hash, u8(info.hw_stage), u16(perm_idx)};

    const bool capture = BbShaderCapture::Enabled();
    std::optional<Shader::Info> in_info;
    const auto in_runtime_info = runtime_info;
    const auto in_binding = binding;
    const bool keep_input = EmulatorSettings.IsPipelineCacheEnabled();
    if (capture || keep_input) {
        in_info.emplace(info);
        BbShaderCapture::BeginInput();
    }
    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    if (keep_input) {
        PipelineStore::SaveShaderInput(
            BbShaderCapture::TakeInput(*in_info, in_runtime_info, in_binding, code, perm_idx,
                                       info.flattened_ud_buf),
            info.pgm_hash, perm_idx);
    }
    if (capture) {
        BbShaderCapture::Write(*in_info, in_runtime_info, profile, in_binding, code, perm_idx, spv,
                               info, binding);
    }
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    const vk::ShaderModule module = CompileSPV(spv, instance.GetDevice());
    PipelineStore::SaveShaderBinary(std::move(spv), info.pgm_hash, perm_idx);
    SetObjectName(instance.GetDevice(), module,
                  GetShaderName(info.hw_stage, info.pgm_hash, perm_idx));
    return module;
}

} // namespace Vulkan
