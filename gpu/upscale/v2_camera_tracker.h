// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the camera of any game, read from the buffer its G-buffer vertex program multiplies
// POS0 by (the v2 motion plan, shader/v2/plan/motion_plan.h), not from Bloodborne's 864-byte
// scene constants. Pure functions without Vulkan: tests/test_v2_universal_motion.cpp checks them.
//
// BB_V2_UNIVERSAL_CAMERA=1 (default): the camera of games without the 864-byte buffer comes from
// the plan; Bloodborne keeps its own. =verify: both are read and the reprojection of a frustum
// is compared (CameraMotion::CommitFrameCamera). =0: off.
#pragma once

#include <array>

#include "common/types.h"
#include "shader/v2/plan/motion_plan.h"

namespace Vulkan::V2Camera {

enum class Mode { Off, On, Verify };

/// BB_V2_UNIVERSAL_CAMERA, read once.
Mode GetMode() noexcept;

/// A camera in CameraMotion's convention: clip = (xs x, ys y, zs z + zo, z) of the view-space
/// point, `view` a 3x4 world-to-view matrix (rows [R | t], column vectors).
struct Camera {
    std::array<float, 12> view{};
    std::array<float, 12> inv_view{};
    std::array<float, 4> proj{}; ///< x scale, y scale, z scale, z offset
    bool valid = false;
    /// The view has a translation. A camera-relative engine (Bloodborne's G-buffer program)
    /// multiplies positions that already have the camera subtracted: the matrix is a rotation
    /// and a projection, the camera's position is somewhere else, and motion made of it would
    /// miss every translation of the camera.
    bool translation_known = false;
};

/// Bytes the plan's camera reads from its buffers: the matrix at camera_offset (48 for a
/// 3x4 view, 64 for a 4x4 view-projection) and, for a view + projection, 64 at projection_offset.
[[nodiscard]] u32 CameraBytes(GcnV2::Plan::CameraLayout layout) noexcept;
inline constexpr u32 ProjectionBytes = 64;

/// A camera from a world-to-view 3x4 (12 floats) and a perspective 4x4 (16 floats, row-major;
/// column-vector or row-vector form, w = +-z). False if either is not what a camera looks like.
bool FromViewAndProjection(const float* view, const float* projection, Camera& out) noexcept;

/// A camera from a world-to-clip 4x4 (16 floats) of a rigid view and a perspective projection.
bool FromViewProjection(const float* view_projection, Camera& out) noexcept;

/// Largest difference, in pixels, of the motion and of the position of frustum points between two
/// sources of the same pair of frames (`a_*` and `b_*`: this frame's and last frame's camera).
/// When either source lacks a translation both are compared as rotations and projections.
float MaxReprojectionError(const Camera& a_current, const Camera& a_previous,
                           const Camera& b_current, const Camera& b_previous, float width,
                           float height) noexcept;

/// The last committed scene camera in the world, for the mods SDK (docs/mods/lua.md's
/// `bine.camera_position()`/`bine.camera_forward()`): CameraMotion::CommitFrameCamera publishes
/// it after it picks the pass whose depth the frame uses. The render thread writes, Lua reads;
/// no lock, the values are a coherent-enough snapshot of one camera (a one-frame delay against
/// the draw that runs now is expected). False before the first scene camera.
void SetWorldCamera(const float position[3], const float forward[3]) noexcept;
void ClearWorldCamera() noexcept;
[[nodiscard]] bool WorldCamera(float position[3], float forward[3]) noexcept;

} // namespace Vulkan::V2Camera
