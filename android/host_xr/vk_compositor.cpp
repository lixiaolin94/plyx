#include "vk_compositor.h"
#include "soft_aa_spv.h"

#include <android/log.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#define VLOGI(...) __android_log_print(ANDROID_LOG_INFO, "PicoXRVk", __VA_ARGS__)
#define VLOGW(...) __android_log_print(ANDROID_LOG_WARN, "PicoXRVk", __VA_ARGS__)
#define VLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PicoXRVk", __VA_ARGS__)

namespace {
struct SoftAaPushConstants {
    float    uv_xform[4];
    float    reproj_row0[4]; /* xyz = H[0..2], w = taa_alpha */
    float    reproj_row1[4]; /* xyz = H[3..5], w = cas_strength */
    float    reproj_row2[4]; /* xyz = H[6..8], w = periph_smooth */
    float    src_texel[2];
    float    hist_texel[2];
    float    active_uv_max[2];
    float    gaze_uv[2];
    float    aspect;
    float    edge_soft;
    uint32_t flags;          /* bit0: dst_is_srgb, bit1: firefly_clamp, bit2: taa_valid */
    float    foveal_r;       /* active 1x1->2x2 FDM radius in UV units [0.20..0.38] */
    float    hist_uv_scale[2];
    float    hist_uv_max[2];
};
static_assert(sizeof(SoftAaPushConstants) == 128, "SoftAaPushConstants layout must match soft_aa.frag");

SoftAaPushConstants build_soft_aa_push(uint32_t src_w, uint32_t src_h,
                                       uint32_t hist_w, uint32_t hist_h,
                                       uint32_t view_w, uint32_t view_h,
                                       const float bounds[4], bool flip_y,
                                       float gaze_uv_x, float gaze_uv_y,
                                       const float reproj_h[9], float taa_alpha,
                                       bool taa_valid, float cas_strength,
                                       float foveal_r,
                                       int soft_aa_mode, VkFormat dst_fmt) {
    float u0 = (bounds && bounds[2] > bounds[0]) ? bounds[0] : 0.0f;
    float v0 = (bounds && bounds[3] > bounds[1]) ? bounds[1] : 0.0f;
    float u1 = (bounds && bounds[2] > bounds[0]) ? bounds[2] : 1.0f;
    float v1 = (bounds && bounds[3] > bounds[1]) ? bounds[3] : 1.0f;
    u0 = std::max(0.0f, std::min(1.0f, u0));
    u1 = std::max(u0 + 1e-4f, std::min(1.0f, u1));
    v0 = std::max(0.0f, std::min(1.0f, v0));
    v1 = std::max(v0 + 1e-4f, std::min(1.0f, v1));

    const float fw = static_cast<float>(src_w > 0 ? src_w : 1u);
    const float fh = static_cast<float>(src_h > 0 ? src_h : 1u);
    const float hw = static_cast<float>(hist_w > 0 ? hist_w : 1u);
    const float hh = static_cast<float>(hist_h > 0 ? hist_h : 1u);
    const float active_w = std::max(1.0f, (u1 - u0) * fw);
    const float active_h = std::max(1.0f, (v1 - v0) * fh);

    static constexpr float kId[9] = {1.0f, 0.0f, 0.0f,
                                     0.0f, 1.0f, 0.0f,
                                     0.0f, 0.0f, 1.0f};
    const float *H = reproj_h ? reproj_h : kId;
    const bool eff_taa_valid = taa_valid && (taa_alpha > 0.001f);

    SoftAaPushConstants pc{};
    pc.uv_xform[0] = u0;
    pc.uv_xform[1] = flip_y ? v1 : v0;
    pc.uv_xform[2] = u1 - u0;
    pc.uv_xform[3] = flip_y ? (v0 - v1) : (v1 - v0);

    pc.reproj_row0[0] = H[0];
    pc.reproj_row0[1] = H[1];
    pc.reproj_row0[2] = H[2];
    pc.reproj_row0[3] = eff_taa_valid ? std::max(0.0f, std::min(0.75f, taa_alpha)) : 0.0f;

    pc.reproj_row1[0] = H[3];
    pc.reproj_row1[1] = H[4];
    pc.reproj_row1[2] = H[5];
    pc.reproj_row1[3] = std::max(0.0f, std::min(1.0f, cas_strength));

    pc.reproj_row2[0] = H[6];
    pc.reproj_row2[1] = H[7];
    pc.reproj_row2[2] = H[8];
    pc.reproj_row2[3] = (soft_aa_mode >= 2) ? 1.25f : 1.0f;

    pc.src_texel[0] = 1.0f / fw;
    pc.src_texel[1] = 1.0f / fh;
    pc.hist_texel[0] = 1.0f / hw;
    pc.hist_texel[1] = 1.0f / hh;
    pc.active_uv_max[0] = std::max(0.5f / fw, (u1 * fw - 0.5f) / fw);
    pc.active_uv_max[1] = std::max(0.5f / fh, (v1 * fh - 0.5f) / fh);
    pc.gaze_uv[0] = std::max(0.05f, std::min(0.95f, gaze_uv_x));
    pc.gaze_uv[1] = std::max(0.05f, std::min(0.95f, gaze_uv_y));
    pc.aspect = active_w / active_h;
    pc.edge_soft = (soft_aa_mode >= 2) ? 1.25f : 1.0f;
    pc.flags = ((dst_fmt == VK_FORMAT_R8G8B8A8_SRGB) ? 1u : 0u) |
               2u | /* firefly clamp */
               (eff_taa_valid ? 4u : 0u);
    pc.foveal_r = std::max(0.20f, std::min(0.38f, foveal_r));
    const float vw = static_cast<float>((view_w > 0 && view_w <= hist_w) ? view_w : (hist_w > 0 ? hist_w : 1u));
    const float vh = static_cast<float>((view_h > 0 && view_h <= hist_h) ? view_h : (hist_h > 0 ? hist_h : 1u));
    pc.hist_uv_scale[0] = vw / hw;
    pc.hist_uv_scale[1] = vh / hh;
    pc.hist_uv_max[0] = std::max(0.5f / hw, (vw - 0.5f) / hw);
    pc.hist_uv_max[1] = std::max(0.5f / hh, (vh - 0.5f) / hh);
    return pc;
}

bool is_rgba8_bit_compatible(uint32_t src_fmt, VkFormat dst_fmt) {
    if (src_fmt == static_cast<uint32_t>(dst_fmt)) return true;
    bool src_rgba8 = (src_fmt == static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM) ||
                      src_fmt == static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_SRGB));
    bool dst_rgba8 = (dst_fmt == VK_FORMAT_R8G8B8A8_UNORM ||
                      dst_fmt == VK_FORMAT_R8G8B8A8_SRGB);
    return src_rgba8 && dst_rgba8;
}

void poll_sync_fd_eintr(int sync_fd, int timeout_ms) {
    if (sync_fd < 0 || timeout_ms <= 0) return;
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t deadline_ms =
        static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL + timeout_ms;
    while (true) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const int64_t now_ms =
            static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
        int rem = static_cast<int>(deadline_ms - now_ms);
        if (rem <= 0) break;
        struct pollfd pfd{};
        pfd.fd = sync_fd;
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, rem);
        if (rc >= 0 || errno != EINTR) break;
    }
}
} // namespace

/* Android native_handle_t binary layout (stable Android ABI) */
struct pico_native_handle {
    int version;
    int numFds;
    int numInts;
    int data[1];
};

namespace pico_host {

VkCompositor::~VkCompositor() {
    shutdown();
}

bool VkCompositor::init_with_openxr(XrInstance xr_instance, XrSystemId xr_system_id) {
    PFN_xrGetVulkanGraphicsRequirements2KHR pfn_get_reqs = nullptr;
    PFN_xrCreateVulkanInstanceKHR           pfn_create_inst = nullptr;
    PFN_xrGetVulkanGraphicsDevice2KHR       pfn_get_phys = nullptr;
    PFN_xrCreateVulkanDeviceKHR             pfn_create_dev = nullptr;

    xrGetInstanceProcAddr(xr_instance, "xrGetVulkanGraphicsRequirements2KHR",
                          reinterpret_cast<PFN_xrVoidFunction *>(&pfn_get_reqs));
    xrGetInstanceProcAddr(xr_instance, "xrCreateVulkanInstanceKHR",
                          reinterpret_cast<PFN_xrVoidFunction *>(&pfn_create_inst));
    xrGetInstanceProcAddr(xr_instance, "xrGetVulkanGraphicsDevice2KHR",
                          reinterpret_cast<PFN_xrVoidFunction *>(&pfn_get_phys));
    xrGetInstanceProcAddr(xr_instance, "xrCreateVulkanDeviceKHR",
                          reinterpret_cast<PFN_xrVoidFunction *>(&pfn_create_dev));

    if (!pfn_get_reqs || !pfn_create_inst || !pfn_get_phys || !pfn_create_dev) {
        VLOGE("Missing XR_KHR_vulkan_enable2 function pointers");
        return false;
    }

    XrGraphicsRequirementsVulkan2KHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    XrResult xr = pfn_get_reqs(xr_instance, xr_system_id, &reqs);
    if (XR_FAILED(xr)) {
        VLOGE("xrGetVulkanGraphicsRequirements2KHR failed: %d", xr);
        return false;
    }
    VLOGI("OpenXR Vulkan reqs: min=%u.%u.%u max=%u.%u.%u",
          XR_VERSION_MAJOR(reqs.minApiVersionSupported),
          XR_VERSION_MINOR(reqs.minApiVersionSupported),
          XR_VERSION_PATCH(reqs.minApiVersionSupported),
          XR_VERSION_MAJOR(reqs.maxApiVersionSupported),
          XR_VERSION_MINOR(reqs.maxApiVersionSupported),
          XR_VERSION_PATCH(reqs.maxApiVersionSupported));

    VkApplicationInfo app_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app_info.pApplicationName = "PicoAlyxHost";
    app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.pEngineName = "PicoAlyxS4";
    app_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo inst_ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    inst_ci.pApplicationInfo = &app_info;

    XrVulkanInstanceCreateInfoKHR xr_inst_ci{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xr_inst_ci.systemId = xr_system_id;
    xr_inst_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    xr_inst_ci.vulkanCreateInfo = &inst_ci;

    VkResult vk_res = VK_SUCCESS;
    xr = pfn_create_inst(xr_instance, &xr_inst_ci, &vk_instance_, &vk_res);
    if (XR_FAILED(xr) || vk_res != VK_SUCCESS) {
        VLOGE("xrCreateVulkanInstanceKHR failed: xr=%d vk=%d", xr, vk_res);
        return false;
    }

    XrVulkanGraphicsDeviceGetInfoKHR get_dev_info{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    get_dev_info.systemId = xr_system_id;
    get_dev_info.vulkanInstance = vk_instance_;
    xr = pfn_get_phys(xr_instance, &get_dev_info, &vk_phys_);
    if (XR_FAILED(xr) || vk_phys_ == VK_NULL_HANDLE) {
        VLOGE("xrGetVulkanGraphicsDevice2KHR failed: xr=%d", xr);
        return false;
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(vk_phys_, &props);
    VLOGI("Host Vulkan GPU: %s (API %u.%u.%u, vendor 0x%x, dev 0x%x)",
          props.deviceName,
          VK_API_VERSION_MAJOR(props.apiVersion),
          VK_API_VERSION_MINOR(props.apiVersion),
          VK_API_VERSION_PATCH(props.apiVersion),
          props.vendorID, props.deviceID);

    /* Find graphics queue family */
    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vk_phys_, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(vk_phys_, &qf_count, qfs.data());
    bool found_qf = false;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            queue_family_index_ = i;
            found_qf = true;
            break;
        }
    }
    if (!found_qf) {
        VLOGE("No graphics queue family found");
        return false;
    }

    /* Inspect available device extensions */
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(vk_phys_, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_exts(ext_count);
    vkEnumerateDeviceExtensionProperties(vk_phys_, nullptr, &ext_count, avail_exts.data());

    auto has_ext = [&](const char *name) {
        for (const auto &e : avail_exts) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    std::vector<const char *> req_exts;
    const char *desired[] = {
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    };
    for (const char *ext : desired) {
        if (has_ext(ext)) {
            req_exts.push_back(ext);
        } else {
            VLOGW("Optional host Vulkan device extension unavailable: %s", ext);
        }
    }
    has_ext_sem_fd_ = has_ext(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    has_foreign_queue_ = has_ext(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo q_ci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q_ci.queueFamilyIndex = queue_family_index_;
    q_ci.queueCount = 1;
    q_ci.pQueuePriorities = &q_prio;

    VkDeviceCreateInfo dev_ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dev_ci.queueCreateInfoCount = 1;
    dev_ci.pQueueCreateInfos = &q_ci;
    dev_ci.enabledExtensionCount = static_cast<uint32_t>(req_exts.size());
    dev_ci.ppEnabledExtensionNames = req_exts.data();

    XrVulkanDeviceCreateInfoKHR xr_dev_ci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xr_dev_ci.systemId = xr_system_id;
    xr_dev_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    xr_dev_ci.vulkanPhysicalDevice = vk_phys_;
    xr_dev_ci.vulkanCreateInfo = &dev_ci;

    xr = pfn_create_dev(xr_instance, &xr_dev_ci, &vk_device_, &vk_res);
    if (XR_FAILED(xr) || vk_res != VK_SUCCESS) {
        VLOGE("xrCreateVulkanDeviceKHR failed: xr=%d vk=%d", xr, vk_res);
        return false;
    }

    vkGetDeviceQueue(vk_device_, queue_family_index_, 0, &vk_queue_);

    pfn_get_ahb_props_ = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(vk_device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    pfn_import_sem_fd_ = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
        vkGetDeviceProcAddr(vk_device_, "vkImportSemaphoreFdKHR"));

    VLOGI("Host VkDevice ready: ahb_props=%p import_sem_fd=%p foreign_q=%d",
          (void *)pfn_get_ahb_props_, (void *)pfn_import_sem_fd_, (int)has_foreign_queue_);

    VkCommandPoolCreateInfo pool_ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_ci.queueFamilyIndex = queue_family_index_;
    if (vkCreateCommandPool(vk_device_, &pool_ci, nullptr, &cmd_pool_) != VK_SUCCESS) {
        VLOGE("vkCreateCommandPool failed");
        return false;
    }

    VkCommandBufferAllocateInfo cb_ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb_ai.commandPool = cmd_pool_;
    cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_ai.commandBufferCount = kInFlight;
    if (vkAllocateCommandBuffers(vk_device_, &cb_ai, cmd_bufs_) != VK_SUCCESS) {
        VLOGE("vkAllocateCommandBuffers failed");
        return false;
    }

    VkFenceCreateInfo fence_ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence_ci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkSemaphoreCreateInfo sem_ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (int i = 0; i < kInFlight; ++i) {
        if (vkCreateFence(vk_device_, &fence_ci, nullptr, &fences_[i]) != VK_SUCCESS ||
            vkCreateSemaphore(vk_device_, &sem_ci, nullptr, &wait_sems_[i]) != VK_SUCCESS) {
            VLOGE("vkCreateFence/vkCreateSemaphore[%d] failed", i);
            return false;
        }
        fence_pending_[i] = false;
    }

    VkCommandBufferAllocateInfo hud_cb_ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    hud_cb_ai.commandPool = cmd_pool_;
    hud_cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    hud_cb_ai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(vk_device_, &hud_cb_ai, &hud_cmd_buf_) == VK_SUCCESS) {
        vkCreateFence(vk_device_, &fence_ci, nullptr, &hud_fence_);
        hud_fence_pending_ = false;
    }

    return true;
}

bool VkCompositor::find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props,
                                    uint32_t *out_idx) const {
    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(vk_phys_, &mem_props);
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & props) == props) {
            *out_idx = i;
            return true;
        }
    }
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if (type_bits & (1u << i)) {
            *out_idx = i;
            return true;
        }
    }
    return false;
}

bool VkCompositor::create_one_shared_surface(uint32_t width, uint32_t height,
                                             SharedEyeSurface *out) {
    if (!pfn_get_ahb_props_) {
        VLOGE("vkGetAndroidHardwareBufferPropertiesANDROID unavailable");
        return false;
    }

    /* Request explicit linear pitch-aligned gralloc buffer (CPU_READ/WRITE + GPU)
     * so Bionic Qualcomm Vulkan and glibc Turnip agree on DRM_FORMAT_MOD_LINEAR
     * with exact desc.stride * 4 rowPitch and zero UBWC tiling mismatch. */
    AHardwareBuffer_Desc desc{};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;

    int rc = AHardwareBuffer_allocate(&desc, &out->ahb);
    if (rc != 0 || !out->ahb) {
        VLOGE("AHardwareBuffer_allocate(%ux%u) failed: %d", width, height, rc);
        return false;
    }

    AHardwareBuffer_Desc actual_desc{};
    AHardwareBuffer_describe(out->ahb, &actual_desc);

    /* Extract primary DMA-BUF fd from AHardwareBuffer native_handle_t */
    using PfnGetNativeHandle = const pico_native_handle *(*)(const AHardwareBuffer *);
    static PfnGetNativeHandle pfn_get_nh = reinterpret_cast<PfnGetNativeHandle>(
        dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle"));
    if (!pfn_get_nh) {
        VLOGE("AHardwareBuffer_getNativeHandle symbol not found");
        return false;
    }
    const pico_native_handle *nh = pfn_get_nh(out->ahb);
    if (!nh || nh->numFds <= 0) {
        VLOGE("AHardwareBuffer_getNativeHandle returned no fds");
        return false;
    }

    uint64_t row_pitch = static_cast<uint64_t>(actual_desc.stride) * 4ull;
    uint64_t min_bytes = row_pitch * static_cast<uint64_t>(actual_desc.height);
    int best_fd = -1;
    uint64_t best_size = 0;

    for (int i = 0; i < nh->numFds; ++i) {
        int cand = nh->data[i];
        if (cand < 0) continue;
        off_t sz = lseek(cand, 0, SEEK_END);
        if (sz > 0 && static_cast<uint64_t>(sz) > best_size) {
            best_size = static_cast<uint64_t>(sz);
            best_fd = cand;
        }
    }
    if (best_fd < 0) {
        /* Fallback to first fd if lseek isn't supported */
        best_fd = nh->data[0];
        best_size = min_bytes;
    }
    out->dmabuf_fd = fcntl(best_fd, F_DUPFD_CLOEXEC, 0);
    if (out->dmabuf_fd < 0) {
        VLOGE("dup(dmabuf_fd) failed: %d", errno);
        return false;
    }

    VkAndroidHardwareBufferFormatPropertiesANDROID ahb_fmt{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID ahb_props{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    ahb_props.pNext = &ahb_fmt;

    VkResult vr = pfn_get_ahb_props_(vk_device_, out->ahb, &ahb_props);
    if (vr != VK_SUCCESS) {
        VLOGE("vkGetAndroidHardwareBufferPropertiesANDROID failed: %d", vr);
        return false;
    }

    VkExternalMemoryImageCreateInfo ext_img_ci{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext_img_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

    VkImageCreateInfo img_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    img_ci.pNext = &ext_img_ci;
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = (ahb_fmt.format != VK_FORMAT_UNDEFINED)
                        ? ahb_fmt.format
                        : VK_FORMAT_R8G8B8A8_UNORM;
    img_ci.extent = {width, height, 1};
    img_ci.mipLevels = 1;
    img_ci.arrayLayers = 1;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    vr = vkCreateImage(vk_device_, &img_ci, nullptr, &out->vk_image);
    if (vr != VK_SUCCESS) {
        VLOGE("vkCreateImage(AHB) failed: %d", vr);
        return false;
    }

    uint32_t mem_type_idx = 0;
    if (!find_memory_type(ahb_props.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                          &mem_type_idx)) {
        VLOGE("No compatible memory type for AHB (bits=0x%x)", ahb_props.memoryTypeBits);
        return false;
    }

    VkImportAndroidHardwareBufferInfoANDROID import_info{
        VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import_info.buffer = out->ahb;

    VkMemoryDedicatedAllocateInfo ded_info{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded_info.pNext = &import_info;
    ded_info.image = out->vk_image;

    VkMemoryAllocateInfo alloc_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc_info.pNext = &ded_info;
    alloc_info.allocationSize = ahb_props.allocationSize;
    alloc_info.memoryTypeIndex = mem_type_idx;

    vr = vkAllocateMemory(vk_device_, &alloc_info, nullptr, &out->vk_memory);
    if (vr != VK_SUCCESS) {
        VLOGE("vkAllocateMemory(AHB) failed: %d", vr);
        return false;
    }

    vr = vkBindImageMemory(vk_device_, out->vk_image, out->vk_memory, 0);
    if (vr != VK_SUCCESS) {
        VLOGE("vkBindImageMemory(AHB) failed: %d", vr);
        return false;
    }

    VkImageViewCreateInfo iv_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    iv_ci.image = out->vk_image;
    iv_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv_ci.format = img_ci.format;
    iv_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vr = vkCreateImageView(vk_device_, &iv_ci, nullptr, &out->vk_view);
    if (vr != VK_SUCCESS) {
        VLOGW("vkCreateImageView(AHB) failed: %d (Soft-AA disabled for this surface)", vr);
        out->vk_view = VK_NULL_HANDLE;
    }

    out->desc.width = width;
    out->desc.height = height;
    out->desc.stride_pixels = actual_desc.stride;
    out->desc.row_pitch_bytes = static_cast<uint32_t>(row_pitch);
    out->desc.vk_format = static_cast<uint32_t>(img_ci.format);
    out->desc.ahb_format = actual_desc.format;
    out->desc.allocation_size = (best_size >= ahb_props.allocationSize)
                                    ? best_size
                                    : ahb_props.allocationSize;
    out->desc.drm_format_modifier = 0; /* DRM_FORMAT_MOD_LINEAR */

    VLOGI("Allocated AHB surface %ux%u stride=%u pitch=%u alloc=%llu fd=%d",
          width, height, actual_desc.stride, out->desc.row_pitch_bytes,
          (unsigned long long)out->desc.allocation_size, out->dmabuf_fd);
    return true;
}

bool VkCompositor::allocate_shared_surfaces(uint32_t eye_width, uint32_t eye_height,
                                            pico_xr_shm_t *shm) {
    destroy_shared_surfaces();
    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            if (!create_one_shared_surface(eye_width, eye_height, &surfaces_[s][e])) {
                destroy_shared_surfaces();
                return false;
            }
            if (shm) {
                shm->dmabufs[s][e] = surfaces_[s][e].desc;
            }
        }
    }
    surfaces_ready_ = true;
    soft_aa_descs_valid_ = false;
    if (soft_aa_mode_ > 0) {
        ensure_soft_aa_pipeline();
    }
    return true;
}

bool VkCompositor::ensure_soft_aa_pipeline() {
    if (soft_aa_mode_ <= 0 || vk_device_ == VK_NULL_HANDLE) return false;
    const VkFormat target_fmt = (swapchain_vk_format_ != VK_FORMAT_UNDEFINED)
                                    ? swapchain_vk_format_
                                    : VK_FORMAT_R8G8B8A8_SRGB;
    if (soft_aa_pipeline_ != VK_NULL_HANDLE && soft_aa_rp_format_ == target_fmt) {
        return true;
    }
    if (soft_aa_pipeline_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk_device_);
        destroy_soft_aa_pipeline();
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vkCreateSampler(vk_device_, &sci, nullptr, &soft_aa_sampler_) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateSampler failed");
        destroy_soft_aa_pipeline();
        return false;
    }

    /* Binding 0 = uSrc (guest AHB), Binding 1 = uHistory (ping-pong UNORM TAA history) */
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo dsl_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl_ci.bindingCount = 2;
    dsl_ci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vk_device_, &dsl_ci, nullptr, &soft_aa_ds_layout_) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateDescriptorSetLayout failed");
        destroy_soft_aa_pipeline();
        return false;
    }

    /* 12 pre-written sets: [slot 0..2][eye 0..1][read_ping 0..1], 2 samplers each = 24 */
    constexpr uint32_t kNumDescSets = PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT * 2;
    VkDescriptorPoolSize pool_sz{};
    pool_sz.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sz.descriptorCount = kNumDescSets * 2;
    VkDescriptorPoolCreateInfo dp_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp_ci.maxSets = kNumDescSets;
    dp_ci.poolSizeCount = 1;
    dp_ci.pPoolSizes = &pool_sz;
    if (vkCreateDescriptorPool(vk_device_, &dp_ci, nullptr, &soft_aa_ds_pool_) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateDescriptorPool failed");
        destroy_soft_aa_pipeline();
        return false;
    }

    /* 2-attachment MRT RenderPass:
     *   Attachment 0 = OpenXR swapchain (target_fmt -> COLOR_ATTACHMENT_OPTIMAL)
     *   Attachment 1 = Ping-pong TAA history (R8G8B8A8_UNORM -> SHADER_READ_ONLY_OPTIMAL) */
    VkAttachmentDescription atts[2]{};
    atts[0].format = target_fmt;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    atts[1].format = VK_FORMAT_R8G8B8A8_UNORM;
    atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkAttachmentReference color_refs[2]{};
    color_refs[0].attachment = 0;
    color_refs[0].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_refs[1].attachment = 1;
    color_refs[1].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 2;
    subpass.pColorAttachments = color_refs;

    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

    VkRenderPassCreateInfo rp_ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp_ci.attachmentCount = 2;
    rp_ci.pAttachments = atts;
    rp_ci.subpassCount = 1;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = 2;
    rp_ci.pDependencies = deps;
    if (vkCreateRenderPass(vk_device_, &rp_ci, nullptr, &soft_aa_rp_) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateRenderPass failed");
        destroy_soft_aa_pipeline();
        return false;
    }

    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(SoftAaPushConstants);
    VkPipelineLayoutCreateInfo pl_ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl_ci.setLayoutCount = 1;
    pl_ci.pSetLayouts = &soft_aa_ds_layout_;
    pl_ci.pushConstantRangeCount = 1;
    pl_ci.pPushConstantRanges = &pc_range;
    if (vkCreatePipelineLayout(vk_device_, &pl_ci, nullptr, &soft_aa_pipe_layout_) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreatePipelineLayout failed");
        destroy_soft_aa_pipeline();
        return false;
    }

    VkShaderModule vert_mod = VK_NULL_HANDLE;
    VkShaderModule frag_mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vs_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vs_ci.codeSize = sizeof(kSoftAaVertSpv);
    vs_ci.pCode = kSoftAaVertSpv;
    VkShaderModuleCreateInfo fs_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fs_ci.codeSize = sizeof(kSoftAaFragSpv);
    fs_ci.pCode = kSoftAaFragSpv;
    if (vkCreateShaderModule(vk_device_, &vs_ci, nullptr, &vert_mod) != VK_SUCCESS ||
        vkCreateShaderModule(vk_device_, &fs_ci, nullptr, &frag_mod) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateShaderModule failed");
        if (vert_mod != VK_NULL_HANDLE) vkDestroyShaderModule(vk_device_, vert_mod, nullptr);
        if (frag_mod != VK_NULL_HANDLE) vkDestroyShaderModule(vk_device_, frag_mod, nullptr);
        destroy_soft_aa_pipeline();
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag_mod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState cba[2]{};
    cba[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cba[1].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 2;
    cb.pAttachments = cba;

    const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo gp_ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp_ci.stageCount = 2;
    gp_ci.pStages = stages;
    gp_ci.pVertexInputState = &vi;
    gp_ci.pInputAssemblyState = &ia;
    gp_ci.pViewportState = &vp;
    gp_ci.pRasterizationState = &rs;
    gp_ci.pMultisampleState = &ms;
    gp_ci.pColorBlendState = &cb;
    gp_ci.pDynamicState = &dyn;
    gp_ci.layout = soft_aa_pipe_layout_;
    gp_ci.renderPass = soft_aa_rp_;
    gp_ci.subpass = 0;

    VkResult pr = vkCreateGraphicsPipelines(vk_device_, VK_NULL_HANDLE, 1, &gp_ci, nullptr, &soft_aa_pipeline_);
    vkDestroyShaderModule(vk_device_, vert_mod, nullptr);
    vkDestroyShaderModule(vk_device_, frag_mod, nullptr);
    if (pr != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateGraphicsPipelines failed: %d", pr);
        destroy_soft_aa_pipeline();
        return false;
    }

    soft_aa_rp_format_ = target_fmt;
    VLOGI("Host Soft-AA MRT pipeline ready (FXAA10+VR-TAA+CAS, mode=%d, dst_fmt=%d, cas=%.2f)",
          soft_aa_mode_, (int)target_fmt, cas_strength_);
    return true;
}

void VkCompositor::destroy_taa_history() {
    if (vk_device_ == VK_NULL_HANDLE) return;
    release_swapchain_targets();
    soft_aa_descs_valid_ = false;
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        for (int p = 0; p < 2; ++p) {
            auto &h = taa_hist_[e][p];
            if (h.view != VK_NULL_HANDLE) vkDestroyImageView(vk_device_, h.view, nullptr);
            if (h.image != VK_NULL_HANDLE) vkDestroyImage(vk_device_, h.image, nullptr);
            if (h.memory != VK_NULL_HANDLE) vkFreeMemory(vk_device_, h.memory, nullptr);
            h = TaaHistoryImage{};
            taa_hist_populated_[e][p] = false;
        }
    }
    taa_hist_w_ = 0;
    taa_hist_h_ = 0;
}

bool VkCompositor::ensure_taa_history(uint32_t width, uint32_t height, bool *out_recreated) {
    if (out_recreated) *out_recreated = false;
    if (vk_device_ == VK_NULL_HANDLE || cmd_pool_ == VK_NULL_HANDLE || width == 0 || height == 0) {
        return false;
    }
    if (taa_hist_w_ == width && taa_hist_h_ == height &&
        taa_hist_[0][0].view != VK_NULL_HANDLE && taa_hist_[1][1].view != VK_NULL_HANDLE) {
        return true;
    }

    destroy_taa_history();

    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        for (int p = 0; p < 2; ++p) {
            auto &h = taa_hist_[e][p];
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {width, height, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(vk_device_, &ici, nullptr, &h.image) != VK_SUCCESS) {
                VLOGE("VR-TAA: vkCreateImage(hist[%d][%d]) failed", e, p);
                destroy_taa_history();
                return false;
            }
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(vk_device_, h.image, &mr);
            uint32_t mem_idx = 0;
            if (!find_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mem_idx)) {
                VLOGE("VR-TAA: no DEVICE_LOCAL memory for hist[%d][%d]", e, p);
                destroy_taa_history();
                return false;
            }
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = mem_idx;
            if (vkAllocateMemory(vk_device_, &mai, nullptr, &h.memory) != VK_SUCCESS ||
                vkBindImageMemory(vk_device_, h.image, h.memory, 0) != VK_SUCCESS) {
                VLOGE("VR-TAA: vkAllocateMemory/Bind failed for hist[%d][%d]", e, p);
                destroy_taa_history();
                return false;
            }
            VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            iv.image = h.image;
            iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
            iv.format = VK_FORMAT_R8G8B8A8_UNORM;
            iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(vk_device_, &iv, nullptr, &h.view) != VK_SUCCESS) {
                VLOGE("VR-TAA: vkCreateImageView failed for hist[%d][%d]", e, p);
                destroy_taa_history();
                return false;
            }
        }
    }

    /* One-shot clear + transition UNDEFINED -> TRANSFER_DST -> SHADER_READ_ONLY_OPTIMAL */
    VkCommandBuffer init_cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cb_ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb_ai.commandPool = cmd_pool_;
    cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_ai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(vk_device_, &cb_ai, &init_cb) != VK_SUCCESS) {
        destroy_taa_history();
        return false;
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(init_cb, &bi);

    VkImageMemoryBarrier to_dst[4]{};
    VkImageMemoryBarrier to_read[4]{};
    int k = 0;
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        for (int p = 0; p < 2; ++p) {
            to_dst[k].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_dst[k].srcAccessMask = 0;
            to_dst[k].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_dst[k].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            to_dst[k].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_dst[k].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_dst[k].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_dst[k].image = taa_hist_[e][p].image;
            to_dst[k].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

            to_read[k].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_read[k].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_read[k].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            to_read[k].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_read[k].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            to_read[k].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_read[k].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_read[k].image = taa_hist_[e][p].image;
            to_read[k].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            k++;
        }
    }
    vkCmdPipelineBarrier(init_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 4, to_dst);
    VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        for (int p = 0; p < 2; ++p) {
            vkCmdClearColorImage(init_cb, taa_hist_[e][p].image,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        }
    }
    vkCmdPipelineBarrier(init_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 4, to_read);
    vkEndCommandBuffer(init_cb);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &init_cb;
    VkResult sr = vkQueueSubmit(vk_queue_, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(vk_queue_);
    vkFreeCommandBuffers(vk_device_, cmd_pool_, 1, &init_cb);
    if (sr != VK_SUCCESS) {
        VLOGE("VR-TAA: init layout transition submit failed: %d", sr);
        destroy_taa_history();
        return false;
    }

    taa_hist_w_ = width;
    taa_hist_h_ = height;
    soft_aa_descs_valid_ = false;
    if (out_recreated) *out_recreated = true;
    VLOGI("VR-TAA ping-pong history allocated: 2x2 %ux%u R8G8B8A8_UNORM", width, height);
    return true;
}

bool VkCompositor::ensure_soft_aa_descriptors() {
    if (!surfaces_ready_ || soft_aa_ds_pool_ == VK_NULL_HANDLE ||
        soft_aa_ds_layout_ == VK_NULL_HANDLE || soft_aa_sampler_ == VK_NULL_HANDLE ||
        taa_hist_w_ == 0 || taa_hist_h_ == 0) {
        return false;
    }
    if (soft_aa_descs_valid_) return true;

    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            if (surfaces_[s][e].vk_view == VK_NULL_HANDLE) return false;
        }
    }
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        for (int p = 0; p < 2; ++p) {
            if (taa_hist_[e][p].view == VK_NULL_HANDLE) return false;
        }
    }

    vkDeviceWaitIdle(vk_device_);
    vkResetDescriptorPool(vk_device_, soft_aa_ds_pool_, 0);

    constexpr int kNumSets = PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT * 2;
    VkDescriptorSetLayout layouts[kNumSets];
    for (int i = 0; i < kNumSets; ++i) {
        layouts[i] = soft_aa_ds_layout_;
    }
    VkDescriptorSet sets[kNumSets]{};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = soft_aa_ds_pool_;
    ai.descriptorSetCount = kNumSets;
    ai.pSetLayouts = layouts;
    if (vkAllocateDescriptorSets(vk_device_, &ai, sets) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkAllocateDescriptorSets(%d) failed", kNumSets);
        return false;
    }

    int idx = 0;
    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            for (int rp = 0; rp < 2; ++rp) {
                VkDescriptorSet ds = sets[idx++];
                soft_aa_desc_sets_[s][e][rp] = ds;

                VkDescriptorImageInfo ii_src{};
                ii_src.sampler = soft_aa_sampler_;
                ii_src.imageView = surfaces_[s][e].vk_view;
                ii_src.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                VkDescriptorImageInfo ii_hist{};
                ii_hist.sampler = soft_aa_sampler_;
                ii_hist.imageView = taa_hist_[e][rp].view;
                ii_hist.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                VkWriteDescriptorSet writes[2]{};
                writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[0].dstSet = ds;
                writes[0].dstBinding = 0;
                writes[0].descriptorCount = 1;
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[0].pImageInfo = &ii_src;

                writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[1].dstSet = ds;
                writes[1].dstBinding = 1;
                writes[1].descriptorCount = 1;
                writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[1].pImageInfo = &ii_hist;

                vkUpdateDescriptorSets(vk_device_, 2, writes, 0, nullptr);
            }
        }
    }
    soft_aa_descs_valid_ = true;
    return true;
}

VkFramebuffer VkCompositor::get_or_create_dst_fb(VkImage dst_image, int eye, int write_ping,
                                                 uint32_t dst_w, uint32_t dst_h) {
    if (dst_image == VK_NULL_HANDLE || soft_aa_rp_ == VK_NULL_HANDLE ||
        dst_w == 0 || dst_h == 0 || eye < 0 || eye >= PICO_EYE_COUNT) {
        return VK_NULL_HANDLE;
    }
    const int wp = write_ping & 1;
    VkImageView hist_view = taa_hist_[eye][wp].view;
    if (hist_view == VK_NULL_HANDLE || taa_hist_w_ != dst_w || taa_hist_h_ != dst_h) {
        return VK_NULL_HANDLE;
    }

    for (auto &t : soft_aa_dst_targets_) {
        if (t.image == dst_image && t.eye == eye && t.write_ping == wp) {
            if (t.width == dst_w && t.height == dst_h && t.fb != VK_NULL_HANDLE) {
                return t.fb;
            }
            vkDeviceWaitIdle(vk_device_);
            if (t.fb != VK_NULL_HANDLE) vkDestroyFramebuffer(vk_device_, t.fb, nullptr);
            if (t.view != VK_NULL_HANDLE) vkDestroyImageView(vk_device_, t.view, nullptr);
            t.fb = VK_NULL_HANDLE;
            t.view = VK_NULL_HANDLE;
            t.width = dst_w;
            t.height = dst_h;

            VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            iv.image = dst_image;
            iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
            iv.format = soft_aa_rp_format_;
            iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(vk_device_, &iv, nullptr, &t.view) != VK_SUCCESS) return VK_NULL_HANDLE;

            VkImageView fb_atts[2] = {t.view, hist_view};
            VkFramebufferCreateInfo fb_ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fb_ci.renderPass = soft_aa_rp_;
            fb_ci.attachmentCount = 2;
            fb_ci.pAttachments = fb_atts;
            fb_ci.width = dst_w;
            fb_ci.height = dst_h;
            fb_ci.layers = 1;
            if (vkCreateFramebuffer(vk_device_, &fb_ci, nullptr, &t.fb) != VK_SUCCESS) {
                vkDestroyImageView(vk_device_, t.view, nullptr);
                t.view = VK_NULL_HANDLE;
                return VK_NULL_HANDLE;
            }
            return t.fb;
        }
    }
    if (soft_aa_dst_targets_.size() >= 24) {
        return VK_NULL_HANDLE;
    }
    SoftAaDstTarget entry{};
    entry.image = dst_image;
    entry.eye = eye;
    entry.write_ping = wp;
    entry.width = dst_w;
    entry.height = dst_h;

    VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    iv.image = dst_image;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = soft_aa_rp_format_;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(vk_device_, &iv, nullptr, &entry.view) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateImageView(swapchain) failed");
        return VK_NULL_HANDLE;
    }

    VkImageView fb_atts[2] = {entry.view, hist_view};
    VkFramebufferCreateInfo fb_ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fb_ci.renderPass = soft_aa_rp_;
    fb_ci.attachmentCount = 2;
    fb_ci.pAttachments = fb_atts;
    fb_ci.width = dst_w;
    fb_ci.height = dst_h;
    fb_ci.layers = 1;
    if (vkCreateFramebuffer(vk_device_, &fb_ci, nullptr, &entry.fb) != VK_SUCCESS) {
        VLOGE("Soft-AA: vkCreateFramebuffer(swapchain) failed");
        vkDestroyImageView(vk_device_, entry.view, nullptr);
        return VK_NULL_HANDLE;
    }
    soft_aa_dst_targets_.push_back(entry);
    return entry.fb;
}

void VkCompositor::destroy_qa_post_resources() {
    if (vk_device_ == VK_NULL_HANDLE) return;
    if (qa_staging_mapped_ && qa_staging_mem_ != VK_NULL_HANDLE) {
        vkUnmapMemory(vk_device_, qa_staging_mem_);
        qa_staging_mapped_ = nullptr;
    }
    if (qa_staging_buf_ != VK_NULL_HANDLE) {
        vkDestroyBuffer(vk_device_, qa_staging_buf_, nullptr);
        qa_staging_buf_ = VK_NULL_HANDLE;
    }
    if (qa_staging_mem_ != VK_NULL_HANDLE) {
        vkFreeMemory(vk_device_, qa_staging_mem_, nullptr);
        qa_staging_mem_ = VK_NULL_HANDLE;
    }
    if (qa_fb_ != VK_NULL_HANDLE) {
        vkDestroyFramebuffer(vk_device_, qa_fb_, nullptr);
        qa_fb_ = VK_NULL_HANDLE;
    }
    if (qa_hist_scratch_view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(vk_device_, qa_hist_scratch_view_, nullptr);
        qa_hist_scratch_view_ = VK_NULL_HANDLE;
    }
    if (qa_hist_scratch_img_ != VK_NULL_HANDLE) {
        vkDestroyImage(vk_device_, qa_hist_scratch_img_, nullptr);
        qa_hist_scratch_img_ = VK_NULL_HANDLE;
    }
    if (qa_hist_scratch_mem_ != VK_NULL_HANDLE) {
        vkFreeMemory(vk_device_, qa_hist_scratch_mem_, nullptr);
        qa_hist_scratch_mem_ = VK_NULL_HANDLE;
    }
    if (qa_img_view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(vk_device_, qa_img_view_, nullptr);
        qa_img_view_ = VK_NULL_HANDLE;
    }
    if (qa_img_ != VK_NULL_HANDLE) {
        vkDestroyImage(vk_device_, qa_img_, nullptr);
        qa_img_ = VK_NULL_HANDLE;
    }
    if (qa_img_mem_ != VK_NULL_HANDLE) {
        vkFreeMemory(vk_device_, qa_img_mem_, nullptr);
        qa_img_mem_ = VK_NULL_HANDLE;
    }
    if (qa_fence_ != VK_NULL_HANDLE) {
        vkDestroyFence(vk_device_, qa_fence_, nullptr);
        qa_fence_ = VK_NULL_HANDLE;
    }
    qa_fence_pending_ = false;
    if (qa_cmd_buf_ != VK_NULL_HANDLE && cmd_pool_ != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(vk_device_, cmd_pool_, 1, &qa_cmd_buf_);
    }
    qa_cmd_buf_ = VK_NULL_HANDLE;
    qa_post_w_ = 0;
    qa_post_h_ = 0;
}

void VkCompositor::release_swapchain_targets() {
    if (vk_device_ == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(vk_device_);
    for (auto &t : soft_aa_dst_targets_) {
        if (t.fb != VK_NULL_HANDLE) vkDestroyFramebuffer(vk_device_, t.fb, nullptr);
        if (t.view != VK_NULL_HANDLE) vkDestroyImageView(vk_device_, t.view, nullptr);
    }
    soft_aa_dst_targets_.clear();
}

void VkCompositor::destroy_soft_aa_pipeline() {
    if (vk_device_ == VK_NULL_HANDLE) return;
    destroy_qa_post_resources();
    destroy_taa_history();
    if (soft_aa_pipeline_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(vk_device_, soft_aa_pipeline_, nullptr);
        soft_aa_pipeline_ = VK_NULL_HANDLE;
    }
    if (soft_aa_pipe_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(vk_device_, soft_aa_pipe_layout_, nullptr);
        soft_aa_pipe_layout_ = VK_NULL_HANDLE;
    }
    if (soft_aa_rp_ != VK_NULL_HANDLE) {
        vkDestroyRenderPass(vk_device_, soft_aa_rp_, nullptr);
        soft_aa_rp_ = VK_NULL_HANDLE;
    }
    if (soft_aa_ds_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(vk_device_, soft_aa_ds_pool_, nullptr);
        soft_aa_ds_pool_ = VK_NULL_HANDLE;
    }
    std::memset(soft_aa_desc_sets_, 0, sizeof(soft_aa_desc_sets_));
    soft_aa_descs_valid_ = false;
    if (soft_aa_ds_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(vk_device_, soft_aa_ds_layout_, nullptr);
        soft_aa_ds_layout_ = VK_NULL_HANDLE;
    }
    if (soft_aa_sampler_ != VK_NULL_HANDLE) {
        vkDestroySampler(vk_device_, soft_aa_sampler_, nullptr);
        soft_aa_sampler_ = VK_NULL_HANDLE;
    }
    soft_aa_rp_format_ = VK_FORMAT_UNDEFINED;
}

bool VkCompositor::dup_dmabuf_fds(int out_fds[PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT]) const {
    if (!surfaces_ready_) return false;
    int k = 0;
    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            out_fds[k] = fcntl(surfaces_[s][e].dmabuf_fd, F_DUPFD_CLOEXEC, 0);
            if (out_fds[k] < 0) {
                for (int j = 0; j < k; ++j) close(out_fds[j]);
                return false;
            }
            k++;
        }
    }
    return true;
}

bool VkCompositor::blit_slot_to_swapchain(uint32_t slot_idx, int eye,
                                          VkImage dst_image, uint32_t dst_w, uint32_t dst_h,
                                          const float bounds[4], bool flip_y,
                                          int sync_fd,
                                          float gaze_uv_x, float gaze_uv_y,
                                          const float reproj_h[9],
                                          float taa_alpha,
                                          int read_ping, int write_ping,
                                          bool taa_valid,
                                          bool *out_wrote_taa_hist,
                                          uint32_t view_w, uint32_t view_h) {
    if (out_wrote_taa_hist) *out_wrote_taa_hist = false;
    if (!surfaces_ready_ || slot_idx >= PICO_SWAPCHAIN_SLOTS || eye < 0 || eye >= PICO_EYE_COUNT) {
        if (sync_fd >= 0) close(sync_fd);
        return false;
    }

    int idx = ring_cursor_;
    ring_cursor_ = (ring_cursor_ + 1) % kInFlight;

    /* Opus N-M2: Bounded 100 ms wait only when slot fence is in flight; never reset
     * command buffer or fence while prior GPU submit may still be executing. */
    if (fence_pending_[idx]) {
        VkResult wr = vkWaitForFences(vk_device_, 1, &fences_[idx], VK_TRUE, 100000000ULL);
        if (wr != VK_SUCCESS) {
            VLOGW("blit_slot_to_swapchain: slot fence[%d] still pending (%d); skipping blit", idx, wr);
            if (sync_fd >= 0) close(sync_fd);
            return false;
        }
        fence_pending_[idx] = false;
    }

    const SharedEyeSurface &src = surfaces_[slot_idx][eye];
    int rp = read_ping & 1;
    int wp = write_ping & 1;
    if (wp == rp) wp = rp ^ 1; /* Strict read/write ping-pong separation */

    bool hist_recreated = false;
    VkFramebuffer soft_aa_fb = VK_NULL_HANDLE;
    const bool use_soft_aa =
        (soft_aa_mode_ > 0) &&
        ensure_soft_aa_pipeline() &&
        ensure_taa_history(dst_w, dst_h, &hist_recreated) &&
        ensure_soft_aa_descriptors() &&
        (soft_aa_desc_sets_[slot_idx][eye][rp] != VK_NULL_HANDLE) &&
        ((soft_aa_fb = get_or_create_dst_fb(dst_image, eye, wp, dst_w, dst_h)) != VK_NULL_HANDLE);
    const bool eff_taa_valid = taa_valid && !hist_recreated && taa_hist_populated_[eye][rp];

    VkCommandBuffer cb = cmd_bufs_[idx];
    VkResult cr = vkResetCommandBuffer(cb, 0);
    if (cr != VK_SUCCESS) {
        VLOGE("vkResetCommandBuffer(blit[%d]) failed: %d", idx, cr);
        if (sync_fd >= 0) close(sync_fd);
        return false;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    cr = vkBeginCommandBuffer(cb, &bi);
    if (cr != VK_SUCCESS) {
        VLOGE("vkBeginCommandBuffer(blit[%d]) failed: %d", idx, cr);
        if (sync_fd >= 0) close(sync_fd);
        return false;
    }

    if (use_soft_aa) {
        /* Wave 13: Single-pass Host Soft-AA + firefly clamp + gaze-radial peripheral smoothing */
        VkImageMemoryBarrier pre_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        pre_src.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        pre_src.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        pre_src.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        pre_src.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pre_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre_src.image = src.vk_image;
        pre_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &pre_src);

        const uint32_t eff_w = (view_w > 0 && view_w <= dst_w) ? view_w : dst_w;
        const uint32_t eff_h = (view_h > 0 && view_h <= dst_h) ? view_h : dst_h;

        VkRenderPassBeginInfo rp_bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rp_bi.renderPass = soft_aa_rp_;
        rp_bi.framebuffer = soft_aa_fb;
        rp_bi.renderArea.offset = {0, 0};
        rp_bi.renderArea.extent = {eff_w, eff_h};
        vkCmdBeginRenderPass(cb, &rp_bi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vp{};
        vp.x = 0.0f;
        vp.y = 0.0f;
        vp.width = static_cast<float>(eff_w);
        vp.height = static_cast<float>(eff_h);
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        VkRect2D sc{{0, 0}, {eff_w, eff_h}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);

        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, soft_aa_pipeline_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, soft_aa_pipe_layout_,
                                0, 1, &soft_aa_desc_sets_[slot_idx][eye][rp], 0, nullptr);

        SoftAaPushConstants pc = build_soft_aa_push(
            src.desc.width, src.desc.height, taa_hist_w_, taa_hist_h_,
            eff_w, eff_h,
            bounds, flip_y, gaze_uv_x, gaze_uv_y,
            reproj_h, eff_taa_valid ? taa_alpha : 0.0f, eff_taa_valid,
            cas_strength_, foveal_radius_, soft_aa_mode_, soft_aa_rp_format_);
        vkCmdPushConstants(cb, soft_aa_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(pc), &pc);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);

        VkImageMemoryBarrier post_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        post_src.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        post_src.dstAccessMask = 0;
        post_src.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        post_src.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        post_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post_src.image = src.vk_image;
        post_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &post_src);
    } else {
        VkImageMemoryBarrier barriers[2]{};
        /* Preserve external DMA-BUF contents & invalidate GPU caches across process boundary */
        barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[0].image = src.vk_image;
        barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[1].srcAccessMask = 0;
        barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[1].image = dst_image;
        barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, barriers);

        float u0 = (bounds && bounds[2] > bounds[0]) ? bounds[0] : 0.0f;
        float v0 = (bounds && bounds[3] > bounds[1]) ? bounds[1] : 0.0f;
        float u1 = (bounds && bounds[2] > bounds[0]) ? bounds[2] : 1.0f;
        float v1 = (bounds && bounds[3] > bounds[1]) ? bounds[3] : 1.0f;

        int32_t sx0 = static_cast<int32_t>(std::lround(u0 * src.desc.width));
        int32_t sx1 = static_cast<int32_t>(std::lround(u1 * src.desc.width));
        int32_t sy0 = static_cast<int32_t>(std::lround((flip_y ? v1 : v0) * src.desc.height));
        int32_t sy1 = static_cast<int32_t>(std::lround((flip_y ? v0 : v1) * src.desc.height));

        const bool copy_subrect_compat =
            !flip_y && sx0 == 0 && sy0 == 0 &&
            sx1 > 0 && sy1 > 0 &&
            sx1 <= static_cast<int32_t>(src.desc.width) &&
            sy1 <= static_cast<int32_t>(src.desc.height) &&
            sx1 <= static_cast<int32_t>(dst_w) &&
            sy1 <= static_cast<int32_t>(dst_h) &&
            dst_w <= src.desc.width && dst_h <= src.desc.height;
        const bool exact_1to1 =
            copy_subrect_compat &&
            sx1 == static_cast<int32_t>(dst_w) &&
            sy1 == static_cast<int32_t>(dst_h);

        if (copy_subrect_compat &&
            swapchain_vk_format_ != VK_FORMAT_UNDEFINED &&
            is_rgba8_bit_compatible(src.desc.vk_format, swapchain_vk_format_)) {
            /* XR-2a: Lossless 32-bit raw copy (valid between UNORM and SRGB per Vulkan 1.1+). */
            VkImageCopy copy_region{};
            copy_region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy_region.srcOffset = {0, 0, 0};
            copy_region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy_region.dstOffset = {0, 0, 0};
            copy_region.extent = {static_cast<uint32_t>(sx1), static_cast<uint32_t>(sy1), 1};
            vkCmdCopyImage(cb,
                           src.vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &copy_region);
        } else {
            VkImageBlit region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[0] = {sx0, sy0, 0};
            region.srcOffsets[1] = {sx1, sy1, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstOffsets[0] = {0, 0, 0};
            region.dstOffsets[1] = {static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h), 1};

            vkCmdBlitImage(cb,
                           src.vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &region,
                           exact_1to1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }

        /* Transition OpenXR swapchain back to COLOR_ATTACHMENT_OPTIMAL for xrReleaseSwapchainImage */
        VkImageMemoryBarrier post_barriers[2]{};
        post_barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post_barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        post_barriers[0].dstAccessMask = 0;
        post_barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        post_barriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        post_barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post_barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post_barriers[0].image = src.vk_image;
        post_barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        post_barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post_barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        post_barriers[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        post_barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        post_barriers[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        post_barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post_barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post_barriers[1].image = dst_image;
        post_barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, nullptr, 0, nullptr, 2, post_barriers);
    }

    cr = vkEndCommandBuffer(cb);
    if (cr != VK_SUCCESS) {
        VLOGE("vkEndCommandBuffer(blit[%d]) failed: %d", idx, cr);
        if (sync_fd >= 0) close(sync_fd);
        return false;
    }

    /* Reset fence ONLY immediately before vkQueueSubmit (Opus N-M2) */
    VkResult rr = vkResetFences(vk_device_, 1, &fences_[idx]);
    if (rr != VK_SUCCESS) {
        VLOGE("vkResetFences(blit[%d]) failed: %d", idx, rr);
        if (sync_fd >= 0) close(sync_fd);
        return false;
    }

    bool use_wait_sem = false;
    if (sync_fd >= 0) {
        if (has_ext_sem_fd_ && pfn_import_sem_fd_) {
            VkImportSemaphoreFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
            imp.semaphore = wait_sems_[idx];
            imp.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
            imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            imp.fd = sync_fd;
            VkResult ir = pfn_import_sem_fd_(vk_device_, &imp);
            if (ir == VK_SUCCESS) {
                use_wait_sem = true;
                sync_fd = -1; /* Ownership transferred to Vulkan */
            } else {
                VLOGW("vkImportSemaphoreFdKHR failed (%d); closing fd", ir);
                close(sync_fd);
                sync_fd = -1;
            }
        } else {
            close(sync_fd);
            sync_fd = -1;
        }
    }

    VkPipelineStageFlags wait_stage = use_soft_aa
        ? (VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
        : VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    if (use_wait_sem) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &wait_sems_[idx];
        si.pWaitDstStageMask = &wait_stage;
    }

    VkResult sr = vkQueueSubmit(vk_queue_, 1, &si, fences_[idx]);
    if (sr != VK_SUCCESS) {
        VLOGE("vkQueueSubmit(blit[%d]) failed: %d", idx, sr);
        return false;
    }
    fence_pending_[idx] = true;
    if (use_soft_aa) {
        taa_hist_populated_[eye][wp] = true;
        if (out_wrote_taa_hist) *out_wrote_taa_hist = true;
    }
    return true;
}

bool VkCompositor::readback_eye_slot_rgba(uint32_t slot_idx, int eye, int sync_fd,
                                          uint32_t copy_w, uint32_t copy_h,
                                          uint8_t *out_rgba) const {
    if (!surfaces_ready_ || !out_rgba || slot_idx >= PICO_SWAPCHAIN_SLOTS ||
        eye < 0 || eye >= PICO_EYE_COUNT) {
        return false;
    }
    const SharedEyeSurface &src = surfaces_[slot_idx][eye];
    if (!src.ahb || copy_w == 0 || copy_h == 0 ||
        copy_w > src.desc.width || copy_h > src.desc.height) {
        return false;
    }
    poll_sync_fd_eintr(sync_fd, 50);
    void *mapped = nullptr;
    if (AHardwareBuffer_lock(src.ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &mapped) != 0 ||
        !mapped) {
        return false;
    }
    AHardwareBuffer_Desc actual_desc{};
    AHardwareBuffer_describe(src.ahb, &actual_desc);
    const uint32_t stride_px = (actual_desc.stride >= src.desc.width) ? actual_desc.stride : src.desc.width;
    const size_t src_pitch = static_cast<size_t>(stride_px) * 4u;
    const size_t dst_pitch = static_cast<size_t>(copy_w) * 4u;
    const uint8_t *src_bytes = static_cast<const uint8_t *>(mapped);
    for (uint32_t y = 0; y < copy_h; ++y) {
        std::memcpy(out_rgba + static_cast<size_t>(y) * dst_pitch,
                    src_bytes + static_cast<size_t>(y) * src_pitch,
                    dst_pitch);
    }
    AHardwareBuffer_unlock(src.ahb, nullptr);
    return true;
}

bool VkCompositor::render_qa_post_rgba(uint32_t slot_idx, int eye, int sync_fd,
                                       const float bounds[4], bool flip_y,
                                       float gaze_uv_x, float gaze_uv_y,
                                       const float reproj_h[9], float taa_alpha,
                                       int read_ping, bool taa_valid,
                                       uint32_t hist_w_hint, uint32_t hist_h_hint,
                                       uint32_t hist_view_w, uint32_t hist_view_h,
                                       uint32_t out_w, uint32_t out_h,
                                       uint8_t *out_rgba) {
    if (!surfaces_ready_ || !out_rgba || out_w == 0 || out_h == 0 ||
        slot_idx >= PICO_SWAPCHAIN_SLOTS || eye < 0 || eye >= PICO_EYE_COUNT ||
        soft_aa_mode_ <= 0 || !ensure_soft_aa_pipeline()) {
        return false;
    }
    bool hist_recreated = false;
    if (taa_hist_w_ == 0 || taa_hist_h_ == 0) {
        const uint32_t init_hw = (hist_w_hint > 0) ? hist_w_hint : out_w;
        const uint32_t init_hh = (hist_h_hint > 0) ? hist_h_hint : out_h;
        if (!ensure_taa_history(init_hw, init_hh, &hist_recreated)) return false;
    }
    if (!ensure_soft_aa_descriptors()) return false;

    const int rp = read_ping & 1;
    const SharedEyeSurface &src = surfaces_[slot_idx][eye];
    VkDescriptorSet qa_ds = soft_aa_desc_sets_[slot_idx][eye][rp];
    if (qa_ds == VK_NULL_HANDLE) return false;

    poll_sync_fd_eintr(sync_fd, 50);

    if (qa_img_ == VK_NULL_HANDLE || qa_hist_scratch_img_ == VK_NULL_HANDLE ||
        qa_post_w_ != out_w || qa_post_h_ != out_h) {
        vkDeviceWaitIdle(vk_device_);
        destroy_qa_post_resources();

        VkCommandBufferAllocateInfo cb_ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cb_ai.commandPool = cmd_pool_;
        cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_ai.commandBufferCount = 1;
        VkFenceCreateInfo f_ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(vk_device_, &cb_ai, &qa_cmd_buf_) != VK_SUCCESS ||
            vkCreateFence(vk_device_, &f_ci, nullptr, &qa_fence_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = soft_aa_rp_format_;
        ici.extent = {out_w, out_h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(vk_device_, &ici, nullptr, &qa_img_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(vk_device_, qa_img_, &mr);
        uint32_t mem_idx = 0;
        if (!find_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mem_idx)) {
            destroy_qa_post_resources();
            return false;
        }
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_idx;
        if (vkAllocateMemory(vk_device_, &mai, nullptr, &qa_img_mem_) != VK_SUCCESS ||
            vkBindImageMemory(vk_device_, qa_img_, qa_img_mem_, 0) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }

        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = qa_img_;
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = soft_aa_rp_format_;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(vk_device_, &iv, nullptr, &qa_img_view_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }

        /* Scratch Attachment 1 (UNORM) so QA capture uses the exact 2-attachment MRT render pass
         * without mutating the live taa_hist_ ping-pong images. */
        VkImageCreateInfo hci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        hci.imageType = VK_IMAGE_TYPE_2D;
        hci.format = VK_FORMAT_R8G8B8A8_UNORM;
        hci.extent = {out_w, out_h, 1};
        hci.mipLevels = 1;
        hci.arrayLayers = 1;
        hci.samples = VK_SAMPLE_COUNT_1_BIT;
        hci.tiling = VK_IMAGE_TILING_OPTIMAL;
        hci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        hci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        hci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(vk_device_, &hci, nullptr, &qa_hist_scratch_img_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }
        VkMemoryRequirements hmr{};
        vkGetImageMemoryRequirements(vk_device_, qa_hist_scratch_img_, &hmr);
        uint32_t hmem_idx = 0;
        if (!find_memory_type(hmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &hmem_idx)) {
            destroy_qa_post_resources();
            return false;
        }
        VkMemoryAllocateInfo hmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        hmai.allocationSize = hmr.size;
        hmai.memoryTypeIndex = hmem_idx;
        if (vkAllocateMemory(vk_device_, &hmai, nullptr, &qa_hist_scratch_mem_) != VK_SUCCESS ||
            vkBindImageMemory(vk_device_, qa_hist_scratch_img_, qa_hist_scratch_mem_, 0) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }
        VkImageViewCreateInfo hiv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        hiv.image = qa_hist_scratch_img_;
        hiv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        hiv.format = VK_FORMAT_R8G8B8A8_UNORM;
        hiv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(vk_device_, &hiv, nullptr, &qa_hist_scratch_view_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }

        VkImageView qa_atts[2] = {qa_img_view_, qa_hist_scratch_view_};
        VkFramebufferCreateInfo fb_ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fb_ci.renderPass = soft_aa_rp_;
        fb_ci.attachmentCount = 2;
        fb_ci.pAttachments = qa_atts;
        fb_ci.width = out_w;
        fb_ci.height = out_h;
        fb_ci.layers = 1;
        if (vkCreateFramebuffer(vk_device_, &fb_ci, nullptr, &qa_fb_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }

        const VkDeviceSize bytes = static_cast<VkDeviceSize>(out_w) * out_h * 4ull;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(vk_device_, &bci, nullptr, &qa_staging_buf_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }
        VkMemoryRequirements bmr{};
        vkGetBufferMemoryRequirements(vk_device_, qa_staging_buf_, &bmr);
        uint32_t smem_idx = 0;
        if (!find_memory_type(bmr.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              &smem_idx)) {
            destroy_qa_post_resources();
            return false;
        }
        VkMemoryAllocateInfo smai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        smai.allocationSize = bmr.size;
        smai.memoryTypeIndex = smem_idx;
        if (vkAllocateMemory(vk_device_, &smai, nullptr, &qa_staging_mem_) != VK_SUCCESS ||
            vkBindBufferMemory(vk_device_, qa_staging_buf_, qa_staging_mem_, 0) != VK_SUCCESS ||
            vkMapMemory(vk_device_, qa_staging_mem_, 0, bytes, 0, &qa_staging_mapped_) != VK_SUCCESS) {
            destroy_qa_post_resources();
            return false;
        }
        qa_post_w_ = out_w;
        qa_post_h_ = out_h;
    }

    if (qa_fence_pending_) {
        VkResult pwr = vkWaitForFences(vk_device_, 1, &qa_fence_, VK_TRUE, 200000000ULL);
        if (pwr != VK_SUCCESS) {
            VLOGW("render_qa_post_rgba: prior qa_fence still pending (%d); skipping", pwr);
            return false;
        }
        qa_fence_pending_ = false;
    }
    vkResetFences(vk_device_, 1, &qa_fence_);
    vkResetCommandBuffer(qa_cmd_buf_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(qa_cmd_buf_, &bi);

    VkImageMemoryBarrier pre_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    pre_src.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    pre_src.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    pre_src.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    pre_src.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    pre_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre_src.image = src.vk_image;
    pre_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(qa_cmd_buf_,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &pre_src);

    VkRenderPassBeginInfo rp_bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rp_bi.renderPass = soft_aa_rp_;
    rp_bi.framebuffer = qa_fb_;
    rp_bi.renderArea.offset = {0, 0};
    rp_bi.renderArea.extent = {out_w, out_h};
    vkCmdBeginRenderPass(qa_cmd_buf_, &rp_bi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{0.0f, 0.0f, static_cast<float>(out_w), static_cast<float>(out_h), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {out_w, out_h}};
    vkCmdSetViewport(qa_cmd_buf_, 0, 1, &vp);
    vkCmdSetScissor(qa_cmd_buf_, 0, 1, &sc);
    vkCmdBindPipeline(qa_cmd_buf_, VK_PIPELINE_BIND_POINT_GRAPHICS, soft_aa_pipeline_);
    vkCmdBindDescriptorSets(qa_cmd_buf_, VK_PIPELINE_BIND_POINT_GRAPHICS, soft_aa_pipe_layout_,
                            0, 1, &qa_ds, 0, nullptr);
    const bool eff_taa_valid = taa_valid && !hist_recreated && taa_hist_populated_[eye][rp];
    const uint32_t eff_hist_vw = (hist_view_w > 0 && hist_view_w <= taa_hist_w_) ? hist_view_w : out_w;
    const uint32_t eff_hist_vh = (hist_view_h > 0 && hist_view_h <= taa_hist_h_) ? hist_view_h : out_h;
    SoftAaPushConstants pc = build_soft_aa_push(
        src.desc.width, src.desc.height, taa_hist_w_, taa_hist_h_,
        eff_hist_vw, eff_hist_vh,
        bounds, flip_y, gaze_uv_x, gaze_uv_y,
        reproj_h, eff_taa_valid ? taa_alpha : 0.0f, eff_taa_valid,
        cas_strength_, foveal_radius_, soft_aa_mode_, soft_aa_rp_format_);
    vkCmdPushConstants(qa_cmd_buf_, soft_aa_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pc), &pc);
    vkCmdDraw(qa_cmd_buf_, 3, 1, 0, 0);
    vkCmdEndRenderPass(qa_cmd_buf_);

    VkImageMemoryBarrier post_barriers[2]{};
    post_barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    post_barriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    post_barriers[0].dstAccessMask = 0;
    post_barriers[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    post_barriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    post_barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post_barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post_barriers[0].image = src.vk_image;
    post_barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    post_barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    post_barriers[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    post_barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post_barriers[1].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    post_barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post_barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post_barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post_barriers[1].image = qa_img_;
    post_barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(qa_cmd_buf_,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, post_barriers);

    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bic.imageExtent = {out_w, out_h, 1};
    vkCmdCopyImageToBuffer(qa_cmd_buf_, qa_img_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           qa_staging_buf_, 1, &bic);
    vkEndCommandBuffer(qa_cmd_buf_);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &qa_cmd_buf_;
    if (vkQueueSubmit(vk_queue_, 1, &si, qa_fence_) != VK_SUCCESS) return false;
    qa_fence_pending_ = true;
    if (vkWaitForFences(vk_device_, 1, &qa_fence_, VK_TRUE, 200000000ULL) != VK_SUCCESS) return false;
    qa_fence_pending_ = false;

    std::memcpy(out_rgba, qa_staging_mapped_, static_cast<size_t>(out_w) * out_h * 4u);
    return true;
}

static float srgb_u8_to_linear(uint8_t c) {
    float s = static_cast<float>(c) / 255.0f;
    if (s <= 0.04045f) return s / 12.92f;
    return std::pow((s + 0.055f) / 1.055f, 2.4f);
}

bool VkCompositor::clear_image(VkImage dst_image, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (dst_image == VK_NULL_HANDLE || vk_device_ == VK_NULL_HANDLE) return false;

    int idx = ring_cursor_;
    ring_cursor_ = (ring_cursor_ + 1) % kInFlight;

    /* Opus N-M2: Bounded 100 ms wait only when slot fence is in flight */
    if (fence_pending_[idx]) {
        VkResult wr = vkWaitForFences(vk_device_, 1, &fences_[idx], VK_TRUE, 100000000ULL);
        if (wr != VK_SUCCESS) {
            VLOGW("clear_image: slot fence[%d] still pending (%d); skipping clear", idx, wr);
            return false;
        }
        fence_pending_[idx] = false;
    }

    VkCommandBuffer cb = cmd_bufs_[idx];
    VkResult cr = vkResetCommandBuffer(cb, 0);
    if (cr != VK_SUCCESS) {
        VLOGE("vkResetCommandBuffer(clear[%d]) failed: %d", idx, cr);
        return false;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    cr = vkBeginCommandBuffer(cb, &bi);
    if (cr != VK_SUCCESS) {
        VLOGE("vkBeginCommandBuffer(clear[%d]) failed: %d", idx, cr);
        return false;
    }

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = dst_image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkClearColorValue cc{};
    if (swapchain_vk_format_ == VK_FORMAT_R8G8B8A8_SRGB) {
        cc.float32[0] = srgb_u8_to_linear(r);
        cc.float32[1] = srgb_u8_to_linear(g);
        cc.float32[2] = srgb_u8_to_linear(b);
        cc.float32[3] = static_cast<float>(a) / 255.0f;
    } else {
        cc.float32[0] = static_cast<float>(r) / 255.0f;
        cc.float32[1] = static_cast<float>(g) / 255.0f;
        cc.float32[2] = static_cast<float>(b) / 255.0f;
        cc.float32[3] = static_cast<float>(a) / 255.0f;
    }
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &range);

    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    cr = vkEndCommandBuffer(cb);
    if (cr != VK_SUCCESS) {
        VLOGE("vkEndCommandBuffer(clear[%d]) failed: %d", idx, cr);
        return false;
    }

    /* Reset fence ONLY immediately before vkQueueSubmit (Opus N-M2) */
    VkResult rr = vkResetFences(vk_device_, 1, &fences_[idx]);
    if (rr != VK_SUCCESS) {
        VLOGE("vkResetFences(clear[%d]) failed: %d", idx, rr);
        return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VkResult sr = vkQueueSubmit(vk_queue_, 1, &si, fences_[idx]);
    if (sr != VK_SUCCESS) {
        VLOGE("vkQueueSubmit(clear[%d]) failed: %d", idx, sr);
        return false;
    }
    fence_pending_[idx] = true;
    return true;
}

bool VkCompositor::clear_swapchain_image(int eye, VkImage dst_image,
                                         uint32_t /*dst_w*/, uint32_t /*dst_h*/,
                                         uint64_t frame_seq) {
    /* Pure-black (#000000) backdrop while the minimal in-VR boot HUD quad is displayed */
    (void)eye;
    (void)frame_seq;
    return clear_image(dst_image, 0x00, 0x00, 0x00, 0xFF);
}

bool VkCompositor::upload_rgba_to_image(const uint8_t *rgba, uint32_t w, uint32_t h,
                                        VkImage dst_image) {
    if (!rgba || w == 0 || h == 0 || dst_image == VK_NULL_HANDLE ||
        vk_device_ == VK_NULL_HANDLE || hud_cmd_buf_ == VK_NULL_HANDLE ||
        hud_fence_ == VK_NULL_HANDLE) {
        return false;
    }

    const VkDeviceSize byte_size = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4ull;

    /* Opus M1: Wait with bounded 100 ms timeout only when a previous HUD submit is in flight.
     * Never call vkResetFences or vkResetCommandBuffer while the previous command buffer may
     * still be executing on the GPU. */
    if (hud_fence_pending_) {
        VkResult wr = vkWaitForFences(vk_device_, 1, &hud_fence_, VK_TRUE, 100000000ULL);
        if (wr != VK_SUCCESS) {
            VLOGW("upload_rgba_to_image: previous HUD fence still pending (%d); skipping upload", wr);
            return false;
        }
        hud_fence_pending_ = false;
    }

    if (hud_staging_buf_ == VK_NULL_HANDLE || hud_staging_size_ < byte_size) {
        release_hud_staging();

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = byte_size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(vk_device_, &bci, nullptr, &hud_staging_buf_) != VK_SUCCESS) {
            VLOGE("vkCreateBuffer(hud_staging) failed");
            return false;
        }

        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(vk_device_, hud_staging_buf_, &mr);
        uint32_t mem_idx = 0;
        if (!find_memory_type(mr.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              &mem_idx)) {
            VLOGE("No host-visible memory type for HUD staging");
            release_hud_staging();
            return false;
        }

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_idx;
        if (vkAllocateMemory(vk_device_, &mai, nullptr, &hud_staging_mem_) != VK_SUCCESS) {
            VLOGE("vkAllocateMemory(hud_staging) failed");
            release_hud_staging();
            return false;
        }

        if (vkBindBufferMemory(vk_device_, hud_staging_buf_, hud_staging_mem_, 0) != VK_SUCCESS ||
            vkMapMemory(vk_device_, hud_staging_mem_, 0, byte_size, 0, &hud_staging_mapped_) != VK_SUCCESS) {
            VLOGE("vkBindBufferMemory/vkMapMemory(hud_staging) failed");
            release_hud_staging();
            return false;
        }
        hud_staging_size_ = byte_size;
    }

    std::memcpy(hud_staging_mapped_, rgba, static_cast<size_t>(byte_size));

    vkResetCommandBuffer(hud_cmd_buf_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(hud_cmd_buf_, &bi);

    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst_image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(hud_cmd_buf_,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(hud_cmd_buf_, hud_staging_buf_, dst_image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(hud_cmd_buf_,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);

    vkEndCommandBuffer(hud_cmd_buf_);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &hud_cmd_buf_;

    /* Reset fence ONLY immediately before vkQueueSubmit so a failed submit never leaves
     * hud_fence_ unsignaled with hud_fence_pending_ == true. */
    VkResult rr = vkResetFences(vk_device_, 1, &hud_fence_);
    if (rr != VK_SUCCESS) {
        VLOGE("vkResetFences(hud_upload) failed: %d", rr);
        return false;
    }
    VkResult sr = vkQueueSubmit(vk_queue_, 1, &si, hud_fence_);
    if (sr != VK_SUCCESS) {
        VLOGE("vkQueueSubmit(hud_upload) failed: %d", sr);
        return false;
    }
    hud_fence_pending_ = true;

    VkResult wr = vkWaitForFences(vk_device_, 1, &hud_fence_, VK_TRUE, 100000000ULL);
    if (wr == VK_SUCCESS) {
        hud_fence_pending_ = false;
    } else {
        VLOGW("vkWaitForFences(hud_upload) pending after 100ms (%d)", wr);
    }
    return true;
}

void VkCompositor::release_hud_staging() {
    if (vk_device_ == VK_NULL_HANDLE) return;
    if (hud_fence_ != VK_NULL_HANDLE && hud_fence_pending_) {
        VkResult wr = vkWaitForFences(vk_device_, 1, &hud_fence_, VK_TRUE, 100000000ULL);
        if (wr != VK_SUCCESS) {
            VLOGW("release_hud_staging: HUD fence still pending (%d); deferring free", wr);
            return;
        }
        hud_fence_pending_ = false;
    }
    if (hud_staging_mapped_ && hud_staging_mem_ != VK_NULL_HANDLE) {
        vkUnmapMemory(vk_device_, hud_staging_mem_);
        hud_staging_mapped_ = nullptr;
    }
    if (hud_staging_buf_ != VK_NULL_HANDLE) {
        vkDestroyBuffer(vk_device_, hud_staging_buf_, nullptr);
        hud_staging_buf_ = VK_NULL_HANDLE;
    }
    if (hud_staging_mem_ != VK_NULL_HANDLE) {
        vkFreeMemory(vk_device_, hud_staging_mem_, nullptr);
        hud_staging_mem_ = VK_NULL_HANDLE;
    }
    hud_staging_size_ = 0;
}

void VkCompositor::destroy_shared_surfaces() {
    if (vk_device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk_device_);
    }
    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            auto &surf = surfaces_[s][e];
            if (surf.vk_view != VK_NULL_HANDLE && vk_device_ != VK_NULL_HANDLE) {
                vkDestroyImageView(vk_device_, surf.vk_view, nullptr);
            }
            if (surf.vk_image != VK_NULL_HANDLE && vk_device_ != VK_NULL_HANDLE) {
                vkDestroyImage(vk_device_, surf.vk_image, nullptr);
            }
            if (surf.vk_memory != VK_NULL_HANDLE && vk_device_ != VK_NULL_HANDLE) {
                vkFreeMemory(vk_device_, surf.vk_memory, nullptr);
            }
            if (surf.dmabuf_fd >= 0) {
                close(surf.dmabuf_fd);
            }
            if (surf.ahb) {
                AHardwareBuffer_release(surf.ahb);
            }
            surf = SharedEyeSurface{};
        }
    }
    surfaces_ready_ = false;
    soft_aa_descs_valid_ = false;
    std::memset(soft_aa_desc_sets_, 0, sizeof(soft_aa_desc_sets_));
}

void VkCompositor::shutdown() {
    destroy_shared_surfaces();
    if (vk_device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk_device_);
        destroy_soft_aa_pipeline();
        hud_fence_pending_ = false;
        release_hud_staging();
        if (hud_fence_ != VK_NULL_HANDLE) {
            vkDestroyFence(vk_device_, hud_fence_, nullptr);
            hud_fence_ = VK_NULL_HANDLE;
        }
        hud_cmd_buf_ = VK_NULL_HANDLE;
        for (int i = 0; i < kInFlight; ++i) {
            fence_pending_[i] = false;
            if (fences_[i] != VK_NULL_HANDLE) vkDestroyFence(vk_device_, fences_[i], nullptr);
            if (wait_sems_[i] != VK_NULL_HANDLE) vkDestroySemaphore(vk_device_, wait_sems_[i], nullptr);
            fences_[i] = VK_NULL_HANDLE;
            wait_sems_[i] = VK_NULL_HANDLE;
        }
        if (cmd_pool_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(vk_device_, cmd_pool_, nullptr);
            cmd_pool_ = VK_NULL_HANDLE;
        }
        vkDestroyDevice(vk_device_, nullptr);
        vk_device_ = VK_NULL_HANDLE;
    }
    if (vk_instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(vk_instance_, nullptr);
        vk_instance_ = VK_NULL_HANDLE;
    }
}

} // namespace pico_host
