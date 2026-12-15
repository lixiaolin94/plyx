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
#include <vector>

namespace pico_host {

struct SharedEyeSurface {
    AHardwareBuffer *ahb = nullptr;
    int              dmabuf_fd = -1;
    VkImage          vk_image = VK_NULL_HANDLE;
    VkDeviceMemory   vk_memory = VK_NULL_HANDLE;
    VkImageView      vk_view = VK_NULL_HANDLE;
    pico_dmabuf_desc_t desc{};
};

struct TaaHistoryImage {
    VkImage        image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView    view = VK_NULL_HANDLE;
};

struct SoftAaDstTarget {
    VkImage       image = VK_NULL_HANDLE;
    int           eye = 0;
    int           write_ping = 0;
    uint32_t      width = 0;
    uint32_t      height = 0;
    VkImageView   view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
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

    /* 1-pass copy/blit or Wave 14 Host FXAA10 + VR-TAA + Foveal CAS from AHB -> OpenXR swapchain.
     * Takes ownership of sync_fd (>= 0) if provided. */
    bool blit_slot_to_swapchain(uint32_t slot_idx, int eye,
                                VkImage dst_image, uint32_t dst_w, uint32_t dst_h,
                                const float bounds[4], bool flip_y,
                                int sync_fd,
                                float gaze_uv_x = 0.5f, float gaze_uv_y = 0.5f,
                                const float reproj_h[9] = nullptr,
                                float taa_alpha = 0.0f,
                                int read_ping = 0, int write_ping = 1,
                                bool taa_valid = false,
                                bool *out_wrote_taa_hist = nullptr,
                                uint32_t view_w = 0, uint32_t view_h = 0);

    /* QA-only synchronous readback of [0..copy_w, 0..copy_h] from shared linear AHB
     * after waiting on sync_fd (does NOT close sync_fd). Zero overhead when unused. */
    bool readback_eye_slot_rgba(uint32_t slot_idx, int eye, int sync_fd,
                                uint32_t copy_w, uint32_t copy_h,
                                uint8_t *out_rgba) const;

    /* QA-only synchronous capture of post-FXAA10+TAA+CAS rendered pixels (uses exact same
     * 2-attachment MRT soft_aa_rp_ + swapchain_vk_format_ hardware sRGB ROP; writes Attachment 1
     * to scratch so live taa_hist_ is untouched; does NOT close sync_fd). */
    bool render_qa_post_rgba(uint32_t slot_idx, int eye, int sync_fd,
                             const float bounds[4], bool flip_y,
                             float gaze_uv_x, float gaze_uv_y,
                             const float reproj_h[9], float taa_alpha,
                             int read_ping, bool taa_valid,
                             uint32_t hist_w_hint, uint32_t hist_h_hint,
                             uint32_t hist_view_w, uint32_t hist_view_h,
                             uint32_t out_w, uint32_t out_h,
                             uint8_t *out_rgba);

    void set_soft_aa_mode(int mode) { soft_aa_mode_ = (mode >= 0 && mode <= 2) ? mode : 1; }
    int  soft_aa_mode() const { return soft_aa_mode_; }
    void set_cas_strength(float s) {
        cas_strength_ = (s < 0.0f) ? 0.0f : ((s > 1.0f) ? 1.0f : s);
    }
    float cas_strength() const { return cas_strength_; }
    void set_foveal_radius(float r) {
        foveal_radius_ = (r < 0.20f) ? 0.20f : ((r > 0.38f) ? 0.38f : r);
    }
    float foveal_radius() const { return foveal_radius_; }
    bool soft_aa_ready() const { return soft_aa_mode_ > 0 && soft_aa_pipeline_ != VK_NULL_HANDLE; }
    void release_swapchain_targets();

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
    bool ensure_soft_aa_pipeline();
    bool ensure_taa_history(uint32_t width, uint32_t height, bool *out_recreated = nullptr);
    void destroy_taa_history();
    bool ensure_soft_aa_descriptors();
    VkFramebuffer get_or_create_dst_fb(VkImage dst_image, int eye, int write_ping,
                                       uint32_t dst_w, uint32_t dst_h);
    void destroy_soft_aa_pipeline();
    void destroy_qa_post_resources();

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

    /* Wave 14: Host Vulkan 10-step FXAA 3.11 + Ping-Pong VR-TAA + Foveal CAS (2-attachment MRT) */
    int                   soft_aa_mode_ = 1; /* 0=off, 1=soft, 2=ultra_soft */
    float                 cas_strength_ = 0.25f;
    float                 foveal_radius_ = 0.22f;
    VkSampler             soft_aa_sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout soft_aa_ds_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool      soft_aa_ds_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet       soft_aa_desc_sets_[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT][2]{};
    bool                  soft_aa_descs_valid_ = false;
    VkRenderPass          soft_aa_rp_ = VK_NULL_HANDLE;
    VkFormat              soft_aa_rp_format_ = VK_FORMAT_UNDEFINED;
    VkPipelineLayout      soft_aa_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline            soft_aa_pipeline_ = VK_NULL_HANDLE;
    TaaHistoryImage       taa_hist_[PICO_EYE_COUNT][2]{};
    bool                  taa_hist_populated_[PICO_EYE_COUNT][2]{};
    uint32_t              taa_hist_w_ = 0;
    uint32_t              taa_hist_h_ = 0;
    std::vector<SoftAaDstTarget> soft_aa_dst_targets_;

    /* Lazy QA-only offscreen target for post-Soft-AA burst capture (0 bytes in gameplay) */
    VkCommandBuffer       qa_cmd_buf_ = VK_NULL_HANDLE;
    VkFence               qa_fence_ = VK_NULL_HANDLE;
    bool                  qa_fence_pending_ = false;
    VkImage               qa_img_ = VK_NULL_HANDLE;
    VkDeviceMemory        qa_img_mem_ = VK_NULL_HANDLE;
    VkImageView           qa_img_view_ = VK_NULL_HANDLE;
    VkImage               qa_hist_scratch_img_ = VK_NULL_HANDLE;
    VkDeviceMemory        qa_hist_scratch_mem_ = VK_NULL_HANDLE;
    VkImageView           qa_hist_scratch_view_ = VK_NULL_HANDLE;
    VkFramebuffer         qa_fb_ = VK_NULL_HANDLE;
    VkBuffer              qa_staging_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory        qa_staging_mem_ = VK_NULL_HANDLE;
    void                 *qa_staging_mapped_ = nullptr;
    uint32_t              qa_post_w_ = 0;
    uint32_t              qa_post_h_ = 0;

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
