// vkprobe: what the CubeXX's Mali Vulkan ICD offers (no loader on the device: the ICD is opened directly).
// Build (WSL): clang --target=aarch64-linux-gnu --sysroot=$HALO3_SYSROOT -I ~/h700/deps/vkinc -O1 vkprobe.c -ldl -o vkprobe
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static PFN_vkGetInstanceProcAddr gipa;
#define LOAD(inst, name) PFN_##name name = (PFN_##name)gipa(inst, #name)

static void format(VkInstance inst, VkPhysicalDevice pd, VkFormat f, const char *name)
{
    LOAD(inst, vkGetPhysicalDeviceFormatProperties);
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(pd, f, &p);
    const VkFormatFeatureFlags t = p.optimalTilingFeatures;
    printf("  %-28s sample %d filter %d color %d blend %d depth %d storage %d (buffer: vertex %d)\n", name,
           !!(t & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT), !!(t & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT),
           !!(t & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT), !!(t & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT),
           !!(t & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT), !!(t & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT),
           !!(p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT));
}

int main(void)
{
    const char *libs[] = {"libvulkan.so.1", "libmali.so", "libmali.so.0", 0};
    void *lib = 0;
    for (int i = 0; libs[i] && !lib; i++)
        if ((lib = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL)))
            printf("opened %s\n", libs[i]);
    if (!lib) { printf("no Vulkan library: %s\n", dlerror()); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) { printf("no GetInstanceProcAddr\n"); return 1; }
    typedef VkResult (*negotiate_t)(uint32_t *);
    negotiate_t negotiate = (negotiate_t)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) { uint32_t v = 5; VkResult r = negotiate(&v); printf("ICD interface version %u (%d)\n", v, r); }

    LOAD(0, vkEnumerateInstanceExtensionProperties);
    LOAD(0, vkCreateInstance);
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(0, &n, 0);
    VkExtensionProperties *ie = calloc(n, sizeof(*ie));
    vkEnumerateInstanceExtensionProperties(0, &n, ie);
    printf("instance extensions (%u):", n);
    const char *want[16]; uint32_t nwant = 0;
    for (uint32_t i = 0; i < n; i++) {
        printf(" %s", ie[i].extensionName);
        if (!strcmp(ie[i].extensionName, "VK_KHR_surface") || !strcmp(ie[i].extensionName, "VK_KHR_display") ||
            !strcmp(ie[i].extensionName, "VK_KHR_get_physical_device_properties2"))
            want[nwant++] = ie[i].extensionName;
    }
    printf("\n");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkprobe", 1, 0, 0, VK_API_VERSION_1_0};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, nwant, want};
    VkInstance inst;
    VkResult r = vkCreateInstance(&ici, 0, &inst);
    if (r != VK_SUCCESS) { printf("vkCreateInstance: %d\n", r); return 1; }
    LOAD(inst, vkEnumeratePhysicalDevices);
    LOAD(inst, vkGetPhysicalDeviceProperties);
    LOAD(inst, vkGetPhysicalDeviceFeatures);
    LOAD(inst, vkGetPhysicalDeviceMemoryProperties);
    LOAD(inst, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(inst, vkEnumerateDeviceExtensionProperties);
    uint32_t np = 0;
    vkEnumeratePhysicalDevices(inst, &np, 0);
    if (!np) { printf("no physical devices\n"); return 1; }
    VkPhysicalDevice pd;
    np = 1;
    vkEnumeratePhysicalDevices(inst, &np, &pd);
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(pd, &p);
    printf("device %s api %u.%u.%u driver 0x%x vendor 0x%x id 0x%x\n", p.deviceName, VK_VERSION_MAJOR(p.apiVersion),
           VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion), p.driverVersion, p.vendorID, p.deviceID);
    const VkPhysicalDeviceLimits *l = &p.limits;
    printf("limits: image2D %u, sets %u, push %u, ubo range %u, ssbo range %u, per-stage samplers %u ubos %u ssbos %u "
           "images %u textures %u, color attachments %u, compute invocations %u, timestampPeriod %.2f (graphics+compute "
           "timestamps %u), minUBOalign %llu, nonCoherentAtom %llu, maxSamplerAniso %.0f, viewports %u\n",
           l->maxImageDimension2D, l->maxBoundDescriptorSets, l->maxPushConstantsSize, l->maxUniformBufferRange,
           l->maxStorageBufferRange, l->maxPerStageDescriptorSamplers, l->maxPerStageDescriptorUniformBuffers,
           l->maxPerStageDescriptorStorageBuffers, l->maxPerStageDescriptorStorageImages,
           l->maxPerStageDescriptorSampledImages, l->maxColorAttachments, l->maxComputeWorkGroupInvocations,
           l->timestampPeriod, l->timestampComputeAndGraphics, (unsigned long long)l->minUniformBufferOffsetAlignment,
           (unsigned long long)l->nonCoherentAtomSize, l->maxSamplerAnisotropy, l->maxViewports);
    VkPhysicalDeviceFeatures f;
    vkGetPhysicalDeviceFeatures(pd, &f);
    printf("features: robustBuffer %u fullUint32Index %u imageCubeArray %u independentBlend %u geometry %u tess %u "
           "sampleRateShading %u dualSrcBlend %u logicOp %u multiDrawIndirect %u drawIndirectFirstInstance %u "
           "depthClamp %u depthBiasClamp %u fillModeNonSolid %u wideLines %u largePoints %u samplerAnisotropy %u "
           "BC %u ETC2 %u ASTC %u occlusionPrecise %u pipelineStats %u vertexStoresAtomics %u fragmentStoresAtomics %u "
           "shaderStorageImageWriteWithoutFormat %u shaderClipDistance %u shaderCullDistance %u float64 %u int64 %u "
           "int16 %u\n", f.robustBufferAccess, f.fullDrawIndexUint32, f.imageCubeArray, f.independentBlend,
           f.geometryShader, f.tessellationShader, f.sampleRateShading, f.dualSrcBlend, f.logicOp, f.multiDrawIndirect,
           f.drawIndirectFirstInstance, f.depthClamp, f.depthBiasClamp, f.fillModeNonSolid, f.wideLines, f.largePoints,
           f.samplerAnisotropy, f.textureCompressionBC, f.textureCompressionETC2, f.textureCompressionASTC_LDR,
           f.occlusionQueryPrecise, f.pipelineStatisticsQuery, f.vertexPipelineStoresAndAtomics,
           f.fragmentStoresAndAtomics, f.shaderStorageImageWriteWithoutFormat, f.shaderClipDistance,
           f.shaderCullDistance, f.shaderFloat64, f.shaderInt64, f.shaderInt16);
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(pd, &m);
    for (uint32_t i = 0; i < m.memoryHeapCount; i++)
        printf("heap %u: %llu MB flags 0x%x\n", i, (unsigned long long)(m.memoryHeaps[i].size >> 20), m.memoryHeaps[i].flags);
    for (uint32_t i = 0; i < m.memoryTypeCount; i++)
        printf("memory type %u: heap %u flags 0x%x\n", i, m.memoryTypes[i].heapIndex, m.memoryTypes[i].propertyFlags);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, 0);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) nq = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    for (uint32_t i = 0; i < nq; i++)
        printf("queue family %u: flags 0x%x count %u timestampBits %u\n", i, qf[i].queueFlags, qf[i].queueCount,
               qf[i].timestampValidBits);
    n = 0;
    vkEnumerateDeviceExtensionProperties(pd, 0, &n, 0);
    VkExtensionProperties *de = calloc(n, sizeof(*de));
    vkEnumerateDeviceExtensionProperties(pd, 0, &n, de);
    printf("device extensions (%u):", n);
    for (uint32_t i = 0; i < n; i++)
        printf(" %s", de[i].extensionName);
    printf("\nformats (optimal tiling):\n");
    struct { VkFormat f; const char *name; } fmts[] = {
        {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "BC1"}, {VK_FORMAT_BC3_UNORM_BLOCK, "BC3"}, {VK_FORMAT_BC5_UNORM_BLOCK, "BC5"},
        {VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, "ETC2_RGBA8"}, {VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, "ETC2_RGB8"},
        {VK_FORMAT_EAC_R11G11_UNORM_BLOCK, "EAC_RG11"}, {VK_FORMAT_ASTC_4x4_UNORM_BLOCK, "ASTC_4x4"},
        {VK_FORMAT_ASTC_8x8_UNORM_BLOCK, "ASTC_8x8"}, {VK_FORMAT_R8G8B8A8_UNORM, "RGBA8"},
        {VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F"}, {VK_FORMAT_B10G11R11_UFLOAT_PACK32, "R11G11B10F"},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, "RGB10A2"}, {VK_FORMAT_R16G16_SFLOAT, "RG16F"},
        {VK_FORMAT_R32_SFLOAT, "R32F"}, {VK_FORMAT_R16G16B16A16_UNORM, "RGBA16"}, {VK_FORMAT_R5G6B5_UNORM_PACK16, "RGB565"},
        {VK_FORMAT_R4G4B4A4_UNORM_PACK16, "RGBA4"}, {VK_FORMAT_A1R5G5B5_UNORM_PACK16, "ARGB1555"},
        {VK_FORMAT_D24_UNORM_S8_UINT, "D24S8"}, {VK_FORMAT_D32_SFLOAT, "D32F"}, {VK_FORMAT_D32_SFLOAT_S8_UINT, "D32FS8"},
        {VK_FORMAT_D16_UNORM, "D16"}, {VK_FORMAT_R8_UNORM, "R8"}, {VK_FORMAT_R8G8_UNORM, "RG8"},
    };
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++)
        format(inst, pd, fmts[i].f, fmts[i].name);
    // presentation without a window system: VK_KHR_display
    PFN_vkGetPhysicalDeviceDisplayPropertiesKHR gdp =
        (PFN_vkGetPhysicalDeviceDisplayPropertiesKHR)gipa(inst, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    if (gdp) {
        uint32_t nd = 0;
        r = gdp(pd, &nd, 0);
        printf("VK_KHR_display: %u displays (%d)\n", nd, r);
        VkDisplayPropertiesKHR dp[4];
        if (nd > 4) nd = 4;
        if (nd && gdp(pd, &nd, dp) >= 0)
            for (uint32_t i = 0; i < nd; i++)
                printf("  display %u: %s %ux%u\n", i, dp[i].displayName ? dp[i].displayName : "?",
                       dp[i].physicalResolution.width, dp[i].physicalResolution.height);
    } else {
        printf("no vkGetPhysicalDeviceDisplayPropertiesKHR\n");
    }
    return 0;
}
