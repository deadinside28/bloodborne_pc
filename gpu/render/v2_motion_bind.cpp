// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, render slice: what the v2 binder learns of a draw's motion plan
// (shader/v2/plan/motion_plan.h). The plan names the buffers a vertex program takes its camera
// matrix and its per-instance world matrices from; the binder passes each of them here as it
// resolves the V# (or the constant table), and the draw's camera reaches CameraMotion without the
// 864-byte constants of Bloodborne (BB_V2_UNIVERSAL_CAMERA), and its instances' hashes reach the
// object motion history (BB_V2_INSTANCE_MOTION).
#include "render/raster_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "render/pipeline.h"
#include "render/shader_v2.h"
#include "render/v2_motion_bind.h"
#include "shader/abi_v2/bindings.h"
#include "shim/bbport_settings.h"
#include "upscale/v2_camera_tracker.h"

namespace Vulkan::V2Motion {

bool InstanceQuantizeEnabled() noexcept {
    const char* value = bb_env("BB_V2_INSTANCE_QUANTIZE");
    return value == nullptr || std::strcmp(value, "0") != 0;
}

uint64_t HashInstanceMatrix(const void* matrix, uint32_t bytes, bool quantize) noexcept {
    if (!quantize || bytes < InstanceMatrixBytes) {
        return XXH3_64bits(matrix, bytes);
    }
    // The 3x4 rows [R|t]: the first three components of a row are the 3x3 basis, the fourth
    // is the translation. Values far outside any world are not rounded (llround would overflow).
    constexpr float MaxQuantized = 1.0e15f;
    std::array<int64_t, 12> q{};
    std::array<float, 12> m{};
    std::memcpy(m.data(), matrix, sizeof(m));
    for (uint32_t i = 0; i < q.size(); ++i) {
        const float value = m[i];
        if (!std::isfinite(value) || std::abs(value) > MaxQuantized) {
            return XXH3_64bits(matrix, bytes);
        }
        if (value == 0.0f) {
            continue; // -0.0 and +0.0 are the same matrix
        }
        const double scale = i % 4 == 3 ? 1024.0 : 4096.0;
        q[i] = std::llround(static_cast<double>(value) * scale);
    }
    return XXH3_64bits(q.data(), sizeof(q));
}

} // namespace Vulkan::V2Motion

namespace Vulkan {

bool V2InstanceMotionEnabled() {
    static const bool enabled = [] {
        const char* value = bb_env("BB_V2_INSTANCE_MOTION");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

bool Rasterizer::V2MotionWanted() const {
    // The plan's matrices have a reader only in a session that consumes them. The upscaler kind
    // is fixed for the session (a menu change needs the next start): "off" and FSR 1 (spatial)
    // read no camera vectors; frame generation does, as do the debug and verify switches.
    static const bool vectors = [] {
        const auto& v = BbSettings::Get();
        return (v.startup_upscaler != BbSettings::UpscalerOff &&
                !BbSettings::IsSpatial(v.startup_upscaler)) ||
               v.frame_generation.load(std::memory_order_relaxed) != BbSettings::FrameGenOff ||
               bb_env_on("BB_DEBUG_MOTION") || V2Camera::GetMode() == V2Camera::Mode::Verify ||
               bb_env_on("BB_V2_MOTION_LOG") || bb_env("BB_MODS_DIR") != nullptr;
    }();
    // Object motion reads the instance matrices; the camera slots have a reader only with
    // `vectors` (CameraMotion::Enabled() stays true for a menu upscaler switch, not a reader by
    // itself: the switch applies at the next start).
    return vectors || object_motion->Enabled();
}

void Rasterizer::NoteV2Motion(const Pipeline& pipeline, const Shader::Info& stage,
                              const ShaderV2::DescriptorBinding& resource, VAddr address,
                              u64 size, u32 stride, bool table, const u8* table_bytes,
                              u32 table_bytes_size) {
    if (!V2MotionWanted() || stage.sw_stage != Shader::SwStage::Vertex || address == 0 ||
        !memory->IsValidGpuMapping(address, 0)) {
        return;
    }
    const GcnV2::Plan::MotionPlan* plan = pipeline.V2MotionPlan(u32(stage.sw_stage));
    if (plan == nullptr) {
        return;
    }
    const auto is = [&](u32 slot) {
        return slot != GcnV2::Plan::NoSlot &&
               resource.binding == Shader::AbiV2::ResourceBinding(true, slot);
    };
    // Instance matrices feed object motion only: the camera tracker reads the camera slots.
    if (plan->has_instance_matrix && !table && object_motion->Enabled() &&
        is(plan->instance_slot)) {
        v2_motion.instance_address = address;
        v2_motion.instance_size = size;
        // The record of one instance: what the program's index expression shows, else the V#'s
        // stride; a 16-byte-stride constant buffer holds 3x4 matrices of 48 bytes (as the old
        // object motion path assumes for foliage).
        v2_motion.instance_stride = plan->instance_stride != 0 ? plan->instance_stride
                                    : stride >= 48            ? stride
                                    : size % 48 == 0          ? 48
                                                              : 0;
        v2_motion.has_instance = true;
    }
    if (!universal_camera_draw || v2_motion.camera_sent || !plan->Valid()) {
        return;
    }
    // The matrices are copied the way the constant ring copies them, not read through a raw
    // pointer (a page may still be with the GPU). A table's extent is what the program reads;
    // the rest of a 64-byte window is guest memory like any other. Stage A's snapshot of a
    // constant table (BB_V2_STAGEA_TABLES) is what the draw actually saw: the live guest bytes
    // are the constant engine's next dump by now.
    const auto read = [&](u32 offset, u32 bytes, float* destination) {
        if (table_bytes != nullptr && u64(offset) + bytes <= table_bytes_size) {
            std::memcpy(destination, table_bytes + offset, bytes);
            return true;
        }
        if (!table && size < u64(offset) + bytes) {
            return false;
        }
        memory->CopySparseMemory(address + offset, reinterpret_cast<u8*>(destination), bytes);
        return true;
    };
    using Layout = GcnV2::Plan::CameraLayout;
    if (is(plan->camera_slot) && !v2_motion.has_camera) {
        v2_motion.has_camera =
            read(plan->camera_offset, V2Camera::CameraBytes(plan->camera_layout),
                 v2_motion.camera.data());
    }
    if (plan->camera_layout == Layout::View3x4Projection4x4 && is(plan->projection_slot) &&
        !v2_motion.has_projection) {
        v2_motion.has_projection = read(plan->projection_offset, V2Camera::ProjectionBytes,
                                        v2_motion.projection.data());
    }
    const bool ready = plan->camera_layout == Layout::ViewProjection4x4
                           ? v2_motion.has_camera
                           : v2_motion.has_camera && v2_motion.has_projection;
    if (!ready) {
        return;
    }
    v2_motion.camera_sent = true;
    V2Camera::Camera camera;
    const bool ok = plan->camera_layout == Layout::ViewProjection4x4
                        ? V2Camera::FromViewProjection(v2_motion.camera.data(), camera)
                        : V2Camera::FromViewAndProjection(v2_motion.camera.data(),
                                                          v2_motion.projection.data(), camera);
    // BB_V2_MOTION_LOG=1: the plan's camera of the first draws that have one.
    static const bool log = bb_env_on("BB_V2_MOTION_LOG");
    static std::array<u64, 128> logged_programs{};
    static u32 logged = 0;
    if (log && logged < logged_programs.size() &&
        std::find(logged_programs.begin(), logged_programs.begin() + logged, stage.pgm_hash) ==
            logged_programs.begin() + logged) {
        logged_programs[logged++] = stage.pgm_hash;
        std::printf("V2 motion: vs %016llx camera %s slot %u +%u (projection slot %u +%u) -> %s",
                    (unsigned long long)stage.pgm_hash, GcnV2::Plan::CameraLayoutName(plan->camera_layout),
                    plan->camera_slot, plan->camera_offset, plan->projection_slot,
                    plan->projection_offset, ok ? "camera" : "rejected");
        if (ok) {
            std::printf(" proj %.4f %.4f %.5f %.5f", camera.proj[0], camera.proj[1], camera.proj[2],
                        camera.proj[3]);
        }
        std::printf("\n  matrix");
        for (u32 i = 0; i < (plan->camera_layout == GcnV2::Plan::CameraLayout::ViewProjection4x4 ? 16u : 12u); ++i) {
            std::printf(" %.5f", v2_motion.camera[i]);
        }
        std::printf("; instance matrix %d (slot %u +%u stride %u) bones %d (stride %u) procedural %d\n",
                    int(plan->has_instance_matrix), plan->instance_slot, plan->instance_offset,
                    plan->instance_stride, int(plan->has_bone_palette), plan->bone_stride,
                    int(plan->has_procedural_vertex_offset));
    }
    if (!ok) {
        return;
    }
    v2_motion.camera_sent = true;
    v2_motion.camera_relative = !camera.translation_known;
}

} // namespace Vulkan
