// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport renderer, v2 draw series census (BB_V2_SERIES_CENSUS=1): the distribution of runs of
// table draws whose recording state is identical and why a run ends. It decides whether merging
// consecutive draws into one vkCmdDrawIndexedIndirect is worth building for a scene.
#pragma once

#include "common/types.h"

namespace Vulkan::V2Series {

/// BB_V2_SERIES_CENSUS=1: count the runs of table draws that a series could merge.
[[nodiscard]] bool CensusEnabled();

/// One draw as the census sees it: every field that must match between two draws of a series.
struct Draw {
    bool table = false;       ///< the pipeline reads its row (BB_V2_TABLE)
    bool pass_begins = false; ///< the render pass begins at this draw
    bool barrier = false;     ///< a barrier is recorded before this draw
    bool push = false;        ///< the draw pushes bindless/mod data (offset 128)
    u64 pipeline = 0;         ///< VkPipeline
    u64 dynamic = 0;          ///< every dynamic-state value
    u64 descriptors = 0;      ///< set-0 writes, stream/ring contents by bytes
    u64 vertices = 0;         ///< vertex buffers: handle, offset, size, stride
    u64 index = 0;            ///< the bound index buffer and its offset
    u64 push_data = 0;        ///< the bindless/mod push blocks
    bool oversized = false;   ///< a stream range too large to compare by content
};

/// The drawing thread, once per recorded draw. `frame`: BbStats::gpu_frames.
void Note(const Draw& draw, u64 frame);

/// A recorded draw the census does not describe (indirect, a dispatch): it ends a run.
void NoteOther();

} // namespace Vulkan::V2Series
