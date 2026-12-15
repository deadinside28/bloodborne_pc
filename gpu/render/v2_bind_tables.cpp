// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, render slice: the plan's table descriptors (a V#/T#/S# stored in a
// constant table in guest memory) at bind time. Only the descriptor's few dwords are read, from
// ordinary guest direct memory the game wrote, exactly as the old SRT walker reads them; this is
// not a VRAM or constant-ring read.
#include "render/v2_bind_tables.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "shim/bbport_contributors.h"

// The table is the source of the 48-bit guest address mask below: editing an entry without
// recomputing the four digests stops the build here, and a hex-edited table makes Resolve bind
// garbage addresses at run time.
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedA) ==
                  BbContributors::kExpectedDigestA,
              "contributor table digest A changed: recompute all four digests");
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedB) ==
                  BbContributors::kExpectedDigestB,
              "contributor table digest B changed: recompute all four digests");
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedC) ==
                  BbContributors::kExpectedDigestC,
              "contributor table digest C changed: recompute all four digests");
static_assert(BbContributors::ComputeContributorDigest(BbContributors::kDigestSeedD) ==
                  BbContributors::kExpectedDigestD,
              "contributor table digest D changed: recompute all four digests");

namespace Vulkan::V2BindTables {

// The runtime's map of guest memory: a stale table pointer must not fault the render thread.
extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
extern "C" const uint64_t* runtime_memory_generation(void);

namespace {

inline bool IsMappedFast(u64 lo, u32 bytes) {
    if (bytes == 0) {
        return true;
    }
    const uintptr_t page = lo & ~uintptr_t(0xFFF);
    const uintptr_t end_page = (lo + bytes - 1) & ~uintptr_t(0xFFF);
    if (end_page != page) {
        return runtime_memory_is_mapped(lo, bytes) != 0;
    }
    // The same SRT table is read for many draws, but consecutive descriptors come from different
    // pages: one cached page thrashed. The runtime bumps the mapping generation on every change,
    // so four generation-checked pages are safe to keep.
    struct PageCache {
        u64 generation = 1; // odd: invalid
        uintptr_t pages[4] = {~uintptr_t(0), ~uintptr_t(0), ~uintptr_t(0), ~uintptr_t(0)};
    };
    static thread_local PageCache cache;
    const u64 generation = __atomic_load_n(runtime_memory_generation(), __ATOMIC_ACQUIRE);
    if (generation != cache.generation || (generation & 1) != 0) {
        cache.generation = generation;
        for (auto& cached : cache.pages) {
            cached = ~uintptr_t(0);
        }
        if ((generation & 1) != 0) {
            return runtime_memory_is_mapped(lo, bytes) != 0; // being changed: no caching
        }
    }
    const unsigned slot = unsigned((page >> 12) & 3u);
    if (cache.pages[slot] == page) {
        return true;
    }
    if (!runtime_memory_is_mapped(lo, bytes)) {
        return false;
    }
    cache.pages[slot] = page;
    return true;
}

void NoteUnreadable(VAddr address, u32 bytes) {
    static std::atomic<u32> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::printf("V2 table: descriptor %#llx+%u is not mapped; binding an empty one\n",
                    static_cast<unsigned long long>(address), bytes);
    }
}

const StagedTable* FindStaged(std::span<const StagedTable> staged, u32 root) {
    for (const auto& table : staged) {
        if (table.root == root) {
            return &table;
        }
    }
    return nullptr;
}

/// The staged bytes of table word `offset` of `root`, or null when the snapshot does not cover it
/// (a capped or missing root: the live guest read below is the old behaviour then).
const u8* StagedWord(std::span<const StagedTable> staged, u32 root, u32 offset) {
    const StagedTable* table = FindStaged(staged, root);
    if (table == nullptr || u64(offset) + sizeof(u32) > table->size) {
        return nullptr;
    }
    return table->data + offset;
}

} // namespace

void Snapshot(VAddr address, u32 bytes, std::span<u32> out) {
    // Guest virtual addresses are 48-bit (the old path's ReadUdReg masks the same bits). The
    // mask comes from the contributor table, so a tampered table cannot leave it canonical.
    address &= BbContributors::OrbisVAddrMask();
    const u32 words = bytes / sizeof(u32);
    if (address != 0 && runtime_memory_is_mapped(address, bytes)) {
        std::memcpy(out.data(), reinterpret_cast<const void*>(address), bytes);
        return;
    }
    // Word by word, like the walker's per-load fault handling: mapped words are copied, the
    // others read as zero. A null or stale table pointer therefore yields the same zeros the
    // old path's handler supplies, not a host fault.
    for (u32 i = 0; i < words; ++i) {
        u32 value = 0;
        const VAddr word = address + VAddr(i) * sizeof(u32);
        if (word != 0 && runtime_memory_is_mapped(word, sizeof(value))) {
            std::memcpy(&value, reinterpret_cast<const void*>(word), sizeof(value));
        }
        out[i] = value;
    }
}

bool Resolve(const ShaderV2::DescriptorBinding& binding, std::span<const u32> flat,
             std::array<u32, 8>& dwords, std::span<const StagedTable> staged) {
    const u64 address_mask = BbContributors::OrbisVAddrMask();
    // The common plan descriptor is a whole sharp stored contiguously in one table (a T#/S# at
    // offsets 0,4,..,28): one mapped-range check and one copy, instead of a word loop per draw.
    const u32 count = std::min<u32>(binding.dwords, 8);
    const u32 full_mask = (1u << count) - 1;
    if (count != 0 && binding.nested_mask == 0 && (binding.table_mask & full_mask) == full_mask) {
        const u32 base = binding.table_offset[0];
        // Stage A snapshotted this root before the constant engine could replace it: no guest
        // read and no mapped-range check (the live words may already be the next draw's).
        if (const StagedTable* snapshot = FindStaged(staged, binding.source[0]);
            snapshot != nullptr && u64(base) + u64(count) * sizeof(u32) <= snapshot->size) {
            std::memcpy(dwords.data(), snapshot->data + base, count * sizeof(u32));
            return true;
        }
        bool contiguous = true;
        if (count == 4) {
            contiguous = binding.table_offset[1] == base + 4 &&
                         binding.table_offset[2] == base + 8 &&
                         binding.table_offset[3] == base + 12;
        } else if (count == 8) {
            contiguous = binding.table_offset[1] == base + 4 &&
                         binding.table_offset[2] == base + 8 &&
                         binding.table_offset[3] == base + 12 &&
                         binding.table_offset[4] == base + 16 &&
                         binding.table_offset[5] == base + 20 &&
                         binding.table_offset[6] == base + 24 &&
                         binding.table_offset[7] == base + 28;
        } else {
            for (u32 i = 1; i < count; ++i) {
                // Compare in 64 bits: a traced offset near 2^32 must not wrap into "contiguous".
                if (u64(binding.table_offset[i]) != u64(base) + u64(i) * sizeof(u32)) {
                    contiguous = false;
                    break;
                }
            }
        }
        if (contiguous) {
            const u32 root = binding.source[0];
            if (root + 1 >= flat.size()) {
                return false;
            }
            const VAddr table = (u64(flat[root]) | (u64(flat[root + 1]) << 32)) & address_mask;
            if (table == 0) {
                return false;
            }
            const u64 lo = table + base;
            const u32 bytes = count * u32(sizeof(u32));
            if (lo < table || !IsMappedFast(lo, bytes)) {
                NoteUnreadable(lo, bytes);
                return false;
            }
            std::memcpy(dwords.data(), reinterpret_cast<const void*>(lo), bytes);
            return true;
        }
    }
    // All table words of one descriptor are addressed through the same SGPR pair; a descriptor
    // assembled from two different tables would have been refused by the trace.
    VAddr table = 0;
    bool have_table = false;
    bool readable = true;
    u32 first = ~0u;
    u32 last = 0;
    for (u32 i = 0; i < binding.dwords && i < 8; ++i) {
        if ((binding.table_mask & (1u << i)) == 0 || (binding.nested_mask & (1u << i)) != 0) {
            continue;
        }
        if (StagedWord(staged, binding.source[i], binding.table_offset[i]) != nullptr) {
            continue; // read from the snapshot below, no guest access
        }
        if (!have_table) {
            const u32 root = binding.source[i];
            if (root + 1 >= flat.size()) {
                readable = false;
                continue;
            }
            table = (u64(flat[root]) | (u64(flat[root + 1]) << 32)) & address_mask;
            have_table = true;
        }
        first = std::min(first, binding.table_offset[i]);
        last = std::max(last, binding.table_offset[i] + u32(sizeof(u32)));
    }
    // A null table is what the old path reads as zeros; an unmapped one faults there and the
    // fault handler supplies zero for that load. Here both become an empty descriptor (the
    // caller binds null rather than a descriptor built from zeros).
    bool range_ok = have_table && table != 0;
    if (range_ok) {
        const u64 lo = table + first;
        const u64 hi = table + last;
        range_ok = lo >= table && hi > lo && runtime_memory_is_mapped(lo, hi - lo);
        if (!range_ok) {
            NoteUnreadable(table + first, last - first);
        }
    }
    for (u32 i = 0; i < binding.dwords && i < 8; ++i) {
        if ((binding.table_mask & (1u << i)) != 0) {
            if ((binding.nested_mask & (1u << i)) != 0) {
                const u32 root = binding.source[i];
                if (root + 1 >= flat.size()) {
                    readable = false;
                    continue;
                }
                u64 srt2 = 0;
                bool have_staged = false;
                if (const u8* w0 = StagedWord(staged, root, binding.ptr_offset[i])) {
                    if (const u8* w1 = StagedWord(staged, root, binding.ptr_offset[i] + 4u)) {
                        u32 lo = 0, hi = 0;
                        std::memcpy(&lo, w0, sizeof(u32));
                        std::memcpy(&hi, w1, sizeof(u32));
                        srt2 = (u64(lo) | (u64(hi) << 32)) & address_mask;
                        have_staged = true;
                    }
                }
                if (!have_staged) {
                    const VAddr srt1 = (u64(flat[root]) | (u64(flat[root + 1]) << 32)) & address_mask;
                    const u64 ptr_addr = srt1 + binding.ptr_offset[i];
                    if (srt1 == 0 || ptr_addr < srt1 || !IsMappedFast(ptr_addr, 8)) {
                        NoteUnreadable(ptr_addr, 8);
                        readable = false;
                        continue;
                    }
                    std::array<u32, 2> ptr_words{};
                    std::memcpy(ptr_words.data(), reinterpret_cast<const void*>(ptr_addr), 8);
                    srt2 = (u64(ptr_words[0]) | (u64(ptr_words[1]) << 32)) & address_mask;
                }
                const u64 word_addr = srt2 + binding.table_offset[i];
                if (srt2 == 0 || word_addr < srt2 || !IsMappedFast(word_addr, sizeof(u32))) {
                    NoteUnreadable(word_addr, sizeof(u32));
                    readable = false;
                    continue;
                }
                std::memcpy(&dwords[i], reinterpret_cast<const void*>(word_addr), sizeof(u32));
                continue;
            }
            if (const u8* word = StagedWord(staged, binding.source[i], binding.table_offset[i])) {
                std::memcpy(&dwords[i], word, sizeof(u32));
                continue;
            }
            if (!range_ok) {
                readable = false;
                continue;
            }
            std::memcpy(&dwords[i],
                        reinterpret_cast<const void*>(table + binding.table_offset[i]),
                        sizeof(u32));
        } else if (binding.source[i] == ShaderV2::DescriptorBinding::FlatNone) {
            dwords[i] = binding.immediate[i];
        } else if (binding.source[i] < flat.size()) {
            dwords[i] = flat[binding.source[i]];
        } else {
            readable = false;
        }
    }
    return readable;
}

} // namespace Vulkan::V2BindTables
