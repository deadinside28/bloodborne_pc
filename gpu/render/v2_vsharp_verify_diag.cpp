// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_vsharp_verify_diag.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/memory.h"
#include "shim/bb_env.h"
#include "shim/bbport_write_log.h"

#ifndef _WIN32
extern "C" {
[[gnu::weak]] void runtime_re_watch_now(std::uint64_t address);
[[gnu::weak]] void runtime_re_watch_report();
}
#endif

namespace Vulkan::VsharpInPlace::Diag {
namespace {

constexpr u32 MaxSnapshotBytes = 64;
constexpr u32 ChunkRingSlots = 16384;
constexpr u32 AllRingSlots = 65536;

struct SnapshotEntry {
    u32 id = 0;
    VAddr address = 0;
    u64 bytes = 0;
    u64 tick = 0;
    BindMeta meta{};
    u32 saved = 0;
    std::array<u8, MaxSnapshotBytes> data{};
};

std::mutex g_mutex;
std::vector<SnapshotEntry> g_ring;
u32 g_next_id = 1;
std::atomic<u64> g_total_changed{0};
std::atomic<u64> g_cross64k_changed{0};
std::atomic<u64> g_tail_only_48b_changed{0};

bool Crosses64K(VAddr address, u64 bytes) {
    return bytes != 0 && (address >> 16) != ((address + bytes - 1) >> 16);
}

void ReadPrefix(Core::MemoryManager& memory, VAddr address, u8* out, u32 len) {
    if (len == 0) {
        return;
    }
    memory.CopySparseMemory(address, out, len);
}

void PrintWordsHex(const char* label, const u8* bytes, u32 len) {
    std::printf("  %s:", label);
    for (u32 off = 0; off < len; off += 4) {
        u32 word = 0;
        std::memcpy(&word, bytes + off, std::min<u32>(4, len - off));
        std::printf(" +%u:%08x", off, word);
    }
    std::printf("\n");
}

} // namespace

Mode GetMode() {
    static const Mode mode = [] {
        const char* value = bb_env("BB_V2_VSHARP_VERIFY_WATCH");
        if (!value || !*value || std::strcmp(value, "0") == 0 ||
            std::strcmp(value, "off") == 0) {
            return Mode::Off;
        }
        return std::strcmp(value, "chunk") == 0 ? Mode::ChunkCrossing : Mode::All;
    }();
    return mode;
}

bool Enabled() {
    static const bool on = GetMode() != Mode::Off;
    return on;
}

u32 CaptureSnapshot(Core::MemoryManager& memory, VAddr address, u64 bytes, u64 tick,
                    const BindMeta& meta) {
    const Mode mode = GetMode();
    if (mode == Mode::Off || address == 0 || bytes == 0) {
        return 0;
    }
    if (mode == Mode::ChunkCrossing && !Crosses64K(address, bytes)) {
        return 0;
    }
    const u32 saved = u32(std::min<u64>(bytes, MaxSnapshotBytes));
    std::array<u8, MaxSnapshotBytes> tmp{};
    ReadPrefix(memory, address, tmp.data(), saved);

    std::scoped_lock lk{g_mutex};
    if (g_ring.empty()) {
        g_ring.resize(mode == Mode::ChunkCrossing ? ChunkRingSlots : AllRingSlots);
    }
    u32 id = g_next_id++;
    if (id == 0) {
        id = g_next_id++;
    }
    SnapshotEntry& slot = g_ring[id & u32(g_ring.size() - 1)];
    slot.id = id;
    slot.address = address;
    slot.bytes = bytes;
    slot.tick = tick;
    slot.meta = meta;
    slot.saved = saved;
    slot.data = tmp;
    return id;
}

void OnChanged(Core::MemoryManager& memory, VAddr address, u64 bytes, u64 tick, u32 diag_id) {
    if (!Enabled()) {
        return;
    }
    const Mode mode = GetMode();
    if (mode == Mode::ChunkCrossing && !Crosses64K(address, bytes)) {
        return;
    }

    SnapshotEntry snap{};
    bool have_snap = false;
    if (diag_id != 0) {
        std::scoped_lock lk{g_mutex};
        if (!g_ring.empty()) {
            const SnapshotEntry& candidate = g_ring[diag_id & u32(g_ring.size() - 1)];
            if (candidate.id == diag_id && candidate.address == address) {
                snap = candidate;
                have_snap = true;
            }
        }
    }

    const u32 now_len = u32(std::min<u64>(bytes, MaxSnapshotBytes));
    std::array<u8, MaxSnapshotBytes> after{};
    ReadPrefix(memory, address, after.data(), now_len);

    u32 first_diff = 0;
    u32 last_diff = 0;
    bool found_diff = false;
    if (have_snap) {
        const u32 cmp_len = std::min(snap.saved, now_len);
        for (u32 i = 0; i < cmp_len; ++i) {
            if (snap.data[i] != after[i]) {
                if (!found_diff) {
                    first_diff = i;
                    found_diff = true;
                }
                last_diff = i;
            }
        }
    }

    g_total_changed.fetch_add(1, std::memory_order_relaxed);
    if (Crosses64K(address, bytes)) {
        g_cross64k_changed.fetch_add(1, std::memory_order_relaxed);
    }
    if (bytes == 48 && have_snap && found_diff && first_diff >= 36) {
        g_tail_only_48b_changed.fetch_add(1, std::memory_order_relaxed);
    }

    static std::atomic<u32> prints{0};
    if (prints.fetch_add(1, std::memory_order_relaxed) < 32) {
        const u64 c0 = address >> 16;
        const u64 c1 = bytes != 0 ? (address + bytes - 1) >> 16 : c0;
        std::printf("V# verify diag: addr=%#llx+%llu chunk64k=%#llx..%#llx eop_tick=%llu",
                    (unsigned long long)address, (unsigned long long)bytes,
                    (unsigned long long)(c0 << 16), (unsigned long long)(c1 << 16),
                    (unsigned long long)tick);
        if (have_snap) {
            std::printf(" bind_tick=%llu pgm=%#018llx stage=%u desc=%u stride=%u records=%u "
                        "sharp_size=%llu",
                        (unsigned long long)snap.tick,
                        (unsigned long long)snap.meta.pgm_hash, snap.meta.sw_stage,
                        snap.meta.desc_index, snap.meta.stride, snap.meta.num_records,
                        (unsigned long long)snap.meta.sharp_size);
        }
        std::printf("\n");
        if (have_snap && found_diff) {
            std::printf("  diff bytes=[%u..%u] (watch_addr=%#llx)\n", first_diff, last_diff,
                        (unsigned long long)(address + first_diff));
            PrintWordsHex("before", snap.data.data(), snap.saved);
            PrintWordsHex("after ", after.data(), now_len);
        } else if (have_snap) {
            std::printf("  diff beyond saved %u bytes (size=%llu)\n", snap.saved,
                        (unsigned long long)bytes);
        } else {
            PrintWordsHex("after (no snap)", after.data(), now_len);
        }
        std::fflush(stdout);
        BbWriteLog::DumpRange(address, bytes);
    }

    // Arm on the first differing byte if known; otherwise for a 64-KiB crossing range watch the
    // second chunk's first bytes (usually the tail written by the neighbour), or the start.
    VAddr target = address;
    if (found_diff) {
        target = address + first_diff;
    } else if (Crosses64K(address, bytes)) {
        target = ((address >> 16) + 1) << 16;
    }
#ifndef _WIN32
    if (runtime_re_watch_now) {
        runtime_re_watch_now(target);
    }
#endif
}

void ReportSummary(bool force) {
    if (!Enabled()) {
        return;
    }
    const u64 total = g_total_changed.load(std::memory_order_relaxed);
    if (total > 0) {
        std::printf("  V# verify diag: %llu changed (%llu crossing 64 KiB, %llu 48B tail-only +36..+47)\n",
                    (unsigned long long)total,
                    (unsigned long long)g_cross64k_changed.load(std::memory_order_relaxed),
                    (unsigned long long)g_tail_only_48b_changed.load(std::memory_order_relaxed));
    }
    if (force) {
#ifndef _WIN32
        if (runtime_re_watch_report) {
            runtime_re_watch_report();
        }
#endif
        std::fflush(stdout);
    }
}

} // namespace Vulkan::VsharpInPlace::Diag
