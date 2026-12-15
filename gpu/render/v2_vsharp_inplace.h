// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: BB_V2_VSHARP_INPLACE — the v2 module reads a read-only V# where the game's memory is
// (the device address of the imported guest chunk), instead of a copy in the constant ring.
//
// The console's contract: a shader reads memory when it runs, and the game does not write what
// the GPU has not read yet (its EOP/EOS labels gate reuse). Our labels are honest (signalled
// after the GPU ran the work), so a read in place is as correct as on the console. What stays
// checked per binding is what is ours, not the game's: (а) a VRAM copy of the range holds newer
// data, (б) one of our own GPU writes over it is queued. What falls away is the ring copy and the
// per-binding proof of BB_GNM_DIRECT_CONSTS (slab wrap distance, tick-free chunks) — the copy was
// a safety net, not a requirement.
//
//   =1       bind in place
//   =verify  the same, and check the contract: the bytes of every V# read in place are hashed
//            when the draw is recorded and again once the GPU ran its tick; the pages of a
//            range that changed in between take the normal bind/copy path for the rest of the
//            run. A lower bound, not a proof: a read whose packet lands in a later tick than
//            the one it was armed for can be checked too early (and counts as verified).
#pragma once

#include <cstdint>
#include <functional>

#include "common/types.h"
#include "render/v2_vsharp_verify_diag.h"

namespace Core {
class MemoryManager;
}

namespace VideoCore {
class BufferCache;
struct Buffer;
} // namespace VideoCore

namespace Vulkan::VsharpInPlace {

enum class Mode : std::uint8_t {
    Off = 0,
    On = 1,
    Verify = 2,
};

[[nodiscard]] Mode GetMode();
/// Whether a V# may be bound where the game's memory is (on, or verify).
[[nodiscard]] bool Enabled();
/// Whether the console's write contract is checked (BB_V2_VSHARP_INPLACE=verify).
[[nodiscard]] bool Verify();

/// Why a V# a draw reads is not bound where the game's memory is (one count per binding).
enum class Refusal : std::uint8_t {
    None = 0,     ///< bound in place
    Mirror,       ///< (а) part of the range is current in a VRAM copy
    PendingWrite, ///< (б) one of our own GPU writes over the range is still queued
    GpuModified,  ///< a GPU write of the range has not been seen done: its data may be elsewhere
    NoSource,     ///< not whole in one imported guest chunk (not direct memory, or split)
    NotWhole,     ///< the V# reaches past its mapping (the copy is clamped) or is absurdly large
    Unaligned,    ///< its chunk offset cannot be expressed as the descriptor's offset
    Written,      ///< the plan writes, stores or atomically updates it
    Formatted,    ///< the plan reads it through a data format (a texel buffer path)
    Fallback,     ///< verify caught the game rewriting it before the GPU read it
    Count,
};
void NoteRefusal(Refusal refusal);

enum class ClassKind : std::uint8_t {
    Writable = 0,
    Formatted = 1,
    Null = 2,
};
/// Per-class outcome: `in_place` = bound in guest memory (or zeroed without copy for Null);
/// `vram_mirror` = served from VRAM mirror or detiled image copy without stream copy.
void NoteClassOutcome(ClassKind kind, bool in_place, bool vram_mirror = false);
void NoteTcsFactorElided(u32 count = 1);

/// Stage A: [address, address + size) is whole in one imported guest chunk the GPU may read, and
/// nothing of ours (a VRAM copy, a queued write) is newer. Fills `buffer`/`offset` (chunk
/// relative) when true; counts the refusal otherwise. `alignment` is what the descriptor's offset
/// needs (an unaligned chunk offset would bind null on stage B, not the copy).
[[nodiscard]] bool Resolve(VideoCore::BufferCache& cache, VAddr address, u64 size,
                           bool pending_write, u64 alignment, const VideoCore::Buffer** buffer,
                           u64* offset);

/// Whether verify found the game rewriting the bytes a V# reads in place before the GPU read
/// them: such a range takes the normal bind/copy path again.
[[nodiscard]] bool IsFallback(VAddr address, u64 size);

/// Stage A, verify: the bytes this draw reads. Once the GPU has run `tick` they are hashed again;
/// a difference means the bytes changed before that check — before the GPU read them, or after
/// (the check cannot tell). The range is reported and takes the normal bind/copy path from then
/// on. A lower bound, not a proof: a read whose packet lands in a later tick than `tick` can be
/// hashed before the GPU reads it and then counts as verified.
void NoteRead(Core::MemoryManager& memory, VAddr address, u64 size, u64 tick,
              const std::function<void(std::function<void()>)>& signal_after_gpu,
              const Diag::BindMeta& meta = {});

/// The bindings' outcome so far (its own 5 s window; `force` prints the final line at exit).
void Report(bool force = false);

} // namespace Vulkan::VsharpInPlace
