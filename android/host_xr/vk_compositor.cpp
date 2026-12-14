#include "vk_compositor.h"

#include <android/log.h>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

#define VLOGI(...) __android_log_print(ANDROID_LOG_INFO, "PicoXRVk", __VA_ARGS__)
#define VLOGW(...) __android_log_print(ANDROID_LOG_WARN, "PicoXRVk", __VA_ARGS__)
#define VLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PicoXRVk", __VA_ARGS__)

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
    return true;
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
                                          int sync_fd) {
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

    const SharedEyeSurface &src = surfaces_[slot_idx][eye];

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

    const bool exact_1to1 =
        !flip_y && sx0 == 0 && sy0 == 0 &&
        sx1 == static_cast<int32_t>(src.desc.width) &&
        sy1 == static_cast<int32_t>(src.desc.height) &&
        src.desc.width == dst_w &&
        src.desc.height == dst_h;

    if (exact_1to1 &&
        swapchain_vk_format_ != VK_FORMAT_UNDEFINED &&
        src.desc.vk_format == static_cast<uint32_t>(swapchain_vk_format_)) {
        VkImageCopy copy_region{};
        copy_region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy_region.srcOffset = {0, 0, 0};
        copy_region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy_region.dstOffset = {0, 0, 0};
        copy_region.extent = {dst_w, dst_h, 1};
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

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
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
}

void VkCompositor::shutdown() {
    destroy_shared_surfaces();
    if (vk_device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk_device_);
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
