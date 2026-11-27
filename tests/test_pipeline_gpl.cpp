// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Tests VK_EXT_graphics_pipeline_library infrastructure: GplManager key hashing/equality,
// 4-part library creation & deduplication, LinkFast, telemetry, and clean Shutdown.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "render/pipeline_gpl.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

// Minimal valid SPIR-V 1.3 Vertex Shader:
//   OpCapability Shader
//   OpMemoryModel Logical GLSL450
//   OpEntryPoint Vertex %main "main" %gl_Position
//   OpDecorate %gl_Position BuiltIn Position
//   %void = OpTypeVoid
//   %fn = OpTypeFunction %void
//   %f32 = OpTypeFloat 32
//   %v4f32 = OpTypeVector %f32 4
//   %ptr_out_v4f32 = OpTypePointer Output %v4f32
//   %gl_Position = OpVariable %ptr_out_v4f32 Output
//   %c0 = OpConstant %f32 0.0
//   %c1 = OpConstant %f32 1.0
//   %pos_val = OpConstantComposite %v4f32 %c0 %c0 %c0 %c1
//   %main = OpFunction %void None %fn
//   %entry = OpLabel
//   OpStore %gl_Position %pos_val
//   OpReturn
//   OpFunctionEnd
constexpr auto kMinimalVertSpv = std::to_array<u32>({
    0x07230203u, 0x00010300u, 0x00080001u, 13u,        0u,
    0x00020011u, 1u,                                             // OpCapability Shader
    0x0003000Eu, 0u,         1u,                                 // OpMemoryModel Logical GLSL450
    0x0006000Fu, 0u,         1u,         0x6E69616Du, 0u,   2u,  // OpEntryPoint Vertex %1 "main" %2
    0x00040047u, 2u,         11u,        0u,                     // OpDecorate %2 BuiltIn Position
    0x00020013u, 3u,                                             // %3 = OpTypeVoid
    0x00030021u, 4u,         3u,                                 // %4 = OpTypeFunction %3
    0x00030016u, 5u,         32u,                                // %5 = OpTypeFloat 32
    0x00040017u, 6u,         5u,         4u,                     // %6 = OpTypeVector %5 4
    0x00040020u, 7u,         3u,         6u,                     // %7 = OpTypePointer Output %6
    0x0004003Bu, 7u,         2u,         3u,                     // %2 = OpVariable %7 Output
    0x0004002Bu, 5u,         8u,         0x00000000u,            // %8 = OpConstant %5 0.0
    0x0004002Bu, 5u,         9u,         0x3F800000u,            // %9 = OpConstant %5 1.0
    0x0007002Cu, 6u,         10u,        8u,          8u,   8u, 9u, // %10 = OpConstantComposite
    0x00050036u, 3u,         1u,         0u,          4u,        // %1 = OpFunction %3 None %4
    0x000200F8u, 11u,                                            // %11 = OpLabel
    0x0003003Eu, 2u,         10u,                                // OpStore %2 %10
    0x000100FDu,                                                 // OpReturn
    0x00010038u,                                                 // OpFunctionEnd
});

// Minimal valid SPIR-V 1.3 Fragment Shader:
//   OpCapability Shader
//   OpMemoryModel Logical GLSL450
//   OpEntryPoint Fragment %main "main" %out_color
//   OpExecutionMode %main OriginUpperLeft
//   OpDecorate %out_color Location 0
//   ... writes vec4(1, 0, 0, 1) to location 0
constexpr auto kMinimalFragSpv = std::to_array<u32>({
    0x07230203u, 0x00010300u, 0x00080001u, 13u,        0u,
    0x00020011u, 1u,                                             // OpCapability Shader
    0x0003000Eu, 0u,         1u,                                 // OpMemoryModel Logical GLSL450
    0x0006000Fu, 4u,         1u,         0x6E69616Du, 0u,   2u,  // OpEntryPoint Fragment %1 "main" %2
    0x00030010u, 1u,         7u,                                 // OpExecutionMode %1 OriginUpperLeft
    0x00040047u, 2u,         30u,        0u,                     // OpDecorate %2 Location 0
    0x00020013u, 3u,                                             // %3 = OpTypeVoid
    0x00030021u, 4u,         3u,                                 // %4 = OpTypeFunction %3
    0x00030016u, 5u,         32u,                                // %5 = OpTypeFloat 32
    0x00040017u, 6u,         5u,         4u,                     // %6 = OpTypeVector %5 4
    0x00040020u, 7u,         3u,         6u,                     // %7 = OpTypePointer Output %6
    0x0004003Bu, 7u,         2u,         3u,                     // %2 = OpVariable %7 Output
    0x0004002Bu, 5u,         8u,         0x00000000u,            // %8 = OpConstant %5 0.0
    0x0004002Bu, 5u,         9u,         0x3F800000u,            // %9 = OpConstant %5 1.0
    0x0007002Cu, 6u,         10u,        9u,          8u,   8u, 9u, // %10 = OpConstantComposite
    0x00050036u, 3u,         1u,         0u,          4u,        // %1 = OpFunction %3 None %4
    0x000200F8u, 11u,                                            // %11 = OpLabel
    0x0003003Eu, 2u,         10u,                                // OpStore %2 %10
    0x000100FDu,                                                 // OpReturn
    0x00010038u,                                                 // OpFunctionEnd
});

void TestKeyHashingAndEquality() {
    Vulkan::GplVertexInputKey vi1{};
    Vulkan::GplVertexInputKey vi2{};
    Check(vi1 == vi2, "VI key default equality");
    Check(Vulkan::GplVertexInputKeyHash{}(vi1) == Vulkan::GplVertexInputKeyHash{}(vi2),
          "VI key hash equality");
    vi2.topology = vk::PrimitiveTopology::eLineList;
    Check(vi1 != vi2, "VI key inequality on topology");

    Vulkan::GplPreRasterKey pr1{.vs_hash = 0x1234ULL};
    Vulkan::GplPreRasterKey pr2{.vs_hash = 0x1234ULL};
    Check(pr1 == pr2, "PreRaster key equality");
    Check(Vulkan::GplPreRasterKeyHash{}(pr1) == Vulkan::GplPreRasterKeyHash{}(pr2),
          "PreRaster key hash equality");
    pr2.polygon_mode = vk::PolygonMode::eLine;
    Check(pr1 != pr2, "PreRaster key inequality on polygon_mode");

    Vulkan::GplFragmentShaderKey fs1{.fs_hash = 0xABCDULL, .color_spec_hash = 0x55ULL};
    Vulkan::GplFragmentShaderKey fs2{.fs_hash = 0xABCDULL, .color_spec_hash = 0x55ULL};
    Check(fs1 == fs2, "FragmentShader key equality");
    Check(Vulkan::GplFragmentShaderKeyHash{}(fs1) == Vulkan::GplFragmentShaderKeyHash{}(fs2),
          "FragmentShader key hash equality");
    fs2.sample_shading_enable = true;
    Check(fs1 != fs2, "FragmentShader key inequality on sample_shading");

    Vulkan::GplFragmentOutputKey fo1{.num_color_attachments = 1};
    fo1.color_formats[0] = vk::Format::eR8G8B8A8Unorm;
    Vulkan::GplFragmentOutputKey fo2 = fo1;
    Check(fo1 == fo2, "FragmentOutput key equality");
    Check(Vulkan::GplFragmentOutputKeyHash{}(fo1) == Vulkan::GplFragmentOutputKeyHash{}(fo2),
          "FragmentOutput key hash equality");
    fo2.depth_format = vk::Format::eD32Sfloat;
    Check(fo1 != fo2, "FragmentOutput key inequality on depth_format");

    std::array<u32, Shader::AbiV2::SpecConstantCount> spec{};
    spec[0] = 1;
    spec[55] = 42;
    Check(Vulkan::GplManager::HashColorSpecConstants(spec) ==
              Vulkan::GplManager::HashColorSpecConstants(spec),
          "HashColorSpecConstants deterministic");

    Vulkan::GplFragmentOutputDesc fo_desc{};
    fo_desc.blend_attachments[0].blendEnable = true;
    Check(Vulkan::GplManager::HashBlendState(fo_desc, 1) ==
              Vulkan::GplManager::HashBlendState(fo_desc, 1),
          "HashBlendState deterministic");
}

bool HasVulkanGpu() {
#ifdef _WIN32
    static vk::detail::DynamicLoader loader;
#else
    static vk::detail::DynamicLoader loader{"libvulkan.so.1"};
#endif
    if (!loader.success()) {
        return false;
    }
    const auto vkGetInstanceProcAddr =
        loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) {
        return false;
    }
    vk::detail::DispatchLoaderDynamic d;
    d.init(vkGetInstanceProcAddr);
    if (!d.vkCreateInstance) {
        return false;
    }
    const vk::ApplicationInfo app_info{
        .pApplicationName = "test_pipeline_gpl",
        .apiVersion = VK_API_VERSION_1_3,
    };
    auto [res, inst] = vk::createInstanceUnique({.pApplicationInfo = &app_info}, nullptr, d);
    if (res != vk::Result::eSuccess) {
        return false;
    }
    d.init(*inst);
    const auto [dev_res, devs] = inst->enumeratePhysicalDevices(d);
    return dev_res == vk::Result::eSuccess && !devs.empty();
}

void TestGplVulkan() {
    if (!HasVulkanGpu()) {
        std::printf("SKIP: no Vulkan GPU available for GplManager Vulkan test\n");
        return;
    }

    const char* val_env = std::getenv("BB_VK_VALIDATION");
    const bool enable_validation = val_env && val_env[0] == '1';
    Vulkan::Instance instance(0, enable_validation);

    if (!instance.IsGraphicsPipelineLibrarySupported()) {
        std::printf("SKIP: VK_EXT_graphics_pipeline_library not supported or disabled\n");
        return;
    }

#ifdef _WIN32
    static vk::detail::DynamicLoader loader;
#else
    static vk::detail::DynamicLoader loader{"libvulkan.so.1"};
#endif
    vk::detail::DispatchLoaderDynamic d;
    d.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
    d.init(instance.GetInstance());
    d.init(instance.GetDevice());

    const vk::Device device = instance.GetDevice();
    auto [layout_res, layout] = device.createPipelineLayoutUnique({}, nullptr, d);
    Check(layout_res == vk::Result::eSuccess, "create empty pipeline layout");
    if (layout_res != vk::Result::eSuccess) {
        return;
    }

    auto [vs_res, vs_mod] = device.createShaderModuleUnique({
        .codeSize = kMinimalVertSpv.size() * sizeof(u32),
        .pCode = kMinimalVertSpv.data(),
    }, nullptr, d);
    Check(vs_res == vk::Result::eSuccess, "create minimal VS shader module");

    auto [fs_res, fs_mod] = device.createShaderModuleUnique({
        .codeSize = kMinimalFragSpv.size() * sizeof(u32),
        .pCode = kMinimalFragSpv.data(),
    }, nullptr, d);
    Check(fs_res == vk::Result::eSuccess, "create minimal FS shader module");
    if (vs_res != vk::Result::eSuccess || fs_res != vk::Result::eSuccess) {
        return;
    }

    Vulkan::GplManager gpl(instance);
    Check(gpl.IsSupported(), "GplManager::IsSupported() true");

    const Vulkan::GplVertexInputKey vi_key{
        .topology = vk::PrimitiveTopology::eTriangleList,
        .primitive_restart_enable = false,
        .vertex_input_dynamic_state = instance.IsVertexInputDynamicState(),
    };
    const Vulkan::GplPreRasterKey pr_key{
        .vs_hash = 0x1111ULL,
        .layout = *layout,
    };
    const Vulkan::GplPreRasterDesc pr_desc{
        .vs_module = *vs_mod,
    };
    const Vulkan::GplFragmentShaderKey fs_key{
        .fs_hash = 0x2222ULL,
        .layout = *layout,
        .rasterization_samples = vk::SampleCountFlagBits::e1,
    };
    const Vulkan::GplFragmentShaderDesc fs_desc{
        .fs_module = *fs_mod,
    };
    Vulkan::GplFragmentOutputDesc fo_desc{};
    fo_desc.blend_attachments[0].colorWriteMask =
        vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
        vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
    Vulkan::GplFragmentOutputKey fo_key{
        .num_color_attachments = 1,
        .rasterization_samples = vk::SampleCountFlagBits::e1,
        .blend_hash = Vulkan::GplManager::HashBlendState(fo_desc, 1),
    };
    fo_key.color_formats[0] = vk::Format::eR8G8B8A8Unorm;

    // First lookup: 4 misses
    const vk::Pipeline vi1 = gpl.GetOrCreateVertexInput(vi_key);
    const vk::Pipeline pr1 = gpl.GetOrCreatePreRaster(pr_key, pr_desc);
    const vk::Pipeline fs1 = gpl.GetOrCreateFragmentShader(fs_key, fs_desc);
    const vk::Pipeline fo1 = gpl.GetOrCreateFragmentOutput(fo_key, fo_desc);
    Check(vi1 && pr1 && fs1 && fo1, "all 4 GPL libraries created");

    auto stats = gpl.GetStats();
    Check(stats.misses == 4 && stats.hits == 0, "4 misses on initial creation");
    Check(stats.vertex_input_count == 1 && stats.pre_raster_count == 1 &&
              stats.fragment_shader_count == 1 && stats.fragment_output_count == 1,
          "1 library of each type counted");

    // Second lookup: 4 hits, identical handles
    const vk::Pipeline vi2 = gpl.GetOrCreateVertexInput(vi_key);
    const vk::Pipeline pr2 = gpl.GetOrCreatePreRaster(pr_key, pr_desc);
    const vk::Pipeline fs2 = gpl.GetOrCreateFragmentShader(fs_key, fs_desc);
    const vk::Pipeline fo2 = gpl.GetOrCreateFragmentOutput(fo_key, fo_desc);
    Check(vi2 == vi1 && pr2 == pr1 && fs2 == fs1 && fo2 == fo1,
          "deduplication returns identical cached VkPipeline handles");

    stats = gpl.GetStats();
    Check(stats.hits == 4 && stats.misses == 4, "4 hits on second lookup");

    // Fast link
    vk::UniquePipeline linked = gpl.LinkFast(vi1, pr1, fs1, fo1, *layout);
    Check(bool(linked), "LinkFast produced valid VkPipeline");
    device.destroyPipeline(linked.release(), nullptr, d);
    stats = gpl.GetStats();
    Check(stats.fast_links == 1, "fast_links == 1");
    Check(stats.AvgFastLinkUs() > 0.0, "AvgFastLinkUs > 0");
    std::printf("GPL LinkFast: %.2f us (fast_linking=%d, independent_interp=%d)\n",
                stats.AvgFastLinkUs(), instance.IsGplFastLinkingSupported() ? 1 : 0,
                instance.IsGplIndependentInterpolationSupported() ? 1 : 0);

    // Optional LTO link if enabled via BB_GPL_LTO=1
    if (gpl.RetainsLtoInfo()) {
        vk::UniquePipeline lto_linked = gpl.LinkOptimized(vi1, pr1, fs1, fo1, *layout);
        Check(bool(lto_linked), "LinkOptimized produced valid VkPipeline");
        device.destroyPipeline(lto_linked.release(), nullptr, d);
        stats = gpl.GetStats();
        Check(stats.optimized_links == 1, "optimized_links == 1");
    }

    // Clean shutdown (and idempotent second Shutdown)
    gpl.Shutdown();
    gpl.Shutdown();
}

} // namespace

int main() {
    TestKeyHashingAndEquality();
    TestGplVulkan();
    if (failures != 0) {
        std::fprintf(stderr, "FAILED: %d check(s)\n", failures);
        return 1;
    }
    std::printf("PASS: test_pipeline_gpl\n");
    return 0;
}
