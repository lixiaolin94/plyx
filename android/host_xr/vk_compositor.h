#pragma once

#include <jni.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <android/hardware_buffer.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "pico_xr_protocol.h"
#include <cstdint>

namespace pico_host {

struct SharedEyeSurface {
    AHardwareBuffer *ahb = nullptr;
    int              dmabuf_fd = -1;
    VkImage          vk_image = VK_NULL_HANDLE;
    VkDeviceMemory   vk_memory = VK_NULL_HANDLE;
    pico_dmabuf_desc_t desc{};
};

class VkCompositor {
public:
    VkCompositor() = default;
    ~VkCompositor();

    bool init_with_openxr(XrInstance xr_instance, XrSystemId xr_system_id);
    bool allocate_shared_surfaces(uint32_t eye_width, uint32_t eye_height,
                                  pico_xr_shm_t *shm);
    void shutdown();

    /* Collect duplicated DMA-BUF fds in [slot0_L, slot0_R, slot1_L, slot1_R, slot2_L, slot2_R] order */
    bool dup_dmabuf_fds(int out_fds[PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT]) const;

    /* 1-blit from imported AHardwareBuffer slot -> OpenXR swapchain image.
     * Takes ownership of sync_fd (>= 0) if provided. */
    bool blit_slot_to_swapchain(uint32_t slot_idx, int eye,
                                VkImage dst_image, uint32_t dst_w, uint32_t dst_h,
                                const float bounds[4], bool flip_y,
                                int sync_fd);

    /* Lightweight uniform color clear using vkCmdClearColorImage (handles sRGB & UNORM) */
    bool clear_image(VkImage dst_image, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255);

    /* Fallback calm dark clear (#080A0F) when guest is not yet submitting */
    bool clear_swapchain_image(int eye, VkImage dst_image, uint32_t dst_w, uint32_t dst_h,
                               uint64_t frame_seq);

    /* Upload RGBA8 CPU pixels into an OpenXR quad swapchain image via staging buffer */
    bool upload_rgba_to_image(const uint8_t *rgba, uint32_t w, uint32_t h, VkImage dst_image);
    void release_hud_staging();

    void set_swapchain_format(VkFormat fmt) { swapchain_vk_format_ = fmt; }
    VkFormat swapchain_format() const { return swapchain_vk_format_; }

    VkInstance       instance() const { return vk_instance_; }
    VkPhysicalDevice physical_device() const { return vk_phys_; }
    VkDevice         device() const { return vk_device_; }
    uint32_t         queue_family_index() const { return queue_family_index_; }
    VkQueue          queue() const { return vk_queue_; }
    bool             has_shared_surfaces() const { return surfaces_ready_; }

private:
    bool find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props, uint32_t *out_idx) const;
    bool create_one_shared_surface(uint32_t width, uint32_t height, SharedEyeSurface *out);
    void destroy_shared_surfaces();

    VkInstance       vk_instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice vk_phys_ = VK_NULL_HANDLE;
    VkDevice         vk_device_ = VK_NULL_HANDLE;
    VkQueue          vk_queue_ = VK_NULL_HANDLE;
    uint32_t         queue_family_index_ = 0;

    VkCommandPool    cmd_pool_ = VK_NULL_HANDLE;
    static constexpr int kInFlight = PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT;
    VkCommandBuffer  cmd_bufs_[kInFlight]{};
    VkFence          fences_[kInFlight]{};
    bool             fence_pending_[kInFlight]{};
    VkSemaphore      wait_sems_[kInFlight]{};
    int              ring_cursor_ = 0;

    SharedEyeSurface surfaces_[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT]{};
    bool             surfaces_ready_ = false;
    bool             has_ext_sem_fd_ = false;
    bool             has_foreign_queue_ = false;
    VkFormat         swapchain_vk_format_ = VK_FORMAT_UNDEFINED;

    /* Dedicated staging buffer & sync for in-VR loading HUD quad uploads */
    VkCommandBuffer  hud_cmd_buf_ = VK_NULL_HANDLE;
    VkFence          hud_fence_ = VK_NULL_HANDLE;
    bool             hud_fence_pending_ = false;
    VkBuffer         hud_staging_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory   hud_staging_mem_ = VK_NULL_HANDLE;
    void            *hud_staging_mapped_ = nullptr;
    VkDeviceSize     hud_staging_size_ = 0;

    PFN_vkGetAndroidHardwareBufferPropertiesANDROID pfn_get_ahb_props_ = nullptr;
    PFN_vkImportSemaphoreFdKHR                      pfn_import_sem_fd_ = nullptr;
};

} // namespace pico_host
