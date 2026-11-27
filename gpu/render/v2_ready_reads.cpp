// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/v2_ready_reads.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <x86intrin.h>
#include <pthread.h>

#include "render/vk_draw_pipe.h"
#include "render/pipeline.h"
#include "render/rasterizer.h"
#include "render/scheduler.h"
#include "render/shader_v2.h"
#include "render/v2_bind_tables.h"
#include "render/v2_ready.h"
#include "render/v2_ready_ce_ring.h"
#include "render/v2_vertex_pull.h"
#include "cp/command_processor.h"
#include "shader/info.h"
#include "shim/bb_env.h"

namespace Vulkan::V2ReadyReads {
namespace {

/// One logged Ready draw. The pipeline outlives its queued draws (the cache never frees one while
/// the port runs); the user data is the raw register copy the push block carries.
struct Entry {
    u64 tick = 0;
    const Pipeline* pipeline = nullptr;
    std::array<u32, 16> vs_ud{};
    std::array<u32, 16> ps_ud{};
    std::array<std::array<u32, 16>, 3> aux_ud{}; ///< HS (0), DS (1), GS (2)
    std::array<u16, 5> ce_redirected_mask{};
    bool include_vertex_inputs = false;
};

/// The read ranges of resolved draws, hashed per granule: 256 bytes for ranges up to 64 KiB (SRT
/// roots are at most 4 KiB, raw constant buffers small), 64 KiB above. A slot holds the newest
/// tick noted over it; old ticks are simply free, so nothing is ever cleared. A collision only
/// makes a store wait longer.
///
/// A range above MaxRangeBytes is not tabled: a 64 KiB granule per step would resolve a 256 MiB
/// storage buffer into 4096 inserts on the first write after the draw, so the cost of one write
/// would follow the size of a buffer, not the number of draws. Such a draw counts as unbounded
/// instead (any write waits for it whole); the limit and the granules inserted are logged.
constexpr u64 MaxRangeBytes = 16_MB;

struct Ranges {
    static constexpr u32 SmallShift = 8;
    static constexpr u32 LargeShift = 16;
    static constexpr u64 SmallLimit = 64_KB;
    static constexpr u32 SmallBits = 18;
    static constexpr u32 LargeBits = 16;
    std::vector<u64> small = std::vector<u64>(1u << SmallBits);
    std::vector<u64> small_summary = std::vector<u64>(1u << LargeBits); ///< per 64 KiB granule
    std::vector<u64> large = std::vector<u64>(1u << LargeBits);
    std::atomic<u64> granules{0}; ///< inserted, the CPU cost of resolving a write's range

    static u64 Slot(u64 granule, u32 bits) {
        return (granule * 0x9E3779B97F4A7C15ull) >> (64 - bits);
    }
    static void Raise(u64& slot, u64 tick) {
        slot = std::max(slot, tick);
    }
    void Note(VAddr address, u64 size, u64 tick) {
        const VAddr end = address + size;
        u64 count = 0;
        if (size <= SmallLimit) {
            for (u64 g = address >> SmallShift; g <= (end - 1) >> SmallShift; ++g) {
                Raise(small[Slot(g, SmallBits)], tick);
                ++count;
            }
            for (u64 g = address >> LargeShift; g <= (end - 1) >> LargeShift; ++g) {
                Raise(small_summary[Slot(g, LargeBits)], tick);
                ++count;
            }
        } else {
            for (u64 g = address >> LargeShift; g <= (end - 1) >> LargeShift; ++g) {
                Raise(large[Slot(g, LargeBits)], tick);
                ++count;
            }
        }
        granules.fetch_add(count, std::memory_order_relaxed);
    }
    /// The newest tick above `done` noted over the range (0 when none).
    u64 Newest(VAddr address, u64 size, u64 done) const {
        const VAddr end = address + size;
        u64 newest = 0;
        for (u64 c = address >> LargeShift; c <= (end - 1) >> LargeShift; ++c) {
            const u64 slot = Slot(c, LargeBits);
            if (large[slot] > done) {
                newest = std::max(newest, large[slot]);
            }
            if (small_summary[slot] <= done) {
                continue;
            }
            const VAddr lo = std::max(address, c << LargeShift);
            const VAddr hi = std::min(end, (c + 1) << LargeShift);
            for (u64 g = lo >> SmallShift; g <= (hi - 1) >> SmallShift; ++g) {
                const u64 tick = small[Slot(g, SmallBits)];
                if (tick > done) {
                    newest = std::max(newest, tick);
                }
            }
        }
        return newest;
    }
};

constexpr u64 RingSize = 1u << 15;

struct State {
    std::unique_ptr<Entry[]> ring = std::make_unique<Entry[]>(RingSize);
    std::atomic<u64> head{0};          ///< written by the recording thread only
    /// The newest tick handed to NoteDraw (before `head` becomes visible): a ring overflow raises
    /// `unknown_tick` to it, so a draw lost from the ring is never under-waited even if the ticks
    /// of the ring are not monotonic (the ring producer is one thread, but a second one would
    /// break the "oldest kept bounds the lost" rule).
    std::atomic<u64> max_noted{0};
    /// Writer side; the mutex only orders stage A (drained) and stage B handing it over.
    std::mutex mutex;
    u64 cursor = 0;
    Ranges ranges;
    /// The newest tick of a draw whose reads are unknown (unresolvable descriptor, a draw
    /// recorded off the sequencer, an entry overwritten before it was resolved): any write waits.
    std::atomic<u64> unknown_tick{0};
    // Statistics (per frame line).
    std::atomic<u64> checks{0}, waits{0}, wait_cycles{0}, resolved{0}, skipped{0}, unknown{0},
        lost{0}, vsharp{0}, worker{0}, probe_ok{0}, probe_bad{0}, unknown_skipped{0};
    /// Per-branch why a draw's reads could not be bounded (Unbounded).
    std::array<std::atomic<u64>, 6> unbounded{};
    /// A trap write that found the draw pipe busy: no queued read over its range at all, the
    /// newest queued read already finished (a later unrecorded draw may still read it), and the
    /// ones BB_READY_WAIT_PIPE flushed first (diagnostic of the early return).
    std::atomic<u64> no_tick_pipe{0}, stale_tick_pipe{0}, pipe_flushed{0};
    /// Serializes the ring write. The ring is written by stage B's recording thread and by a
    /// BB_GAME_VK_DIRECT flush on the GPU thread: D1 spans are logged when the flush records them
    /// (their tick is that submission's), and an explicit BB_DRAW_PIPE=1 beside D1 keeps stage B
    /// alive for the spans D1 refuses. Uncontended in the default single-producer modes.
    std::mutex note_mutex;
    u32 logged = 0;
};

/// Why NoteEntry could not bound a draw's reads (diagnostics: the first branch that failed).
enum class Unbounded : u32 {
    Stage,      ///< a stage the Ready read enumeration does not know
    Root,       ///< an SRT root pointer or length missing from the user data
    Constants,  ///< a constants descriptor's root missing
    Resolve,    ///< a storage V# the bind tables could not resolve
    Large,      ///< a storage range above MaxRangeBytes
    VertexPull, ///< BB_V2_READY_VERTEX_PULL could not bound a pulled attribute
    Count,
};
static_assert(u32(Unbounded::Count) == 6);

State& GetState() {
    static State* state = new State;
    return *state;
}

void RaiseUnknown(State& s, u64 tick) {
    u64 seen = s.unknown_tick.load(std::memory_order_relaxed);
    while (seen < tick && !s.unknown_tick.compare_exchange_weak(seen, tick, std::memory_order_relaxed)) {
    }
}

/// Counts one unresolvable read and returns false (NoteEntry's failure).
bool NoteUnbounded(State& s, Unbounded why) {
    s.unbounded[u32(why)].fetch_add(1, std::memory_order_relaxed);
    return false;
}

/// Notes one draw's reads: the SRT roots its S_LOADs read (bounded by V2Ready::RootSpans at
/// compile time) and the raw V# buffers of its plan, resolved from the same user data and tables
/// the GPU will read. False when a read cannot be bounded. `probe` is the last range noted (the
/// self-check looks it up again), `sharp` says a V# buffer was among them.
bool NoteEntry(State& s, const Entry& e, VAddr& probe, bool& sharp) {
    Ranges& ranges = s.ranges;
    for (const auto* stage : e.pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        const bool vertex = stage->sw_stage == Shader::SwStage::Vertex;
        std::span<const u32> ud;
        switch (stage->sw_stage) {
        case Shader::SwStage::Vertex:
            ud = e.vs_ud;
            break;
        case Shader::SwStage::Fragment:
            ud = e.ps_ud;
            break;
        case Shader::SwStage::TessellationControl:
            ud = e.aux_ud[0];
            break;
        case Shader::SwStage::TessellationEval:
            ud = e.aux_ud[1];
            break;
        case Shader::SwStage::Geometry:
            ud = e.aux_ud[2];
            break;
        default:
            return NoteUnbounded(s, Unbounded::Stage);
        }
        const u32 st = u32(stage->sw_stage);
        const u16 ce_redir =
            (!ShaderV2::ReadyVerifyWanted() && st < e.ce_redirected_mask.size())
                ? e.ce_redirected_mask[st]
                : 0;
        const auto& summary = e.pipeline->GetV2StageSummary(st);
        const u32 mask = u32(e.pipeline->ReadyRootMask(st)) | summary.pending_read_mask;
        const auto root_bytes = e.pipeline->ReadyRootBytes(st);
        for (u32 root = 0; root < 16; ++root) {
            if ((mask & (1u << root)) == 0 || (ce_redir & (1u << root)) != 0) {
                continue;
            }
            const u32 bytes = std::max(root < root_bytes.size() ? root_bytes[root] : 0u,
                                       root < summary.pending_read_bytes.size()
                                           ? summary.pending_read_bytes[root] : 0u);
            if (root + 1 >= ud.size() || bytes == 0) {
                return NoteUnbounded(s, Unbounded::Root);
            }
            const VAddr address = u64(ud[root]) | (u64(ud[root + 1] & 0xFFFFu) << 32);
            if (address != 0) {
                ranges.Note(address, bytes, e.tick);
                probe = address;
            }
        }
        for (const auto& desc : e.pipeline->V2Descriptors(st)) {
            if (desc.kind == ShaderV2::DescriptorKind::Constants) {
                const u32 root = desc.source[0];
                if (root < 16 && (ce_redir & (1u << root)) != 0) {
                    continue;
                }
                if (root + 1 >= ud.size()) {
                    return NoteUnbounded(s, Unbounded::Constants);
                }
                const VAddr address = u64(ud[root]) | (u64(ud[root + 1] & 0xFFFFu) << 32);
                const u64 bytes = u64(desc.immediate[0]) + u64(desc.dwords) * 4;
                if (address != 0 && bytes != 0) {
                    ranges.Note(address, bytes, e.tick);
                    probe = address;
                }
                continue;
            }
            if (desc.kind != ShaderV2::DescriptorKind::StorageBuffer) {
                continue; // images and samplers are read from the texture cache's copies
            }
            std::array<u32, 8> words{};
            if (desc.dwords < 3 || !V2BindTables::Resolve(desc, ud, words)) {
                return NoteUnbounded(s, Unbounded::Resolve);
            }
            // As the module computes it (ReadyLoad): a 40-bit base, Gcn::Buffer::GetSize.
            const VAddr base = u64(words[0]) | (u64(words[1] & 0xFFu) << 32);
            const u32 stride = (words[1] >> 16) & 0x3FFFu;
            const u64 size = stride == 0 ? u64(words[2]) : u64(u32(words[2] * stride));
            if (base == 0 || size == 0) {
                continue;
            }
            if (size > MaxRangeBytes) {
                return NoteUnbounded(s, Unbounded::Large);
            }
            ranges.Note(base, size, e.tick);
            probe = base;
            sharp = true;
        }
        // BB_V2_READY_VERTEX_PULL (and D1 HW-VFETCH): the vertex data the module or hardware
        // vertex input loads directly from guest memory (its V# tables are roots above).
        if (vertex &&
            !V2VertexPull::NoteReads(
                *e.pipeline, ud,
                [&](VAddr address, u64 bytes) { ranges.Note(address, bytes, e.tick); },
                e.include_vertex_inputs)) {
            return NoteUnbounded(s, Unbounded::VertexPull);
        }
    }
    return true;
}

} // namespace

bool RangesWanted() {
    static const bool on = !bb_env_off("BB_V2_READY_WRITE_WAIT");
    return on;
}

bool PipeWaitWanted() {
    static const bool on = !bb_env_off("BB_READY_WAIT_PIPE");
    return on;
}

namespace {

/// A guest thread writing guest memory a queued Ready draw reads must not submit the draws
/// itself: the submission records into the sequencer's stream, and a Record there beside stage B's
/// is what corrupted the command chunk (Scheduler's ProducerScope reports it as "CONCURRENT
/// recording"). It asks the producer instead: stage A (bb:GpuComm, `SendLightCommand`: run between
/// packets, no drain of the draw pipe) puts one ordered task into the draw pipe after the packets
/// handed over before it; stage B runs the task, so the draws queued for the table are recorded
/// and go out in its submission, and the GPU runs them.
///
/// Requests are batched by number: one task covers every request issued before the task was
/// queued. A request issued after that snapshot (served < its number, `queued` cleared) is asked
/// for again by its waiter.
struct FlushRequests {
    std::mutex mutex;
    std::condition_variable_any cv;
    u64 issued = 0;         ///< requests handed out; `served` counts those a task covered
    u64 served = 0;
    bool queued = false;    ///< the task is asked for and has not run yet
    u64 requested_tick = 0; ///< newest tick a guest waits for (diagnostics)
    std::atomic<u64> requests{0};  ///< requests issued (the wait branch was taken)
    std::atomic<u64> tasks{0};     ///< flush tasks put into the draw pipe
    std::atomic<u64> flushes{0};   ///< tasks that ran and submitted (or finished)
    std::atomic<u64> watchdogs{0}; ///< 5 s reports of a wait that did not end
};

FlushRequests& GetFlushRequests() {
    static FlushRequests* requests = new FlushRequests;
    return *requests;
}

/// How often a guest write's wait for the producer reports what is stuck (diagnostics only: the
/// wait goes on; a timeout must never let the store through).
constexpr std::chrono::milliseconds GuestWaitWatchdog{5000};

/// Stage B, an ordered task: submit what the guests asked for after the draws queued before it.
/// The coarse rule (BB_V2_READY_WRITE_WAIT=0, the pass pool's stream mode) is Finish(), here too.
void ServeFlushTask(Rasterizer& rasterizer, const u8* data) {
    u64 target;
    std::memcpy(&target, data, sizeof(target));
    if (RangesWanted()) {
        rasterizer.Flush();
    } else {
        rasterizer.Finish();
    }
    FlushRequests& requests = GetFlushRequests();
    requests.flushes.fetch_add(1, std::memory_order_relaxed);
    {
        std::scoped_lock lk{requests.mutex};
        requests.served = std::max(requests.served, target);
        requests.queued = false;
        requests.requested_tick = 0;
    }
    requests.cv.notify_all();
}

/// Stage A (a light command): one task for every request issued so far. RunInOrder puts it after
/// the packets handed over before it (it drains the pipe and runs the task here without one).
void QueueFlushTask(Rasterizer& rasterizer) {
    FlushRequests& requests = GetFlushRequests();
    u64 target;
    {
        std::scoped_lock lk{requests.mutex};
        target = requests.issued;
    }
    requests.tasks.fetch_add(1, std::memory_order_relaxed);
    rasterizer.RunInOrder(&ServeFlushTask, &target, sizeof(target), BbToggle::PipelinedTasks,
                          false);
}

} // namespace

void NoteDraw(const Pipeline& pipeline, const std::array<u32, 16>& vs_ud,
              const std::array<u32, 16>& ps_ud, u64 tick, bool include_vertex_inputs,
              const std::array<u16, 5>& ce_redirected_mask) {
    if (!RangesWanted()) {
        return;
    }
    State& s = GetState();
    std::scoped_lock note_lock{s.note_mutex};
    const u64 head = s.head.load(std::memory_order_relaxed);
    Entry& e = s.ring[head & (RingSize - 1)];
    e.tick = tick;
    e.pipeline = &pipeline;
    e.vs_ud = vs_ud;
    e.ps_ud = ps_ud;
    e.ce_redirected_mask = ce_redirected_mask;
    e.include_vertex_inputs = include_vertex_inputs;
    if (pipeline.IsMultiStageReady()) {
        constexpr std::array<std::pair<Shader::SwStage, u32>, 3> kAuxMap{{
            {Shader::SwStage::TessellationControl, 0u},
            {Shader::SwStage::TessellationEval, 1u},
            {Shader::SwStage::Geometry, 2u},
        }};
        for (const auto& [sw, aux] : kAuxMap) {
            e.aux_ud[aux] = {};
            if (const Shader::Info* st = pipeline.GetStages()[u32(sw)]) {
                const auto src = st->UserData();
                std::copy_n(src.begin(), std::min(e.aux_ud[aux].size(), src.size()),
                            e.aux_ud[aux].begin());
            }
        }
    }
    // Before the entry is published: a ring overflow raises `unknown` to the newest tick noted,
    // which must cover every entry it may have lost.
    u64 max = s.max_noted.load(std::memory_order_relaxed);
    while (max < tick && !s.max_noted.compare_exchange_weak(max, tick, std::memory_order_relaxed)) {
    }
    s.head.store(head + 1, std::memory_order_release);
}

u64 NewestOver(Scheduler& scheduler, VAddr address, u64 size) {
    State& s = GetState();
    static const bool unknown_scoped = bb_env_on("BB_READY_UNKNOWN_SCOPED");
    // Whether an unresolved draw could read this write at all: outside the page table's window
    // (or a window whose blocks are not backed) no Ready module reaches the bytes. Asked before
    // the range lock: the page-table lookup takes its own locks.
    const bool unknown_applies = !unknown_scoped || V2Ready::AnyReadyRangeBacked(address, size);
    // The driver ioctl (throttled) and the tick stay out of the lock over the range table: a
    // `done` read a moment early only makes the lookup more conservative.
    auto* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    const u64 done = semaphore->KnownGpuTick();
    std::scoped_lock lock{s.mutex};
    s.checks.fetch_add(1, std::memory_order_relaxed);
    const u64 head = s.head.load(std::memory_order_acquire);
    if (head - s.cursor > RingSize) {
        // Entries overwritten before a write resolved them: the oldest one kept does not bound
        // them (a second producer would break the monotonic order), the newest tick ever noted
        // does.
        s.lost.fetch_add(head - RingSize - s.cursor, std::memory_order_relaxed);
        s.cursor = head - RingSize;
        RaiseUnknown(s, s.max_noted.load(std::memory_order_relaxed));
    }
    VAddr probe = 0;
    u64 probe_tick = 0;
    for (; s.cursor < head; ++s.cursor) {
        const Entry& e = s.ring[s.cursor & (RingSize - 1)];
        if (e.tick <= done) {
            s.skipped.fetch_add(1, std::memory_order_relaxed);
            continue; // the GPU has run it: its reads are over
        }
        s.resolved.fetch_add(1, std::memory_order_relaxed);
        VAddr last = 0;
        bool sharp = false;
        if (!NoteEntry(s, e, last, sharp)) {
            s.unknown.fetch_add(1, std::memory_order_relaxed);
            RaiseUnknown(s, e.tick);
        } else {
            if (sharp) {
                s.vsharp.fetch_add(1, std::memory_order_relaxed);
            }
            if (last != 0) {
                probe = last;
                probe_tick = e.tick;
            }
        }
    }
    u64 newest = s.ranges.Newest(address, size, done);
    if (const u64 unknown = s.unknown_tick.load(std::memory_order_relaxed); unknown > done) {
        // BB_READY_UNKNOWN_SCOPED: an unresolved draw's reads are unknown, not everywhere: the
        // module still reads guest memory only through the Ready page table. A CPU fallback write
        // outside that window (flexible RAM, labels, counters) is read by no Ready draw - not even
        // an unresolved one - so waiting for it only drains the GPU (in D1 one such write a frame
        // stalled bb:GpuComm for 40-70 ms). Inside the window every write still waits.
        if (unknown_applies) {
            newest = std::max(newest, unknown);
        } else {
            s.unknown_skipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (ShaderV2::ReadyLog()) {
        // Self-check of the live table: a range just noted (a root or a V# buffer) must be found
        // again at its tick. It only proves Note and Newest agree, not that every read is tabled.
        if (probe != 0) {
            (s.ranges.Newest(probe, 4, done) >= probe_tick ? s.probe_ok : s.probe_bad)
                .fetch_add(1, std::memory_order_relaxed);
        }
        if (s.logged < 24) {
            ++s.logged;
            std::printf("Ready CPU-write check: %#llx+%llu, done tick %llu, queued Ready draws up "
                        "to tick %llu, overlap tick %llu\n",
                        (unsigned long long)address, (unsigned long long)size,
                        (unsigned long long)done,
                        (unsigned long long)(head ? s.ring[(head - 1) & (RingSize - 1)].tick : 0),
                        (unsigned long long)newest);
        }
    }
    return newest > done ? newest : 0;
}

namespace {

/// BB_V2_READY_WRITE_WAIT_TEST=<addr>|<size>: a diagnostic range resolved in addition to the
/// write's own, so the wait branch runs in a scene whose command writes miss every Ready read.
/// `0|0` takes the newest queued Ready draw whatever it reads.
struct WaitTest {
    bool active = false;
    bool newest = false;
    VAddr address = 0;
    u64 size = 0;
};

const WaitTest& GetWaitTest() {
    static const WaitTest test = [] {
        WaitTest t;
        const char* env = bb_env("BB_V2_READY_WRITE_WAIT_TEST");
        if (env == nullptr || *env == '\0') {
            return t;
        }
        char* end = nullptr;
        t.address = VAddr(std::strtoull(env, &end, 16)); // guest addresses are logged in hex
        if (end == env || (*end != '|' && *end != '/')) {
            // Only <address hex>|<size>: a typo must not silently become `0|0`. The document
            // shows it as `<address hex>/<size>` (its table cannot hold a pipe), so both work.
            std::printf("BB_V2_READY_WRITE_WAIT_TEST=%s: not <address hex>|<size>, off\n", env);
            return t;
        }
        char* size_end = nullptr;
        t.size = std::strtoull(end + 1, &size_end, 0);
        if (size_end == end + 1) {
            std::printf("BB_V2_READY_WRITE_WAIT_TEST=%s: no size, off\n", env);
            return t;
        }
        t.newest = t.address == 0 && t.size == 0;
        t.active = t.newest || t.size != 0;
        return t;
    }();
    return test;
}

} // namespace

u64 TestTick(Scheduler& scheduler) {
    const WaitTest& test = GetWaitTest();
    if (!test.active) {
        return 0;
    }
    if (!test.newest) {
        return NewestOver(scheduler, test.address, test.size);
    }
    // The newest queued draw, resolved or not: the write waits for the whole tail of the ring.
    State& s = GetState();
    auto* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    const u64 done = semaphore->KnownGpuTick();
    std::scoped_lock lock{s.mutex};
    const u64 head = s.head.load(std::memory_order_acquire);
    u64 newest = s.unknown_tick.load(std::memory_order_relaxed);
    for (u64 c = std::max(s.cursor, head > RingSize ? head - RingSize : 0); c < head; ++c) {
        newest = std::max(newest, s.ring[c & (RingSize - 1)].tick);
    }
    return newest > done ? newest : 0;
}

void NoteWorkerStore(VAddr address, u64 size) {
    State& s = GetState();
    s.worker.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<u32> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
        std::printf("Ready CPU-write: %#llx+%llu on a pass worker, not waited (the command tasks "
                    "store it after the GPU)\n",
                    (unsigned long long)address, (unsigned long long)size);
    }
}

void NotePipeBusy(bool tick_zero, bool flushed) {
    State& s = GetState();
    if (flushed) {
        s.pipe_flushed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    (tick_zero ? s.no_tick_pipe : s.stale_tick_pipe).fetch_add(1, std::memory_order_relaxed);
    // A diagnostic line only: the counts are in the window summary. BB_V2_READY_TRAP_STATS is the
    // existing switch of the trap write's attribution; BB_READY_WAIT_PIPE is the fix that keeps
    // the write from landing under an unrecorded draw.
    static const bool tell = PipeWaitWanted() || bb_env_on("BB_V2_READY_TRAP_STATS") != 0;
    static std::atomic<u32> told{0};
    if (tell && told.fetch_add(1, std::memory_order_relaxed) < 4) {
        std::printf("Ready CPU-write: the draw pipe is busy and the newest queued read over the "
                    "write is %s; BB_READY_WAIT_PIPE=0 is set, so the trap is lifted without a "
                    "flush\n",
                    tick_zero ? "missing" : "already finished");
    }
}

void NoteWait(u64 cycles) {
    State& s = GetState();
    s.waits.fetch_add(1, std::memory_order_relaxed);
    s.wait_cycles.fetch_add(cycles, std::memory_order_relaxed);
}

void PrintSummary() {
    if (!V2Ready::Available()) {
        return;
    }
    State& s = GetState();
    const u64 checks = s.checks.exchange(0, std::memory_order_relaxed);
    const u64 waits = s.waits.exchange(0, std::memory_order_relaxed);
    const u64 cycles = s.wait_cycles.exchange(0, std::memory_order_relaxed);
    const u64 resolved = s.resolved.exchange(0, std::memory_order_relaxed);
    const u64 skipped = s.skipped.exchange(0, std::memory_order_relaxed);
    const u64 unknown = s.unknown.exchange(0, std::memory_order_relaxed);
    const u64 lost = s.lost.exchange(0, std::memory_order_relaxed);
    const u64 vsharp = s.vsharp.exchange(0, std::memory_order_relaxed);
    const u64 worker = s.worker.exchange(0, std::memory_order_relaxed);
    const u64 granules = s.ranges.granules.exchange(0, std::memory_order_relaxed);
    const u64 probe_ok = s.probe_ok.exchange(0, std::memory_order_relaxed);
    const u64 probe_bad = s.probe_bad.exchange(0, std::memory_order_relaxed);
    FlushRequests& requests = GetFlushRequests();
    std::printf("Ready CPU-write waits (%s): %llu checks, %llu waits (%.1f Mcycles, %llu on "
                "workers); draws resolved %llu, already run %llu, unbounded %llu, lost %llu, "
                "with V# %llu (%llu granules); self-check %llu ok %llu bad; guest flush requests "
                "%llu (tasks %llu, flushes %llu, watchdogs %llu)\n",
                RangesWanted() ? "ranges" : "finish", (unsigned long long)checks,
                (unsigned long long)waits, double(cycles) / 1e6, (unsigned long long)worker,
                (unsigned long long)resolved, (unsigned long long)skipped,
                (unsigned long long)unknown, (unsigned long long)lost, (unsigned long long)vsharp,
                (unsigned long long)granules, (unsigned long long)probe_ok,
                (unsigned long long)probe_bad,
                (unsigned long long)requests.requests.load(std::memory_order_relaxed),
                (unsigned long long)requests.tasks.load(std::memory_order_relaxed),
                (unsigned long long)requests.flushes.load(std::memory_order_relaxed),
                (unsigned long long)requests.watchdogs.load(std::memory_order_relaxed));
    V2ReadyCeRing::ReportStats();
    const u64 unknown_skipped = s.unknown_skipped.exchange(0, std::memory_order_relaxed);
    const auto reason = [&s](Unbounded why) {
        return s.unbounded[u32(why)].exchange(0, std::memory_order_relaxed);
    };
    const u64 reasons[] = {reason(Unbounded::Stage), reason(Unbounded::Root),
                           reason(Unbounded::Constants), reason(Unbounded::Resolve),
                           reason(Unbounded::Large), reason(Unbounded::VertexPull)};
    u64 reason_sum = 0;
    for (const u64 n : reasons) {
        reason_sum += n;
    }
    if (reason_sum != 0 || unknown_skipped != 0) {
        // The branch that made a draw unbounded (a diagnostic of the fallback draws in D1) and
        // the writes BB_READY_UNKNOWN_SCOPED spared because no Ready read can reach them.
        std::printf("Ready CPU-write unbounded draws by reason: stage %llu, root %llu, constants "
                    "%llu, resolve %llu, large %llu, vertex-pull %llu; unknown writes skipped "
                    "(not Ready-readable) %llu\n",
                    (unsigned long long)reasons[0], (unsigned long long)reasons[1],
                    (unsigned long long)reasons[2], (unsigned long long)reasons[3],
                    (unsigned long long)reasons[4], (unsigned long long)reasons[5],
                    (unsigned long long)unknown_skipped);
    }
    const u64 no_tick_pipe = s.no_tick_pipe.exchange(0, std::memory_order_relaxed);
    const u64 stale_tick_pipe = s.stale_tick_pipe.exchange(0, std::memory_order_relaxed);
    const u64 pipe_flushed = s.pipe_flushed.exchange(0, std::memory_order_relaxed);
    if (no_tick_pipe != 0 || stale_tick_pipe != 0 || pipe_flushed != 0) {
        std::printf("Ready CPU-write: draw pipe busy with no queued read %llu times, with only a "
                    "finished one %llu; flushed first %llu (BB_READY_WAIT_PIPE=%d)\n",
                    (unsigned long long)no_tick_pipe,
                    (unsigned long long)stale_tick_pipe,
                    (unsigned long long)pipe_flushed, int(PipeWaitWanted()));
    }
}

} // namespace Vulkan::V2ReadyReads

namespace Vulkan {

void Rasterizer::WaitForReadyReadsOf(VAddr address, u64 size) {
    if (!V2Ready::Available() || size == 0) {
        return;
    }
    if (!V2ReadyReads::RangesWanted()) {
        // BB_V2_READY_WRITE_WAIT=0: the coarse rule (eb04e8c).
        const u64 start = __rdtsc();
        Finish();
        V2ReadyReads::NoteWait(__rdtsc() - start);
        return;
    }
    const bool on_b = DrawPipe::OnStageB();
    if (draw_pipe && !on_b) {
        // Every Ready draw before this write must be logged: stage B records them.
        DrainDrawPipe();
    }
    // The test range first: NewestOver resolves the queued draws and moves the ring cursor, so
    // `0|0` (the newest queued draw) would find its tail empty after it.
    u64 tick = V2ReadyReads::TestTick(scheduler);
    tick = std::max(tick, V2ReadyReads::NewestOver(scheduler, address, size));
    if (tick == 0 || scheduler.IsFree(tick)) {
        return;
    }
    const u64 start = __rdtsc();
    // Rasterizer::Finish published on both stages, so does this; the function no-ops elsewhere.
    PublishSignals();
    scheduler.Wait(tick); // submits the tick first when it is still being recorded
    V2ReadyReads::NoteWait(__rdtsc() - start);
}

void Rasterizer::ReadyReadAttribution(VAddr address, u64 size, u64* chunk_tick, u64* page_tick,
                                      u64* exact_tick, u64* recording, u64* done) {
    *chunk_tick = *page_tick = *exact_tick = 0;
    *recording = scheduler.CurrentTick();
    auto* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    *done = semaphore->KnownGpuTick();
    if (!V2Ready::Available() || size == 0 || !V2ReadyReads::RangesWanted()) {
        return;
    }
    const VAddr end = address + size;
    // The same lookup the writer side does, at three granularities (the live table's granules:
    // 256 B up to 64 KiB, 64 KiB above).
    for (u64 c = address >> 16; c <= (end - 1) >> 16; ++c) {
        const VAddr lo = std::max<VAddr>(address, c << 16);
        const VAddr hi = std::min<VAddr>(end, (c + 1) << 16);
        *chunk_tick = std::max(*chunk_tick, V2ReadyReads::NewestOver(scheduler, c << 16, 64_KB));
        for (u64 p = lo >> 12; p <= (hi - 1) >> 12; ++p) {
            const VAddr plo = std::max<VAddr>(lo, p << 12);
            const VAddr phi = std::min<VAddr>(hi, (p + 1) << 12);
            *page_tick = std::max(*page_tick, V2ReadyReads::NewestOver(scheduler, plo, phi - plo));
        }
    }
    *exact_tick = V2ReadyReads::NewestOver(scheduler, address, size);
}

void Rasterizer::WaitForReadyReadsOfNoSubmit(VAddr address, u64 size) {
    if (!V2Ready::Available() || size == 0) {
        return;
    }
    const bool ranges = V2ReadyReads::RangesWanted();
    const u64 start = __rdtsc();
    V2ReadyReads::FlushRequests& requests = V2ReadyReads::GetFlushRequests();
    // A long wait prints what is stuck; it never lets the write through (the store follows the
    // fault handler's return, and the queued draws would then read the new bytes).
    const auto watchdog = [this](const char* what, u64 tick, u64 waited) {
        V2ReadyReads::FlushRequests& requests = V2ReadyReads::GetFlushRequests();
        requests.watchdogs.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<u32> reports{0};
        if (reports.fetch_add(1, std::memory_order_relaxed) >= 16) {
            return;
        }
        char name[32] = "?";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        u64 issued, served, requested;
        bool queued;
        {
            std::scoped_lock lk{requests.mutex};
            issued = requests.issued;
            served = requests.served;
            queued = requests.queued;
            requested = requests.requested_tick;
        }
        std::printf("Ready CPU-write: %s on thread %s waits %llu ms for the producer (tick %llu, "
                    "recording %llu, handed to the queue %llu, GPU finished %llu, draw pipe %s, "
                    "backlog %llu bytes; requests %llu served %llu queued %d, newest requested "
                    "tick %llu)\n",
                    what, name, (unsigned long long)waited, (unsigned long long)tick,
                    (unsigned long long)scheduler.CurrentTick(),
                    (unsigned long long)scheduler.SubmittedTick(),
                    (unsigned long long)semaphore->KnownGpuTick(),
                    DrawPipeIdle() ? "idle" : "busy",
                    (unsigned long long)(draw_pipe ? draw_pipe->Backlog() : 0),
                    (unsigned long long)issued, (unsigned long long)served, int(queued),
                    (unsigned long long)requested);
        std::fflush(stdout);
    };
    const auto request_flush = [this](u64 tick) -> u64 {
        V2ReadyReads::FlushRequests& requests = V2ReadyReads::GetFlushRequests();
        u64 number;
        bool send = false;
        {
            std::scoped_lock lk{requests.mutex};
            number = ++requests.issued;
            requests.requested_tick = std::max(requests.requested_tick, tick);
            if (!requests.queued) {
                requests.queued = true;
                send = true;
            }
        }
        requests.requests.fetch_add(1, std::memory_order_relaxed);
        if (send) {
            // Stage A, between packets: one ordered task after the draws queued before it. The
            // recording side submits; this thread never records nor submits (ProducerScope).
            liverpool->SendCommand([this] { V2ReadyReads::QueueFlushTask(*this); });
        }
        return number;
    };
    // Waits until the flush task numbered `request` ran. A task that snapshotted the requests
    // before this one is asked for again. `stop_when_submitted` keeps the old shortcut for a
    // known tick (a tick below the recording one is already in a submission on its way); the pipe
    // flush waits for the task itself, because only the task proves the queued draws were
    // recorded, and there is no tick to fall back on when the lookup found none.
    const auto wait_flush = [&](u64 request, u64 tick, bool stop_when_submitted) {
        for (;;) {
            bool covered = false;
            {
                std::unique_lock lk{requests.mutex};
                auto next_report =
                    std::chrono::steady_clock::now() + V2ReadyReads::GuestWaitWatchdog;
                while (requests.served < request && requests.queued) {
                    if (requests.cv.wait_until(lk, next_report) == std::cv_status::timeout) {
                        const auto now = std::chrono::steady_clock::now();
                        if (now >= next_report) {
                            lk.unlock();
                            watchdog("a flush request", tick, 5000);
                            lk.lock();
                            next_report = std::chrono::steady_clock::now() +
                                          V2ReadyReads::GuestWaitWatchdog;
                        }
                    }
                }
                covered = requests.served >= request;
            }
            // The flush task ran after the request, or the tick went out meanwhile.
            if (covered || (stop_when_submitted && tick != 0 && scheduler.IsSubmitted(tick))) {
                return;
            }
            // The task's snapshot of the requests was taken before this one: ask once more.
            request = request_flush(tick);
        }
    };
    u64 tick = 0;
    bool waited = false;
    if (ranges) {
        // Stage B logs a draw's reads as it records them. This thread is not stage A: no drain
        // here (DrainDrawPipe is stage A's). The draws committed but not recorded yet are still
        // covered: the flush task below goes after them in the draw pipe.
        tick = V2ReadyReads::TestTick(scheduler);
        tick = std::max(tick, V2ReadyReads::NewestOver(scheduler, address, size));
        if (!DrawPipeIdle()) {
            // A draw is still being recorded, so it is not in the read table: the lookup above
            // cannot see that it reads this range. This is true when it found nothing, and also
            // when its newest answer is an older draw the GPU already finished. The flush task
            // goes after the draws handed over before this write; wait for the task itself, then
            // look again.
            if (V2ReadyReads::PipeWaitWanted()) {
                // The request itself is identified by the submission being recorded: the lookup
                // tick may be 0 or an already finished draw, but the flush covers what this
                // recording hands over before the write.
                const u64 request_tick = scheduler.CurrentTick();
                wait_flush(request_flush(request_tick), request_tick, false);
                waited = true;
                V2ReadyReads::NotePipeBusy(tick == 0, true);
                tick = V2ReadyReads::TestTick(scheduler);
                tick = std::max(tick, V2ReadyReads::NewestOver(scheduler, address, size));
            } else {
                V2ReadyReads::NotePipeBusy(tick == 0, false);
            }
        }
        if (tick == 0 || scheduler.IsFree(tick)) {
            if (waited) {
                V2ReadyReads::NoteWait(__rdtsc() - start);
            }
            return;
        }
    }
    // Only a tick still being recorded needs a flush request: a tick below the recording one is
    // already in a submission on its way to the queue.
    if (!ranges || (!scheduler.IsSubmitted(tick) && tick >= scheduler.CurrentTick())) {
        wait_flush(request_flush(tick), tick, ranges);
        waited = true;
    }
    if (ranges) {
        // No timeout: skipping the submission wait would let the store land under the queued
        // reads. Past a watchdog interval the wait says what is stuck and goes on.
        scheduler.WaitSubmittedWork();
        scheduler.GetWorkSemaphore()->Wait(tick);
        waited = true;
    }
    if (waited) {
        V2ReadyReads::NoteWait(__rdtsc() - start);
    }
}


} // namespace Vulkan
