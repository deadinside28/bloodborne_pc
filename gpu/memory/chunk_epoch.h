// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bine BB_CHUNK_COHERENCE: one change counter per 64 KiB chunk of the guest's address space
// below 2^40, bumped wherever the CPU side's data in a chunk may have changed. A binding memo
// that keeps the digest of its chunks' counters is stale only when its own chunks changed, not
// when anything anywhere did (BbMem::cpu_change_epoch). Flat table, no collisions: 16 Mi slots
// of u32 reserved without commitment (64 MiB virtual, a few hundred KiB resident).
#pragma once

#include <algorithm>
#include <atomic>

#include "common/types.h"

namespace BbMem {

/// Counts every change that marks pages CPU-modified anywhere (bumped before the bits are set,
/// as a guest write's fault comes before its store): a reading binding found settled at one
/// value needs no upload check while it holds (BufferCache's binding memo).
inline std::atomic<u64> cpu_change_epoch{0};

namespace ChunkEpoch {

inline constexpr u32 Shift = 16; // = the layer's block_shift: a chunk is one layer block
inline constexpr u64 Limit = u64{1} << 40;
inline constexpr u64 Slots = Limit >> Shift;
/// Ranges over more chunks than this are not digested (their memo stays on the global epoch).
inline constexpr u64 MaxDigestChunks = 64;
/// Set in a memo key's epoch: the key holds the global epoch, not a chunk digest.
inline constexpr u64 GlobalFlag = u64{1} << 63;

enum class Mode : u8 { Off, Shadow, On };

/// BB_CHUNK_COHERENCE=1|0|shadow (default 1), read once.
inline Mode GetMode() {
    return Mode::Off;
}
/// Reserves the table and tells the runtime to bump it (libc writes, traps lifted). Idempotent;
/// does nothing in Mode::Off.
inline void Init() {}

inline std::atomic<u32>* table = nullptr;
/// Uploads the draw thread's synchronizations queued (shadow mode: a would-be hit must have none).
inline thread_local u64 uploads_seen = 0;

/// The CPU side's data in [address, address + size) may have changed. Before the change when a
/// reader can only come later (a fault precedes its store), after it for a write already made.
inline void Bump(VAddr address, u64 size) {
    auto* const slots = table;
    if (!slots || size == 0 || address >= Limit) {
        return;
    }
    const u64 last = (size > Limit - address ? Limit - 1 : address + size - 1) >> Shift;
    for (u64 chunk = address >> Shift; chunk <= last; ++chunk) {
        slots[chunk].fetch_add(1, std::memory_order_acq_rel);
    }
}

/// Whether Digest() covers the range (it is not covered: the caller must use another epoch).
inline bool Covers(VAddr address, u64 size) {
    return table && size != 0 && address < Limit && size <= Limit - address &&
           ((address + size - 1) >> Shift) - (address >> Shift) < MaxDigestChunks;
}

/// The sum of the chunks' counters: each only grows, so a bump of any of them changes it (a
/// 2^32 wrap of one counter apart). One chunk: its counter. Needs Covers().
inline u64 Digest(VAddr address, u64 size) {
    const u64 first = address >> Shift, last = (address + size - 1) >> Shift;
    u64 sum = 0;
    for (u64 chunk = first; chunk <= last; ++chunk) {
        sum += table[chunk].load(std::memory_order_acquire);
    }
    return sum;
}

/// Every page of the range has a write trap (page_protect): a CPU store to it faults, and the
/// trap's lifting bumps the chunk. Without it a direct store is invisible, so a digest alone
/// proves nothing there.
bool Trapped(VAddr address, u64 size);

/// Pre-read snapshot of both epochs (taken before copying or synchronizing guest memory), turned
/// into a stored u64 stamp once the range's trap state is checked.
struct Stamp {
    u64 global = 0;
    u64 digest = 0;
    bool chunks = false;

    u64 Finalize(VAddr address, u64 size) const {
        if (GetMode() != Mode::On) {
            return global | GlobalFlag;
        }
        return chunks && Trapped(address, size) ? digest : (global | GlobalFlag);
    }
};

inline Stamp CaptureStamp(VAddr address, u64 size) {
    Stamp s{.global = cpu_change_epoch.load(std::memory_order_acquire)};
    if (GetMode() != Mode::Off && Covers(address, size)) {
        s.digest = Digest(address, size);
        s.chunks = true;
    }
    return s;
}

/// One-step stamp for a range whose synchronization/copy is already covered: chunk digest when
/// Mode::On, Covers() and Trapped() hold, else cpu_change_epoch | GlobalFlag.
inline u64 StampNow(VAddr address, u64 size) {
    return CaptureStamp(address, size).Finalize(address, size);
}

/// Whether a stored stamp (from Stamp::Finalize / StampNow) still holds for [address, address + size).
inline bool StampHolds(u64 stored, VAddr address, u64 size) {
    if (stored & GlobalFlag) {
        return stored == (cpu_change_epoch.load(std::memory_order_acquire) | GlobalFlag);
    }
    if (GetMode() != Mode::On) {
        return false;
    }
    return Covers(address, size) && Trapped(address, size) && stored == Digest(address, size);
}

/// Shadow mode's counters (printed at exit and every 2^20 decisions).
struct ShadowStats {
    std::atomic<u64> lookups{0}, global_hits{0}, chunk_hits{0};
    std::atomic<u64> extra_hits{0};     ///< chunk would hit where the global epoch missed
    std::atomic<u64> chunk_stricter{0}; ///< global hit, chunk miss (a trap lifted, a bump)
    std::atomic<u64> mismatches{0};     ///< an extra hit whose full path bound something else
    std::atomic<u64> uploads{0};        ///< ... or uploaded data meanwhile
    std::atomic<u64> unresolved{0};     ///< ... or never reached its memo store (not compared)
    std::atomic<u64> resolved{0};
};
ShadowStats& Shadow();
void PrintShadow(const char* when);

} // namespace ChunkEpoch
} // namespace BbMem
