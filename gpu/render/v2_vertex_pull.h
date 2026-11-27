// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// BB_V2_READY_VERTEX_PULL, the CPU side: which draws a Ready vertex module may load its fetch
// attributes for itself (spirv_vertex_pull.cpp), and the guest ranges such a draw reads for the
// CPU-write tracker (v2_ready_reads.cpp). The draw then binds no vertex buffers and sets no
// vertex input: the fetch shader's code is all the module needs, not the V#s.
#pragma once

#include <functional>
#include <span>

#include "common/types.h"
#include "shader/v2/spirv/spirv.h"

namespace Shader {
struct Info;
namespace Gcn {
struct FetchShaderData;
struct VertexAttribute;
}
}

namespace Vulkan {
class Pipeline;
class Scheduler;
}

namespace Vulkan::V2VertexPull {

/// BB_V2_READY_VERTEX_PULL=1 (default 0) with BB_V2_READY active: every Ready vertex module
/// pulls its attributes; a PassLight pull draw does too. BB_GAME_VK_DIRECT=verify also selects
/// the pulled form for its ordinary walk (the spans it compares must reach the catalog).
[[nodiscard]] bool Wanted();

/// BB_GAME_VK_DIRECT: the recorder's catalog names only pipelines without a fixed-function vertex
/// input, so a pulled twin of each published Ready pipeline has to exist. The inline draw itself
/// keeps the hardware vertex fetch (Wanted() is false outside a CatalogScope unless
/// BB_V2_READY_VERTEX_PULL=1 was asked for explicitly).
[[nodiscard]] bool CatalogWanted();

/// Makes Wanted() true for the selection that builds a catalog twin (thread-local, one scope
/// around the second selection of the draw; the drawing selection itself stays unpulled).
class CatalogScope {
public:
    CatalogScope() noexcept;
    ~CatalogScope() noexcept;
    CatalogScope(const CatalogScope&) = delete;
    CatalogScope& operator=(const CatalogScope&) = delete;
};

/// Whether this draw's fetch shader can be pulled at all: the switch is on, the mode the stage
/// is specialized for is supported, and every current V# uses a format the decoder covers.
[[nodiscard]] bool CanPull(const Shader::Info& vs, const Shader::Gcn::FetchShaderData& fetch,
                           bool motion_vectors) noexcept;

/// BB_V2_READY_TYPED_PULL (with BB_V2_READY_TYPED_SPEC): the data/number format one pulled
/// attribute decodes with. A typed fetch (TBUFFER) carries it in the instruction; a
/// BUFFER_LOAD_FORMAT_* fetch leaves it to the draw's V#, which the stage state hashes so the
/// folded decoder is selected with the format it was built for. A V# format the typed decoder
/// does not take keeps the generic decoder, still keyed by that format.
void PulledFormat(const Shader::Info& vs, const Shader::Gcn::VertexAttribute& attrib,
                  u8& data_format, u8& num_format) noexcept;

/// The pulled form of a vertex stage state: `in` without vertex inputs, with the fetch shader's
/// attributes as module loads. False (keep the inputs) when CanPull refuses.
[[nodiscard]] bool MakePulled(const Shader::Info& vs, const GcnV2::Spirv::VertexStageInfo& in,
                              GcnV2::Spirv::VertexStageInfo& out);

/// The V# tables and vertex data a pulled (or, with `include_non_pulled`, hardware-vfetch D1)
/// draw reads, from the user data it was recorded with (the tables are already Ready roots; this
/// adds the data). False when a range is unbounded.
[[nodiscard]] bool NoteReads(const Pipeline& pipeline, std::span<const u32> vs_ud,
                             const std::function<void(VAddr, u64)>& note,
                             bool include_non_pulled = false);

/// The Ready gate: every vertex range a pulled draw reads is mapped in the guest page table
/// (true for a pipeline that is not pulled).
[[nodiscard]] bool DataBacked(const Pipeline& pipeline, std::span<const u32> vs_ud);

/// Recording thread, a pulled draw: with dynamic vertex input the state must still be set once
/// in the command buffer; an empty set is recorded only when nothing was set yet (attributes
/// left by an earlier draw are not consumed by the pulled module).
void EnsureVertexInput(Scheduler& scheduler, bool dynamic_input);

/// Recording thread: counts pulled draws, a summary line every 65536.
void NoteDraw();

} // namespace Vulkan::V2VertexPull
