// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: optimizations that can be switched off while the game runs (BB_TOGGLE_FILE,
// see runtime_memory.c), to find which one changes rendering without restarting.
#pragma once
#include <array>
#include "shim/bb_env.h"
#include <atomic>
#include <csetjmp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C" std::uint64_t runtime_disabled_optimizations;
/// Temporary experiment bits: the second number in BB_TOGGLE_FILE (runtime_memory.c).
extern "C" std::uint64_t runtime_experiment_bits;
/// Recovery point for speculative guest memory reads on this thread (runtime_memory.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace Toggles {
/// BB_FAST_DRAW_STATE (default on): Stage B reuses the draw's dynamic state (viewports,
/// scissors, depth/stencil, blend, primitive assembly) while its registers and the draw's other
/// inputs did not change. =0 rebuilds it at every draw (A/B, or a suspected state bug);
/// =verify checks every skip against a rebuild without recording it (mismatches must be 0);
/// =pipeline keys a skip on the pipeline pointer as the port did before the colour write masks
/// (the masks of a new pipeline rebuild even when they are the same, for an A/B on one binary).
enum class FastDrawStateMode { Off, On, Verify, Pipeline };
inline FastDrawStateMode FastDrawStateModeNow() {
    static const FastDrawStateMode mode = [] {
        const char* value = bb_env("BB_FAST_DRAW_STATE");
        if (value && value[0] == '0') {
            return FastDrawStateMode::Off;
        }
        if (value && std::strcmp(value, "verify") == 0) {
            return FastDrawStateMode::Verify;
        }
        if (value && std::strcmp(value, "pipeline") == 0) {
            return FastDrawStateMode::Pipeline;
        }
        return FastDrawStateMode::On;
    }();
    return mode;
}
} // namespace Toggles

namespace BbToggle {
enum : std::uint64_t {
    RegionCache = 1,
    FetchShaderCache = 2,
    PageTrackingEarlyExit = 4,
    PendingPollLimit = 8,
    ThreadedRecording = 16,
    ImageDescCache = 32,
    LockFreeUploadCheck = 64,
    FindImageCache = 128,
    DeferredUploads = 256,
    TextureBindingMemo = 1024,
    CoarseReadTracking = 2048, ///< set: buffer reads tracked by 4 KiB pages (before 2026-10-29)
    PreparedResources = 4096,
    DrawPreparation = 8192,
    DeferredStreamCopies = 16384,
    HotPages = 32768,
    FaultWindow = 65536,
    ParallelCopies = 131072,
    PoolSmallCopies = 524288,
    RecordPrefetch = 1ull << 32,
    TextureViewMemo = 1ull << 33,
    TextureBindHelper = 1ull << 34,
    EarlyDrawInputs = 1ull << 35,
    ConstantRing = 1ull << 36,
    DrawPipeline = 1ull << 37,
    PipelinedTasks = 1ull << 38,
    PendingFenceWaits = 1ull << 39,
    PipelinedDispatch = 1ull << 40,
    PipelinedMemoryWrites = 1ull << 42,
    MultiCopyShader = 1ull << 43,
    RenderStateMemo = 1ull << 44,
    TextureSetMemo = 1ull << 45,
    PipelinedIndirectDraws = 1ull << 46,
    SceneAttachmentsOnly = 1ull << 47,
    SampleSceneProxies = 1ull << 48,
    SceneHalfRes = 1ull << 50, ///< live scaling also reduces the 960x540 post targets
    /// A copy shader (IsComputeImageCopy) into memory that is no image yet makes the image there
    /// instead of running through memory; bit set: the shader runs.
    ComputeCopyNewImage = 1ull << 49,
    /// Such a copy of a reduced scene target copies its proxy (SceneTargets::CopyProxy); bit
    /// set: the native images, after a resolve.
    SceneProxyCopies = 1ull << 41,
    /// Clears of proxied scene images clear the proxy too instead of resolving it first.
    SceneClearProxies = 1ull << 20,
    UpdateImageFastPath = 1u << 30,
    /// Bit set: the texture collector frees nothing (A/B of its evictions while the game runs).
    TextureCollector = 1ull << 31,
    // TAA A/B in one run: optional techniques, off by default (no measured gain, 2026-10-02).
    TaaTonemapBlend = 1ull << 51,
    TaaClip = 1ull << 52,
    TaaVariance = 1ull << 53,
    TaaFilter = 1ull << 54,
    // On by default (bit set: off): history of a thin feature this jitter phase missed is kept
    // when nothing moves. Static-camera flicker of railings/window bars p99.9 -45% (2026-10-03).
    TaaKeepNearerHistory = 1ull << 55,
    /// FSR 4 (4.0 and 4.1.1) gets the motion vectors with y negated (motionVectorScale.y = -1); FSR 3
    /// and TAA keep them. A/B of the vertical convention FSR 4 expects.
    Fsr4MotionYFlip = 1ull << 56,
    SceneMipBias = 1ull << 57, ///< negative LOD bias of G-buffer samplers at reduced scene sizes
    /// The command stream is cut into segments recorded in parallel (BB_VK_RECORD_THREADS);
    /// bit set: no new cuts, one recording thread at a time.
    ParallelRecording = 1ull << 58,
    /// Finished GPU writes are read back on the readback queue (BufferCache::DownloadMemory);
    /// bit set: on the graphics queue after everything queued, as before.
    ReadbackQueue = 1ull << 59,
    /// Camera vectors from the inverse of the view matrix itself instead of the game's stored
    /// inverse; bit set: the other one of BB_CAMERA_INVERSE (A/B while the game runs).
    CameraOwnInverse = 1ull << 60,
    /// Scene textures use BB_ANISO (16) times anisotropic filtering instead of the game's
    /// ratio; bit set: the game's own samplers (A/B while the game runs).
    ForcedAniso = 1ull << 61,
    /// Camera motion vectors: the screen y sign derived from the G-buffer viewport, inverted
    /// (A/B of the y convention while the game runs).
    CameraYFlip = 1ull << 62,
    /// FSR 4 on the scaled presets gets the tonemapped frame decoded to linear light (its output
    /// encoded again); bit set: the encoded frame as before (A/B while the game runs).
    Fsr4EncodedInput = 1ull << 63,
    // Bits 20-29 are used as raw debug toggles by the camera/object motion and the upscaler.
};
inline bool Disabled(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_RELAXED) & bit) != 0;
}
/// BB_V2_PUSH_DEDUP (=1; default off): a v2 draw records only the set-0 descriptors and
/// push-constant words its command buffer does not already hold for the same pipeline layout.
/// Off: the bookkeeping cost more than the writes it saved in a 4-run ABBA (4.63 vs 4.18 us).
inline bool V2PushDedup() {
    static const bool enabled = bb_env_on("BB_V2_PUSH_DEDUP");
    return enabled;
}
/// BB_V2_MATERIAL_MEMO (default on; =0 off): enable the v2 stage's material bundle cache (the
/// bindless image and sampler indices kept by the SRT table pointer and its ChunkEpoch or stage
/// A's snapshot). Not a BB_TOGGLE_FILE bit.
inline bool V2MaterialMemo() {
    static const bool on = !bb_env_off("BB_V2_MATERIAL_MEMO");
    return on;
}
/// BB_V2_STAGEA_TABLES (default on; =0 off): a v2 stage's SRT root tables are copied into the
/// constant ring on stage A, before the next constant-engine dump can replace them; stage B reads
/// that copy instead of the game's memory.
inline bool V2StageATables() {
    static const bool on = !bb_env_off("BB_V2_STAGEA_TABLES");
    return on;
}
/// BB_V2_FLAT_RESOLVER (default on): a resolve worker builds the flat user-data record in its ring
/// while stage A only queues the binding; =0: stage A copies it into the constant ring.
inline bool V2FlatResolver() {
    static const bool on = !bb_env_off("BB_V2_FLAT_RESOLVER");
    return on;
}
/// A temporary experiment switched on by bit `bit` of the second number in BB_TOGGLE_FILE.
inline bool Experiment(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_experiment_bits, __ATOMIC_RELAXED) & bit) != 0;
}
} // namespace BbToggle

namespace BbStats {
/// Guest writes caught by page protection, and pages currently left unprotected as hot.
inline std::atomic<std::uint64_t> tracker_faults{0};
/// Writes the GPU side heard of from the writers (libc copies over watched pages, no write tracking).
inline std::atomic<std::uint64_t> cpu_write_notes{0}, cpu_write_note_bytes{0};
inline std::atomic<std::uint64_t> fast_writer_faults{0}; ///< write faults of the game's bookkeeping, no pipeline wait
/// Ranges the game's GPU memory allocator handed out (guest hook).
inline std::atomic<std::uint64_t> gpu_range_allocs{0}, gpu_range_alloc_bytes{0};
/// Buffer bindings: bytes bound where the game's memory is (read over PCIe on a
/// discrete GPU) and bytes bound to VRAM copies.
inline std::atomic<std::uint64_t> bound_in_place_bytes{0}, bound_vram_bytes{0};
inline std::atomic<std::uint64_t> bound_in_place_written_bytes{0};
/// Vertex and index data of the draws, by where the GPU reads it: [0] the game's memory in place
/// (over the bus on a discrete GPU), [1] a VRAM copy or the stream buffer; vertex streams and
/// index buffers as bound (sizes of the draw's ranges, not unique bytes).
inline std::atomic<std::uint64_t> vertex_bytes[2]{}, index_bytes[2]{}, geometry_draws{0};
/// Command processor writes put into the GPU's VRAM data (no readback); blocks whose GPU data went
/// back to the game's memory before moving in place; downloads of GPU data (readbacks).
inline std::atomic<std::uint64_t> gpu_data_updates{0}, copied_back_blocks{0}, readbacks{0};
inline std::atomic<std::uint64_t> late_vram_writes{0}; ///< labels and the like put into VRAM copies
/// Copies of in-place data the CPU writes into VRAM for reading (ShadowCopy).
inline std::atomic<std::uint64_t> shadow_copies{0}, shadow_bytes{0};
/// Ranges a dispatch wrote in place copied into VRAM after it (ShadowGpuWrites), and bindings
/// served from those copies.
inline std::atomic<std::uint64_t> write_shadow_copies{0}, write_shadow_bytes{0}, write_shadow_hits{0},
    write_shadow_misses{0}; ///< small in-place reads with none to read
/// Submissions sent early because the GPU had finished everything before them.
inline std::atomic<std::uint64_t> idle_flushes{0};
inline std::atomic<std::uint64_t> drain_flushes{0}; ///< submissions sent as the GPU reached the last one
/// BB_STREAM_SUBMIT: submissions sent mid-decode as the GPU ran dry.
inline std::atomic<std::uint64_t> stream_submits{0};
/// BB_GAME_VK_IDLE_FLUSH: submissions sent mid-DCB from the game span path as the GPU ran dry,
/// those started at the cap while the previous tick still ran, the checks that reached the draw
/// threshold, and those that found the GPU still busy.
inline std::atomic<std::uint64_t> game_vk_idle_flushes{0}, game_vk_idle_caps{0};
inline std::atomic<std::uint64_t> game_vk_idle_checks{0}, game_vk_idle_busy{0};
/// EOP fences with data: decoded, and their labels written (a growing gap: lost fences, guest leaks).
inline std::atomic<std::uint64_t> eop_decoded{0}, eop_written{0}, gpu_labels{0};
/// sceGnmAreSubmitsAllowed calls, and those that answered no (submission lock held).
inline std::atomic<std::uint64_t> submits_allowed_queries{0}, submits_refused{0}, submit_done_calls{0};
/// Guest time blocked in Gnm submissions on the previous frame (submission lock or BB_SUBMIT_LOCK=frame).
inline std::atomic<std::uint64_t> gnm_frame_waits{0}, gnm_frame_wait_ns{0};
/// Submissions to the compute queues (sceGnmDingDong).
inline std::atomic<std::uint64_t> asc_submits{0};
/// BB_CP_CENSUS: what the compute queues carry, per virtual queue and per 5 s window: packets
/// that dispatch, wait (and of those, block), signal or wait on a memory semaphore, release.
/// Acquires never wait: they are counted in the window's total only. The queue index is the GNM
/// virtual queue id (1..56); 64 slots are always enough.
inline constexpr std::size_t AscCensusQueues = 64;
inline std::array<std::atomic<std::uint64_t>, AscCensusQueues> asc_queue_submits{},
    asc_queue_dispatches{}, asc_queue_waits{}, asc_queue_wait_blocks{}, asc_queue_sem_signals{},
    asc_queue_sem_waits{}, asc_queue_releases{};
inline std::atomic<std::uint64_t> asc_dispatches{0}, asc_waits{0}, asc_wait_blocks{0},
    asc_sem_signals{0}, asc_sem_waits{0}, asc_releases{0}, asc_acquires{0};
/// The game's submissions to any queue, numbered from 1 when made (Work::stamp), and the highest
/// one stage A started to decode: what the game did on its CPU in between (a heap block freed)
/// comes before every submission numbered higher.
inline std::atomic<std::uint64_t> guest_submit_stamp{0}, started_submit_stamp{0};
/// The game's GPU range allocators (seen at their collector, 0x26aa860): object, live ranges, bytes.
inline std::array<std::atomic<std::uint64_t>, 4> range_allocators{}, range_live{}, range_bytes{};
inline std::atomic<std::int64_t> hot_pages{0};
/// Stall diagnostics (BB_FRAME_STATS): per-frame deltas printed for frames over 40 ms.
inline std::atomic<std::uint64_t> images_registered{0};
inline std::atomic<std::uint64_t> image_upload_bytes{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<std::uint64_t> draws{0}, dispatches{0}, submissions{0};
/// BB_DRAW_STAT_SPANS: the draws a recorded Direct span executed (Rasterizer::Draw is not called
/// for them, so BbStats::draws alone undercounts a D1 frame). The frame line prints its own
/// us/draw when the flag is on; the classic counters stay untouched for comparable logs.
inline std::atomic<std::uint64_t> span_draws{0};
/// BB_SHADER_V2=on: the draws whose selected pipeline has a v2 stage (per-frame rate, frame stats).
inline std::atomic<std::uint64_t> v2_draws{0};
/// BB_FAST_DRAW_STATE: draws whose dynamic state was reused, the ones only its colour write
/// masks changed for, and the ones it was rebuilt for.
inline std::atomic<std::uint64_t> fast_draw_state_skips{0}, fast_draw_state_mask_only{0},
    fast_draw_state_updates{0};
/// BB_FAST_DRAW_STATE=verify: skips checked against a rebuild, and those whose setters would have
/// changed something (must be 0).
inline std::atomic<std::uint64_t> fast_draw_state_verify_hits{0},
    fast_draw_state_verify_mismatches{0};
/// BB_BIND_MEMO_FAST: reading bindings the memo served within the frame their in-place answer was
/// resolved in, and verify mode's checks and mismatches against the full path.
inline std::atomic<std::uint64_t> bind_memo_frame_hits{0}, bind_memo_verify_hits{0},
    bind_memo_verify_mismatches{0};
/// BB_V2_BINDLESS=1: the v2 draws whose fragment stage reads the set-1 arrays (frame stats).
inline std::atomic<std::uint64_t> v2_bindless_draws{0};
/// BB_V2_BINDLESS step 2: draws whose image binds all reused a set-1 element (no descriptor was
/// written for a new view or layout), binds that took another element because a known view's
/// layout changed, and binds that found their array full (they use slot 0).
inline std::atomic<std::uint64_t> v2_bindless_stable_draws{0}, v2_bindless_relayouts{0},
    v2_bindless_pool_full{0};
/// BB_BINDLESS_TICK_CHECK=1 (diagnostic): slots retired at a tick the GPU already passed (the
/// next Acquire may hand them out at once), image and sampler separately, and of those the ones
/// released while the Port was still recording beyond the GPU.
inline std::atomic<std::uint64_t> v2_bindless_stale_retire_img{0},
    v2_bindless_stale_retire_smp{0}, v2_bindless_stale_retire_live{0};
/// BB_V2_TABLE=1: draws recorded with a set-2 row, and those whose every V# resolved (the
/// shader reads PushData and all buffers from the row).
inline std::atomic<std::uint64_t> v2_table_draws{0}, v2_table_full_draws{0};
inline std::atomic<std::uint64_t> v2_ready_draws{0};
/// BB_V2_READY_TSHARP_INDEX: image/sampler slots whose pushed bindless index the CPU knew, and
/// those that fell back to the shader's hash lookup; index_mismatch is the GPU verify oracle
/// (a pushed index that disagreed with the hash lookup).
inline std::atomic<std::uint64_t> v2_ready_index_pushed{0}, v2_ready_index_fallback{0},
    v2_ready_index_mismatch{0};
/// BB_V2_READY_FLAT_ROOTS: root words and typed elements the GPU verify read both ways, and the
/// ones where the flat device address disagreed with the page-table reader.
inline std::atomic<std::uint64_t> v2_ready_flat_mismatch{0};
/// BB_V2_READY_FLAT_ROOTS: rows carved for Ready draws, root/V# entries that got a device address,
/// draws with no flat row (nothing to resolve) and the resolution memo's hits.
inline std::atomic<std::uint64_t> v2_ready_flat_rows{0}, v2_ready_flat_roots{0},
    v2_ready_flat_vsharp{0}, v2_ready_flat_empty{0}, v2_ready_flat_memo_hits{0};
/// BB_V2_READY_TSHARP_INDEX fallback reasons: the descriptor's sharp could not be resolved, the
/// live T#/S# did not reproduce the module's specialization, or the mirror had no entry under the
/// published epoch. The shader hashes in all three cases; the split tells which path to fix.
inline std::atomic<std::uint64_t> v2_ready_index_fb_match{0}, v2_ready_index_fb_lookup{0},
    v2_ready_index_fb_resolve{0};
/// BB_V2_READY_INDEX_ON_WORKERS: Ready draws whose push block T#/S# halves were copied from the
/// admission worker's block, and the ones that walked the descriptors instead, by reason (the
/// slot carried no block, the table epoch moved, or the mirror generation moved).
inline std::atomic<std::uint64_t> v2_ready_index_worker_used{0},
    v2_ready_index_worker_no_block{0}, v2_ready_index_worker_epoch{0},
    v2_ready_index_worker_generation{0};
/// BB_V2_READY_TSHARP_INDEX: blocks the prepare-phase gate built itself (its copy at record) and
/// draws the gate sent to the non-Ready twin because a matched sharp had no mirror entry. The
/// record walk's own no-entry answers are the gate-to-record race (must stay 0 in verify).
inline std::atomic<std::uint64_t> v2_ready_index_gate_used{0}, v2_ready_index_gate_plain{0},
    v2_ready_index_record_missing{0};
/// BB_V2_BINDLESS census: the first refusal reason of a v2 draw whose pipeline does not read
/// set 1, indexed by Vulkan::ShaderV2::BindlessRefusal. Frame stats prints the window's counts.
inline std::array<std::atomic<std::uint64_t>, 16> v2_bindless_refusals{};
/// BB_V2_BINDLESS census, image level: draws of a bindless fragment stage with at least one
/// sampled image on its set-0 descriptor, by Vulkan::ShaderV2::BindlessMiss (minus None).
inline std::array<std::atomic<std::uint64_t>, 6> v2_bindless_image_misses{};
/// Image copy/clear shaders taken as HLE although their data buffers are followed by a flattened
/// user-data buffer: calls, bytes copied/cleared, and candidates left alone (BB_HLE_FLATBUF=0).
inline std::atomic<std::uint64_t> hle_flatbuf_copy{0}, hle_flatbuf_clear{0}, hle_flatbuf_bytes{0},
    hle_flatbuf_blocked{0};
/// Frames the GPU command thread has started (display pass), for per-frame diagnostics.
inline std::atomic<std::uint64_t> gpu_frames{0};
/// Wall time spent in operations suspected of stalls (ns, all threads).
inline std::atomic<std::uint64_t> t_resident{0}, t_protect{0}, t_image_create{0}, t_refresh{0},
    t_staging{0}, t_host_wait{0}, t_copy{0}, copy_bytes{0}, t_read_faults{0}, read_faults{0},
    t_write_faults{0}, t_copy_cpu{0}, copy_sys_us{0}, copy_minflt{0};
/// Layer memory module (BB_LAYER_MEMORY), wall time per kind (ns, inclusive): 0 mprotect for write
/// traps, 1 promotions, 2 demotions, 3 trap processing, 4 yielding VRAM, 5 volatile refreshes,
/// 6 republishing paged entries, 7 paged uploads; and the mprotect calls.
inline std::array<std::atomic<std::uint64_t>, 12> t_layer{};
/// Page table entries written (blocks); 8-11 of t_layer: their staging request, guest view, mirrors,
/// copy command.
inline std::atomic<std::uint64_t> layer_entries_written{0};
inline std::atomic<std::uint64_t> layer_mprotects{0};
/// Diagnostics are collected only with BB_FRAME_STATS=1.
inline const bool enabled = [] {
    return bb_env_on("BB_FRAME_STATS");
}();
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!enabled) {
            return;
        }
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
    }
};
/// Wall time the GPU command thread waited for guest submissions (ns).
inline std::atomic<std::uint64_t> gpu_idle_ns{0};
/// Draws recorded into the reduced scene targets, and draws after the scene started.
inline std::atomic<std::uint64_t> reduced_draws{0}, scene_draws{0};
/// Wall time spent blocked in the scheduler (ns): waiting for the recording thread to drain,
/// for host copies before a submission or fence, and for GPU ticks.
inline std::atomic<std::uint64_t> sync_recording_ns{0}, host_copies_wait_ns{0}, tick_wait_ns{0},
    copy_threads_wait_ns{0}, host_copy_waits{0}, host_copy_waits_skipped{0};
/// BB_STREAM_STATS: stream ring traffic: bytes and pieces reserved, laps, and the waits for a
/// section's previous lap (the ring is a lap of in-flight data).
inline std::atomic<std::uint64_t> stream_bytes{0}, stream_copies{0}, stream_waits{0},
    stream_wait_ns{0}, stream_wraps{0};
/// BB_STREAM_STATS: v2 binder copies into it (flattened user data, constant-table snapshots).
inline std::atomic<std::uint64_t> v2_flat_bytes{0}, v2_table_bytes{0}, v2_table_copies{0};
/// Wall time the frame preparation waited for the GPU to finish an earlier frame (BB_FRAMES_AHEAD):
/// how GPU-bound the frames are (BB_FRAME_LOG).
inline std::atomic<std::uint64_t> present_wait_ns{0};
/// Wall time the frame preparation waited for a free presenter frame (all of them still being
/// presented: with frame generation the presenter keeps each for the generated frames too).
inline std::atomic<std::uint64_t> frame_pool_wait_ns{0};
/// Wall time in vkQueuePresentKHR (with the submission mutex held).
inline std::atomic<std::uint64_t> present_call_ns{0};
/// Frames shown (Presenter::PrepareFrame).
inline std::atomic<std::uint32_t> frame_number{0};
/// Device memory allocated (VMA blocks, arena residency) and freed, bytes.
inline std::atomic<std::uint64_t> device_alloc_bytes{0}, device_free_bytes{0};
/// Memory statistics: registered images (their guest size) and how many; the buffer cache's VRAM
/// for guest blocks (allocated, never returned to the driver), and the part of it unused (its
/// free list and the rest of the current 64 MiB block).
inline std::atomic<std::uint64_t> live_image_bytes{0}, live_images{0};
/// Every Vulkan image we allocated (their memory as allocated: host sizes, mips, scene targets).
inline std::atomic<std::uint64_t> vk_image_bytes{0};
/// Host texture replacements installed (the mods' images sampled for guest textures) and their
/// bytes.
inline std::atomic<std::uint64_t> tex_replace_images{0}, tex_replace_bytes{0};
/// Time inside vmaCreate*/vmaDestroy* of buffers and images (ns) and their calls, always on: a
/// device memory allocation or free on Windows (WDDM) can take tens of ms near the VRAM budget.
inline std::atomic<std::uint64_t> t_vk_alloc{0}, t_vk_free{0}, n_vk_alloc{0}, n_vk_free{0};
/// Time inside vkQueueSubmit2 (ns): WDDM pages evicted memory back in there.
inline std::atomic<std::uint64_t> t_vk_submit{0}, n_vk_submit{0};
/// Image creation split (ns): vkCreateImage, the memory, vkBindImageMemory.
inline std::atomic<std::uint64_t> t_img_create{0}, t_img_alloc{0}, t_img_bind{0};
/// Device memory made by kind (the Device memory lines): new mirrors (not from the pool), images.
inline std::atomic<std::uint64_t> mirror_new_bytes{0}, image_new_bytes{0};
/// New mirror bytes by where they were made: [0] promotion, [1] merge across, [2] compaction.
inline std::atomic<std::uint64_t> mirror_new_by[3]{};
inline thread_local int mirror_new_reason = 0;
struct VkMemTimer {
    std::atomic<std::uint64_t>& total;
    std::atomic<std::uint64_t>& count;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~VkMemTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_relaxed);
    }
};
inline std::atomic<std::uint64_t> residency_alloc_bytes{0}, residency_unused_bytes{0};
/// The texture cache collector: the usage it compares, the mark it starts at, images it freed.
inline std::atomic<std::uint64_t> gc_used_bytes{0}, gc_trigger_bytes{0}, gc_freed_images{0};
/// Its critical mark (images used a moment ago evicted past it): VRAM copies of the game's
/// memory stop short of it and yield first (BufferCache::VramPromotionsPaused, LayerProcessIdle).
inline std::atomic<std::uint64_t> gc_critical_bytes{0};
/// Copies of loaded blocks wait for VRAM (BufferCache::VramPromotionsPaused with candidates): only
/// then the texture collector makes room for the mirrors under their floor.
inline std::atomic<bool> mirror_copies_waiting{false};
/// MiB the driver's VRAM budget for the game is below the most seen this session (other programs
/// took video memory: browsers with hardware acceleration, video players, overlays); the FPS
/// readout shows it from 150 MiB on.
inline std::atomic<std::uint32_t> vram_budget_lost_mb{0};
/// Seconds of a steady clock, updated at every guest submission (cheap ages for caches).
inline std::atomic<std::uint32_t> coarse_second{0};
/// VRAM blocks moved back in place when idle, unbound with the memory the game unmapped, and
/// residency chunks given back to the driver.
inline std::atomic<std::uint64_t> vram_idle_bytes{0}, vram_unmapped_bytes{0}, vram_chunks_freed_bytes{0};
/// Dynamic blocks the loaders wrote whole since: they may have a VRAM copy again (ProcessPendingAssets).
inline std::atomic<std::uint64_t> dynamic_reloaded_bytes{0};
/// GPU writes (binding sizes) kept in place because the CPU wrote their blocks (layer_cpu_blocks).
inline std::atomic<std::uint64_t> gpu_writes_kept_by_cpu_bytes{0};
/// Residency chunks, chunks sent away (ProcessIdleBlocks), and their blocks that had to stay.
inline std::atomic<std::uint64_t> residency_chunk_count{0}, evacuations{0}, evac_kept_gpu{0}, evac_kept_other{0};
/// Images the collector passed over (GPU-written, not evictable without memory pressure).
inline std::atomic<std::uint64_t> gc_kept_images{0};
inline std::atomic<std::uint64_t> mirror_system_bytes{0}, mirror_no_room{0}, mirror_deferred{0},
    mirror_system_demoted{0}, mirror_not_device_local{0};
inline std::atomic<std::uint32_t> mirror_system_count{0};
struct WaitTimer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start).count(),
                        std::memory_order_relaxed);
    }
};
/// GPU thread rusage, refreshed after each graphics submission.
inline std::atomic<std::uint64_t> gpu_sys_us{0}, gpu_user_us{0}, gpu_invol_switches{0},
    gpu_vol_switches{0}, gpu_minor_faults{0};
/// Protection faults (signals) taken by the GPU thread itself.
inline std::atomic<std::uint64_t> gpu_signal_faults{0};
/// Protection changes: calls and pages, those removing write access (TLB shootdowns) apart.
inline std::atomic<std::uint64_t> protect_calls{0}, protect_pages{0}, protect_revoke_calls{0},
    protect_revoke_pages{0};
/// Multi-draw coalescing and redundant Vulkan command skipping (render/multi_draw.cpp).
inline std::atomic<std::uint64_t> multi_draw_batches{0}, multi_draw_merged{0};
inline std::atomic<std::uint64_t> dedup_pipe{0}, dedup_push{0}, dedup_set0{0}, dedup_vi{0},
    dedup_vb{0}, dedup_ib{0};
/// GPL fast-link & library cache telemetry (render/pipeline_gpl.cpp).
inline std::atomic<std::uint64_t> gpl_fast_links{0}, gpl_fast_link_total_ns{0},
    gpl_optimized_links{0}, gpl_lib_hits{0}, gpl_lib_misses{0},
    gpl_pre_raster_hits{0}, gpl_pre_raster_misses{0},
    gpl_fs_hits{0}, gpl_fs_misses{0};
} // namespace BbStats
