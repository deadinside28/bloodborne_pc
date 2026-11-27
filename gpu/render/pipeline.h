// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Vulkan pipelines for translated shaders. A pipeline holds its stages' Info
// (resources in binding order), a descriptor set layout (push descriptors when they fit) and a
// pipeline layout with the PushData block. Graphics pipelines are keyed by the stages and the
// fixed-function state that cannot be dynamic; compute pipelines by their shader permutation.
#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <array>
#include <condition_variable>
#include <functional>
#include <span>
#include <string>
#include <vector>
#include <mutex>

#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "gcn/regs_raster.h"
#include "gcn/regs_targets.h"
#include "render/shader_v2.h"
#include "render/v2_material_memo.h"
#include "render/v2_set_skip.h"
#include "shader/abi_v2/bindless.h"
#include "shader/abi_v2/mod_params.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "vulkan/vk_common.h"

namespace Shader {
struct Info;
struct PushData;
} // namespace Shader

namespace Serialization {
struct Archive;
}

namespace Vulkan {

class Instance;
class Scheduler;
class DescriptorHeap;
class GplManager;

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eTessellationEvaluation |
    vk::ShaderStageFlagBits::eTessellationControl | vk::ShaderStageFlagBits::eVertex;

static constexpr u32 MaxShaderStages = static_cast<u32>(Shader::SwStage::NumLogicalStages);
static constexpr u32 MaxVertexBufferCount = 32;

template <typename T>
using VertexInputs = boost::container::static_vector<T, MaxVertexBufferCount>;

class Pipeline {
public:
    Pipeline(Instance const& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
             Shader::Profile const& profile, bool compute);
    virtual ~Pipeline();

    /// Waits for a deferred compile (the recording threads ask when they record the draw).
    vk::Pipeline Handle() const noexcept {
        if (!compiled.load(std::memory_order_acquire)) [[unlikely]] {
            WaitCompiled();
        }
        if (const VkPipeline active = active_handle.load(std::memory_order_acquire)) {
            return vk::Pipeline{active};
        }
        return *pipeline;
    }

    /// bbport: a pipeline the driver compiles on a worker thread (BB_DEFERRED_PIPELINES). Its
    /// layout and stages are there at once and the game goes on decoding and binding; only the
    /// recording of its draw waits for the driver. A burst of new pipelines (a new area: 100-800
    /// of them, 7-8 ms each) then compiles on several threads instead of one after the other on
    /// the GPU command thread.
    struct Deferral {
        std::function<void(std::function<void()>)> submit; ///< runs the compile on a worker
    };
    /// Whether the driver's compile went to a worker (its results are saved from there).
    [[nodiscard]] bool Deferred() const noexcept {
        return deferred;
    }

    [[nodiscard]] vk::PipelineLayout GetLayout() const noexcept {
        return ready_layout ? ready_layout : *pipeline_layout;
    }

    /// The stages present (the compute slot, or the graphics ones), null where absent.
    [[nodiscard]] auto GetStages() const {
        static_assert(static_cast<u32>(Shader::SwStage::Compute) == Shader::MaxStageTypes - 1);
        return is_compute ? std::span{stages.cend() - 1, stages.cend()}
                          : std::span{stages.cbegin(), stages.cend() - 1};
    }

    [[nodiscard]] const Shader::Info& GetStage(Shader::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

    /// BB_SHADER_V2=on: the stages whose descriptors are the v2 layout (Plan slots and the
    /// user-data SSBO) rather than the old backend's fixed bindings.
    [[nodiscard]] u32 V2Stages() const noexcept {
        return v2_stages;
    }

    /// The v2 stages (as a `1 << sw_stage` mask) whose module reads a flat user-data record; the
    /// others bind none. A compute stage always counts.
    [[nodiscard]] u32 V2FlatStages() const noexcept {
        return (v2_stages & Shader::AbiV2::FlatStageMask) >> Shader::AbiV2::FlatStageShift;
    }

    /// The v2 stages (as a `1 << sw_stage` mask) that bind at least one V# StorageBuffer or
    /// declare a written buffer; stages outside this mask need no stage-A constant-ring scan over
    /// old `Shader::Info::buffers`.
    [[nodiscard]] u32 V2StorageBufferStages() const noexcept {
        return v2_storage_buffer_stages;
    }

    /// Number of store-only Hull (TCS) tess-factor V# descriptors elided by this pipeline's v2 HS.
    [[nodiscard]] u32 V2ElidedTcsFactors() const noexcept {
        return v2_elided_tcs_factors;
    }

    /// The v2 stages (as a `1 << sw_stage` mask) whose non-aligned V# offsets may be passed in
    /// PushData::buf_offsets: every other stage of the draw is v2 too or binds no guest buffer.
    [[nodiscard]] u32 V2OffsetsExclusiveStages() const noexcept {
        return v2_offsets_exclusive_stages;
    }

    struct V2StageSummary {
        std::array<V2SetSkip::TableBindingMemo, Shader::NUM_USER_DATA_REGS> tables{};
        std::array<u32, Shader::NUM_USER_DATA_REGS> root_max_bytes{};
        std::array<u32, Shader::NUM_USER_DATA_REGS> pending_read_bytes{};
        u32 pending_read_mask = 0;
        u32 table_count = 0;
        u32 num_img_smp = 0;
        u32 non_bindless_count = 0;
        bool has_storage_img = false;
        bool stage_has_bindless = false;
        /// BB_V2_MATERIAL_MEMO: every sampled image and sampler is bindless, none is a storage
        /// image, and the count fits the set-1 push block: the stage's whole image/sampler bind
        /// can be cached as one bundle.
        bool material_eligible = false;
        /// The user-data words the image/sampler descriptors read: inline sharp words and the
        /// table pointer pairs. A table pointer is the guest ring address, which the constant
        /// engine rewrites every frame, so this full mask is only the fallback key (a root
        /// outside stage A's snapshot, where the table's ChunkEpoch digest is the identity).
        u16 material_flat_mask = 0;
        /// The same, without the table pointer pairs: only the words held inline in the user
        /// data. Stage A's snapshot of every table root covers the rest by its bytes, which is
        /// what makes the material key stable across the ring's rewrites.
        u16 material_inline_flat_mask = 0;
        /// The user-data roots that hold a table pointer of an image/sampler descriptor, and the
        /// byte ranges of that table the descriptors read (for their ChunkEpoch digest and the
        /// staged snapshot hash). The ranges are sorted by root and offset and merged where they
        /// touch, so the dynamic per-draw V# pointers between a game's S# and T# halves are not
        /// part of the material key.
        u16 material_table_mask = 0;
        std::vector<MaterialTableSpan> material_spans;
        /// The plan descriptors that are not sampled images or samplers, in descriptor order.
        /// The binder's fast paths walk only these to bind tables, buffers and GDS.
        std::vector<u16> non_image_descriptors;
    };

    /// The draw-time descriptor sources of a v2 stage (empty for a stage on the old path).
    [[nodiscard]] std::span<const ShaderV2::DescriptorBinding> V2Descriptors(
        u32 stage) const noexcept {
        return v2_descriptors[stage];
    }

    [[nodiscard]] const V2StageSummary& GetV2StageSummary(u32 stage) const noexcept {
        return v2_stage_summaries[stage];
    }

    /// The vertex program's POS0 motion plan of a v2 stage (null for the old path or a
    /// fragment module). The universal camera tracker and instance history read it.
    [[nodiscard]] const GcnV2::Plan::MotionPlan* V2MotionPlan(u32 stage) const noexcept {
        return v2_motion_present[stage] ? &v2_motion[stage] : nullptr;
    }

    /// The upscale hints of a v2 stage, nullptr for a stage on the old path.
    [[nodiscard]] const GcnV2::Plan::UpscaleHints* V2Upscale(u32 stage) const noexcept {
        return (v2_stages & (1u << stage)) != 0 ? &v2_upscale[stage] : nullptr;
    }

    [[nodiscard]] bool IsCompute() const {
        return is_compute;
    }

    /// BB_SHADER_V2 mod injection: the vertex module reads AbiV2::ModPushData from the second
    /// push range (there is one only on such a pipeline).
    [[nodiscard]] bool HasModPush() const noexcept {
        return has_mod_push;
    }
    /// BB_V2_BINDLESS: at least one v2 stage reads the set-1 arrays; the layout then has a
    /// second set and the push range covers the per-draw indices at AbiV2::BindlessPushOffset.
    [[nodiscard]] bool HasBindless() const noexcept {
        return has_bindless;
    }
    /// BB_V2_TABLE: the v2 stages read PushData and their V# buffers from the set-2 row named
    /// by the push constant; the layout has no buffer descriptors and a 4-byte push range (the
    /// bindless indices keep their offset when HasBindless()).
    [[nodiscard]] bool UsesTable() const noexcept {
        return uses_table;
    }
    [[nodiscard]] bool UsesReady() const noexcept {
        return (v2_stages & Shader::AbiV2::ReadyStageBit) != 0;
    }
    [[nodiscard]] bool IsMultiStageReady() const noexcept {
        constexpr u32 kAuxStagesMask = (1u << u32(Shader::SwStage::TessellationControl)) |
                                       (1u << u32(Shader::SwStage::TessellationEval)) |
                                       (1u << u32(Shader::SwStage::Geometry));
        return UsesReady() && (v2_stages & kAuxStagesMask) != 0;
    }
    [[nodiscard]] bool VertexPulled() const noexcept {
        return (v2_stages & Shader::AbiV2::VertexPullStageBit) != 0;
    }
    [[nodiscard]] bool UsesReadyImages() const noexcept {
        return uses_ready_images;
    }
    [[nodiscard]] bool UsesReadySceneMipBias() const noexcept {
        return uses_ready_scene_mip_bias;
    }
    [[nodiscard]] u64 ReadyStageState(u32 stage) const noexcept {
        return v2_ready_stage_states[stage];
    }
    [[nodiscard]] bool StageHasReadyResources(u32 stage) const noexcept {
        return v2_ready_stage_has_resources[stage];
    }
    [[nodiscard]] u16 ReadyRootMask(u32 stage) const noexcept {
        return v2_ready_root_masks[stage];
    }
    [[nodiscard]] u16 ReadyCpuRootMask(u32 stage) const noexcept {
        return v2_ready_cpu_root_masks[stage];
    }
    [[nodiscard]] u16 ReadyConstOnlyRootMask(u32 stage) const noexcept {
        return v2_ready_const_only_root_masks[stage];
    }
    [[nodiscard]] std::span<const u32> ReadyRootBytes(u32 stage) const noexcept {
        return v2_ready_root_bytes[stage];
    }
    [[nodiscard]] std::span<const ShaderV2::ReadyNestedSrtSpan> ReadyNestedSrts(
        u32 stage) const noexcept {
        return v2_ready_nested_srts[stage];
    }
    /// BB_V2_READY_TSHARP_INDEX: the stage's force_degamma as the module's image spec keys saw
    /// it; the draw record rebuilds the spec key from the live T# with this flag.
    [[nodiscard]] bool ReadyForceDegamma(u32 stage) const noexcept {
        return v2_ready_force_degamma[stage];
    }
    /// BB_V2_TABLE_DRAW_ID: a table pipeline whose modules add gl_DrawID to the pushed row, so
    /// consecutive draws with consecutive rows share one push constant and can merge.
    [[nodiscard]] bool UsesTableDrawId() const noexcept {
        return uses_table && table_draw_id;
    }
    /// BB_VERTEX_REBASE: whether folding an aligned vertex-buffer offset into the draw's
    /// firstVertex leaves every value the vertex stage reads unchanged. False when v0 may be the
    /// vertex id (gl_VertexIndex moves with firstVertex), when the old motion path subtracts the
    /// draw's own, unshifted vertex offset from it, or when there is no vertex stage at all.
    [[nodiscard]] bool CanRebaseFirstVertex() const noexcept {
        return can_rebase_first_vertex;
    }
    /// BB_V2_BINDLESS census: the first reason this pipeline's draw is not read from set 1
    /// (`None` when HasBindless()). Set from the stage and its plan descriptors at creation.
    [[nodiscard]] ShaderV2::BindlessRefusal BindlessRefusalReason() const noexcept {
        return bindless_refusal;
    }

    /// BB_V2_READY_CENSUS: why the pair gate left this pipeline non-Ready, and the stage that
    /// carried the refusal (a `Shader::SwStage` value, or 0xFF for a pair-wide class). Set once,
    /// right after construction, from the selection that built it.
    void SetReadyRefusal(ShaderV2::ReadyRefusal reason, u32 stage) noexcept {
        ready_refusal = reason;
        ready_refusal_stage = u8(stage);
    }
    [[nodiscard]] ShaderV2::ReadyRefusal ReadyRefusal() const noexcept {
        return ready_refusal;
    }
    [[nodiscard]] u32 ReadyRefusalStage() const noexcept {
        return ready_refusal_stage;
    }
    /// BB_V2_READY_CENSUS: the ready_resource sub-class (ShaderV2::ReadyResourceDetail).
    [[nodiscard]] u8 ReadyRefusalDetail() const noexcept {
        return ready_refusal_detail;
    }
    /// BB_V2_BINDLESS image census: bit (BindlessMiss - 1) set for every class of sampled image
    /// this pipeline's fragment stage binds through set 0. The draw census counts the first bit.
    [[nodiscard]] u8 BindlessImageMissMask() const noexcept {
        return bindless_image_miss_mask;
    }
    /// The mod's parameters with a zero clock; the caller writes the frame's seconds.
    [[nodiscard]] Shader::AbiV2::ModPushData ModPush() const noexcept {
        Shader::AbiV2::ModPushData data{};
        for (size_t i = 0; i < data.params.size() && i < mod_params.size(); ++i) {
            data.params[i] = mod_params[i];
        }
        return data;
    }

    using DescriptorWrites = std::vector<vk::WriteDescriptorSet>;
    using ImageInfos = std::span<const vk::DescriptorImageInfo>;
    using BufferInfos = std::span<const vk::DescriptorBufferInfo>;
    /// Records the push data and the descriptors. `image_infos` and `buffer_infos`: the arrays
    /// the writes point into, if known (their descriptors are then copied for the recording
    /// thread in one piece each); `table_infos` is the v2 binder's separate constant-table array
    /// (also copied in one piece, so a v2 draw takes the bulk path too). `mod_push`: this draw's
    /// AbiV2::ModPushData when HasModPush(). `bindless_push`: this draw's
    /// AbiV2::BindlessPushData when HasBindless().
    /// `table_row`: this draw's row in the set-2 per-draw table when UsesTable(); the push
    /// constant then carries the row index instead of the PushData block.
    void BindResources(DescriptorWrites& writes, Shader::PushData const& push_data,
                       ImageInfos image_infos = {}, BufferInfos buffer_infos = {},
                       BufferInfos table_infos = {},
                       const Shader::AbiV2::ModPushData* mod_push = nullptr,
                       const Shader::AbiV2::BindlessPushData* bindless_push = nullptr,
                       u32 table_row = ~0u) const;

protected:
    void WaitCompiled() const;
    void MarkCompiled();
    /// Runs `build` now, or on `deferral`'s worker (Handle() waits for it).
    void BuildOrDefer(const Deferral* deferral, std::function<void()> build);

    /// The descriptor set layout of the stages' resources (buffers, images, samplers per stage,
    /// in the bindings the backend assigned) and the pipeline layout.
    void CreateLayouts(vk::ShaderStageFlags push_stages, const char* kind,
                       const std::string& debug_name);

    /// The stages' shader names, for debug object names.
    [[nodiscard]] std::string GetDebugString() const;

    const Instance& instance;
    Scheduler& scheduler;
    const Shader::Profile& profile;
    DescriptorHeap& desc_heap;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipeline pipeline;
    std::atomic<VkPipeline> active_handle{VK_NULL_HANDLE};
    std::array<const Shader::Info*, Shader::MaxStageTypes> stages{};
    bool is_compute;
    bool uses_push_descriptors{};
    u32 v2_stages = 0; ///< stages bound to v2 modules (GraphicsPipelineKey::v2_stages)
    u32 v2_storage_buffer_stages = 0; ///< v2 stages with V# StorageBuffer or written buffers
    u32 v2_elided_tcs_factors = 0; ///< elided store-only Hull tess-factor V# descriptors
    u32 v2_offsets_exclusive_stages = 0; ///< v2 stages whose buf_offsets slots no old stage shares
    bool has_mod_push = false; ///< v2_stages has AbiV2::ModPushStageBit
    bool uses_table = false;   ///< the v2 stages read the set-2 per-draw row (BB_V2_TABLE)
    vk::PipelineLayout ready_layout{}; ///< owned by V2Ready for the whole session
    bool uses_ready_images = false;
    bool uses_ready_scene_mip_bias = false;
    std::array<u64, Shader::MaxStageTypes> v2_ready_stage_states{};
    std::array<bool, Shader::MaxStageTypes> v2_ready_stage_has_resources{};
    std::array<u16, Shader::MaxStageTypes> v2_ready_root_masks{};
    std::array<u16, Shader::MaxStageTypes> v2_ready_cpu_root_masks{};
    std::array<u16, Shader::MaxStageTypes> v2_ready_const_only_root_masks{};
    std::array<std::array<u32, 16>, Shader::MaxStageTypes> v2_ready_root_bytes{};
    std::array<std::vector<ShaderV2::ReadyNestedSrtSpan>, Shader::MaxStageTypes>
        v2_ready_nested_srts{};
    std::array<bool, Shader::MaxStageTypes> v2_ready_force_degamma{};
    bool table_draw_id = false; ///< the row is the pushed base plus gl_DrawID
    bool can_rebase_first_vertex = false; ///< BB_VERTEX_REBASE: the shift cannot alter v0
    bool has_bindless = false; ///< a v2 stage reads the set-1 arrays (BB_V2_BINDLESS)
    vk::UniqueDescriptorSetLayout table_gap_layout; ///< an empty set 1 between set 0 and the table
    ShaderV2::BindlessRefusal bindless_refusal = ShaderV2::BindlessRefusal::None;
    ShaderV2::ReadyRefusal ready_refusal = ShaderV2::ReadyRefusal::Unknown;
    u8 ready_refusal_stage = 0xFF; ///< a Shader::SwStage value, 0xFF for a pair-wide class
    u8 ready_refusal_detail = 0;   ///< ShaderV2::ReadyResourceDetail behind a ReadyResource
    u8 bindless_image_miss_mask = 0; ///< BB_V2_BINDLESS census, see BindlessImageMissMask
    std::array<float, 16> mod_params{}; ///< the injection's params[0..3]
    std::array<std::vector<ShaderV2::DescriptorBinding>, Shader::MaxStageTypes> v2_descriptors;
    std::array<V2StageSummary, Shader::MaxStageTypes> v2_stage_summaries{};
    /// The v2 stages' POS0 motion plans (PipelineCache::V2ProgramModule::motion), copied like the
    /// descriptors: the module cache may be cleared while a pipeline lives.
    std::array<GcnV2::Plan::MotionPlan, Shader::MaxStageTypes> v2_motion{};
    std::array<bool, Shader::MaxStageTypes> v2_motion_present{};
    std::array<GcnV2::Plan::UpscaleHints, Shader::MaxStageTypes> v2_upscale{};
    mutable std::mutex compile_mutex;
    mutable std::condition_variable compile_cv;
    bool deferred = false;
    std::atomic<bool> compiled{true};
};

struct ComputePipelineKey {
    std::size_t value;

    [[nodiscard]] friend bool operator==(const ComputePipelineKey&,
                                        const ComputePipelineKey&) = default;

    bool Deserialize(Serialization::Archive& ar);
    void Serialize(Serialization::Archive& ar) const;
};

class ComputePipeline : public Pipeline {
public:
    /// (Nothing beyond the key and shader is needed to recreate it.)
    struct SerializationSupport {
        u32 dummy{};

        bool Deserialize(Serialization::Archive& ar);
        void Serialize(Serialization::Archive& ar) const;
    };

    /// `preloading`: recreated from the pipeline cache (a driver rejection is corrupt data).
    /// `v2_descriptors` (BB_SHADER_V2=on): the module came from the v2 translator, so the layout is
    /// the v2 ABI's (the user-data SSBO and the Plan slots), not the backend's fixed bindings.
    ComputePipeline(Instance const& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                    Shader::Profile const& profile, vk::PipelineCache cache,
                    ComputePipelineKey key, const Shader::Info& program_info,
                    vk::ShaderModule shader_module, SerializationSupport& serialization,
                    bool from_cache, const Deferral* deferred_compile = nullptr,
                    const std::vector<ShaderV2::DescriptorBinding>* descriptors_v2 = nullptr);
    ~ComputePipeline() override;

private:
    ComputePipelineKey compute_key;
    /// A host replacement's module (games/<game>.cpp, render/shader_replace): the pipeline holds
    /// it for as long as the driver's pipeline may refer to it.
    vk::UniqueShaderModule replacement_module;
};

/// The fixed-function state baked into a graphics pipeline (compared bytewise).
struct GraphicsPipelineKey {
    std::array<std::size_t, MaxShaderStages> stage_hashes{};
    std::array<vk::Format, MaxVertexBufferCount> vertex_buffer_formats{};
    u32 patch_control_points{};
    u32 num_color_attachments{};
    std::array<Shader::PsColorBuffer, Gcn::NUM_COLOR_BUFFERS> color_buffers{};
    std::array<Gcn::BlendControl, Gcn::NUM_COLOR_BUFFERS> blend_controls{};
    std::array<vk::ColorComponentFlags, Gcn::NUM_COLOR_BUFFERS> write_masks{};
    Gcn::ColorBufferMask cb_shader_mask{};
    Gcn::ColorControl::LogicOp logic_op{};
    u8 num_samples{};
    u8 depth_samples{};
    std::array<u8, Gcn::NUM_COLOR_BUFFERS> color_samples{};
    u32 mrt_mask{};
    u32 motion_vectors = 0;
    u32 v2_stages = 0; ///< BB_SHADER_V2=on: stages whose modules came from the v2 translator
    struct {
        Gcn::DepthBuffer::ZFormat z_format : 2;
        Gcn::DepthBuffer::StencilFormat stencil_format : 1;
        u32 depth_clamp_enable : 1;
    };
    struct {
        Gcn::PrimitiveType prim_type : 5;
        Gcn::PolygonMode polygon_mode : 2;
        Gcn::ClipSpace clip_space : 1;
        Gcn::ProvokingVtxLast provoking_vtx_last : 1;
        u32 depth_clip_enable : 1 = 0;
    };

    GraphicsPipelineKey() {
        std::memset(static_cast<void*>(this), 0, sizeof *this);
    }

    [[nodiscard]] bool operator==(const GraphicsPipelineKey& other) const noexcept {
        return std::memcmp(this, &other, sizeof other) == 0;
    }

    bool Deserialize(Serialization::Archive& ar);
    void Serialize(Serialization::Archive& ar) const;
};

class GraphicsPipeline : public Pipeline {
public:
    /// What recreating the pipeline from the cache needs besides the key and modules: the
    /// vertex input (without dynamic vertex input), multisampling, and the generated auxiliary
    /// shaders (rect/quad tessellation, clip distance discard).
    struct SerializationSupport {
        vk::PipelineMultisampleStateCreateInfo multisampling{};
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors{};
        VertexInputs<vk::VertexInputAttributeDescription> vertex_attributes{};
        VertexInputs<vk::VertexInputBindingDescription> vertex_bindings{};
        std::vector<u32> tes{};
        std::vector<u32> tcs{};
        std::vector<u32> fragment{};
        /// BB_SHADER_V2: per v2 stage, the old permutation hash (ShaderMeta) its selection came
        /// from. The module is keyed by the v2 stage hash; preloading needs the old program for
        /// the rasterizer's fetch/vertex-input state and the motion check.
        std::array<u64, MaxShaderStages> v2_backing{};

        bool Deserialize(Serialization::Archive& ar);
        void Serialize(Serialization::Archive& ar) const;
    };

    GraphicsPipeline(Instance const& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                     Shader::Profile const& profile, const GraphicsPipelineKey& key,
                     vk::PipelineCache driver_cache,
                     std::span<Shader::Info const*, MaxShaderStages> infos,
                     std::span<Shader::RuntimeInfo const, MaxShaderStages> runtime_infos,
                     std::optional<const Shader::Gcn::FetchShaderData> fetch_shader,
                     std::span<vk::ShaderModule const> stage_modules,
                     SerializationSupport& serial_data, bool preloading,
                     const Deferral* deferred_compile = nullptr,
                     std::function<void(const SerializationSupport&)> on_compiled = {},
                     std::array<const std::vector<ShaderV2::DescriptorBinding>*,
                                MaxShaderStages> descriptors_v2 = {},
                     std::array<const GcnV2::Plan::MotionPlan*, MaxShaderStages> motion = {},
                     bool mod_push = false, const std::array<float, 16>& mod_params = {},
                     std::array<GcnV2::Plan::UpscaleHints, MaxShaderStages> upscale = {},
                     bool table_draw_id = false, u32 v2_elided_tcs_factors = 0,
                     std::array<u64, MaxShaderStages> ready_stage_states = {},
                     bool uses_ready_images_ = false,
                     std::array<u16, MaxShaderStages> ready_root_masks_ = {},
                     std::array<std::array<u32, 16>, MaxShaderStages> ready_root_bytes_ = {},
                     std::array<bool, MaxShaderStages> ready_force_degamma_ = {},
                     ShaderV2::ReadyRefusal ready_refusal_ = ShaderV2::ReadyRefusal::Unknown,
                     u32 ready_refusal_stage_ = 0xFF, u8 ready_refusal_detail_ = 0,
                     bool uses_ready_scene_mip_bias_ = false,
                     std::array<u16, MaxShaderStages> ready_cpu_root_masks_ = {},
                     std::array<u16, MaxShaderStages> ready_const_only_root_masks_ = {},
                     std::array<std::vector<ShaderV2::ReadyNestedSrtSpan>, MaxShaderStages>
                         ready_nested_srts_ = {},
                     GplManager* gpl_manager = nullptr,
                     std::array<u64, MaxShaderStages> ready_module_stage_states_ = {});
    ~GraphicsPipeline() override;

    [[nodiscard]] const std::optional<const Shader::Gcn::FetchShaderData>& GetFetchShader()
        const noexcept {
        return fetch_shader;
    }

    [[nodiscard]] GraphicsPipelineKey const& GetGraphicsKey() const {
        return key;
    }

    /// bbport frame picker: this pipeline's ID variant, created once. The same vertex (and
    /// tessellation) stages, the pipeline layout and vertex input; one R32_UINT colour target
    /// and a flat fragment shader that writes the draw ID pushed at PushData::scene_size (an
    /// offset no vertex stage reads). Null when the driver refuses it.
    [[nodiscard]] vk::Pipeline GetPickPipeline() const;

    /// The vertex input attributes and bindings of the fetch shader's attributes. `sharps`,
    /// when given, are their V#s as the GPU command thread read them (in the draw packet): the
    /// tables they come from may have been rewritten by a later constant engine dump by the
    /// time the recording thread gets here.
    template <typename Attribute, typename Binding>
    void GetVertexInputs(VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
                         VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
                         VertexInputs<Gcn::Buffer>& guest_buffers, u32 step_rate_0,
                         u32 step_rate_1, std::span<const Gcn::Buffer> sharps = {}) const;

    [[nodiscard]] const GraphicsPipeline* NonReadyFallback() const noexcept {
        return non_ready_fallback;
    }
    void SetNonReadyFallback(const GraphicsPipeline* fallback) const noexcept {
        non_ready_fallback = fallback;
    }

private:
    /// The driver's part: the create info from the key, stages and modules, and the pipeline.
    void Build(std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
               const std::array<vk::ShaderModule, MaxShaderStages>& modules,
               SerializationSupport& serialization, vk::PipelineCache cache, bool from_cache);
    bool BuildWithGpl(GplManager& gpl_manager,
                      std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
                      const std::array<vk::ShaderModule, MaxShaderStages>& modules,
                      SerializationSupport& serialization, vk::PipelineCache cache);

    struct GplLtoState {
        std::atomic<bool> alive{true};
        std::mutex mutex;
    };

    GraphicsPipelineKey key;
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader{};
    // bbport frame picker: what its ID variant recreates from (the vertex input and the
    // generated rect/quad tessellation), the stage modules, and the driver pipeline cache.
    SerializationSupport pick_support{};
    std::array<vk::ShaderModule, MaxShaderStages> pick_modules{};
    vk::PipelineCache driver_cache{};
    mutable vk::UniquePipeline pick_pipeline;
    mutable const GraphicsPipeline* non_ready_fallback = nullptr;
    std::array<u64, MaxShaderStages> ready_module_stage_states{};
    std::shared_ptr<GplLtoState> gpl_lto_state;
};

class ClipDistanceShaderKey {
public:
    std::array<std::tuple<u8, u8>, 8> clip_locations;

    [[nodiscard]] bool operator==(const ClipDistanceShaderKey& other) const noexcept {
        return std::memcmp(this, &other, sizeof other) == 0;
    }
};

} // namespace Vulkan

template <>
struct std::hash<Vulkan::GraphicsPipelineKey> {
    std::size_t operator()(Vulkan::GraphicsPipelineKey const& key) const noexcept {
        return XXH3_64bits(&key, sizeof key);
    }
};

template <>
struct std::hash<Vulkan::ClipDistanceShaderKey> {
    std::size_t operator()(Vulkan::ClipDistanceShaderKey const& key) const noexcept {
        return XXH3_64bits(&key, sizeof key);
    }
};

template <>
struct std::hash<Vulkan::ComputePipelineKey> {
    std::size_t operator()(Vulkan::ComputePipelineKey const& key) const noexcept {
        return std::hash<std::size_t>{}(key.value);
    }
};
