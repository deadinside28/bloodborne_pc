// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport render: the game's shader programs and the pipelines built from them. A program is a
// guest shader (by the hash of its code) with its translated permutations; a pipeline is keyed by
// the permutations of its stages and the fixed-function state. The GPU thread selects (and, when
// missing, creates) them per draw; draw-preparation workers select ahead of it, read-only. New
// graphics pipelines of passes drawn every frame are compiled on worker threads
// (BB_ASYNC_PIPELINES). Everything created is written to the pipeline cache on disk and preloaded
// at the next start (pipeline_store.cpp).
#pragma once

#include <chrono>

#include <functional>

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>

#include "render/pipeline.h"
#include "render/pipeline_select_memo.h"
#include "render/shader_v2.h"
#include "shader/profile.h"
#include "shader/recompiler.h"
#include "shader/specialization.h"
#include "vulkan/descriptor_heap.h"

namespace BbCp {
class CommandProcessor;
}

namespace Gcn {
union Regs;
}

namespace Serialization {
struct Archive;
}

namespace GcnV2::Inject {
struct Program;
}

namespace Vulkan {

class Instance;
class GplManager;
class Scheduler;
namespace DriverPcache {
class Saver;
}

/// A guest shader program and its translated permutations (one per specialization).
struct Program {
    struct Module final {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr std::size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, (MaxPermutations)>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< permutation of the previous lookup, compared first
    /// BB_V2_READY_PLAIN_UPGRADE: count of Ready variants published for this program and stage.
    /// A remembered plain selection names the generation it saw and re-asks the admission when
    /// a newer variant exists (pipeline_plain_upgrade.h). Written only by the draw thread that
    /// publishes, read by the same thread's selection.
    std::atomic<u32> ready_publish_gen{0};
    /// `info` as translated, for draw-preparation workers (they must not read `info`, whose user
    /// data the GPU thread rewrites every draw). Guarded by PipelineCache::programs_mutex.
    std::unique_ptr<Shader::Info> info_template;

    Program() = default;
    Program(Shader::HwStage bine_stage, Shader::SwStage bine_lStage, Shader::ShaderParams bine_params)
        : info{bine_stage, bine_lStage, bine_params} {}

    void AddPermut(vk::ShaderModule bine_module, Shader::StageSpecialization&& bine_spec) {
        modules.emplace_back(bine_module, std::move(bine_spec));
    }

    /// At its index as cached: permutation hashes include the index.
    void InsertPermut(vk::ShaderModule bine_module, Shader::StageSpecialization&& bine_spec,
                      size_t bine_permIdx) {
        modules.resize(std::max(modules.size(), bine_permIdx + 1));
        modules[bine_permIdx] = {bine_module, std::move(bine_spec)};
    }
};

/// BB_SHADER_V2=on: one program's module from the v2 translator, kept in memory only, with the
/// descriptor layout the module was generated for (bindings are Plan slots; the runtime binder
/// rebuilds each sharp from the stage's flattened user data).
struct V2ProgramModule {
    vk::ShaderModule module;
    std::vector<ShaderV2::DescriptorBinding> descriptors;
    ShaderV2::FragmentInterface interp; ///< Generated::interp (fragment stage's VINTRP slots)
    GcnV2::Plan::MotionPlan motion;     ///< Generated::motion (vertex POS0 path)
    bool table = false; ///< BB_V2_TABLE: the module reads the set-2 per-draw row
    bool uses_flat_ud = false; ///< Generated::uses_flat_ud: the stage binds a flat record
    GcnV2::Plan::UpscaleHints upscale; ///< Generated::upscale
    bool table_draw_id = false; ///< BB_V2_TABLE_DRAW_ID: the row is base + gl_DrawID
    bool ready = false; ///< session-local Ready module
    u64 stage_state = 0; ///< exact stage_state under which the module was compiled
    u16 ready_root_mask = 0;
    u16 ready_cpu_root_mask = 0;
    u16 ready_const_only_root_mask = 0;
    std::array<u32, 16> ready_root_bytes{};
    std::vector<ShaderV2::ReadyNestedSrtSpan> ready_nested_srts;
    u16 ready_sharp_ud_mask = 0;
    bool ready_force_degamma = false;
    bool ready_scene_mip_bias = false;
    std::vector<ShaderV2::ReadyResourceSlot> ready_resources;
    u32 elided_tcs_factors = 0; ///< store-only Hull tess-factor V# descriptors elided
    u32 subgroup_size = 64; ///< effective subgroup size the module was generated for (32 or 64)
    bool auto_wave32 = false; ///< true when BB_V2_AUTO_WAVE32 chose Wave32 for this module
};

/// Indirect draws: the user data registers the vertex and instance offsets go to.
struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

/// The state of one pipeline selection. The GPU thread owns one (PipelineCache::sel);
/// draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const Gcn::Regs* regs{};
    std::array<Shader::RuntimeInfo, (MaxShaderStages)> runtime_infos{};
    std::array<const Shader::Info*, (MaxShaderStages)> infos{};
    std::array<vk::ShaderModule, (MaxShaderStages)> modules{};
    /// The v2 stages' draw-time descriptor sources (PipelineCache::v2_modules entries).
    std::array<const std::vector<ShaderV2::DescriptorBinding>*, MaxShaderStages> v2_descriptors{};
    /// The v2 stages' POS0 motion plans (PipelineCache::v2_modules entries).
    std::array<const GcnV2::Plan::MotionPlan*, MaxShaderStages> v2_motion{};
    /// The v2 stages' upscale hints (V2ProgramModule::upscale), kept on the Pipeline.
    std::array<GcnV2::Plan::UpscaleHints, MaxShaderStages> v2_upscale{};
    /// The old permutation hash (ShaderMeta) each v2 stage's selection came from: saved with
    /// the pipeline so a preload restores the Program::info and draw state (v2_backing).
    std::array<u64, MaxShaderStages> v2_backing{};
    /// BB_SHADER_V2 mod injection of the vertex module: the pipeline layout gets the second
    /// push range and each draw pushes the mod's vec4 x4 (AbiV2::ModPushData).
    bool v2_mod_push = false;
    /// BB_V2_TABLE_DRAW_ID: both table modules add gl_DrawID to the pushed row.
    bool v2_table_draw_id = false;
    std::array<u64, MaxShaderStages> v2_ready_stage_states{};
    std::array<u64, MaxShaderStages> v2_ready_module_stage_states{};
    std::array<u64, MaxShaderStages> v2_ready_gate_states{};
    std::array<u16, MaxShaderStages> v2_ready_root_masks{};
    std::array<u16, MaxShaderStages> v2_ready_cpu_root_masks{};
    std::array<u16, MaxShaderStages> v2_ready_const_only_root_masks{};
    std::array<std::array<u32, 16>, MaxShaderStages> v2_ready_root_bytes{};
    std::array<std::vector<ShaderV2::ReadyNestedSrtSpan>, MaxShaderStages> v2_ready_nested_srts{};
    /// BB_V2_READY_TSHARP_INDEX: the stage's software-degamma flag, as baked into the module's
    /// image spec keys; the record path reproduces that key from the draw's T#.
    std::array<bool, MaxShaderStages> v2_ready_force_degamma{};
    bool v2_ready_has_images = false;
    bool v2_ready_scene_mip_bias = false;
    u32 v2_elided_tcs_factors = 0;
    std::array<float, 16> v2_mod_params{};
    /// BB_V2_READY_CENSUS: why the pair gate did not produce a Ready pipeline (set by
    /// TryV2Stages; copied to the GraphicsPipeline at construction).
    ShaderV2::ReadyRefusal ready_refusal = ShaderV2::ReadyRefusal::Unknown;
    u8 ready_refusal_stage = 0xFF;
    /// The ready_resource sub-class behind `ready_refusal` (ReadyResourceDetail; 0 = none).
    u8 ready_refusal_detail = 0;
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool motion = false;
    /// The draw's arguments are in memory. gl_DrawID counts the commands of one indirect draw,
    /// so a table module that adds it would read another row per command; such a draw keeps the
    /// pushed row (all its commands share one draw state anyway).
    bool indirect = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
};

/// A draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
    };
    // Node-based: stages keep pointers to these Infos while later stages are inserted.
    std::unordered_map<const Program*, Shader::Info> infos;
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;
class PipelineCompiler;

class PipelineCache {
public:
    /// Draws skipped because the fetch shader their program calls did not decode (guest memory
    /// still being filled, or reused): counted for the closing log line.
    static std::atomic<u64> fetch_shader_skips;

    [[nodiscard]] const Instance& GetInstance() const noexcept {
        return instance;
    }
    explicit PipelineCache(const Instance& bine_instance, Scheduler& bine_scheduler,
                           BbCp::CommandProcessor* bine_liverpool, u32 bine_sparsePageShift);
    ~PipelineCache();

    /// Preloads the pipeline cache on disk: after the object motion buffers exist (their
    /// addresses decide whether cached motion shaders are valid). `precompile_later`: the startup
    /// precompile and the recipe import wait for RunDeferredPrecompile (the presenter runs them
    /// once it can show the startup screen).
    void Preload(bool precompile_later = false) {
        WarmUp();
        precompile_pending = precompile_later;
        if (!precompile_later) {
            RunStartupGplPrecompile();
            StartShaderImport();
        }
    }
    /// What Preload(true) left; nothing otherwise.
    void RunDeferredPrecompile() {
        if (std::exchange(precompile_pending, false)) {
            RunStartupGplPrecompile();
            StartShaderImport();
        }
    }

    [[nodiscard]] GplManager* Gpl() noexcept {
        return gpl_manager.get();
    }
    [[nodiscard]] const GplManager* Gpl() const noexcept {
        return gpl_manager.get();
    }
    void DrainGplRetired(u64 current_frame);

    /// bb-probe --shader-stats: opens the cache directory and creates its pipelines (WarmUp), no
    /// recipe import. The caller sets BB_PRELOAD_BACKGROUND=0 so WarmUp creates the graphics
    /// pipelines on its own pool and returns after they are all made.
    void PreloadForStats() {
        WarmUp();
    }

    /// Closes the pipeline cache on disk (writes what is pending).
    void Sync();

    /// Makes what the GPU wrote over a range readable by the CPU (the rasterizer's ReadMemory):
    /// for programs the game copies into place with the GPU.
    void SetProgramMemorySync(std::function<void(VAddr, u64)> bine_sync) {
        program_memory_sync = std::move(bine_sync);
    }
    /// GPU command thread: before reading program code, the GPU's writes there (a copy into place
    /// queued before the draw) are waited for.
    void SetProgramWriteSync(std::function<void(VAddr, u64)> bine_sync) {
        program_write_sync = std::move(bine_sync);
    }

    /// `indirect`: the draw's arguments are in memory (never skipped while compiling).
    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams bine_params = {},
                                                const PreparedDraw* bine_prepared = nullptr,
                                                bool bine_indirect = false);

    /// BB_GAME_VK_DIRECT: the pulled twin of a non-pulled Ready pipeline for the recorder's
    /// catalog (BB_GAME_VK_DIRECT), built by a full selection in V2VertexPull::CatalogScope and
    /// kept for the pipeline's lifetime. `plain` itself when it is not Ready, already pulled or
    /// has no fetch shader; `plain` when the fetch can never be pulled; null while the pulled
    /// form is not built yet (a transient admission refusal): the caller then publishes nothing,
    /// because an ineligible directory entry would hide the twin built by a later retry. The
    /// drawing selection is untouched.
    const GraphicsPipeline* CatalogTwin(const GraphicsPipeline* bine_plain);

    /// BB_V2_READY_DRAW_POOL=shadow: a read-only lookup of a pipeline by key, for a producer that
    /// must not compile and must not wait for a compile. Takes the graphics map's shared lock
    /// without blocking; null when the key is not in the map (or `busy` when a writer holds the
    /// lock: the caller counts a fallback for that draw).
    [[nodiscard]] const GraphicsPipeline* FindGraphicsPipeline(const GraphicsPipelineKey& bine_key,
                                                               bool* bine_busy = nullptr) const;

    /// Worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& bine_sel);

    /// GPU-thread side: the pipeline for a prepared draw after checking that registers and
    /// flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& bine_prepared);

    /// The prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }

    const ComputePipeline* GetComputePipeline();

    /// Registers a packet carried to the recording thread (before it clears them): what the
    /// remembered selection compares (pipeline_select_memo.h).
    void NoteRegsSent(const Gcn::RegDirty& bine_dirty) {
        if (select_regs) {
            select_regs->Accumulate(bine_dirty);
        }
    }
    /// The recording thread's registers were resynchronized: every register counts as changed.
    void ForgetSelection() {
        if (select_regs) {
            select_regs->Invalidate();
        }
    }

    /// A stage's translation: its Info, module, fetch shader and permutation hash.
    using FetchData = std::optional<Shader::Gcn::FetchShaderData>;
    using Result = std::tuple<const Shader::Info*, vk::ShaderModule, FetchData, u64>;
    Result GetProgram(PipelineSelection& bine_sel, Shader::HwStage bine_stage, Shader::SwStage bine_lStage,
                      const Shader::ShaderParams& bine_params, Shader::Backend::Bindings& bine_binding);

    static std::string GetShaderName(Shader::HwStage bine_stage, u64 bine_hash,
                                     std::optional<size_t> bine_perm = {});

    auto& GetProfile() const {
        return profile;
    }

private:
    bool RefreshGraphicsKey(PipelineSelection& bine_sel);
    bool RefreshGraphicsStages(PipelineSelection& bine_sel);
    /// A stage's program info for this draw (its base, user data, flattened user data); false
    /// when its fetch shader does not decode (the draw is skipped).
    bool RefreshProgramInfo(Program& bine_program, const Shader::ShaderParams& bine_params, bool bine_worker);
    /// Whether a G-buffer draw with these registers may write motion vectors, and whether its
    /// vertex stage `vs` (user data current) has a bone palette (RefreshGraphicsKey).
    bool MotionPossible(const Gcn::Regs& bine_regs) const;
    /// The key's color targets from the registers (what the fragment stage's runtime info takes);
    /// returns how many are bound.
    static u32 FillColorTargets(const Gcn::Regs& bine_regs, GraphicsPipelineKey& bine_key,
                                bool bine_keepTmaskZero = false);
    bool MotionWanted(const Shader::Info* bine_vs) const;

    // Direct draws' selections by the key of their registers, reused while their programs and
    // specializations still hold (pipeline_select_fast.cpp). Two tables: the programs of a key
    // (one select_key names a program pair), and the pipeline of each permutation pair that pair
    // selected (a key can select a dozen mesh variants through the fetch shader permutation and
    // motion). The second table is why a v2 stage's shared pipeline no longer makes every draw
    // overwrite the same slot: the entries differ by their permutations.
    /// BB_PIPELINE_DRAW_MEMO: 0 off, 1 on, 2 checking (GetGraphicsPipeline runs the full
    /// selection too and compares the two results).
    [[nodiscard]] static int DrawMemoMode();
    /// A draw's stage state: the fingerprints of the dwords StageSpecialization::Matches reads
    /// from the stage's descriptors and fetch shader (pipeline_select_fast.cpp), plus the v2
    /// modules' constant-table formats, the motion state and the permutation pair. A draw whose
    /// state matches one already selected takes its pipeline without running the matches.
    struct RememberedVariant {
        u64 vs_spec = 0;
        u64 ps_spec = 0;
        u64 fetch = 0;
        const GraphicsPipeline* pipeline = nullptr; ///< null: an empty slot
        u32 vs_perm = ~0u;
        u32 ps_perm = ~0u;
        u8 motion = 0;
        u64 table_formats = 0;
        u64 ready_fetch = 0;
        /// V2Ready::StageState of both stages as the draw keyed them: the published Ready state
        /// the upgrade probe asks this draw's admission slot for (0: the stage has no v2 state).
        u64 vs_gate_state = 0;
        u64 ps_gate_state = 0;
        /// BB_V2_READY_PLAIN_UPGRADE: ReadyPublishGeneration of the pair when this variant was
        /// remembered (a plain variant re-asks the admission when it changed).
        u64 pub_gen = 0;
        /// BB_V2_READY_PLAIN_UPGRADE: the admission slot (BbGnmReady::AdmittedSlotSeq) the last
        /// per-draw upgrade probe ran on. The same slot is not asked again (memo).
        u64 admit_asked_seq = 0;
        ShaderV2::ReadyRefusal ready_refusal = ShaderV2::ReadyRefusal::Unknown;
        bool ready_checked = false;
        bool gnm_ready_checked = false;
        /// A remembered Ready variant that does not pull its vertex attributes: the full
        /// selection was re-run once to let it build the pulled variant (BB_GAME_VK_DIRECT).
        /// The variant's identity includes the vertex-module form, so the hardware-fetch draw
        /// and its catalog twin hold separate slots and the flag never names the other form.
        bool pull_upgrade_tried = false;
    };
    static constexpr size_t RememberedDrawVariants = 4;
    struct RememberedHeader {
        RegsState::Key key{};
        Program* ps = nullptr;
        u64 ps_hash = 0;
        Program* vs = nullptr;
        u64 vs_hash = 0;
        bool valid = false;
        std::array<RememberedVariant, RememberedDrawVariants> variants{};
        u8 variant_clock = 0;
    };
    struct RememberedEntry {
        RegsState::Key key{};
        Program* vs = nullptr;
        Program* ps = nullptr;
        u32 vs_perm = ~0u;
        u32 ps_perm = ~0u;
        u8 motion = 0;
        /// ShaderV2::TableFormatsState of both stages when the pipeline was selected: a v2
        /// module lowers those formats, so another format is another pipeline.
        u64 table_formats = 0;
        /// ShaderV2::ModuleStageState of both stages when the pipeline was selected (0 for a
        /// stage without a v2 module). A v1 permutation does not name a T#'s exact sampled
        /// class or a fetch attribute's number format and conversion, but the v2 module does:
        /// another state is another pipeline.
        u64 vs_v2_state = 0;
        u64 ps_v2_state = 0;
        /// BB_V2_READY_TYPED_PULL, Ready pulled pipeline only: the draw's V# dfmt/nfmt are
        /// folded into the module, so a draw with another fetched sharp set is another pipeline
        /// even though vs_v2_state names only the number format and conversion. 0 otherwise.
        u64 ready_fetch = 0;
        /// The same states after V2Ready::StageState (page shift and the ready flags applied):
        /// what the upgrade probe hands to the admission lookup, kept here so a plain hit does
        /// not rehash per draw (0 when the stage has none).
        u64 vs_gate_state = 0;
        u64 ps_gate_state = 0;
        const GraphicsPipeline* pipeline = nullptr; ///< null: an empty slot
        /// The pair's Ready publication generation when the pipeline was selected (see
        /// RememberedVariant::pub_gen).
        u64 pub_gen = 0;
        /// The admission slot the last per-draw upgrade probe ran on (RememberedVariant).
        u64 admit_asked_seq = 0;
        ShaderV2::ReadyRefusal ready_refusal = ShaderV2::ReadyRefusal::Unknown;
        bool ready_checked = false;
        bool gnm_ready_checked = false;
    };
    u64 ReadyFetchSpec(const Shader::Info& info, const Shader::Gcn::FetchShaderData* fetch,
                       Shader::DrawSharps* capture) const;
    const GraphicsPipeline* TryReadySelection(RememberedHeader& header, Shader::DrawSharps* capture);
    const GraphicsPipeline* GetGraphicsPipelineImpl(const DrawIndirectParams bine_params,
                                                    const PreparedDraw* bine_prepared,
                                                    bool bine_indirect,
                                                    bool bine_skipMemo = false);
    void EnsureNonReadyFallback(const GraphicsPipeline* pipeline, const DrawIndirectParams& params,
                                bool indirect);
    /// A Ready pipeline returned from a cached/pending selection must still pass the draw-time
    /// gate of the draw it is about to draw: a pipeline shared by many draws names their stages,
    /// not which images/samplers the command processor admitted for this one. False admission
    /// makes the GPU look up T#/S# that the current table epoch does not contain (verify miss).
    const GraphicsPipeline* GateReadySelection(const GraphicsPipeline* pipeline,
                                               const DrawIndirectParams& params, bool indirect);
    /// BB_V2_READY_DRAW_POOL / BB_GNM_READY_CAPTURE_KEY: stage B's final answer for this draw,
    /// published into the draw's admission slot (BbGnmReady::PublishPairReady) for the pool's
    /// join — the step 3 oracle, replaced there by the admission computed from the record. The
    /// call is gated by one cached bool at the call site; it changes no selection.
    void PublishPairReady(bool ready);
    bool suppress_ready_ = false;
    static constexpr size_t RememberedHeaderWays = 2;
    static constexpr size_t RememberedHeaderSets = 2048;
    static constexpr size_t RememberedHeaderSlots = RememberedHeaderSets * RememberedHeaderWays;
    static constexpr size_t RememberedEntryWays = 4;
    static constexpr size_t RememberedEntrySets = 2048;
    static constexpr size_t RememberedEntrySlots = RememberedEntrySets * RememberedEntryWays;
    /// The entry set of one (selection, permutation pair, motion) tuple.
    [[nodiscard]] static size_t PermEntrySet(const RegsState::Key& bine_key, u32 bine_vsPerm,
                                             u32 bine_psPerm, bool bine_motion);
    const GraphicsPipeline* TryRememberedSelection();
    void RememberSelection(const GraphicsPipeline* bine_pipeline);
    void ForgetRemembered();
    /// The fingerprint of the descriptor dwords StageSpecialization::Matches compares (the V#s'
    /// base addresses only where BufferCache::LayerPagedActive's paged test reads them). `capture`:
    /// also resolve the draw's V#s into the snapshot the ring copies and vertex streams read, as
    /// Matches would.
    u64 StageDrawSpec(const Shader::Info& bine_info, Shader::DrawSharps* bine_capture) const;
    /// ShaderV2::ModuleStageState of one stage as the draw's current selection keys it: the
    /// v2 module fields a v1 permutation does not name. 0 when v2 is off or the stage has no
    /// v2 module state.
    u64 V2StageState(const Shader::Info& bine_info, Shader::SwStage bine_stage,
                     std::span<const u32> bine_code) const;
    /// The parsed fetch shader's compared fields (null: the stage has none).
    static u64 FetchDrawSpec(const Shader::Gcn::FetchShaderData* bine_fetch);
    void RememberDrawVariant(RememberedHeader& bine_header, u64 bine_vsSpec, u64 bine_psSpec,
                             u64 bine_fetch, const GraphicsPipeline* bine_pipeline, u32 bine_vsPerm,
                             u32 bine_psPerm, bool bine_motion, u64 bine_tableFormats,
                             bool bine_readyChecked = false, bool bine_gnmReadyChecked = false,
                             u64 bine_vsGateState = 0, u64 bine_psGateState = 0,
                             ShaderV2::ReadyRefusal bine_readyRefusal =
                                 ShaderV2::ReadyRefusal::Unknown);
    /// BB_V2_READY_PLAIN_UPGRADE: a Ready variant of this stage was published (the program's
    /// generation moves, so a remembered plain selection for it re-asks the admission once).
    void NoteReadyStagePublished(u64 bine_pgmHash, u32 bine_swStage);
    u64 draw_memo_hits = 0, draw_memo_misses = 0;
    std::unique_ptr<RememberedHeader[]> remembered_headers;
    std::unique_ptr<RememberedEntry[]> remembered_entries;
    /// Round-robin insertion within a set.
    std::array<u8, RememberedHeaderSets> remembered_header_clock{};
    std::array<u8, RememberedEntrySets> remembered_entry_clock{};
    std::unique_ptr<RegsState> select_regs;
    RegsState::Key select_key{}; ///< the key of the draw being selected
    u64 remembered_hits = 0, remembered_misses = 0, remembered_mismatches = 0;
    /// BB_V2_READY_PLAIN_UPGRADE: full selections forced by a newer Ready publication or by the
    /// current draw's admission opening.
    u64 plain_upgrade_misses = 0;
    /// BB_V2_READY_PLAIN_UPGRADE: per-draw admission probes run and how many of them opened.
    u64 plain_upgrade_probes = 0, plain_upgrade_opens = 0;
    u64 inject_generation = 0; ///< GcnV2::Inject::Generation() the remembered slots were built under
    std::array<u64, 10> remembered_why{}; ///< statistics: misses and refusals by reason
    bool RefreshComputeKey();
    Result LookUpProgram(PipelineSelection& bine_sel, const Shader::RuntimeInfo& bine_runtimeInfo,
                         const Shader::ShaderParams& bine_params, Shader::Backend::Bindings& bine_binding,
                         Shader::HwStage bine_hwStage);

    void DumpShader(std::span<const u32> bine_code, u64 bine_hash, Shader::HwStage bine_stage, size_t bine_permIdx,
                    std::string_view bine_ext);
    /// BB_SHADER_V2=on: translates a program for the v2 runtime adapter once and keeps the
    /// module (keyed by program, stage and the stage's draw state). Refusals are counted by
    /// ShaderV2. A vertex module needs the fetch shader state; without it the module cannot be
    /// equivalent and is not built.
    void CompileV2Module(const Shader::Info& bine_info, std::span<const u32> bine_code, u64 bine_stageState,
                         const GcnV2::Spirv::VertexStageInfo* bine_vertex,
                         const GcnV2::Spirv::FragmentStageInfo* bine_fragment,
                         const GcnV2::Spirv::FloatModes& bine_floatModes,
                         const GcnV2::Inject::Program* bine_injection = nullptr, bool bine_table = false,
                         bool bine_tableDrawId = false,
                         const GcnV2::Spirv::TessellationInfo* bine_tess = nullptr,
                         const GcnV2::Spirv::GeometryInfo* bine_geometry = nullptr,
                         bool bine_multistage = false, bool ready = false, bool bine_pulled = false);
    /// The v2 module by PipelineStore::ShaderV2ModuleKey (a pipeline key's stage hash); null
    /// when the translator refused it.
    [[nodiscard]] const V2ProgramModule* FindV2ModuleByKey(u64 bine_key) const;
    const V2ProgramModule* ReadyModule(const Shader::Info& info, std::span<const u32> code,
        u64 state, const GcnV2::Spirv::VertexStageInfo* vertex,
        const GcnV2::Spirv::FragmentStageInfo* fragment,
        const GcnV2::Spirv::FloatModes& modes, bool worker, u64& key,
        ShaderV2::ReadyRefusal* refusal = nullptr, bool pulled = false,
        const GcnV2::Spirv::TessellationInfo* tess = nullptr,
        const GcnV2::Spirv::GeometryInfo* geometry = nullptr,
        bool multistage = false);
    /// ReadyModule of a vertex program, as its pulled form first (BB_V2_READY_VERTEX_PULL,
    /// pipeline_compile_ready.cpp); `pulled` says which one was found.
    const V2ProgramModule* ReadyVertexModule(const Shader::Info& info, std::span<const u32> code,
        u64 state, const GcnV2::Spirv::VertexStageInfo& vertex,
        const GcnV2::Spirv::FloatModes& modes, bool worker, u64& key, bool& pulled,
        ShaderV2::ReadyRefusal* refusal = nullptr);
    /// The pair half of the v2 gate: both modules exist and are compatible with this draw, so
    /// the selection swaps them in and marks the pipeline key. Counts refusals by reason.
    void TryV2Stages(PipelineSelection& bine_sel);
    void TryV2DepthOnly(PipelineSelection& bine_sel, const GcnV2::Spirv::VertexStageInfo& vs_state,
                        u64 vs_state_hash, bool vs_state_ok,
                        const GcnV2::Spirv::FloatModes& vs_float_modes,
                        const GcnV2::Inject::Program* injection, std::span<const u32> vs_code,
                        const std::array<u64, 6>& old_hashes,
                        bool row_crosses_generated_tessellation);
    void BindV2PairResult(PipelineSelection& bine_sel, const V2ProgramModule* vs_module,
                          const V2ProgramModule* fs_module, u64 vs_key, u64 fs_key,
                          u64 vs_state_hash, u64 fs_state_hash,
                          const GcnV2::Inject::Program* injection,
                          const std::array<u64, 6>& old_hashes, bool ready_pair,
                          bool table_pair, bool table_draw_id, bool vs_pulled);
    bool ResolveV2PairModules(PipelineSelection& bine_sel, const Shader::Info& vs,
                              const Shader::Info& fs, std::span<const u32> vs_code,
                              std::span<const u32> fs_code,
                              const GcnV2::Spirv::VertexStageInfo& vs_state,
                              const GcnV2::Spirv::FragmentStageInfo& fs_state, u64 vs_state_hash,
                              u64 fs_state_hash, bool vs_state_ok, bool fs_state_ok,
                              const std::string& vs_reason,
                              const GcnV2::Spirv::FloatModes& vs_float_modes,
                              const GcnV2::Spirv::FloatModes& fs_float_modes,
                              const GcnV2::Inject::Program* injection, bool table,
                              bool table_draw_id, const V2ProgramModule*& vs_module,
                              const V2ProgramModule*& fs_module, u64& vs_key, u64& fs_key,
                              bool& table_pair);
    bool TryV2PairReady(PipelineSelection& bine_sel, const Shader::Info& vs,
                        const Shader::Info& fs, std::span<const u32> vs_code,
                        std::span<const u32> fs_code,
                        const GcnV2::Spirv::VertexStageInfo& vs_state,
                        const GcnV2::Spirv::FragmentStageInfo& fs_state, u64 vs_state_hash,
                        u64 fs_state_hash, bool vs_state_ok, bool fs_state_ok,
                        const GcnV2::Spirv::FloatModes& vs_float_modes,
                        const GcnV2::Spirv::FloatModes& fs_float_modes,
                        const GcnV2::Inject::Program* injection,
                        bool row_crosses_generated_tessellation,
                        const V2ProgramModule*& vs_module, const V2ProgramModule*& fs_module,
                        u64& vs_key, u64& fs_key, bool& table_pair, bool& vs_pulled);
    /// BB_V2_MULTISTAGE: the whole LsHs (local+hull+domain) or EsGs (export+geometry) pipeline
    /// through the v2 translator, all stages or none. Called from TryV2Stages for those two
    /// stage configurations; `selection` is left untouched when any stage is refused.
    void TryV2MultiStage(PipelineSelection& bine_sel);
    bool TryV2MultiStageReady(PipelineSelection& bine_sel,
                              const std::array<u64, 6>& old_hashes, bool tess_mode,
                              u64 pipeline_state, const GcnV2::Spirv::TessellationInfo* tess_ptr,
                              const GcnV2::Spirv::GeometryInfo* geometry_ptr,
                              const GcnV2::Spirv::VertexStageInfo& vs_state, u64 vs_state_hash,
                              const GcnV2::Spirv::VertexStageInfo& hs_carrier, u64 hs_state_hash,
                              const GcnV2::Spirv::VertexStageInfo& ds_state, u64 ds_state_hash,
                              const GcnV2::Spirv::VertexStageInfo& gs_carrier, u64 gs_state_hash,
                              const GcnV2::Spirv::FragmentStageInfo& fs_state, u64 fs_state_hash);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& bine_sel, Shader::HwStage bine_stage,
                                                Shader::SwStage bine_lStage);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   std::span<const u32> code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);

    // The pipeline cache on disk (pipeline_store.cpp).
    void WarmUp();
    /// BB_SHADER_V2=on: the v2 modules the pipeline keys name, loaded before the keys; returns
    /// the number of damaged entries (WarmUp rebuilds the cache for them).
    u32 LoadShaderV2Modules();
    void SaveProfile();
    void DropPreloaded();
    bool LoadComputePipeline(Serialization::Archive& bine_ar);
    /// A preloaded graphics pipeline still to create (WarmUp creates them on several threads).
    using PreloadJob = std::pair<GraphicsPipelineKey, std::function<std::unique_ptr<GraphicsPipeline>()>>;
    bool LoadGraphicsPipeline(Serialization::Archive& bine_ar, std::vector<PreloadJob>& bine_jobs);
    /// `binary`: load the legacy SPIR-V module a meta was written with. False for a v2 stage's
    /// backing meta (its module comes from the v2 cache; the .spv is not part of a 14C cache).
    bool LoadPipelineStage(Serialization::Archive& bine_ar, size_t bine_stage,
                           const Shader::StageSpecialization** bine_spec = nullptr,
                           bool bine_binary = true);

    const Instance& instance;
    Scheduler& scheduler;
    BbCp::CommandProcessor* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    /// The driver cache's file (driver_pcache.h): destroyed before the cache it snapshots.
    std::unique_ptr<DriverPcache::Saver> driver_pcache;
    std::unique_ptr<GplManager> gpl_manager;
    u64 gpl_scan_fingerprint = 0;
    std::atomic<bool> gpl_precompile_stop{false};
    std::jthread gpl_precompile_thread;
    bool precompile_pending = false; ///< Preload(true) until RunDeferredPrecompile
    std::mutex gpl_flusher_mutex;
    std::condition_variable_any gpl_flusher_wake;
    std::jthread gpl_flusher_thread;
    void RunStartupGplPrecompile();
    void StartGplStateFlusher();
    void StopGplBackgroundTasks();
    Shader::Profile profile{};
    Shader::Pools pools;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    std::function<void(VAddr, u64)> program_memory_sync;
    std::function<void(VAddr, u64)> program_write_sync;
    /// Program addresses synchronized without making them whole, and when (GPU command thread).
    std::unordered_map<VAddr, std::chrono::steady_clock::time_point> program_sync_tried;
    bool ProgramDecodes(const Shader::ShaderParams& bine_params, Shader::HwStage bine_stage);
    bool LooksLikeProgram(const u32* bine_code, Shader::HwStage bine_stage, bool bine_maySync);
    bool SyncProgramMemory(VAddr bine_address, u64 bine_size);
    /// Exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    const PreparedDraw* used_prepared = nullptr;
    tsl::robin_map<ComputePipelineKey,
                   std::unique_ptr<ComputePipeline, std::default_delete<ComputePipeline>>>
        compute_pipelines;
    /// Writers (compile, preload, clear) take it exclusively; BB_V2_READY_DRAW_POOL's producer
    /// reads under a shared, non-blocking lock so a compile never stalls the fold thread.
    mutable std::shared_mutex graphics_mutex;
    tsl::robin_map<GraphicsPipelineKey,
                   std::unique_ptr<GraphicsPipeline, std::default_delete<GraphicsPipeline>>>
        graphics_pipelines;
    /// PipelineCache::CatalogTwin's answer per drawn pipeline; cleared with graphics_pipelines.
    std::mutex catalog_twins_mutex;
    std::unordered_map<const GraphicsPipeline*, const GraphicsPipeline*> catalog_twins;
    /// Transient CatalogTwin refusals per drawn pipeline (see CatalogTwin); same lock.
    std::unordered_map<const GraphicsPipeline*, u8> catalog_twin_attempts;
    /// BB_SHADER_V2=on: modules of programs that fit the slice, by ShaderV2ModuleKey(stage
    /// hash). The GPU thread inserts; draw-preparation workers read (the entries never move and
    /// are never erased, so a returned pointer stays valid).
    std::unordered_map<u64, V2ProgramModule> v2_modules;
    mutable std::shared_mutex v2_mutex;
    std::unordered_set<u64> v2_checked;
    PipelineSelection sel{}; ///< GPU thread selection state
    ComputePipelineKey compute_key{};

    /// BB_ASYNC_PIPELINES: a new graphics pipeline of a pass drawn every frame is compiled on
    /// worker threads (PipelineCompiler) while its draws go without it for a frame or two,
    /// instead of the game standing still for the driver (18 ms a pipeline on a GTX 1060, 1-4 s
    /// hitches on a first session). Other passes (one-time renders) compile at once.
    struct PendingPipeline;
    /// Per render target (its address): the frames in a row draws went to it.
    struct TargetStreak {
        u32 last_frame = ~0u;
        u32 frames = 0;
    };
    void NoteDrawTarget(const Gcn::Regs& bine_regs);
    bool AsyncSkippable(const PipelineSelection& bine_sel, bool bine_indirect);
    const GraphicsPipeline* CompileInBackground(const PipelineSelection& bine_sel);
    const GraphicsPipeline* FinishPipeline(const GraphicsPipelineKey& bine_key, PendingPipeline& bine_job);
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<PendingPipeline>> pending_graphics;
    std::unordered_map<u64, TargetStreak> target_streaks;
    u64 last_target = 0;
    u32 last_target_frame = ~0u;
    u32 stats_frame = ~0u;
    u64 frame_start_draws = 0, last_frame_draws = 0;
    u32 stats_printed = 0;
    u64 async_started = 0, async_skipped = 0, async_waited = 0; ///< statistics
    PipelineCompiler& Compiler();
    /// The preloaded graphics pipelines, created in the background while the game starts (a cold
    /// driver cache: about a minute on a 4-thread laptop with NVIDIA); a draw that needs one first
    /// creates it itself (pending_graphics). BB_PRELOAD_BACKGROUND=0: before the game starts.
    void QueuePreloaded(std::vector<PreloadJob>& bine_jobs);
    std::atomic<u32> preload_done{0};
    u32 preload_total = 0;
    std::chrono::steady_clock::time_point preload_start{};

    /// Shader recipes (shader_rebuild.h, pipeline_store.cpp): the programs of the recorded game
    /// translated for this GPU by a background process (bb-probe --import-shaders) at start,
    /// then merged into this cache a few programs a frame, their pipelines created on the
    /// compiler's threads.
    struct ShaderImport;
    void StartShaderImport();
#ifdef _WIN32
    static bool LaunchShaderImport(ShaderImport& state);
#endif
    /// GPU thread: merges what the import process wrote once it has finished.
    void PollShaderImport() {
        if (import_ready.load(std::memory_order_relaxed)) [[unlikely]] {
            MergeShaderImport(false);
        }
    }
    void MergeShaderImport(bool bine_atStart);
    // Its steps (pipeline_import.cpp): one program's files, the permutations of one the game
    // translated meanwhile, one pipeline key and the pipeline it names.
    void MergeImportedProgram(ShaderImport& bine_state, size_t bine_index);
    void AdoptImportedProgram(ShaderImport& bine_state, u64 bine_hash, std::span<const size_t> bine_perms);
    void MergeImportedKey(ShaderImport& bine_state, std::vector<u8>&& bine_bytes);
    void MergeImportedRecipeMeta(ShaderImport& state, const std::filesystem::path& path);
    void MergeImportedV2(ShaderImport& bine_state, size_t bine_index);
    void QueueImportedCompute(ShaderImport& bine_state, Serialization::Archive& bine_ar);
    void QueueImportedGraphics(ShaderImport& bine_state, Serialization::Archive& bine_ar);
    /// An imported permutation of a program the game translated meanwhile (programs_mutex held):
    /// its index there, the one with its specialization or a new one appended (saved under it).
    std::optional<size_t> AdoptImportedPermutation(std::vector<u8>&& bine_meta, std::vector<u32>&& bine_spv,
                                                   std::vector<u8>&& bine_input, bool metadata_only = false);
    std::atomic<bool> import_ready{false};
    std::unique_ptr<ShaderImport> import; ///< destroyed after the compiler (its jobs done)

    std::unique_ptr<PipelineCompiler> preload_compiler; ///< QueuePreloaded's threads
    /// BB_DEFERRED_PIPELINES (default on): new pipelines the game needs at once compile here while
    /// the GPU command thread goes on (Pipeline::Deferral); null when off.
    const Pipeline::Deferral* Deferral();
    std::unique_ptr<PipelineCompiler> deferred_compiler;
    Pipeline::Deferral deferral;
    std::unique_ptr<PipelineCompiler> compiler; ///< last: its threads are joined first
};

} // namespace Vulkan
