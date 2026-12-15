// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the in-place V# binding of the v2 render slice (see v2_vsharp_inplace.h).
#include "render/v2_vsharp_inplace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <tuple>
#include <vector>

#include "buffers/buffer_cache.h"
#include "render/raster_internal.h"
#include "render/shader_v2.h"
#include "shim/bb_env.h"

namespace Vulkan::VsharpInPlace {
namespace {

/// A V# larger than this is not a V# the console's buffers name; such a range keeps the copy.
constexpr u64 MaxRange = u64{1} << 30;
/// Verify hashes at most this much of a binding: the ring copies this path replaces are capped at
/// STREAM_THRESHOLD, and a whole vertex buffer would only cost time (counted, and reported).
constexpr u64 VerifyBytes = u64{16} << 10;
/// Pages holding bytes verify found rewritten before the GPU read them: the first VerifyBytes of
/// such a range, the same bytes it hashes. Open-addressed, keyed by page number + 1 (0: empty).
/// A page's other bindings fall back too: the console contract is checked by page, not by range.
constexpr u32 UnstableSlots = 1u << 16;
std::array<std::atomic<u64>, UnstableSlots> unstable_pages{};
std::atomic<u32> unstable_marked{0};

u32 UnstableStart(u64 page) {
    return u32((page * 0x9E3779B97F4A7C15ull) >> (64 - 16)); // 16 == log2(UnstableSlots)
}

std::array<std::atomic<u64>, std::size_t(Refusal::Count)> counts{};

struct ClassCounters {
    std::atomic<u64> in_place{0};
    std::atomic<u64> vram_mirror{0};
    std::atomic<u64> copied{0};
};
std::array<ClassCounters, 3> class_counts{};
std::atomic<u64> tcs_elided_count{0};

struct Read {
    VAddr address = 0;
    u64 size = 0;
    u64 hash = 0;
    u32 diag_id = 0;
};

std::mutex batch_mutex;
struct Batch {
    std::mutex mutex;
    std::vector<Read> reads;
    bool closed = false; ///< its callback took the reads (later ones are counted, not checked)
};
std::shared_ptr<Batch> batch;
u64 batch_tick = 0;
std::atomic<u64> verified_reads{0};
std::atomic<u64> verify_changed{0};
std::atomic<u64> verify_late{0};
std::atomic<u64> verify_dropped{0};
std::atomic<u64> verify_large{0};

void NoteUnstable(VAddr address, u64 size) {
    const u64 first = address >> 12;
    const u64 last = (address + size - 1) >> 12;
    for (u64 page = first; page <= last; ++page) {
        const u64 key = page + 1;
        u32 slot = UnstableStart(page);
        bool placed = false;
        for (u32 probe = 0; probe < UnstableSlots; ++probe) {
            u64 expected = 0;
            if (unstable_pages[slot].compare_exchange_strong(expected, key,
                                                             std::memory_order_acq_rel)) {
                placed = true;
                break;
            }
            if (expected == key) {
                placed = true;
                break;
            }
            slot = (slot + 1) & (UnstableSlots - 1);
        }
        if (!placed) {
            // The table is full: the page keeps being read in place. Counted, never silent.
            verify_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    unstable_marked.store(1, std::memory_order_release);
}

void NoteVisible() {
    static const bool registered = [] {
        std::atexit([] { Report(true); });
        return true;
    }();
    (void)registered;
}

u64 HashBytes(Core::MemoryManager& memory, VAddr address, u64 size) {
    static thread_local std::vector<u8> scratch;
    scratch.resize(size);
    memory.CopySparseMemory(address, scratch.data(), size);
    return XXH3_64bits(scratch.data(), size);
}

} // namespace

Mode GetMode() {
    static const Mode mode = [] {
        const char* value = bb_env("BB_V2_VSHARP_INPLACE");
        if (!value || !*value || std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0) {
            return Mode::Off;
        }
        return std::strcmp(value, "verify") == 0 ? Mode::Verify : Mode::On;
    }();
    return mode;
}

bool Enabled() {
    static const bool on = GetMode() != Mode::Off;
    return on;
}

bool Verify() {
    static const bool on = GetMode() == Mode::Verify;
    return on;
}

void NoteRefusal(Refusal refusal) {
    const std::size_t at = std::size_t(refusal);
    if (at < counts.size()) {
        counts[at].fetch_add(1, std::memory_order_relaxed);
    }
}

void NoteClassOutcome(ClassKind kind, bool in_place, bool vram_mirror) {
    NoteVisible();
    const std::size_t idx = std::size_t(kind);
    if (idx >= class_counts.size()) {
        return;
    }
    if (in_place) {
        class_counts[idx].in_place.fetch_add(1, std::memory_order_relaxed);
    } else if (vram_mirror) {
        class_counts[idx].vram_mirror.fetch_add(1, std::memory_order_relaxed);
    } else {
        class_counts[idx].copied.fetch_add(1, std::memory_order_relaxed);
    }
}

void NoteTcsFactorElided(u32 count) {
    if (count == 0) {
        return;
    }
    NoteVisible();
    tcs_elided_count.fetch_add(count, std::memory_order_relaxed);
}

bool IsFallback(VAddr address, u64 size) {
    if (unstable_marked.load(std::memory_order_acquire) == 0) {
        return false;
    }
    // The bytes verify hashes: a page beside them is not evidence about this binding.
    const u64 bytes = std::min<u64>(size, VerifyBytes);
    const u64 first = address >> 12;
    const u64 last = (address + bytes - 1) >> 12;
    for (u64 page = first; page <= last; ++page) {
        const u64 key = page + 1;
        u32 slot = UnstableStart(page);
        for (u32 probe = 0; probe < UnstableSlots; ++probe) {
            const u64 got = unstable_pages[slot].load(std::memory_order_acquire);
            if (got == 0) {
                break;
            }
            if (got == key) {
                return true;
            }
            slot = (slot + 1) & (UnstableSlots - 1);
        }
    }
    return false;
}

bool Resolve(VideoCore::BufferCache& cache, VAddr address, u64 size, bool pending_write,
             u64 alignment, const VideoCore::Buffer** buffer, u64* offset) {
    NoteVisible();
    if (address == 0 || size == 0 || size > MaxRange) {
        NoteRefusal(Refusal::NotWhole);
        return false;
    }
    if (IsFallback(address, size)) {
        NoteRefusal(Refusal::Fallback);
        return false;
    }
    if (pending_write) {
        NoteRefusal(Refusal::PendingWrite);
        return false;
    }
    // The guest chunk's device address exists only with the layer's memory module (the chunk
    // buffer is created with eShaderDeviceAddress there); the sparse arena binds copies.
    if (!VideoCore::BufferCache::LayerActive()) {
        NoteRefusal(Refusal::NoSource);
        return false;
    }
    if (cache.IsRegionGpuModified(address, size)) {
        NoteRefusal(Refusal::GpuModified);
        return false;
    }
    if (VideoCore::BufferCache::LayerMirrored(address, size)) {
        NoteRefusal(Refusal::Mirror);
        return false;
    }
    const auto bound = cache.LayerInPlace(address, size);
    if (!bound || bound->first == nullptr || !bound->first->Valid() ||
        bound->second > bound->first->SizeBytes() ||
        size > bound->first->SizeBytes() - bound->second) {
        NoteRefusal(Refusal::NoSource);
        return false;
    }
    // Stage B's descriptor starts at the chunk-relative offset implicitly: a nonzero adjust it
    // cannot express binds null (a missing draw), so such a range keeps the copy.
    if (alignment != 0 && bound->second % alignment != 0) {
        NoteRefusal(Refusal::Unaligned);
        return false;
    }
    counts[std::size_t(Refusal::None)].fetch_add(1, std::memory_order_relaxed);
    *buffer = bound->first;
    *offset = bound->second;
    return true;
}

void NoteRead(Core::MemoryManager& memory, VAddr address, u64 size, u64 tick,
              const std::function<void(std::function<void()>)>& signal_after_gpu,
              const Diag::BindMeta& meta) {
    NoteVisible();
    const u64 bytes = std::min<u64>(size, VerifyBytes);
    if (size > VerifyBytes) {
        verify_large.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 diag_id = Diag::CaptureSnapshot(memory, address, bytes, tick, meta);
    Read read{address, bytes, HashBytes(memory, address, bytes), diag_id};
    std::shared_ptr<Batch> current;
    bool fresh = false;
    {
        std::scoped_lock lk{batch_mutex};
        if (!batch || batch_tick != tick) {
            batch = std::make_shared<Batch>();
            batch_tick = tick;
            fresh = true;
        }
        current = batch;
    }
    {
        std::scoped_lock lk{current->mutex};
        if (current->closed) {
            // The callback for this tick already took its reads: this one is not checked (the
            // draw may have landed in a later tick than the read was armed for).
            verify_late.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        current->reads.push_back(read);
    }
    if (!fresh) {
        return;
    }
    // Once the GPU ran this tick's work: whatever the game wrote after the bind and before the
    // read is a contract violation; whatever it wrote after the read still differs here (the
    // check cannot tell the two apart, so it is conservative).
    Core::MemoryManager* memory_ptr = &memory;
    signal_after_gpu([current, memory_ptr, tick] {
        std::vector<Read> reads;
        {
            std::scoped_lock lk{current->mutex};
            current->closed = true;
            reads.swap(current->reads);
        }
        for (const Read& read : reads) {
            verified_reads.fetch_add(1, std::memory_order_relaxed);
            if (HashBytes(*memory_ptr, read.address, read.size) == read.hash) {
                continue;
            }
            verify_changed.fetch_add(1, std::memory_order_relaxed);
            Diag::OnChanged(*memory_ptr, read.address, read.size, tick, read.diag_id);
            NoteUnstable(read.address, read.size);
            static std::atomic<u32> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
                std::printf("V# in place verify: %#llx+%llu changed before the GPU read it\n",
                            (unsigned long long)read.address, (unsigned long long)read.size);
            }
        }
    });
}

void Report(bool force) {
    const bool show_classes = ShaderV2::VsharpWritableOn() || ShaderV2::VsharpFmtNullOn();
    if (!Enabled() && !show_classes) {
        return;
    }
    // PrintPipeStats calls this wherever its packet counter and 5-second gate pass, which can be
    // several times per window (it resets the window only at its very end): own the window here.
    static std::mutex window_mutex;
    static std::chrono::steady_clock::time_point window{};
    if (!force) {
        std::scoped_lock lk{window_mutex};
        const auto now = std::chrono::steady_clock::now();
        if (window != std::chrono::steady_clock::time_point{} && now - window < std::chrono::seconds(5)) {
            return;
        }
        window = now;
    }
    const u64 bound = counts[std::size_t(Refusal::None)].load(std::memory_order_relaxed);
    u64 considered = bound;
    for (std::size_t i = 1; i < counts.size(); ++i) {
        considered += counts[i].load(std::memory_order_relaxed);
    }
    u64 class_total = tcs_elided_count.load(std::memory_order_relaxed);
    for (const auto& c : class_counts) {
        class_total += c.in_place.load(std::memory_order_relaxed) +
                       c.vram_mirror.load(std::memory_order_relaxed) +
                       c.copied.load(std::memory_order_relaxed);
    }
    if (considered == 0 && class_total == 0) {
        return;
    }
    if (considered != 0) {
        std::printf("\n  V# in place: %llu of %llu V# bindings (%.1f%%)",
                    (unsigned long long)bound, (unsigned long long)considered,
                    100.0 * double(bound) / double(considered));
        static constexpr const char* names[] = {
            "",          "mirror", "pending write", "gpu modified", "no source",
            "not whole", "unaligned", "written",   "formatted", "verify fallback",
        };
        for (std::size_t i = 1; i < counts.size() && i < sizeof(names) / sizeof(names[0]); ++i) {
            if (const u64 n = counts[i].load(std::memory_order_relaxed); n != 0) {
                std::printf(", %s %llu", names[i], (unsigned long long)n);
            }
        }
        if (Verify()) {
            std::printf("; verify: %llu reads hashed at bind and at EOP, %llu changed, %llu late "
                        "(not checked), %llu over %u bytes left partly unhashed",
                        (unsigned long long)verified_reads.load(std::memory_order_relaxed),
                        (unsigned long long)verify_changed.load(std::memory_order_relaxed),
                        (unsigned long long)verify_late.load(std::memory_order_relaxed),
                        (unsigned long long)verify_large.load(std::memory_order_relaxed),
                        unsigned(VerifyBytes));
            if (const u64 dropped = verify_dropped.load(std::memory_order_relaxed); dropped != 0) {
                std::printf(", %llu unstable pages dropped (table full)",
                            (unsigned long long)dropped);
            }
        }
        std::printf("\n");
    } else {
        std::printf("\n");
    }
    if (class_total != 0) {
        const auto load_class = [&](ClassKind kind) {
            const auto& c = class_counts[std::size_t(kind)];
            const u64 ip = c.in_place.load(std::memory_order_relaxed);
            const u64 vr = c.vram_mirror.load(std::memory_order_relaxed);
            const u64 cp = c.copied.load(std::memory_order_relaxed);
            return std::tuple<u64, u64, u64, u64>{ip, vr, cp, ip + vr + cp};
        };
        const auto [w_ip, w_vr, w_cp, w_tot] = load_class(ClassKind::Writable);
        const auto [f_ip, f_vr, f_cp, f_tot] = load_class(ClassKind::Formatted);
        const auto [n_ip, n_vr, n_cp, n_tot] = load_class(ClassKind::Null);
        const u64 tcs_el = tcs_elided_count.load(std::memory_order_relaxed);
        std::printf("  V# in place classes:");
        if (w_tot != 0 || tcs_el != 0) {
            const double pct = w_tot != 0 ? 100.0 * double(w_ip) / double(w_tot) : 0.0;
            std::printf(" writable %llu/%llu (%.1f%%) in place", (unsigned long long)w_ip,
                        (unsigned long long)w_tot, pct);
            if (w_vr != 0 || w_cp != 0) {
                std::printf(" [%llu mirror, %llu copy]", (unsigned long long)w_vr,
                            (unsigned long long)w_cp);
            }
            if (tcs_el != 0) {
                std::printf(" (+%llu TCS factor V# elided)", (unsigned long long)tcs_el);
            }
            std::printf(";");
        }
        if (f_tot != 0) {
            const double gp = 100.0 * double(f_ip) / double(f_tot);
            const double np = 100.0 * double(f_ip + f_vr) / double(f_tot);
            std::printf(" formatted %llu/%llu (%.1f%%) guest in place, %llu VRAM mirror/image "
                        "(%.1f%% no-copy), %llu copied;",
                        (unsigned long long)f_ip, (unsigned long long)f_tot, gp,
                        (unsigned long long)f_vr, np, (unsigned long long)f_cp);
        }
        if (n_tot != 0) {
            const double np = 100.0 * double(n_ip) / double(n_tot);
            std::printf(" null %llu/%llu (%.1f%%) zeroed in place;",
                        (unsigned long long)n_ip, (unsigned long long)n_tot, np);
        }
        std::printf("\n");
    }
    std::printf("\n");
    Diag::ReportSummary(force);
}

} // namespace Vulkan::VsharpInPlace
