// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_ready_flat.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <utility>

#include "buffers/buffer_cache.h"
#include "gcn/sharps.h"
#include "layer/bblayer_gpu_memory.h"
#include "render/pipeline.h"
#include "render/shader_v2.h"
#include "render/v2_bind_tables.h"
#include "render/v2_ready.h"
#include "render/v2_ready_ce_ring.h"
#include "shader/abi_v2/ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "shader/frontend/fetch_shader.h"
#include "shim/bbport_toggles.h"

namespace Vulkan::V2Ready {
namespace {
using Shader::AbiV2::ReadyFlatArgs;
using Shader::AbiV2::ReadyFlatBufferSlot;

constexpr u32 RowBytesPlain = sizeof(ReadyFlatArgs);
/// BB_V2_READY_TYPED_HW: the row carries the pulled-attribute array at
/// ReadyFlatPullAttrRowOffset; the bytes between the flat block and the array stay zero.
constexpr u32 RowBytesTypedHw =
    Shader::AbiV2::ReadyFlatPullAttrRowOffsetSingle +
    Shader::AbiV2::ReadyFlatPullAttrCount * u32(sizeof(Shader::AbiV2::ReadyFlatPullAttr));
constexpr u32 RowBytesNestedSrt = RowBytesTypedHw + u32(sizeof(Shader::AbiV2::ReadyFlatExtArgs));
constexpr u32 RowAlign = 64;
constexpr u32 SlabRows = 128;
static_assert(RowBytesPlain == 512);
static_assert(RowBytesTypedHw == 960);
static_assert(RowBytesNestedSrt == 1344);
static_assert(((RowBytesPlain * SlabRows) % RowAlign) == 0);
static_assert(((RowBytesTypedHw * SlabRows) % RowAlign) == 0);
static_assert(((RowBytesNestedSrt * SlabRows) % RowAlign) == 0);
/// The window a small range is resolved in. Root SRTs and constant buffers are bump allocations
/// of a few dozen bytes in one large source; resolving their whole 1 MiB window once turns
/// thousands of per-allocation resolutions into one per window.
constexpr u64 WindowBytes = u64{1} << 20;
constexpr u32 WindowSets = 256; ///< two-way: 512 windows
constexpr u32 LargeSets = 128;  ///< two-way: 256 exact ranges for V# buffers above a window

/// The row stride this process allocates: the typed-hw row only when the switch is on, so the
/// default layout and stream-ring use stay byte for byte what they were.
u32 RowBytes() noexcept {
    static const u32 bytes = ShaderV2::ReadyNestedSrtWanted()
                                 ? RowBytesNestedSrt
                                 : (ShaderV2::ReadyTypedHwWanted() ? RowBytesTypedHw
                                                                   : RowBytesPlain);
    return bytes;
}
u32 SlabBytes() noexcept { return RowBytes() * SlabRows; }

/// The layer counters that change what a resolution answers: a promotion/demotion
/// (BufferCache::LayerGeneration), a mirror block made valid or invalid
/// (GpuMemory::ValidVersion), a source added or removed (SourceVersion) and a Ready invalidation
/// (unmap, table drop).
struct ResolveKey {
    u64 layer = 0;
    u64 valid = 0;
    u64 source = 0;
    u64 inv = 0;
};

/// One cached answer for a guest range while nothing moved. A non-zero `bda` covers
/// [base, end) contiguously, so a request inside it is `bda + (va - base)`; a zero `bda` is an
/// exact range the layer could not resolve whole (any request inside it stays on the page-table
/// reader, which is always correct).
struct RangeEntry {
    u64 base = 0; ///< 0: empty (a resolved guest range never starts at 0)
    u64 end = 0;
    u64 bda = 0;
    u64 layer = 0;
    u64 valid = 0;
    u64 source = 0;
    u64 inv = 0;

    [[nodiscard]] bool Live(const ResolveKey& key) const noexcept {
        return base != 0 && layer == key.layer && valid == key.valid &&
               source == key.source && inv == key.inv;
    }
    [[nodiscard]] bool Holds(u64 va, u64 size, const ResolveKey& key) const noexcept {
        return Live(key) && va >= base && va <= end && size <= end - va;
    }
};

/// One 2-way cache. Windows and exact large ranges have their own instance so the bump
/// allocations of a frame cannot evict the static V# buffers (and the other way around).
struct RangeSet {
    std::array<RangeEntry, 2 * WindowSets> entries;
    std::array<RangeEntry*, 2> mru{};
};

void Promote(RangeSet& set, RangeEntry* entry) noexcept {
    if (set.mru[0] == entry) {
        return;
    }
    if (set.mru[1] == entry) {
        std::swap(set.mru[0], set.mru[1]);
        return;
    }
    set.mru[1] = set.mru[0];
    set.mru[0] = entry;
}

RangeSet& CacheOf(std::unique_ptr<RangeSet>& cache) {
    if (!cache) {
        cache = std::make_unique<RangeSet>();
    }
    return *cache;
}

bool CacheLookup(RangeSet& set, u32 index, u64 va, u64 size, const ResolveKey& key,
                 u64& bda) noexcept {
    for (RangeEntry* entry : set.mru) {
        if (entry != nullptr && entry->Holds(va, size, key)) {
            bda = entry->bda != 0 ? entry->bda + (va - entry->base) : 0;
            Promote(set, entry);
            return true;
        }
    }
    RangeEntry* ways = &set.entries[2 * index];
    for (u32 way = 0; way < 2; ++way) {
        if (ways[way].Holds(va, size, key)) {
            bda = ways[way].bda != 0 ? ways[way].bda + (va - ways[way].base) : 0;
            Promote(set, &ways[way]);
            return true;
        }
    }
    return false;
}

void CacheStore(RangeSet& set, u32 index, const ResolveKey& key, u64 base, u64 end,
                u64 bda) noexcept {
    RangeEntry* ways = &set.entries[2 * index];
    RangeEntry* victim = &ways[0];
    if (!ways[0].Live(key)) {
        victim = &ways[0];
    } else if (!ways[1].Live(key)) {
        victim = &ways[1];
    } else if (set.mru[0] == &ways[0]) {
        victim = &ways[1];
    }
    *victim = RangeEntry{.base = base,
                         .end = end,
                         .bda = bda,
                         .layer = key.layer,
                         .valid = key.valid,
                         .source = key.source,
                         .inv = key.inv};
    Promote(set, victim);
}

/// One thread's bump allocation of rows out of a 64 KiB stream-ring slab. A row is never handed
/// out twice: a draw recorded now may run long after the next one is recorded, so reusing its row
/// would let a later write change what the queued draw reads. The slab is dropped when it is full
/// and the next draw carves a new one; the ring's section holds the old one until the GPU is done
/// with the draws that read it.
struct ThreadState {
    u8* data = nullptr;
    u64 offset = 0;
    u64 base_bda = 0;
    /// The ring lap the slab was carved in and the submission tick of its rows' newest user.
    /// Touch extends the slab's section hold when a later draw of the same slab lands in a
    /// newer tick, so a lap wrap cannot reuse memory a queued draw still reads.
    u64 lap = 0;
    u64 tick = 0;
    u32 rows = 0;
    std::unique_ptr<RangeSet> windows;
    std::unique_ptr<RangeSet> large;
};

thread_local std::unique_ptr<ThreadState> thread_state;

u64 RangeKey(VAddr va, u64 size) noexcept {
    return (va * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
}

ResolveKey CurrentKey(VideoCore::BufferCache& buffer_cache) noexcept {
    const auto& memory = BbLayer::GpuMemory::Get();
    return ResolveKey{
        .layer = buffer_cache.LayerGeneration(),
        .valid = memory.ValidVersion(),
        .source = memory.SourceVersion(),
        .inv = V2Ready::InvalidationEpoch(),
    };
}

/// The device address of [va, va + size) when one source holds it whole; 0 otherwise.
u64 ResolveExact(VAddr va, u64 size) noexcept {
    const BbLayer::Resolution resolution = BbLayer::GpuMemory::Get().Resolve(va, size);
    if (resolution.kind == BbLayer::Resolution::Kind::Mirror) {
        // Resolve's span points into the layer's mirror map; another thread may merge or drop
        // that mirror before the pointer is read. MirrorAt returns a copy under the layer's lock;
        // a mirror that no longer covers the range leaves the page-table reader (0).
        const auto mirror = BbLayer::GpuMemory::Get().MirrorAt(va);
        if (mirror && va >= mirror->base && va + size <= mirror->base + mirror->size &&
            mirror->device_address != 0) {
            return mirror->device_address + (va - mirror->base);
        }
        return 0;
    }
    if (resolution.kind == BbLayer::Resolution::Kind::InPlace &&
        resolution.span.source != nullptr && resolution.span.source->device_address != 0) {
        // A guest source stays allocated when its owner goes (RemoveGuestSource keeps the record),
        // so its device address is safe to read from the span.
        return resolution.span.source->device_address + resolution.span.offset;
    }
    return 0;
}

/// This draw's resolution state: the layer version read once, and the counters bumped once at
/// the end (the recording thread is hot; a per-rich-resolution atomic would cost more than the
/// lookup).
struct RowContext {
    ResolveKey key;
    u32 roots = 0;
    u32 vsharp = 0;
    u32 hits = 0;
};

/// The device address of [va, va + size): a window one source holds whole (any request inside it
/// is the window's BDA plus the offset), an exact answer for a larger V#, or 0 when nothing holds
/// it whole (the read keeps the page-table reader).
u64 ResolveBda(RowContext& ctx, VAddr va, u64 size) noexcept {
    if (va == 0 || size == 0) {
        return 0;
    }
    ThreadState& t = *thread_state;
    const bool large = size > WindowBytes;
    RangeSet& cache = CacheOf(large ? t.large : t.windows);
    const u32 index = large ? u32((RangeKey(va, size) >> 57) & (LargeSets - 1))
                            : u32((va >> 20) & (WindowSets - 1));
    u64 bda = 0;
    if (CacheLookup(cache, index, va, size, ctx.key, bda)) {
        ++ctx.hits;
        return bda;
    }
    if (!large) {
        const u64 window = va & ~(WindowBytes - 1);
        // A request that crosses the window edge is rare (an allocation on a 1 MiB boundary);
        // resolve it exactly instead of splitting it.
        if (va + size <= window + WindowBytes) {
            const u64 window_bda = ResolveExact(window, WindowBytes);
            if (window_bda != 0) {
                CacheStore(cache, index, ctx.key, window, window + WindowBytes, window_bda);
                return window_bda + (va - window);
            }
            // A 1 MiB window that straddles a partial mirror or chunk still holds whole 64 KiB
            // blocks: caching the block covers the bump allocations inside it without re-probing
            // the 1 MiB window on every draw.
            constexpr u64 BlockBytes = u64{64} << 10;
            const u64 block = va & ~(BlockBytes - 1);
            if (va + size <= block + BlockBytes) {
                const u64 block_bda = ResolveExact(block, BlockBytes);
                if (block_bda != 0) {
                    CacheStore(cache, index, ctx.key, block, block + BlockBytes, block_bda);
                    return block_bda + (va - block);
                }
            }
        }
    }
    bda = ResolveExact(va, size);
    CacheStore(cache, index, ctx.key, va, va + size, bda);
    return bda;
}

/// The guest pointer a user-data root pair names, as a 40-bit address (the module's mask).
VAddr RootAddress(std::span<const u32> ud, u32 root) noexcept {
    if (root + 1 >= ud.size()) {
        return 0;
    }
    return (u64(ud[root]) | (u64(ud[root + 1] & 0xFFFFu) << 32)) & 0xFFFFFFFFFFFFull;
}

void FillRoots(RowContext& ctx, const Pipeline& pipeline, u32 stage, std::span<const u32> ud,
               std::span<u64> out, u32& ce_redirects, bool allow_ce_ring = true) noexcept {
    const u16 mask = pipeline.ReadyRootMask(stage);
    const u16 ce_const_mask = pipeline.ReadyConstOnlyRootMask(stage);
    const auto bytes = pipeline.ReadyRootBytes(stage);
    if (mask == 0 || bytes.empty()) {
        return;
    }
    const bool ce_enabled = allow_ce_ring && V2ReadyCeRing::Enabled();
    for (u32 root = 0; root < out.size() && root < bytes.size(); ++root) {
        if ((mask & (1u << root)) == 0 || bytes[root] == 0) {
            continue;
        }
        const VAddr addr = RootAddress(ud, root);
        u64 bda = 0;
        if (ce_enabled && ce_redirects < 6 && (ce_const_mask & (1u << root)) != 0) {
            bda = V2ReadyCeRing::Lookup(addr, bytes[root], 0);
            if (bda != 0) {
                ++ce_redirects;
            }
        }
        if (bda == 0) {
            bda = ResolveBda(ctx, addr, bytes[root]);
        }
        out[root] = bda;
        if (out[root] != 0) {
            ++ctx.roots;
        }
    }
}

void FillVSharp(RowContext& ctx, const Pipeline& pipeline, u32 stage, std::span<const u32> ud,
                std::span<ReadyFlatBufferSlot> out,
                std::span<ReadyFlatBufferSlot> out_ext = {}) noexcept {
    for (const auto& descriptor : pipeline.V2Descriptors(stage)) {
        if (descriptor.kind != ShaderV2::DescriptorKind::StorageBuffer) {
            continue;
        }
        const u32 slot = descriptor.table_index;
        ReadyFlatBufferSlot* dst_slot = nullptr;
        if (slot < out.size()) {
            dst_slot = &out[slot];
        } else if (slot < out.size() + out_ext.size()) {
            dst_slot = &out_ext[slot - out.size()];
        } else {
            continue;
        }
        std::array<u32, 8> words{};
        if (!V2BindTables::Resolve(descriptor, ud, words)) {
            continue;
        }
        Gcn::Buffer sharp;
        std::memcpy(&sharp, words.data(), sizeof(sharp));
        const u64 size = sharp.GetSize();
        if (size == 0 || size > BbLayer::WholeLimit) {
            continue;
        }
        const u32 resolved_dwords = static_cast<u32>(std::min<u64>(size >> 2, 0xFFFFFFull));
        if (resolved_dwords == 0) {
            continue;
        }
        const u64 bda = ResolveBda(ctx, sharp.base_address & 0xFFFFFFFFFFFFull, size);
        if (bda == 0) {
            continue;
        }
        ReadyFlatBufferSlot& slot_out = *dst_slot;
        slot_out.bda_lo = u32(bda);
        slot_out.bda_hi = u32(bda >> 32);
        slot_out.d0 = words[0];
        // Low 8 address bits in 0..7; resolved dword count (non-zero = filled) in 8..31.
        slot_out.d1_tag = (words[1] & 0xFFu) | (resolved_dwords << 8);
        ++ctx.vsharp;
    }
}

void FillNestedSrts(RowContext& ctx, const Pipeline& pipeline, u32 stage, std::span<const u32> ud,
                    std::span<u64> out) noexcept {
    const auto nested = pipeline.ReadyNestedSrts(stage);
    const size_t count = std::min(nested.size(), out.size());
    for (size_t i = 0; i < count; ++i) {
        const auto& ns = nested[i];
        if (ns.bytes == 0 || ns.root >= 15) {
            continue;
        }
        const VAddr srt1 = RootAddress(ud, ns.root);
        if (srt1 == 0) {
            continue;
        }
        std::array<u32, 2> ptr_words{};
        V2BindTables::Snapshot(srt1 + ns.ptr_offset, sizeof(ptr_words), ptr_words);
        const VAddr srt2 =
            (u64(ptr_words[0]) | (u64(ptr_words[1] & 0xFFFFu) << 32)) & 0xFFFFFFFFFFFFull;
        if (srt2 == 0) {
            continue;
        }
        const u64 bda = ResolveBda(ctx, srt2, ns.bytes);
        if (bda != 0) {
            out[i] = bda;
            ++ctx.roots;
        }
    }
}

/// BB_V2_READY_TYPED_HW: one pulled vertex attribute of the draw. The V# words are read from
/// the same user-data table the module would read; `valid` marks them (a later guest write is
/// covered by the Ready table trap, and the words are what the admission hashed). The element's
/// base resolves only when one source holds its contiguous prefix whole; the module reads that
/// prefix directly and keeps the page-table reader past it.
void FillPullAttrs(RowContext& ctx, const Pipeline& pipeline, std::span<const u32> vs_ud,
                   std::span<Shader::AbiV2::ReadyFlatPullAttr> out) noexcept {
    if (!ShaderV2::ReadyTypedHwWanted() || out.empty() || pipeline.IsCompute() ||
        !pipeline.VertexPulled()) {
        return;
    }
    const auto& fetch = static_cast<const GraphicsPipeline&>(pipeline).GetFetchShader();
    if (!fetch.has_value()) {
        return;
    }
    const size_t count = std::min(fetch->attributes.size(), out.size());
    for (size_t i = 0; i < count; ++i) {
        const Shader::Gcn::VertexAttribute& attrib = fetch->attributes[i];
        if (attrib.sgpr_base >= 15 || attrib.sgpr_base + 1 >= vs_ud.size()) {
            // The plan stops at the same attribute (BuildPlan), so the row's entries stay the
            // fetch-shader indices and the module's fallback covers the rest.
            break;
        }
        // The fetch shader's V# load: the draw's user-data pair -> guest table -> four sharp
        // dwords, through the same safe snapshot the pull gate uses (never a raw host read).
        const VAddr table = u64(vs_ud[attrib.sgpr_base]) |
                            (u64(vs_ud[attrib.sgpr_base + 1] & 0xFFFFu) << 32);
        std::array<u32, 4> words{};
        if (table != 0) {
            V2BindTables::Snapshot(table + u64(attrib.dword_offset) * 4, sizeof(words),
                                   words);
        }
        Gcn::Buffer sharp;
        std::memcpy(&sharp, words.data(), sizeof(sharp));
        Shader::AbiV2::ReadyFlatPullAttr& entry = out[i];
        entry.d0 = words[0];
        entry.d1 = words[1];
        entry.d2 = words[2];
        entry.d3 = words[3];
        // A null table reads as the zero page in the module's old path; valid 0 keeps the same
        // zero values through the page-table fallback instead of pretending the V# was read.
        entry.valid = table != 0 ? 1u : 0u;
        const u64 size = sharp.GetSize();
        if (size == 0 || size > BbLayer::WholeLimit) {
            continue;
        }
        const u64 span = std::min<u64>(size, Shader::AbiV2::ReadyGpuPrepTypedHwPrefixBytes);
        if (span < 4) {
            continue;
        }
        const u64 bda = ResolveBda(ctx, sharp.base_address & 0xFFFFFFFFFFFFull, span);
        if (bda == 0) {
            continue;
        }
        entry.bda_lo = u32(bda);
        entry.bda_hi = u32(bda >> 32);
        entry.resolved_dwords = static_cast<u32>(std::min<u64>(span >> 2, 0xFFFFFFull));
    }
}

/// `row_count` consecutive rows of this thread's slab, or null when the ring has no room (the
/// draw then keeps the page-table reader). `offset` is the byte offset in the stream buffer.
u8* CarveRows(VideoCore::BufferCache& buffer_cache, u64 current_tick, u64& offset,
              u32 row_count = 1) noexcept {
    if (row_count == 0 || row_count > SlabRows) {
        return nullptr;
    }
    if (!thread_state) {
        thread_state = std::make_unique<ThreadState>();
    }
    ThreadState& t = *thread_state;
    const u32 row_bytes = RowBytes();
    const u32 slab_bytes = SlabBytes();
    VideoCore::StreamBuffer& stream = buffer_cache.GetStreamBuffer();
    if (t.data != nullptr && t.rows + row_count <= SlabRows && t.tick != current_tick) {
        // The rows carved before this tick were committed in an older submission. If the ring
        // wrapped since, the slab may already belong to another allocation and Touch refuses.
        if (!stream.Touch(t.offset, slab_bytes, t.lap, current_tick)) {
            t.data = nullptr;
        } else {
            t.tick = current_tick;
        }
    }
    if (t.data == nullptr || t.rows + row_count > SlabRows) {
        // A full ring waits for the GPU here (once per SlabRows draws); a refused wait would
        // silently turn the flat path off for the rest of the session, so the wait is allowed.
        const auto [data, slab_offset] = stream.Map(slab_bytes, RowAlign, true);
        if (data == nullptr) {
            return nullptr;
        }
        // Commit closes the Map's thread-local range at once; the per-row Flush below publishes
        // the bytes actually written (a no-op on coherent memory).
        stream.Commit();
        t.data = data;
        t.offset = slab_offset;
        t.base_bda = stream.BufferDeviceAddress() + slab_offset;
        t.lap = stream.Lap();
        t.tick = current_tick;
        t.rows = 0;
    }
    const u32 row = t.rows;
    t.rows += row_count;
    offset = t.offset + u64(row) * row_bytes;
    return t.data + u64(row) * row_bytes;
}
} // namespace

u64 ResolveSnapshot(VideoCore::BufferCache& buffer_cache) noexcept {
    const ResolveKey key = CurrentKey(buffer_cache);
    // One mixed value: only equality is read, and a collision can only keep a moved row in the
    // comparison (the mismatch class it exists to exclude), never hide a still one.
    u64 h = key.layer * 0x9E3779B97F4A7C15ull;
    h ^= key.valid * 0xC2B2AE3D27D4EB4Full;
    h ^= key.source * 0xBF58476D1CE4E5B9ull;
    h ^= key.inv * 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

bool BuildFlatRow(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                  std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                  Shader::AbiV2::ReadyFlatArgs& out,
                  std::span<Shader::AbiV2::ReadyFlatPullAttr> pull,
                  bool allow_ce_ring, Shader::AbiV2::ReadyFlatExtArgs* ext) noexcept {
    if (!FlatRootsUsable()) {
        return false;
    }
    if (!thread_state) {
        // ResolveBda caches per thread, and the row is filled before a slab is carved.
        thread_state = std::make_unique<ThreadState>();
    }
    const u32 vertex = u32(Shader::SwStage::Vertex);
    const u32 fragment = u32(Shader::SwStage::Fragment);
    out = {};
    RowContext ctx{.key = CurrentKey(buffer_cache)};
    u32 ce_redirects = 0;
    FillRoots(ctx, pipeline, vertex, vs_ud, out.vs_root_bda, ce_redirects, allow_ce_ring);
    FillRoots(ctx, pipeline, fragment, ps_ud, out.ps_root_bda, ce_redirects, allow_ce_ring);
    std::span<ReadyFlatBufferSlot> vs_ext;
    std::span<ReadyFlatBufferSlot> ps_ext;
    if (ext != nullptr) {
        vs_ext = ext->vs_vsharp_ext;
        ps_ext = ext->ps_vsharp_ext;
        FillNestedSrts(ctx, pipeline, vertex, vs_ud, ext->vs_nested_bda);
        FillNestedSrts(ctx, pipeline, fragment, ps_ud, ext->ps_nested_bda);
    }
    FillVSharp(ctx, pipeline, vertex, vs_ud, out.vs_vsharp, vs_ext);
    FillVSharp(ctx, pipeline, fragment, ps_ud, out.ps_vsharp, ps_ext);
    FillPullAttrs(ctx, pipeline, vs_ud, pull);
    if (ctx.hits != 0) {
        BbStats::v2_ready_flat_memo_hits.fetch_add(ctx.hits, std::memory_order_relaxed);
    }
    if (ctx.roots != 0) {
        BbStats::v2_ready_flat_roots.fetch_add(ctx.roots, std::memory_order_relaxed);
    }
    if (ctx.vsharp != 0) {
        BbStats::v2_ready_flat_vsharp.fetch_add(ctx.vsharp, std::memory_order_relaxed);
    }
    bool pull_ok = false;
    for (const auto& entry : pull) {
        pull_ok = pull_ok || entry.valid != 0;
    }
    return ctx.roots != 0 || ctx.vsharp != 0 || pull_ok;
}

bool BuildFlatArgs(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                   std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                   Shader::AbiV2::ReadyFlatArgs& out) noexcept {
    return BuildFlatRow(buffer_cache, pipeline, vs_ud, ps_ud, out,
                        std::span<Shader::AbiV2::ReadyFlatPullAttr>{});
}

u64 RecordFlatArgs(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                   std::span<const u32> vs_ud, std::span<const u32> ps_ud, u64 current_tick) {
    if (!FlatRootsUsable()) {
        return 0;
    }
    // The row is built on the stack and copied to the stream ring in one go: the ring is WC
    // memory, where a field-by-field write would flush partial cache lines per root and V#.
    // BB_V2_READY_TYPED_HW grows the row by the pulled-attribute array; a plain row keeps the
    // exact 512-byte record it had.
    std::array<u8, RowBytesNestedSrt> local{};
    auto& flat = *reinterpret_cast<ReadyFlatArgs*>(local.data());
    std::span<Shader::AbiV2::ReadyFlatPullAttr> pull;
    if (RowBytes() >= RowBytesTypedHw) {
        pull = std::span<Shader::AbiV2::ReadyFlatPullAttr>(
            reinterpret_cast<Shader::AbiV2::ReadyFlatPullAttr*>(
                local.data() + Shader::AbiV2::ReadyFlatPullAttrRowOffsetSingle),
            Shader::AbiV2::ReadyFlatPullAttrCount);
    }
    Shader::AbiV2::ReadyFlatExtArgs* ext = nullptr;
    if (RowBytes() == RowBytesNestedSrt) {
        ext = reinterpret_cast<Shader::AbiV2::ReadyFlatExtArgs*>(local.data() + RowBytesTypedHw);
    }
    if (!BuildFlatRow(buffer_cache, pipeline, vs_ud, ps_ud, flat, pull, true, ext)) {
        // Nothing to read flat: a zero row BDA leaves every root and V# on the page-table reader,
        // exactly like a row of zeros would, so the carve and the push block can be skipped.
        BbStats::v2_ready_flat_empty.fetch_add(1u, std::memory_order_relaxed);
        return 0;
    }
    u64 offset = 0;
    u8* row = CarveRows(buffer_cache, current_tick, offset, 1u);
    if (row == nullptr) {
        return 0;
    }
    std::memcpy(row, local.data(), RowBytes());
    VideoCore::StreamBuffer& stream = buffer_cache.GetStreamBuffer();
    stream.Flush(offset, RowBytes());
    BbStats::v2_ready_flat_rows.fetch_add(1u, std::memory_order_relaxed);
    return stream.BufferDeviceAddress() + offset;
}

bool ReserveMultiStageFlatRow(VideoCore::BufferCache& buffer_cache, u64 current_tick,
                                ReservedFlatRow& out) noexcept {
    out = {};
    if (!FlatRootsUsable()) {
        return false;
    }
    if (!thread_state) {
        thread_state = std::make_unique<ThreadState>();
    }
    const u32 row_bytes = RowBytes();
    const u32 kMultiStageRows = std::max<u32>(
        1u, (u32(sizeof(Shader::AbiV2::ReadyMultiStageFlatArgs)) + row_bytes - 1u) / row_bytes);
    u64 offset = 0;
    u8* row = CarveRows(buffer_cache, current_tick, offset, kMultiStageRows);
    if (row == nullptr) {
        return false;
    }
    out = ReservedFlatRow{
        .data = row,
        .bda = buffer_cache.GetStreamBuffer().BufferDeviceAddress() + offset,
        .offset = offset,
        .rows = kMultiStageRows,
    };
    return true;
}

bool BuildMultiStageFlatArgs(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                             std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                             const AuxIndexBlock& aux_index,
                             Shader::AbiV2::ReadyMultiStageFlatArgs& out) noexcept {
    if (!FlatRootsUsable()) {
        return false;
    }
    if (!thread_state) {
        thread_state = std::make_unique<ThreadState>();
    }
    out = {};
    for (u32 s = 0; s < out.aux.size(); ++s) {
        out.aux[s].image_index = aux_index.aux[s].image;
        out.aux[s].sampler_index = aux_index.aux[s].sampler;
    }
    RowContext ctx{.key = CurrentKey(buffer_cache)};
    const u32 vertex = u32(Shader::SwStage::Vertex);
    const u32 fragment = u32(Shader::SwStage::Fragment);
    u32 ce_redirects = 0;
    FillRoots(ctx, pipeline, vertex, vs_ud, out.base.vs_root_bda, ce_redirects);
    FillRoots(ctx, pipeline, fragment, ps_ud, out.base.ps_root_bda, ce_redirects);
    FillVSharp(ctx, pipeline, vertex, vs_ud, out.base.vs_vsharp);
    FillVSharp(ctx, pipeline, fragment, ps_ud, out.base.ps_vsharp);

    constexpr std::array<std::pair<Shader::SwStage, u32>, 3> kAuxMap{{
        {Shader::SwStage::TessellationControl, Shader::AbiV2::ReadyAuxSlotHull},
        {Shader::SwStage::TessellationEval, Shader::AbiV2::ReadyAuxSlotDomain},
        {Shader::SwStage::Geometry, Shader::AbiV2::ReadyAuxSlotGeometry},
    }};
    for (const auto& [sw, aux_slot] : kAuxMap) {
        const Shader::Info* stage = pipeline.GetStages()[u32(sw)];
        if (stage == nullptr) {
            continue;
        }
        auto& dst = out.aux[aux_slot];
        const auto src_ud = stage->UserData();
        std::copy_n(src_ud.begin(), std::min(dst.ud.size(), src_ud.size()), dst.ud.begin());
        FillRoots(ctx, pipeline, u32(sw), dst.ud, dst.root_bda, ce_redirects);
        FillVSharp(ctx, pipeline, u32(sw), dst.ud, dst.vsharp);
    }
    if (ctx.hits != 0) {
        BbStats::v2_ready_flat_memo_hits.fetch_add(ctx.hits, std::memory_order_relaxed);
    }
    if (ctx.roots != 0) {
        BbStats::v2_ready_flat_roots.fetch_add(ctx.roots, std::memory_order_relaxed);
    }
    if (ctx.vsharp != 0) {
        BbStats::v2_ready_flat_vsharp.fetch_add(ctx.vsharp, std::memory_order_relaxed);
    }
    return true;
}

bool BuildMultiStageFlatRow(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                            std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                            std::span<const u32> hs_ud, std::span<const u32> ds_ud,
                            std::span<const u32> gs_ud, const AuxIndexBlock& aux_index,
                            Shader::AbiV2::ReadyMultiStageFlatArgs& out,
                            std::span<Shader::AbiV2::ReadyFlatPullAttr> pull, bool allow_ce_ring,
                            Shader::AbiV2::ReadyFlatExtArgs* ext) noexcept {
    if (!FlatRootsUsable()) {
        return false;
    }
    if (!thread_state) {
        thread_state = std::make_unique<ThreadState>();
    }
    out = {};
    for (u32 s = 0; s < out.aux.size(); ++s) {
        out.aux[s].image_index = aux_index.aux[s].image;
        out.aux[s].sampler_index = aux_index.aux[s].sampler;
    }
    RowContext ctx{.key = CurrentKey(buffer_cache)};
    const u32 vertex = u32(Shader::SwStage::Vertex);
    const u32 fragment = u32(Shader::SwStage::Fragment);
    u32 ce_redirects = 0;
    FillRoots(ctx, pipeline, vertex, vs_ud, out.base.vs_root_bda, ce_redirects, allow_ce_ring);
    FillRoots(ctx, pipeline, fragment, ps_ud, out.base.ps_root_bda, ce_redirects, allow_ce_ring);
    std::span<ReadyFlatBufferSlot> vs_ext;
    std::span<ReadyFlatBufferSlot> ps_ext;
    if (ext != nullptr) {
        vs_ext = ext->vs_vsharp_ext;
        ps_ext = ext->ps_vsharp_ext;
        FillNestedSrts(ctx, pipeline, vertex, vs_ud, ext->vs_nested_bda);
        FillNestedSrts(ctx, pipeline, fragment, ps_ud, ext->ps_nested_bda);
    }
    FillVSharp(ctx, pipeline, vertex, vs_ud, out.base.vs_vsharp, vs_ext);
    FillVSharp(ctx, pipeline, fragment, ps_ud, out.base.ps_vsharp, ps_ext);

    constexpr std::array<std::pair<Shader::SwStage, u32>, 3> kAuxMap{{
        {Shader::SwStage::TessellationControl, Shader::AbiV2::ReadyAuxSlotHull},
        {Shader::SwStage::TessellationEval, Shader::AbiV2::ReadyAuxSlotDomain},
        {Shader::SwStage::Geometry, Shader::AbiV2::ReadyAuxSlotGeometry},
    }};
    const std::array<std::span<const u32>, 3> aux_uds{hs_ud, ds_ud, gs_ud};
    for (const auto& [sw, aux_slot] : kAuxMap) {
        const Shader::Info* stage = pipeline.GetStages()[u32(sw)];
        if (stage == nullptr) {
            continue;
        }
        auto& dst = out.aux[aux_slot];
        const std::span<const u32> src_ud = aux_uds[aux_slot];
        std::copy_n(src_ud.begin(), std::min(dst.ud.size(), src_ud.size()), dst.ud.begin());
        FillRoots(ctx, pipeline, u32(sw), dst.ud, dst.root_bda, ce_redirects, allow_ce_ring);
        FillVSharp(ctx, pipeline, u32(sw), dst.ud, dst.vsharp);
    }
    FillPullAttrs(ctx, pipeline, vs_ud, pull);
    if (ctx.hits != 0) {
        BbStats::v2_ready_flat_memo_hits.fetch_add(ctx.hits, std::memory_order_relaxed);
    }
    if (ctx.roots != 0) {
        BbStats::v2_ready_flat_roots.fetch_add(ctx.roots, std::memory_order_relaxed);
    }
    if (ctx.vsharp != 0) {
        BbStats::v2_ready_flat_vsharp.fetch_add(ctx.vsharp, std::memory_order_relaxed);
    }
    return true;
}

u64 CommitMultiStageFlatRow(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                              std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                              const AuxIndexBlock& aux_index,
                              const ReservedFlatRow& reserved) noexcept {
    if (reserved.data == nullptr || reserved.bda == 0 || reserved.rows == 0) {
        return 0;
    }
    using Shader::AbiV2::ReadyMultiStageFlatArgs;
    ReadyMultiStageFlatArgs local{};
    if (!BuildMultiStageFlatArgs(buffer_cache, pipeline, vs_ud, ps_ud, aux_index, local)) {
        return 0;
    }
    std::memcpy(reserved.data, &local, sizeof(local));
    VideoCore::StreamBuffer& stream = buffer_cache.GetStreamBuffer();
    stream.Flush(reserved.offset, reserved.rows * RowBytes());
    BbStats::v2_ready_flat_rows.fetch_add(reserved.rows, std::memory_order_relaxed);
    return reserved.bda;
}

u64 RecordMultiStageFlatArgs(VideoCore::BufferCache& buffer_cache, const Pipeline& pipeline,
                             std::span<const u32> vs_ud, std::span<const u32> ps_ud,
                             const AuxIndexBlock& aux_index, u64 current_tick) {
    ReservedFlatRow reserved;
    if (!ReserveMultiStageFlatRow(buffer_cache, current_tick, reserved)) {
        return 0;
    }
    return CommitMultiStageFlatRow(buffer_cache, pipeline, vs_ud, ps_ud, aux_index, reserved);
}
} // namespace Vulkan::V2Ready
