// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the Ready by-value registry's epoch stamps, memo validity and image write generations.
#include "resources/ready_value_epoch.h"

#include <atomic>

#include "render/v2_ready.h"

namespace BbResources::ReadyValues {

namespace {
std::atomic<u64> g_local_epoch{1};
/// Bumped by NoteMemoEpoch: the hit path's only global load.
std::atomic<u64> g_memo_stamp{1};

/// Image index -> write generation. The table is indexed by the slot-vector index, so a hit is
/// one load with no key compare. An index beyond it (never seen in practice) is refused by
/// MemoValid: an image the table cannot track is not trusted to keep a memo fresh.
constexpr u32 kImageGenSlots = 1u << 16;
std::atomic<u64> g_image_gen[kImageGenSlots];

ValueEpoch CaptureRaw() noexcept {
    ValueEpoch epoch{};
    epoch.table_epoch = Vulkan::V2Ready::CurrentEpoch();
    epoch.invalidation_epoch = Vulkan::V2Ready::InvalidationEpoch();
    epoch.registration_seq = Vulkan::V2Ready::RegistrationSeq();
    epoch.published_seq = Vulkan::V2Ready::PublishedSeq();
    epoch.local_epoch = g_local_epoch.load(std::memory_order_acquire);
    epoch.stamp = g_memo_stamp.load(std::memory_order_acquire);
    return epoch;
}
} // namespace

u64 CaptureMemoStamp() noexcept {
    return g_memo_stamp.load(std::memory_order_acquire);
}

ValueEpoch CaptureMemoEpoch() noexcept {
    ValueEpoch epoch{};
    epoch.stamp = CaptureMemoStamp();
    return epoch;
}

ValueEpoch CaptureValueEpoch() noexcept {
    ValueEpoch epoch = CaptureRaw();
    epoch.table_quiet = !Vulkan::V2Ready::HasTableFlushWork();
    return epoch;
}

bool MemoValid(const ValueMemo& memo) noexcept {
    if (memo.status == ValueStatus::None) {
        return false;
    }
    if (memo.epoch.stamp != g_memo_stamp.load(std::memory_order_acquire)) {
        return false;
    }
    if (memo.image_tag == 0) {
        return true;
    }
    if (memo.image_tag > kImageGenSlots) {
        return false;
    }
    return g_image_gen[memo.image_tag - 1u].load(std::memory_order_acquire) == memo.image_gen;
}

u64 ImageWriteGen(u32 image_tag) noexcept {
    if (image_tag == 0 || image_tag > kImageGenSlots) {
        return 0;
    }
    return g_image_gen[image_tag - 1u].load(std::memory_order_acquire);
}

void NoteImageWritten(u32 image_index) noexcept {
    if (image_index >= kImageGenSlots) {
        return;
    }
    g_image_gen[image_index].fetch_add(1, std::memory_order_release);
}

void ResetImageWriteGensForUnitTest() noexcept {
    for (auto& gen : g_image_gen) {
        gen.store(0, std::memory_order_relaxed);
    }
}

u16 MemoMissMask(const ValueMemo& memo, const ValueEpoch& now) noexcept {
    if (memo.status == ValueStatus::None) {
        return MemoMissStatus;
    }
    u16 mask = 0;
    if (!now.table_quiet) {
        mask |= MemoMissTableNotQuiet;
    }
    if (memo.epoch.table_epoch != now.table_epoch) {
        mask |= MemoMissTableEpoch;
    }
    if (memo.epoch.invalidation_epoch != now.invalidation_epoch) {
        mask |= MemoMissInvalidation;
    }
    // I1, per image: only a write to the memo's own target is a reason to refuse it. A write to
    // another target changed no input the memo's answer depends on.
    if (memo.image_tag != 0 && memo.image_gen != ImageWriteGen(memo.image_tag)) {
        mask |= MemoMissWrittenTargets;
    }
    if (memo.epoch.registration_seq != now.registration_seq) {
        mask |= MemoMissRegistrationSeq;
    }
    if (memo.epoch.local_epoch != now.local_epoch) {
        mask |= MemoMissLocalEpoch;
    }
    // A Pending memo is only the answer while its sequence is unpublished; after the flush the
    // direct PreRegister answers PublishedEligible and the memo must be refilled. The other
    // statuses are not useful as a memo.
    if (memo.status == ValueStatus::Pending) {
        if (memo.required_seq == 0 || now.published_seq >= memo.required_seq) {
            mask |= MemoMissPendingPublished;
        }
    } else if (memo.status != ValueStatus::PublishedEligible) {
        mask |= MemoMissStatus;
    }
    // A stamp change no detailed field explains: a dirty-table transition or a bindless release
    // between the fill and the miss. Nothing the memo can name, but nothing it may trust either.
    if (mask == 0 && memo.epoch.stamp != now.stamp) {
        mask |= MemoMissStamp;
    }
    return mask;
}

void NoteMemoEpoch() noexcept {
    g_memo_stamp.fetch_add(1, std::memory_order_release);
}

void InvalidateEpoch() noexcept {
    g_local_epoch.fetch_add(1, std::memory_order_release);
    NoteMemoEpoch();
}

void ReportValues() noexcept {}

} // namespace BbResources::ReadyValues
