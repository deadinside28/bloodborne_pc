// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "render/v2_ready_cpu.h"
#include <chrono>
#include <cstdio>

namespace Vulkan::V2Ready {
u64 TscHz() {
    static const u64 hz = [] {
        // TSC is invariant on the x86-64 targets this port runs on; the steady clock gives the
        // conversion to nanoseconds. Long enough that a short preemption does not matter.
        const auto begin = std::chrono::steady_clock::now();
        const u64 first = CpuNow();
        while (std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(20)) {
        }
        const u64 second = CpuNow();
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        return seconds > 0.0 ? u64(double(second - first) / seconds) : 0ull;
    }();
    return hz;
}

void PrintCpuSummary() {
    if (!BbSections::Enabled()) {
        return;
    }
    const double hz = double(TscHz());
    const auto ns = [hz](u64 ticks) { return hz > 0.0 ? 1e9 * double(ticks) / hz : 0.0; };
    std::array<u64, CpuCount> totals{}, samples{}, clocks{}, clock_n{};
    std::array<u64, PhCount> ticks{};
    for (u32 p = 0; p < CpuCount; ++p) {
        totals[p] = part_ticks[p].exchange(0, std::memory_order_relaxed);
        samples[p] = part_samples[p].exchange(0, std::memory_order_relaxed);
        clocks[p] = clock_ticks[p].exchange(0, std::memory_order_relaxed);
        clock_n[p] = clock_samples[p].exchange(0, std::memory_order_relaxed);
    }
    for (u32 p = 0; p < PhCount; ++p) {
        ticks[p] = phase_ticks[p].exchange(0, std::memory_order_relaxed);
        phase_samples[p].exchange(0, std::memory_order_relaxed);
    }
    const u64 nested = post_nested_ticks.exchange(0, std::memory_order_relaxed);
    const u64 index_ticks = index_push_ticks.exchange(0, std::memory_order_relaxed);
    const u64 index_samples = index_push_samples.exchange(0, std::memory_order_relaxed);
    const u64 copy_ticks = index_copy_ticks.exchange(0, std::memory_order_relaxed);
    const u64 copy_samples = index_copy_samples.exchange(0, std::memory_order_relaxed);
    const auto part_ns = [&](CpuPart part) {
        return samples[part] != 0 ? ns(totals[part]) / double(samples[part]) : 0.0;
    };
    const auto pair_ns = [&](CpuPart part) {
        return clock_n[part] != 0 ? ns(clocks[part]) / double(clock_n[part]) : 0.0;
    };
    std::printf("Ready CPU ns/draw (rdtsc wall): A %.0f post %.0f (nested %.0f%%) B %.0f; "
                "n A/post/B %llu/%llu/%llu; rdtsc pair A %.1f post %.1f B %.1f ns; tsc %.2f GHz\n",
                part_ns(CpuA), part_ns(CpuPost),
                totals[CpuPost] != 0 ? 100.0 * double(nested) / double(totals[CpuPost]) : 0.0,
                part_ns(CpuB), (unsigned long long)samples[CpuA],
                (unsigned long long)samples[CpuPost], (unsigned long long)samples[CpuB],
                pair_ns(CpuA), pair_ns(CpuPost), pair_ns(CpuB), hz / 1e9);
    if (index_samples != 0) {
        std::printf("Ready index push (FillReadyIndexPush): %.0f ns/draw (n %llu)\n",
                    ns(index_ticks) / double(index_samples),
                    static_cast<unsigned long long>(index_samples));
        std::array<u64, IndexPartCount> parts{};
        for (u32 i = 0; i < u32(IndexPartCount); ++i) {
            parts[i] = index_part_ticks[i].exchange(0, std::memory_order_relaxed);
        }
        const u64 entries = index_part_entries.exchange(0, std::memory_order_relaxed);
        const u64 memo_hits = index_memo_hits.exchange(0, std::memory_order_relaxed);
        const u64 memo_stale = index_memo_stale.exchange(0, std::memory_order_relaxed);
        std::printf("Ready index parts:");
        for (u32 i = 0; i < u32(IndexPartCount); ++i) {
            std::printf(" %s %.0fns |", IndexPartNames[i],
                        index_samples != 0 ? ns(parts[i]) / double(index_samples) : 0.0);
        }
        std::printf(" entries/draw %.1f, ns/entry %.1f, memo hit %llu stale %llu\n",
                    index_samples != 0 ? double(entries) / double(index_samples) : 0.0,
                    entries != 0 ? ns(index_ticks) / double(entries) : 0.0,
                    static_cast<unsigned long long>(memo_hits),
                    static_cast<unsigned long long>(memo_stale));
        const u64 setup = index_setup_ticks.exchange(0, std::memory_order_relaxed);
        const u64 walk = index_walk_ticks.exchange(0, std::memory_order_relaxed);
        const u64 finish = index_finish_ticks.exchange(0, std::memory_order_relaxed);
        const u64 scanned = index_scan_entries.exchange(0, std::memory_order_relaxed);
        std::printf("Ready index walk: setup %.0fns walk %.0fns finish %.0fns other %.0fns | "
                    "scan/draw %.1f\n",
                    index_samples != 0 ? ns(setup) / double(index_samples) : 0.0,
                    index_samples != 0 ? ns(walk) / double(index_samples) : 0.0,
                    index_samples != 0 ? ns(finish) / double(index_samples) : 0.0,
                    index_samples != 0
                        ? ns(index_ticks > setup + walk + finish
                                 ? index_ticks - setup - walk - finish
                                 : 0) /
                              double(index_samples)
                        : 0.0,
                    index_samples != 0 ? double(scanned) / double(index_samples) : 0.0);
    }
    if (copy_samples != 0) {
        std::printf("Ready index copy (worker block): %.0f ns/draw (n %llu)\n",
                    ns(copy_ticks) / double(copy_samples),
                    static_cast<unsigned long long>(copy_samples));
    }
    for (u32 part = 0; part < CpuCount; ++part) {
        if (samples[part] == 0) {
            continue;
        }
        const double total = double(totals[part]);
        u64 children = 0;
        std::printf("Ready CPU %s", CpuPartNames[part]);
        for (u32 phase = PhaseBegin[part]; phase < PhaseEnd[part]; ++phase) {
            const double share = total > 0.0 ? 100.0 * double(ticks[phase]) / total : 0.0;
            std::printf(" %s %.0fns %.1f%% |", CpuPhaseNames[phase],
                        ns(ticks[phase]) / double(samples[part]), share);
            children += ticks[phase];
        }
        // The post packing is inside stage A's total when it ran on the command thread.
        if (part == CpuA) {
            children += nested;
        }
        const u64 other = totals[part] > children ? totals[part] - children : 0;
        std::printf(" other %.0fns %.1f%%\n", ns(other) / double(samples[part]),
                    total > 0.0 ? 100.0 * double(other) / total : 0.0);
    }
    // GetGraphicsPipeline splits into its selection and the non-Ready fallback build.
    if (samples[CpuA] != 0 && ticks[PhA_Pipeline] != 0) {
        const double total = double(ticks[PhA_Pipeline]);
        u64 children = 0;
        std::printf("Ready CPU A pipeline");
        for (u32 phase = PhA_SubFirst; phase < PhA_SubEnd; ++phase) {
            const double share = total > 0.0 ? 100.0 * double(ticks[phase]) / total : 0.0;
            std::printf(" %s %.0fns %.1f%% |", CpuPhaseNames[phase],
                        ns(ticks[phase]) / double(samples[CpuA]), share);
            children += ticks[phase];
        }
        const u64 other = ticks[PhA_Pipeline] > children ? ticks[PhA_Pipeline] - children : 0;
        std::printf(" other %.0fns %.1f%%\n", ns(other) / double(samples[CpuA]),
                    total > 0.0 ? 100.0 * double(other) / total : 0.0);
    }
    // BeginDraw splits the B "dynamic" block: its own line, because these phases are inside it
    // and must not be added to B's flat sum twice.
    if (samples[CpuB] != 0 && ticks[PhB_Dynamic] != 0) {
        const double total = double(ticks[PhB_Dynamic]);
        u64 children = 0;
        std::printf("Ready CPU B dynamic");
        for (u32 phase = PhB_DynFirst; phase < PhB_DynEnd; ++phase) {
            const double share = total > 0.0 ? 100.0 * double(ticks[phase]) / total : 0.0;
            std::printf(" %s %.0fns %.1f%% |", CpuPhaseNames[phase],
                        ns(ticks[phase]) / double(samples[CpuB]), share);
            children += ticks[phase];
        }
        const u64 other = ticks[PhB_Dynamic] > children ? ticks[PhB_Dynamic] - children : 0;
        std::printf(" other %.0fns %.1f%%\n", ns(other) / double(samples[CpuB]),
                    total > 0.0 ? 100.0 * double(other) / total : 0.0);
    }
    // The pulled draw's remaining vertex work: its index resolve/emit and the empty vertex
    // input (BB_V2_READY_B_COUNTERS; the sub-phases are not collected otherwise).
    if (samples[CpuB] != 0 && ticks[PhB_Vertex] != 0) {
        const double total = double(ticks[PhB_Vertex]);
        u64 children = 0;
        std::printf("Ready CPU B vertex");
        for (u32 phase = PhB_VertexSubFirst; phase < PhB_VertexSubEnd; ++phase) {
            const double share = total > 0.0 ? 100.0 * double(ticks[phase]) / total : 0.0;
            std::printf(" %s %.0fns %.1f%% |", CpuPhaseNames[phase],
                        ns(ticks[phase]) / double(samples[CpuB]), share);
            children += ticks[phase];
        }
        const u64 other = ticks[PhB_Vertex] > children ? ticks[PhB_Vertex] - children : 0;
        std::printf(" other %.0fns %.1f%%\n", ns(other) / double(samples[CpuB]),
                    total > 0.0 ? 100.0 * double(other) / total : 0.0);
    }
}
} // namespace Vulkan::V2Ready
