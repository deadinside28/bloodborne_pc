// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: epochs and the registration memo of the Ready by-value registry. The pure derivation
// (spec key, bindless kind, null) never goes stale. A memo of the GPU table registration is
// valid only while every input the table's answer depends on is unchanged: the image-table
// epoch, the invalidation epoch, the registration sequence, a pending table flush and, for a
// T# tagged with a render target, that image's write generation (I1).
//
// The hit path does not capture those inputs one by one. A single global memo stamp is bumped at
// every site that can change a registration answer (an invalidation, a new or published
// registration sequence, a dirty-table transition, a bindless release), so a hit compares one
// counter instead of nine atomics. A write to a render target is the one input that must not
// invalidate every image memo: the memo stores the image tag its T# was registered with and that
// image's own write generation, so a written target stales only the memos of the T#s tagged with
// it. The detailed fields stay in the memo for the fold profile's miss histogram; they are read
// only on a miss (and then with a fresh detailed capture).
#pragma once

#include "common/types.h"

namespace BbResources::ReadyValues {

enum class ValueStatus : u8 {
    None = 0,
    Missing,
    Pending,
    PublishedEligible,
    ContextUnavailable,
};

/// The detailed epoch: a diagnostic snapshot taken on a miss (BB_GNM_READY_CAPTURE_PROFILE and
/// the registry shadow). `stamp` is the only field the hit path compares; the rest only name
/// which input changed. A cheap fill captures `stamp` alone (CaptureMemoEpoch).
struct ValueEpoch {
    u32 table_epoch = 0;
    u64 invalidation_epoch = 0;
    u64 registration_seq = 0;
    u64 published_seq = 0;
    u64 local_epoch = 0;
    bool table_quiet = true;
    u64 stamp = 0;
};

struct ValueMemo {
    ValueStatus status = ValueStatus::None;
    u16 table_slot = 0xFFFFu;
    u64 required_seq = 0;
    /// Image index + 1 of the render target the T# was tagged with in the registration table;
    /// 0 when the value has no image (a sampler, an untagged T#, a derived-only value).
    u32 image_tag = 0;
    /// ImageWriteGen(image_tag) at capture: a write to that target stales this memo only.
    u64 image_gen = 0;
    ValueEpoch epoch{};
};

/// The answer of one PreRegister call, as the memo records it.
struct MemoFill {
    ValueStatus status = ValueStatus::None;
    u16 table_slot = 0xFFFFu;
    u64 required_seq = 0;
    u32 image_tag = 0;
    u64 image_gen = 0;
    ValueEpoch epoch{};
};

/// The current memo stamp: one atomic. Captured before PreRegister, so a stamp change during
/// the call stales the memo instead of refreshing it.
[[nodiscard]] u64 CaptureMemoStamp() noexcept;

/// A cheap fill's epoch: the stamp only (the diagnostic fields stay zero).
[[nodiscard]] ValueEpoch CaptureMemoEpoch() noexcept;

/// Every input, for the miss histogram. Called only when the profile or the shadow is on.
[[nodiscard]] ValueEpoch CaptureValueEpoch() noexcept;

/// The hot check: the global stamp and, for a tagged T#, the image's own write generation.
/// A memo holding a non-admitting answer (Missing, ContextUnavailable) stays valid as that answer:
/// the fold refuses the draw on the status either way, so re-asking the table would only repeat it.
[[nodiscard]] bool MemoValid(const ValueMemo& memo) noexcept;

/// Which input of a memo changed. The shadow reports the histogram; zero means usable.
enum MemoMissReason : u16 {
    MemoMissNone = 0,
    MemoMissStatus = 1u << 0,          ///< the memo was never filled
    MemoMissTableNotQuiet = 1u << 1,   ///< a dirty bucket/epoch sync is waiting for a publish
    MemoMissTableEpoch = 1u << 2,
    MemoMissInvalidation = 1u << 3,
    MemoMissWrittenTargets = 1u << 4,  ///< I1: the memo's own image was written
    MemoMissRegistrationSeq = 1u << 5,
    MemoMissLocalEpoch = 1u << 6,
    MemoMissPendingPublished = 1u << 7, ///< a Pending answer has since been published
    MemoMissStamp = 1u << 8,            ///< a dirty-table transition or a bindless release
    MemoMissCount = 9,
};

/// A memo is usable only if nothing it was derived from changed. `now` is a detailed snapshot:
/// the per-image generation is read here, the global inputs come from the snapshot.
[[nodiscard]] u16 MemoMissMask(const ValueMemo& memo, const ValueEpoch& now) noexcept;

/// Invalidates every memo without touching the pure derivations (unit test hook and the explicit
/// "table unavailable" boundary: the local epoch is one of the stamp's inputs).
void InvalidateEpoch() noexcept;

/// Bumps the global memo stamp: the registration answer recorded by any memo may have changed.
/// One release add; every site that moves an epoch input calls it (see the header comment).
void NoteMemoEpoch() noexcept;

/// The write generation of the image tagged `image_tag` (index + 1). Zero for tag 0 or a tag
/// beyond the table, which MemoValid refuses: an image the table cannot track is never trusted.
[[nodiscard]] u64 ImageWriteGen(u32 image_tag) noexcept;

/// A render target was written: stales the memos of the T#s tagged with it, and only those.
void NoteImageWritten(u32 image_index) noexcept;

void ResetImageWriteGensForUnitTest() noexcept;

/// Reports the shadow counters (BB_READY_VALUE_REGISTRY=shadow); a no-op when off.
void ReportValues() noexcept;

} // namespace BbResources::ReadyValues
