// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport BB_V2_FLAT_STATS=1 (diagnostics): how a v2 stage's flat user-data record reached stage B.
// Stage A copies it into the constant ring once per packet; stage B either binds that copy
// (ring_hits) or falls back to a stream copy. The miss counters say which half broke: stage A
// never pushed a record (staged/stage_full) or stage B did not find it (no_ring_stage/no_entry).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "shim/bb_env.h"
#include "shim/bbport_toggles.h"

namespace Vulkan::V2FlatStats {

inline std::atomic<u64> staged{0};        ///< stage A: records put into the constant ring
inline std::atomic<u64> reused{0};        ///< stage A: records an earlier packet's ring copy served
inline std::atomic<u64> stage_pending{0}; ///< stage A: records left to a resolve worker
inline std::atomic<u64> stage_full{0};    ///< stage A: the ring had no room
inline std::atomic<u64> ring_hits{0};     ///< stage B: bound the ring copy
inline std::atomic<u64> no_ring_stage{0}; ///< stage B: the packet carried no ring bindings
inline std::atomic<u64> no_entry{0};      ///< stage B: ring bindings, but no flat entry for it

inline bool Enabled() {
    static const bool on = bb_env_on("BB_V2_FLAT_STATS");
    return on;
}

/// Called from stage B: prints the counters once per 5 s while enabled.
inline void Report() {
    if (!Enabled()) {
        return;
    }
    static std::atomic<uint64_t> last{0};
    const u64 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    u64 before = last.load(std::memory_order_relaxed);
    if (now - before < 5 || !last.compare_exchange_strong(before, now)) {
        return;
    }
    std::printf("V2 flat (5 s): staged %llu, reused %llu, pending %llu, ring full %llu; ring hits "
                "%llu, no ring stage %llu, no entry %llu\n",
                (unsigned long long)staged.exchange(0), (unsigned long long)reused.exchange(0),
                (unsigned long long)stage_pending.exchange(0),
                (unsigned long long)stage_full.exchange(0),
                (unsigned long long)ring_hits.exchange(0),
                (unsigned long long)no_ring_stage.exchange(0),
                (unsigned long long)no_entry.exchange(0));
}

} // namespace Vulkan::V2FlatStats
