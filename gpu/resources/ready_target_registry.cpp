// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the render-target registry of the Ready by-value layer.
#include "resources/ready_target_registry.h"

#include <atomic>

#include "resources/ready_value_key.h"
#include "resources/ready_value_table.h"

namespace BbResources::ReadyValues {

namespace {
struct TargetHash {
    [[nodiscard]] size_t operator()(u64 base) const noexcept {
        return size_t(MixHash(base));
    }
};

using TargetTable = StripedValueTable<u64, TargetInfo, TargetHash>;
std::atomic<u64> g_target_generation{1};

TargetTable& Table() {
    static TargetTable table;
    return table;
}
} // namespace

bool NoteDrawTargets(const DrawTargets& targets) noexcept {
    bool changed = false;
    for (u32 i = 0; i < targets.count && i < targets.targets.size(); ++i) {
        const DrawTargetDesc& desc = targets.targets[i];
        if (desc.base == 0) {
            continue;
        }
        TargetInfo info{};
        if (Table().Find(desc.base, info)) {
            if (info.width == desc.width && info.height == desc.height &&
                info.depth == desc.depth && info.format == desc.format &&
                info.kind == desc.kind && info.index == desc.index) {
                continue;
            }
            info.width = desc.width;
            info.height = desc.height;
            info.depth = desc.depth;
            info.format = desc.format;
            info.kind = desc.kind;
            info.index = desc.index;
            info.generation = g_target_generation.fetch_add(1, std::memory_order_acq_rel) + 1u;
            Table().Upsert(desc.base, info);
            changed = true;
            continue;
        }
        info.base = desc.base;
        info.width = desc.width;
        info.height = desc.height;
        info.depth = desc.depth;
        info.format = desc.format;
        info.kind = desc.kind;
        info.index = desc.index;
        info.generation = g_target_generation.fetch_add(1, std::memory_order_acq_rel) + 1u;
        Table().Upsert(desc.base, info);
        changed = true;
    }
    return changed;
}

bool FindTarget(u64 base, TargetInfo& out) noexcept {
    return Table().Find(base, out);
}

u64 TargetGeneration() noexcept {
    return g_target_generation.load(std::memory_order_acquire);
}

u32 TargetCount() noexcept {
    return Table().Size();
}

void ResetTargetsForUnitTest() noexcept {
    Table().Clear();
    g_target_generation.store(1, std::memory_order_release);
}

} // namespace BbResources::ReadyValues
