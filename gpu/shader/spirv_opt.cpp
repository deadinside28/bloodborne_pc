// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "shader/spirv_opt.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>

#include "shim/bb_env.h"

#if defined(BB_HAVE_SPIRV_TOOLS) && !defined(_WIN32)
#include <spirv-tools/libspirv.hpp>
#include <spirv-tools/optimizer.hpp>
#endif

namespace Shader::SpirvOpt {

namespace {

std::atomic<u64> optimized{0};
std::atomic<u64> failed{0};
std::atomic<u64> invalid{0};
std::atomic<u64> nanoseconds{0};
std::mutex failures_mutex;
std::vector<Failure> failures;
std::set<std::pair<u64, u64>> optimized_modules;

void RecordFailure(u64 program, u64 permutation, const std::string& reason) {
    if (program == 0) {
        return;
    }
    std::scoped_lock lock{failures_mutex};
    failures.push_back({program, permutation, reason});
}

} // namespace

bool Enabled() {
#if defined(BB_HAVE_SPIRV_TOOLS) && !defined(_WIN32)
    static const bool enabled = [] {
        const char* value = bb_env("BB_SHADER_OPT");
        return value && value[0] == '1';
    }();
    return enabled;
#else
    return false;
#endif
}

Counters GetCounters() {
    return {optimized.load(std::memory_order_relaxed), failed.load(std::memory_order_relaxed),
            invalid.load(std::memory_order_relaxed), nanoseconds.load(std::memory_order_relaxed)};
}

std::vector<Failure> Failures() {
    std::scoped_lock lock{failures_mutex};
    return failures;
}

bool WasOptimized(u64 program, u64 permutation) {
    std::scoped_lock lock{failures_mutex};
    return optimized_modules.contains({program, permutation});
}

#if defined(BB_HAVE_SPIRV_TOOLS) && !defined(_WIN32)

bool Optimize(std::vector<u32>& spv, std::string* error, u64 program, u64 permutation) {
    const auto start = std::chrono::steady_clock::now();
    constexpr spv_target_env env = SPV_ENV_VULKAN_1_3;
    std::string message;
    {
        spvtools::SpirvTools tools{env};
        tools.SetMessageConsumer([&](spv_message_level_t, const char*, const spv_position_t&,
                                     const char* text) { message = text ? text : "invalid SPIR-V"; });
        if (spv.empty() || !tools.Validate(spv.data(), spv.size())) {
            ++invalid;
            const std::string reason =
                "input: " + (message.empty() ? std::string{"spirv-val failed"} : message);
            if (error) {
                *error = reason;
            }
            RecordFailure(program, permutation, reason);
            return false;
        }
    }

    spvtools::Optimizer optimizer{env};
    optimizer.SetMessageConsumer([&](spv_message_level_t, const char*, const spv_position_t&,
                                     const char* text) { message = text ? text : "optimizer failed"; });
    optimizer.RegisterPerformancePasses();
    std::vector<u32> out;
    if (!optimizer.Run(spv.data(), spv.size(), &out)) {
        ++failed;
        const std::string reason = message.empty() ? "spirv-opt failed" : message;
        if (error) {
            *error = reason;
        }
        RecordFailure(program, permutation, reason);
        return false;
    }
    {
        spvtools::SpirvTools tools{env};
        std::string output_message;
        tools.SetMessageConsumer([&](spv_message_level_t, const char*, const spv_position_t&,
                                     const char* text) {
            output_message = text ? text : "invalid SPIR-V";
        });
        if (!tools.Validate(out.data(), out.size())) {
            ++invalid;
            const std::string reason =
                "output: " + (output_message.empty() ? std::string{"spirv-val failed"}
                                                     : output_message);
            if (error) {
                *error = reason;
            }
            RecordFailure(program, permutation, reason);
            return false;
        }
    }
    spv = std::move(out);
    ++optimized;
    {
        std::scoped_lock lock{failures_mutex};
        optimized_modules.emplace(program, permutation);
    }
    nanoseconds.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count()),
                          std::memory_order_relaxed);
    return true;
}

#else

bool Optimize(std::vector<u32>&, std::string* error, u64 program, u64 permutation) {
    if (error) {
        *error = "SPIRV-Tools is not linked in this build";
    }
    RecordFailure(program, permutation, "SPIRV-Tools is not linked in this build");
    return false;
}

#endif

} // namespace Shader::SpirvOpt
