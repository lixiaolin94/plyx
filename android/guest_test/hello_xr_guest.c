#define _GNU_SOURCE
#include "pico_xr_protocol.h"
#include "pico_xr_ipc.h"
#include "synth_shaders_spv.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ============================================================================
 * Minimal self-contained Vulkan 1.1 + graphics pipeline + timestamp query +
 * external memory/semaphore ABI declarations (builds with zig cc without SDK).
 * ============================================================================ */
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t  VkResult;
typedef struct VkInstance_T        *VkInstance;
typedef struct VkPhysicalDevice_T  *VkPhysicalDevice;
typedef struct VkDevice_T          *VkDevice;
typedef struct VkQueue_T           *VkQueue;
typedef struct VkCommandPool_T     *VkCommandPool;
typedef struct VkCommandBuffer_T   *VkCommandBuffer;
typedef struct VkImage_T           *VkImage;
typedef struct VkImageView_T       *VkImageView;
typedef struct VkBuffer_T          *VkBuffer;
typedef struct VkDeviceMemory_T    *VkDeviceMemory;
typedef struct VkSemaphore_T       *VkSemaphore;
typedef struct VkFence_T           *VkFence;
typedef struct VkRenderPass_T      *VkRenderPass;
typedef struct VkFramebuffer_T     *VkFramebuffer;
typedef struct VkShaderModule_T    *VkShaderModule;
typedef struct VkPipelineLayout_T  *VkPipelineLayout;
typedef struct VkPipeline_T        *VkPipeline;
typedef struct VkPipelineCache_T   *VkPipelineCache;
typedef struct VkQueryPool_T       *VkQueryPool;
typedef void (*PFN_vkVoidFunction)(void);

#define VK_SUCCESS 0
#define VK_NULL_HANDLE 0
#define VK_TRUE 1u
#define VK_FALSE 0u
#define VK_API_VERSION_1_1 ((1u << 22) | (1u << 12))
#define VK_QUEUE_GRAPHICS_BIT 0x00000001u
#define VK_QUEUE_FAMILY_IGNORED (~0u)
#define VK_SUBPASS_EXTERNAL (~0u)

#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO 2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO 3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO 4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 5
#define VK_STRUCTURE_TYPE_FENCE_CREATE_INFO 8
#define VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO 9
#define VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO 11
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO 12
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO 14
#define VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO 15
#define VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO 16
#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO 18
#define VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO 19
#define VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO 20
#define VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO 22
#define VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO 23
#define VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO 24
#define VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO 26
#define VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO 28
#define VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO 30
#define VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO 37
#define VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO 38
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO 39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO 40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO 42
#define VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO 43
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER 45
#define VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO 1000072001
#define VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR 1000074000
#define VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR 1000074001
#define VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO 1000077000
#define VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR 1000079001
#define VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO 1000127001
#define VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT 1000158004

#define VK_FORMAT_R8G8B8A8_UNORM 37
#define VK_IMAGE_TYPE_2D 1
#define VK_IMAGE_VIEW_TYPE_2D 1
#define VK_IMAGE_TILING_OPTIMAL 0
#define VK_IMAGE_TILING_LINEAR 1
#define VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT 1000158000
#define VK_IMAGE_USAGE_TRANSFER_SRC_BIT 0x01u
#define VK_IMAGE_USAGE_TRANSFER_DST_BIT 0x02u
#define VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT 0x10u
#define VK_BUFFER_USAGE_TRANSFER_SRC_BIT 0x01u
#define VK_SHARING_MODE_EXCLUSIVE 0
#define VK_IMAGE_LAYOUT_UNDEFINED 0
#define VK_IMAGE_LAYOUT_GENERAL 1
#define VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL 2
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL 6
#define VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL 7
#define VK_IMAGE_ASPECT_COLOR_BIT 0x01u
#define VK_SAMPLE_COUNT_1_BIT 1u
#define VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT 0x02u
#define VK_COMMAND_BUFFER_LEVEL_PRIMARY 0
#define VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT 0x01u
#define VK_FENCE_CREATE_SIGNALED_BIT 0x01u
#define VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT 0x00000001u
#define VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT 0x00000400u
#define VK_PIPELINE_STAGE_TRANSFER_BIT 0x00001000u
#define VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT 0x00002000u
#define VK_PIPELINE_STAGE_ALL_COMMANDS_BIT 0x00010000u
#define VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT 0x00000100u
#define VK_ACCESS_TRANSFER_READ_BIT 0x00000800u
#define VK_ACCESS_TRANSFER_WRITE_BIT 0x00001000u
#define VK_ACCESS_MEMORY_READ_BIT 0x00008000u
#define VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT 0x01u
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT 0x02u
#define VK_MEMORY_PROPERTY_HOST_COHERENT_BIT 0x04u
#define VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT 0x00000200u
#define VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT 0x00000010u
#define VK_SHADER_STAGE_VERTEX_BIT 0x00000001u
#define VK_SHADER_STAGE_FRAGMENT_BIT 0x00000010u
#define VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST 3
#define VK_POLYGON_MODE_FILL 0
#define VK_CULL_MODE_NONE 0
#define VK_FRONT_FACE_COUNTER_CLOCKWISE 0
#define VK_COLOR_COMPONENT_RGBA 0x0Fu
#define VK_ATTACHMENT_LOAD_OP_DONT_CARE 2
#define VK_ATTACHMENT_STORE_OP_STORE 0
#define VK_ATTACHMENT_LOAD_OP_CLEAR 1
#define VK_PIPELINE_BIND_POINT_GRAPHICS 0
#define VK_SUBPASS_CONTENTS_INLINE 0
#define VK_QUERY_TYPE_TIMESTAMP 2
#define VK_QUERY_RESULT_64_BIT 0x00000001u
#define VK_QUERY_RESULT_WAIT_BIT 0x00000002u

typedef struct {
    int32_t sType; const void *pNext;
    const char *pApplicationName; uint32_t applicationVersion;
    const char *pEngineName; uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

/* Verified against NDK r29 vulkan_core.h: sizeof=824, limits@296, timestampPeriod@720 */
typedef struct {
    uint32_t apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t _align4[4];
    uint8_t _limits_pre[424];
    float timestampPeriod;
    uint8_t _rest[256];
} VkPhysicalDeviceProperties;

_Static_assert(__builtin_offsetof(VkPhysicalDeviceProperties, timestampPeriod) == 720,
               "timestampPeriod offset must match Vulkan 1.1 ABI (720)");

typedef struct {
    VkFlags queueFlags;
    uint32_t queueCount, timestampValidBits;
    uint32_t minImageTransferGranularity[3];
} VkQueueFamilyProperties;

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueFamilyIndex, queueCount;
    const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct { VkFlags propertyFlags; uint32_t heapIndex; } VkMemoryType;
typedef struct { VkDeviceSize size; VkFlags flags; } VkMemoryHeap;
typedef struct {
    uint32_t memoryTypeCount; VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount; VkMemoryHeap memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;

typedef struct { VkDeviceSize size, alignment; uint32_t memoryTypeBits; } VkMemoryRequirements;

typedef struct {
    int32_t sType; const void *pNext; VkFlags handleTypes;
} VkExternalMemoryImageCreateInfo;

typedef struct {
    VkDeviceSize offset, size, rowPitch, arrayPitch, depthPitch;
} VkSubresourceLayout;

typedef struct {
    int32_t sType; const void *pNext;
    uint64_t drmFormatModifier;
    uint32_t drmFormatModifierPlaneCount;
    const VkSubresourceLayout *pPlaneLayouts;
} VkImageDrmFormatModifierExplicitCreateInfoEXT;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    int32_t imageType, format;
    uint32_t extent[3];
    uint32_t mipLevels, arrayLayers, samples;
    int32_t tiling; VkFlags usage; int32_t sharingMode;
    uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
    int32_t initialLayout;
} VkImageCreateInfo;

typedef struct { uint32_t r, g, b, a; } VkComponentMapping;
typedef struct { VkFlags aspectMask; uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct { VkFlags aspectMask; uint32_t mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkImage image; int32_t viewType; int32_t format;
    VkComponentMapping components;
    VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkDeviceSize size; VkFlags usage; int32_t sharingMode;
    uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkImage image; VkBuffer buffer;
} VkMemoryDedicatedAllocateInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkFlags handleType; int fd;
} VkImportMemoryFdInfoKHR;

typedef struct {
    int32_t sType; void *pNext;
    uint32_t memoryTypeBits;
} VkMemoryFdPropertiesKHR;

typedef struct {
    int32_t sType; const void *pNext;
    VkDeviceSize allocationSize; uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct { int32_t sType; const void *pNext; VkFlags handleTypes; } VkExportSemaphoreCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; } VkSemaphoreCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkSemaphore semaphore; VkFlags handleType; } VkSemaphoreGetFdInfoKHR;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; } VkFenceCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkCommandPool commandPool; int32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; int32_t queryType; uint32_t queryCount; VkFlags pipelineStatistics; } VkQueryPoolCreateInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkFlags srcAccessMask, dstAccessMask;
    int32_t oldLayout, newLayout;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkImage image; VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;

typedef union { float float32[4]; int32_t int32[4]; uint32_t uint32[4]; } VkClearColorValue;
typedef union { VkClearColorValue color; struct { float depth; uint32_t stencil; } depthStencil; } VkClearValue;

typedef struct {
    VkDeviceSize bufferOffset; uint32_t bufferRowLength, bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    int32_t imageOffset[3]; uint32_t imageExtent[3];
} VkBufferImageCopy;

typedef struct {
    VkImageSubresourceLayers srcSubresource;
    int32_t srcOffset[3];
    VkImageSubresourceLayers dstSubresource;
    int32_t dstOffset[3];
    uint32_t extent[3];
} VkImageCopy;

typedef struct {
    int32_t sType; const void *pNext;
    uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores; const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    size_t codeSize; const uint32_t *pCode;
} VkShaderModuleCreateInfo;

typedef struct {
    VkFlags stageFlags; uint32_t offset; uint32_t size;
} VkPushConstantRange;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t setLayoutCount; const void *pSetLayouts;
    uint32_t pushConstantRangeCount; const VkPushConstantRange *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct {
    VkFlags flags; int32_t format; uint32_t samples;
    int32_t loadOp, storeOp, stencilLoadOp, stencilStoreOp;
    int32_t initialLayout, finalLayout;
} VkAttachmentDescription;

typedef struct { uint32_t attachment; int32_t layout; } VkAttachmentReference;

typedef struct {
    VkFlags flags; int32_t pipelineBindPoint;
    uint32_t inputAttachmentCount; const VkAttachmentReference *pInputAttachments;
    uint32_t colorAttachmentCount; const VkAttachmentReference *pColorAttachments;
    const VkAttachmentReference *pResolveAttachments;
    const VkAttachmentReference *pDepthStencilAttachment;
    uint32_t preserveAttachmentCount; const uint32_t *pPreserveAttachments;
} VkSubpassDescription;

typedef struct {
    uint32_t srcSubpass, dstSubpass;
    VkFlags srcStageMask, dstStageMask;
    VkFlags srcAccessMask, dstAccessMask;
    VkFlags dependencyFlags;
} VkSubpassDependency;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t attachmentCount; const VkAttachmentDescription *pAttachments;
    uint32_t subpassCount; const VkSubpassDescription *pSubpasses;
    uint32_t dependencyCount; const VkSubpassDependency *pDependencies;
} VkRenderPassCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkRenderPass renderPass;
    uint32_t attachmentCount; const VkImageView *pAttachments;
    uint32_t width, height, layers;
} VkFramebufferCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkFlags stage; VkShaderModule module; const char *pName;
    const void *pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t vertexBindingDescriptionCount; const void *pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount; const void *pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    int32_t topology; VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;

typedef struct { float x, y, width, height, minDepth, maxDepth; } VkViewport;
typedef struct { int32_t offset[2]; uint32_t extent[2]; } VkRect2D;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t viewportCount; const VkViewport *pViewports;
    uint32_t scissorCount; const VkRect2D *pScissors;
} VkPipelineViewportStateCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkBool32 depthClampEnable, rasterizerDiscardEnable;
    int32_t polygonMode; VkFlags cullMode; int32_t frontFace;
    VkBool32 depthBiasEnable;
    float depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor, lineWidth;
} VkPipelineRasterizationStateCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t rasterizationSamples; VkBool32 sampleShadingEnable;
    float minSampleShading; const uint32_t *pSampleMask;
    VkBool32 alphaToCoverageEnable, alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;

typedef struct {
    VkBool32 blendEnable;
    int32_t srcColorBlendFactor, dstColorBlendFactor, colorBlendOp;
    int32_t srcAlphaBlendFactor, dstAlphaBlendFactor, alphaBlendOp;
    VkFlags colorWriteMask;
} VkPipelineColorBlendAttachmentState;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkBool32 logicOpEnable; int32_t logicOp;
    uint32_t attachmentCount; const VkPipelineColorBlendAttachmentState *pAttachments;
    float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t stageCount; const VkPipelineShaderStageCreateInfo *pStages;
    const VkPipelineVertexInputStateCreateInfo *pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo *pInputAssemblyState;
    const void *pTessellationState;
    const VkPipelineViewportStateCreateInfo *pViewportState;
    const VkPipelineRasterizationStateCreateInfo *pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo *pMultisampleState;
    const void *pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo *pColorBlendState;
    const void *pDynamicState;
    VkPipelineLayout layout;
    VkRenderPass renderPass;
    uint32_t subpass;
    VkPipeline basePipelineHandle;
    int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkRenderPass renderPass; VkFramebuffer framebuffer;
    VkRect2D renderArea;
    uint32_t clearValueCount; const VkClearValue *pClearValues;
} VkRenderPassBeginInfo;

typedef struct {
    float time;
    uint32_t eye;
    uint32_t iterations;
    float gaze_x;
    float gaze_y;
    float trigger;
} synth_push_t;

/* Function pointer types */
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties *);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void *);
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef VkResult (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
typedef void (*PFN_vkDestroyImage)(VkDevice, VkImage, const void *);
typedef VkResult (*PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo *, const void *, VkImageView *);
typedef void (*PFN_vkDestroyImageView)(VkDevice, VkImageView, const void *);
typedef void (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *);
typedef VkResult (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
typedef void (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
typedef VkResult (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
typedef void (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void *);
typedef VkResult (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
typedef VkResult (*PFN_vkGetMemoryFdPropertiesKHR)(VkDevice, VkFlags, int, VkMemoryFdPropertiesKHR *);
typedef VkResult (*PFN_vkCreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo *, const void *, VkSemaphore *);
typedef void (*PFN_vkDestroySemaphore)(VkDevice, VkSemaphore, const void *);
typedef VkResult (*PFN_vkGetSemaphoreFdKHR)(VkDevice, const VkSemaphoreGetFdInfoKHR *, int *);
typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
typedef void (*PFN_vkDestroyFence)(VkDevice, VkFence, const void *);
typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence *);
typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
typedef void (*PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void *);
typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
typedef VkResult (*PFN_vkResetCommandBuffer)(VkCommandBuffer, VkFlags);
typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *);
typedef void (*PFN_vkCmdClearColorImage)(VkCommandBuffer, VkImage, int32_t, const VkClearColorValue *, uint32_t, const VkImageSubresourceRange *);
typedef void (*PFN_vkCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, int32_t, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdCopyImage)(VkCommandBuffer, VkImage, int32_t, VkImage, int32_t, uint32_t, const VkImageCopy *);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkDeviceWaitIdle)(VkDevice);
typedef VkResult (*PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo *, const void *, VkRenderPass *);
typedef VkResult (*PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo *, const void *, VkFramebuffer *);
typedef VkResult (*PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
typedef void (*PFN_vkDestroyShaderModule)(VkDevice, VkShaderModule, const void *);
typedef VkResult (*PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
typedef VkResult (*PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);
typedef void (*PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo *, int32_t);
typedef void (*PFN_vkCmdEndRenderPass)(VkCommandBuffer);
typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, int32_t, VkPipeline);
typedef void (*PFN_vkCmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void *);
typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
typedef VkResult (*PFN_vkCreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const void *, VkQueryPool *);
typedef void (*PFN_vkCmdResetQueryPool)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t);
typedef void (*PFN_vkCmdWriteTimestamp)(VkCommandBuffer, VkFlags, VkQueryPool, uint32_t);
typedef VkResult (*PFN_vkGetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void *, VkDeviceSize, VkFlags);

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

typedef struct guest_vk {
    void *lib;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qf_idx;
    VkCommandPool pool;

    VkImage images[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];
    VkDeviceMemory mems[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];
    VkCommandBuffer cbs[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];
    VkFence fences[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];
    VkSemaphore sems[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];

    /* 64x64 RGBA8 crosshair / reticle marker staging buffer (lightweight mode) */
    VkBuffer reticle_buf;
    VkDeviceMemory reticle_mem;
    uint32_t *reticle_ptr;

    /* Synthetic >= 10 ms FBM graphics pipeline + OPTIMAL offscreen targets + GPU timestamps */
    int synth_ready;
    uint32_t eye_w, eye_h;
    float timestamp_period_ns;
    uint32_t timestamp_valid_bits;
    VkImage off_images[PICO_EYE_COUNT];
    VkDeviceMemory off_mems[PICO_EYE_COUNT];
    VkImageView off_views[PICO_EYE_COUNT];
    VkFramebuffer off_fbs[PICO_EYE_COUNT];
    VkRenderPass render_pass;
    VkPipelineLayout pipe_layout;
    VkPipeline pipeline;
    VkQueryPool query_pool;

    int has_sync_fd;

    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdClearColorImage CmdClearColorImage;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
    PFN_vkCmdCopyImage CmdCopyImage;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkCreateRenderPass CreateRenderPass;
    PFN_vkCreateFramebuffer CreateFramebuffer;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdDraw CmdDraw;
    PFN_vkCreateQueryPool CreateQueryPool;
    PFN_vkCmdResetQueryPool CmdResetQueryPool;
    PFN_vkCmdWriteTimestamp CmdWriteTimestamp;
    PFN_vkGetQueryPoolResults GetQueryPoolResults;
} guest_vk_t;

static int find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                         uint32_t bits, VkFlags req_props, uint32_t *out_idx) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req_props) == req_props) {
            *out_idx = i;
            return 1;
        }
    }
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i) {
        if (bits & (1u << i)) { *out_idx = i; return 1; }
    }
    return 0;
}

static int init_synth_pipeline(guest_vk_t *vk, const VkPhysicalDeviceMemoryProperties *mp,
                               uint32_t w, uint32_t h) {
    vk->eye_w = w;
    vk->eye_h = h;

    /* 1. RenderPass: single RGBA8 color attachment -> COLOR_ATTACHMENT_OPTIMAL */
    VkAttachmentDescription att = {
        0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {
        0, VK_PIPELINE_BIND_POINT_GRAPHICS,
        0, NULL, 1, &color_ref, NULL, NULL, 0, NULL
    };
    VkSubpassDependency dep = {
        VK_SUBPASS_EXTERNAL, 0,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0
    };
    VkRenderPassCreateInfo rpci = {
        VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0,
        1, &att, 1, &subpass, 1, &dep
    };
    if (vk->CreateRenderPass(vk->dev, &rpci, NULL, &vk->render_pass) != VK_SUCCESS) {
        fprintf(stderr, "[hello_xr_guest] vkCreateRenderPass failed\n");
        return 0;
    }

    /* 2. OPTIMAL offscreen color targets + ImageViews + Framebuffers (1 per eye) */
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        VkImageCreateInfo ici = {
            VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0,
            VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
            {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED
        };
        if (vk->CreateImage(vk->dev, &ici, NULL, &vk->off_images[e]) != VK_SUCCESS) return 0;

        VkMemoryRequirements reqs;
        vk->GetImageMemoryRequirements(vk->dev, vk->off_images[e], &reqs);
        uint32_t midx = 0;
        if (!find_mem_type(mp, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &midx)) return 0;

        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, reqs.size, midx};
        if (vk->AllocateMemory(vk->dev, &mai, NULL, &vk->off_mems[e]) != VK_SUCCESS) return 0;
        if (vk->BindImageMemory(vk->dev, vk->off_images[e], vk->off_mems[e], 0) != VK_SUCCESS) return 0;

        VkImageViewCreateInfo ivci = {
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0,
            vk->off_images[e], VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
            {0, 0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}
        };
        if (vk->CreateImageView(vk->dev, &ivci, NULL, &vk->off_views[e]) != VK_SUCCESS) return 0;

        VkFramebufferCreateInfo fbci = {
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0,
            vk->render_pass, 1, &vk->off_views[e], w, h, 1
        };
        if (vk->CreateFramebuffer(vk->dev, &fbci, NULL, &vk->off_fbs[e]) != VK_SUCCESS) return 0;
    }

    /* 3. Shader modules + PipelineLayout + GraphicsPipeline */
    VkShaderModule vert_mod = VK_NULL_HANDLE, frag_mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vci = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
        sizeof(kSynthVertSpv), kSynthVertSpv
    };
    VkShaderModuleCreateInfo fci = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
        sizeof(kSynthFragSpv), kSynthFragSpv
    };
    if (vk->CreateShaderModule(vk->dev, &vci, NULL, &vert_mod) != VK_SUCCESS ||
        vk->CreateShaderModule(vk->dev, &fci, NULL, &frag_mod) != VK_SUCCESS) {
        fprintf(stderr, "[hello_xr_guest] vkCreateShaderModule failed\n");
        return 0;
    }

    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(synth_push_t)};
    VkPipelineLayoutCreateInfo plci = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0,
        0, NULL, 1, &pcr
    };
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &vk->pipe_layout) != VK_SUCCESS) return 0;

    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
         VK_SHADER_STAGE_VERTEX_BIT, vert_mod, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
         VK_SHADER_STAGE_FRAGMENT_BIT, frag_mod, "main", NULL},
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 0, NULL, 0, NULL
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE
    };
    VkViewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {w, h}};
    VkPipelineViewportStateCreateInfo vps = {
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE,
        VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0.0f, 0.0f, 0.0f, 1.0f
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
        VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 1.0f, NULL, VK_FALSE, VK_FALSE
    };
    VkPipelineColorBlendAttachmentState cba = {
        VK_FALSE, 0, 0, 0, 0, 0, 0, VK_COLOR_COMPONENT_RGBA
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, 0, 1, &cba, {0.0f, 0.0f, 0.0f, 0.0f}
    };
    VkGraphicsPipelineCreateInfo gpci = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0,
        2, stages, &vi, &ia, NULL, &vps, &rs, &ms, NULL, &cb, NULL,
        vk->pipe_layout, vk->render_pass, 0, VK_NULL_HANDLE, -1
    };
    VkResult pr = vk->CreateGraphicsPipelines(vk->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &vk->pipeline);
    vk->DestroyShaderModule(vk->dev, vert_mod, NULL);
    vk->DestroyShaderModule(vk->dev, frag_mod, NULL);
    if (pr != VK_SUCCESS) {
        fprintf(stderr, "[hello_xr_guest] vkCreateGraphicsPipelines failed: %d\n", pr);
        return 0;
    }

    /* 4. Timestamp query pool: 4 queries per swapchain slot (start/end per eye) */
    VkQueryPoolCreateInfo qpci = {
        VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
        VK_QUERY_TYPE_TIMESTAMP, PICO_SWAPCHAIN_SLOTS * 4u, 0
    };
    if (vk->CreateQueryPool(vk->dev, &qpci, NULL, &vk->query_pool) != VK_SUCCESS) {
        fprintf(stderr, "[hello_xr_guest] vkCreateQueryPool(TIMESTAMP) failed\n");
        return 0;
    }

    vk->synth_ready = 1;
    fprintf(stderr, "[hello_xr_guest] Synthetic FBM graphics pipeline + VK_QUERY_TYPE_TIMESTAMP READY (%ux%u, tsPeriod=%.3fns, validBits=%u)\n",
            w, h, vk->timestamp_period_ns, vk->timestamp_valid_bits);
    return 1;
}

static int init_guest_vulkan(guest_vk_t *vk, const pico_xr_shm_t *shm,
                             const int dmabuf_fds[PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT],
                             int enable_synth) {
    memset(vk, 0, sizeof(*vk));

    vk->lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!vk->lib) vk->lib = dlopen("libvulkan_freedreno.so", RTLD_NOW | RTLD_LOCAL);
    if (!vk->lib) {
        fprintf(stderr, "[hello_xr_guest] dlopen Vulkan failed: %s\n", dlerror());
        return 0;
    }

    vk->gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->lib, "vkGetInstanceProcAddr");
    if (!vk->gipa) vk->gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->lib, "vk_icdGetInstanceProcAddr");
    if (!vk->gipa) return 0;

    PFN_vkCreateInstance CreateInstance = (PFN_vkCreateInstance)vk->gipa(NULL, "vkCreateInstance");
    if (!CreateInstance) return 0;

    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "hello_xr_guest", 1, "PicoAlyxS4", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 0, NULL};
    if (CreateInstance(&ici, NULL, &vk->inst) != VK_SUCCESS) return 0;

    vk->DestroyInstance = (PFN_vkDestroyInstance)vk->gipa(vk->inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices EnumPhys = (PFN_vkEnumeratePhysicalDevices)vk->gipa(vk->inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties GetProps = (PFN_vkGetPhysicalDeviceProperties)vk->gipa(vk->inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetQFs = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vk->gipa(vk->inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties EnumDevExts = (PFN_vkEnumerateDeviceExtensionProperties)vk->gipa(vk->inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties GetMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)vk->gipa(vk->inst, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkCreateDevice CreateDevice = (PFN_vkCreateDevice)vk->gipa(vk->inst, "vkCreateDevice");
    vk->gdpa = (PFN_vkGetDeviceProcAddr)vk->gipa(vk->inst, "vkGetDeviceProcAddr");

    uint32_t pd_count = 0;
    if (EnumPhys(vk->inst, &pd_count, NULL) != VK_SUCCESS || pd_count == 0) return 0;
    VkPhysicalDevice pds[8];
    if (pd_count > 8) pd_count = 8;
    EnumPhys(vk->inst, &pd_count, pds);
    vk->phys = pds[0];

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    GetProps(vk->phys, &props);
    vk->timestamp_period_ns = (props.timestampPeriod > 0.01f && props.timestampPeriod < 100000.0f)
                                  ? props.timestampPeriod
                                  : 52.083333f;
    fprintf(stderr, "[hello_xr_guest] Guest Vulkan GPU: %s (vendor=0x%x dev=0x%x tsPeriod=%.3fns)\n",
            props.deviceName, props.vendorID, props.deviceID, vk->timestamp_period_ns);

    uint32_t qf_count = 0;
    GetQFs(vk->phys, &qf_count, NULL);
    VkQueueFamilyProperties qfs[16];
    if (qf_count > 16) qf_count = 16;
    GetQFs(vk->phys, &qf_count, qfs);
    vk->qf_idx = 0;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            vk->qf_idx = i;
            vk->timestamp_valid_bits = qfs[i].timestampValidBits;
            break;
        }
    }

    uint32_t ext_count = 0;
    EnumDevExts(vk->phys, NULL, &ext_count, NULL);
    VkExtensionProperties *exts = (VkExtensionProperties *)calloc(ext_count + 1, sizeof(*exts));
    EnumDevExts(vk->phys, NULL, &ext_count, exts);

    const char *want[] = {
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_EXT_image_drm_format_modifier",
        "VK_KHR_external_semaphore_fd",
    };
    const char *enabled[4];
    uint32_t n_enabled = 0;
    int has_dmabuf = 0, has_mod = 0, has_sem_fd = 0;
    for (int w = 0; w < 4; ++w) {
        for (uint32_t i = 0; i < ext_count; ++i) {
            if (strcmp(exts[i].extensionName, want[w]) == 0) {
                enabled[n_enabled++] = want[w];
                if (w == 1) has_dmabuf = 1;
                if (w == 2) has_mod = 1;
                if (w == 3) has_sem_fd = 1;
                break;
            }
        }
    }
    free(exts);
    if (!has_dmabuf) return 0;
    vk->has_sync_fd = has_sem_fd;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, vk->qf_idx, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, n_enabled, enabled, NULL};
    if (CreateDevice(vk->phys, &dci, NULL, &vk->dev) != VK_SUCCESS) return 0;

#define LOAD_DEV(name) vk->name = (PFN_vk##name)vk->gdpa(vk->dev, "vk" #name)
    LOAD_DEV(DestroyDevice); LOAD_DEV(DeviceWaitIdle);
    LOAD_DEV(CreateImage); LOAD_DEV(DestroyImage); LOAD_DEV(CreateImageView);
    LOAD_DEV(GetImageMemoryRequirements);
    LOAD_DEV(AllocateMemory); LOAD_DEV(FreeMemory); LOAD_DEV(BindImageMemory);
    LOAD_DEV(GetMemoryFdPropertiesKHR);
    LOAD_DEV(CreateSemaphore); LOAD_DEV(DestroySemaphore); LOAD_DEV(GetSemaphoreFdKHR);
    LOAD_DEV(CreateFence); LOAD_DEV(DestroyFence); LOAD_DEV(WaitForFences); LOAD_DEV(ResetFences);
    LOAD_DEV(CreateCommandPool); LOAD_DEV(DestroyCommandPool); LOAD_DEV(AllocateCommandBuffers);
    LOAD_DEV(ResetCommandBuffer); LOAD_DEV(BeginCommandBuffer); LOAD_DEV(EndCommandBuffer);
    LOAD_DEV(CmdPipelineBarrier); LOAD_DEV(CmdClearColorImage); LOAD_DEV(CmdCopyBufferToImage);
    LOAD_DEV(CmdCopyImage); LOAD_DEV(QueueSubmit);
    LOAD_DEV(CreateRenderPass); LOAD_DEV(CreateFramebuffer);
    LOAD_DEV(CreateShaderModule); LOAD_DEV(DestroyShaderModule);
    LOAD_DEV(CreatePipelineLayout); LOAD_DEV(CreateGraphicsPipelines);
    LOAD_DEV(CmdBeginRenderPass); LOAD_DEV(CmdEndRenderPass);
    LOAD_DEV(CmdBindPipeline); LOAD_DEV(CmdPushConstants); LOAD_DEV(CmdDraw);
    LOAD_DEV(CreateQueryPool); LOAD_DEV(CmdResetQueryPool);
    LOAD_DEV(CmdWriteTimestamp); LOAD_DEV(GetQueryPoolResults);
#undef LOAD_DEV
    PFN_vkGetDeviceQueue GetDeviceQueue = (PFN_vkGetDeviceQueue)vk->gdpa(vk->dev, "vkGetDeviceQueue");
    PFN_vkCreateBuffer CreateBuffer = (PFN_vkCreateBuffer)vk->gdpa(vk->dev, "vkCreateBuffer");
    PFN_vkGetBufferMemoryRequirements GetBufReqs = (PFN_vkGetBufferMemoryRequirements)vk->gdpa(vk->dev, "vkGetBufferMemoryRequirements");
    PFN_vkBindBufferMemory BindBufMem = (PFN_vkBindBufferMemory)vk->gdpa(vk->dev, "vkBindBufferMemory");
    PFN_vkMapMemory MapMemory = (PFN_vkMapMemory)vk->gdpa(vk->dev, "vkMapMemory");
    GetDeviceQueue(vk->dev, vk->qf_idx, 0, &vk->queue);

    VkPhysicalDeviceMemoryProperties mp;
    GetMemProps(vk->phys, &mp);

    /* Import all 6 AHardwareBuffer DMA-BUF fds */
    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            int fd = dmabuf_fds[s * PICO_EYE_COUNT + e];
            const pico_dmabuf_desc_t *desc = &shm->dmabufs[s][e];

            VkSubresourceLayout plane = {0, desc->allocation_size, desc->row_pitch_bytes, 0, 0};
            VkImageDrmFormatModifierExplicitCreateInfoEXT mod_ci = {
                VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
                NULL, desc->drm_format_modifier, 1, &plane
            };
            VkExternalMemoryImageCreateInfo ext_ci = {
                VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                has_mod ? (const void *)&mod_ci : NULL,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
            };
            VkImageCreateInfo ici_img = {
                VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext_ci, 0,
                VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                {desc->width, desc->height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                has_mod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED
            };
            VkResult r = vk->CreateImage(vk->dev, &ici_img, NULL, &vk->images[s][e]);
            if (r != VK_SUCCESS && has_mod) {
                ext_ci.pNext = NULL;
                ici_img.tiling = VK_IMAGE_TILING_LINEAR;
                r = vk->CreateImage(vk->dev, &ici_img, NULL, &vk->images[s][e]);
            }
            if (r != VK_SUCCESS) return 0;

            VkMemoryRequirements reqs;
            vk->GetImageMemoryRequirements(vk->dev, vk->images[s][e], &reqs);

            uint32_t type_bits = reqs.memoryTypeBits;
            if (vk->GetMemoryFdPropertiesKHR) {
                VkMemoryFdPropertiesKHR fdp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, NULL, 0};
                if (vk->GetMemoryFdPropertiesKHR(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                                 fd, &fdp) == VK_SUCCESS) {
                    type_bits &= fdp.memoryTypeBits;
                }
            }
            uint32_t mem_idx = 0;
            if (!find_mem_type(&mp, type_bits, 0, &mem_idx)) return 0;

            int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
            VkImportMemoryFdInfoKHR imp = {
                VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dup_fd
            };
            VkMemoryDedicatedAllocateInfo ded = {
                VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp,
                vk->images[s][e], VK_NULL_HANDLE
            };
            VkDeviceSize alloc_sz = (desc->allocation_size > reqs.size) ? desc->allocation_size : reqs.size;
            VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded, alloc_sz, mem_idx};
            r = vk->AllocateMemory(vk->dev, &mai, NULL, &vk->mems[s][e]);
            if (r != VK_SUCCESS) { close(dup_fd); return 0; }
            if (vk->BindImageMemory(vk->dev, vk->images[s][e], vk->mems[s][e], 0) != VK_SUCCESS) return 0;
        }
    }

    /* Reticle staging buffer for lightweight mode */
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 64 * 64 * 4,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (CreateBuffer && CreateBuffer(vk->dev, &bci, NULL, &vk->reticle_buf) == VK_SUCCESS) {
        VkMemoryRequirements breq;
        GetBufReqs(vk->dev, vk->reticle_buf, &breq);
        uint32_t bidx = 0;
        if (find_mem_type(&mp, breq.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &bidx)) {
            VkMemoryAllocateInfo bmai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, breq.size, bidx};
            if (vk->AllocateMemory(vk->dev, &bmai, NULL, &vk->reticle_mem) == VK_SUCCESS) {
                BindBufMem(vk->dev, vk->reticle_buf, vk->reticle_mem, 0);
                void *mapped = NULL;
                if (MapMemory(vk->dev, vk->reticle_mem, 0, 64 * 64 * 4, 0, &mapped) == VK_SUCCESS) {
                    vk->reticle_ptr = (uint32_t *)mapped;
                    for (int y = 0; y < 64; ++y) {
                        for (int x = 0; x < 64; ++x) {
                            int dx = x - 32, dy = y - 32;
                            int r2 = dx * dx + dy * dy;
                            int on_ring = (r2 >= 24 * 24 && r2 <= 28 * 28);
                            int on_cross = ((abs(dx) <= 2 && abs(dy) <= 18) || (abs(dy) <= 2 && abs(dx) <= 18));
                            vk->reticle_ptr[y * 64 + x] = (on_ring || on_cross) ? 0xFF00F0FFu : 0xFF102038u;
                        }
                    }
                }
            }
        }
    }

    /* Command pool, command buffers, fences, exportable sync_file semaphores */
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, vk->qf_idx};
    if (vk->CreateCommandPool(vk->dev, &cpci, NULL, &vk->pool) != VK_SUCCESS) return 0;

    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        vk->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT};
    VkCommandBuffer flat_cbs[PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT];
    if (vk->AllocateCommandBuffers(vk->dev, &cbai, flat_cbs) != VK_SUCCESS) return 0;

    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
    VkExportSemaphoreCreateInfo esci = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, NULL,
                                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                 vk->has_sync_fd ? (const void *)&esci : NULL, 0};

    int k = 0;
    for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            vk->cbs[s][e] = flat_cbs[k++];
            vk->CreateFence(vk->dev, &fci, NULL, &vk->fences[s][e]);
            vk->CreateSemaphore(vk->dev, &sci, NULL, &vk->sems[s][e]);
        }
    }

    if (enable_synth) {
        init_synth_pipeline(vk, &mp, shm->eye_width, shm->eye_height);
    }

    fprintf(stderr, "[hello_xr_guest] Turnip Vulkan DMA-BUF import READY (sync_fd=%d synth=%d)\n",
            vk->has_sync_fd, vk->synth_ready);
    return 1;
}

static int render_eye_vk(guest_vk_t *vk, uint32_t slot, int eye,
                         const pico_frame_state_t *fs, uint32_t synth_iters,
                         int *out_sync_fd) {
    *out_sync_fd = -1;
    VkFence fence = vk->fences[slot][eye];
    VkCommandBuffer cb = vk->cbs[slot][eye];
    VkImage img = vk->images[slot][eye];
    VkSemaphore sem = vk->sems[slot][eye];

    vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, UINT64_MAX);
    vk->ResetFences(vk->dev, 1, &fence);
    vk->ResetCommandBuffer(cb, 0);

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vk->BeginCommandBuffer(cb, &bi);

    float phase = (float)(fs->frame_seq % 360) * (3.14159265f / 180.0f);
    float gx = fs->gaze.valid ? fs->gaze.ndc_x[eye] : (0.35f * sinf(phase));
    float gy = fs->gaze.valid ? fs->gaze.ndc_y[eye] : (0.20f * cosf(phase));

    if (vk->synth_ready && synth_iters > 0) {
        uint32_t qbase = slot * 4u + (uint32_t)eye * 2u;
        vk->CmdResetQueryPool(cb, vk->query_pool, qbase, 2);
        vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk->query_pool, qbase + 0);

        VkRenderPassBeginInfo rpbi = {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL,
            vk->render_pass, vk->off_fbs[eye],
            {{0, 0}, {vk->eye_w, vk->eye_h}},
            0, NULL
        };
        vk->CmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->pipeline);
        synth_push_t push = {
            (float)fs->frame_seq * (1.0f / 72.0f),
            (uint32_t)eye,
            synth_iters,
            gx, gy,
            fs->hands[eye].trigger
        };
        vk->CmdPushConstants(cb, vk->pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof(push), &push);
        vk->CmdDraw(cb, 3, 1, 0, 0);
        vk->CmdEndRenderPass(cb);

        /* Copy OPTIMAL rendered image -> linear DMA-BUF shared image */
        VkImageMemoryBarrier pre[2] = {
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
             vk->off_images[eye], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
             0, VK_ACCESS_TRANSFER_WRITE_BIT,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
             img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}}
        };
        vk->CmdPipelineBarrier(cb,
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, 0, NULL, 0, NULL, 2, pre);

        VkImageCopy ic = {
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
            {vk->eye_w, vk->eye_h, 1}
        };
        vk->CmdCopyImage(cb, vk->off_images[eye], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);

        VkImageMemoryBarrier post = {
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}
        };
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, 0, NULL, 0, NULL, 1, &post);
        vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->query_pool, qbase + 1);
    } else {
        /* Lightweight clear + reticle copy mode */
        VkImageMemoryBarrier b = {
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}
        };
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, 0, NULL, 0, NULL, 1, &b);

        float trig = fs->hands[eye].trigger;
        VkClearColorValue cc;
        cc.float32[0] = (eye == 0 ? 0.08f : 0.04f) + 0.15f * trig;
        cc.float32[1] = 0.14f + 0.08f * sinf(phase);
        cc.float32[2] = (eye == 0 ? 0.22f : 0.30f) + 0.08f * cosf(phase);
        cc.float32[3] = 1.0f;
        VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk->CmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);

        if (vk->reticle_buf && fs->eye_width >= 128 && fs->eye_height >= 128) {
            int32_t cx = (int32_t)((gx * 0.5f + 0.5f) * (float)(fs->eye_width - 64));
            int32_t cy = (int32_t)((-gy * 0.5f + 0.5f) * (float)(fs->eye_height - 64));
            if (cx < 0) cx = 0;
            if (cy < 0) cy = 0;
            if ((uint32_t)cx > fs->eye_width - 64) cx = (int32_t)(fs->eye_width - 64);
            if ((uint32_t)cy > fs->eye_height - 64) cy = (int32_t)(fs->eye_height - 64);
            VkBufferImageCopy copy = {
                0, 64, 64, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {cx, cy, 0}, {64, 64, 1}
            };
            vk->CmdCopyBufferToImage(cb, vk->reticle_buf, img,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }

        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, 0, NULL, 0, NULL, 1, &b);
    }

    vk->EndCommandBuffer(cb);

    VkSubmitInfo si = {
        VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL,
        0, NULL, NULL,
        1, &cb,
        vk->has_sync_fd ? 1u : 0u, vk->has_sync_fd ? &sem : NULL
    };
    if (vk->QueueSubmit(vk->queue, 1, &si, fence) != VK_SUCCESS) return 0;

    if (vk->has_sync_fd && vk->GetSemaphoreFdKHR) {
        VkSemaphoreGetFdInfoKHR gfi = {
            VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, NULL,
            sem, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
        };
        int sfd = -1;
        if (vk->GetSemaphoreFdKHR(vk->dev, &gfi, &sfd) == VK_SUCCESS) {
            *out_sync_fd = sfd;
        }
    }
    return 1;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double calc_pct(const double *sorted, size_t n, double p) {
    if (n == 0) return 0.0;
    double idx = p * (double)(n - 1);
    size_t lo = (size_t)idx;
    size_t hi = (lo + 1 < n) ? (lo + 1) : (n - 1);
    double frac = idx - (double)lo;
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

static void write_guest_gpu_metrics(const char *path, double target_ms,
                                    const guest_vk_t *vk, uint32_t iters,
                                    const double *stereo_samples, size_t n_samples,
                                    double sum_stereo, double sum_eye0, double sum_eye1,
                                    uint64_t invalid_cnt) {
    if (!path || !path[0] || n_samples == 0) return;
    double *tmp_arr = (double *)malloc(n_samples * sizeof(double));
    if (!tmp_arr) return;
    memcpy(tmp_arr, stereo_samples, n_samples * sizeof(double));
    qsort(tmp_arr, n_samples, sizeof(double), cmp_double);

    double p50 = calc_pct(tmp_arr, n_samples, 0.50);
    double p95 = calc_pct(tmp_arr, n_samples, 0.95);
    double p99 = calc_pct(tmp_arr, n_samples, 0.99);
    double pmin = tmp_arr[0];
    double pmax = tmp_arr[n_samples - 1];
    double mean = sum_stereo / (double)n_samples;
    free(tmp_arr);

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *f = fopen(tmp_path, "w");
    if (!f) return;
    fprintf(f,
            "{\n"
            "  \"mode\": \"synth_fbm_timestamp\",\n"
            "  \"eye_width\": %u,\n"
            "  \"eye_height\": %u,\n"
            "  \"target_gpu_ms\": %.3f,\n"
            "  \"calibrated_iterations\": %u,\n"
            "  \"timestamp_period_ns\": %.6f,\n"
            "  \"timestamp_valid_bits\": %u,\n"
            "  \"samples_harvested\": %zu,\n"
            "  \"invalid_samples\": %llu,\n"
            "  \"stereo_gpu_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"mean\": %.3f, \"min\": %.3f, \"max\": %.3f},\n"
            "  \"eye0_gpu_ms_mean\": %.3f,\n"
            "  \"eye1_gpu_ms_mean\": %.3f,\n"
            "  \"s4_synth_gpu_ge_10ms\": %s\n"
            "}\n",
            vk->eye_w, vk->eye_h, target_ms, iters,
            vk->timestamp_period_ns, vk->timestamp_valid_bits,
            n_samples, (unsigned long long)invalid_cnt,
            p50, p95, p99, mean, pmin, pmax,
            sum_eye0 / (double)n_samples, sum_eye1 / (double)n_samples,
            (p50 >= 10.0 && n_samples >= 72) ? "true" : "false");
    fclose(f);
    rename(tmp_path, path);
}

int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    const char *sock_path = getenv("PICO_XR_SOCK");
    if (!sock_path || !sock_path[0]) {
        fprintf(stderr, "[hello_xr_guest] PICO_XR_SOCK not set\n");
        return 1;
    }

    double target_gpu_ms = 0.0;
    const char *synth_env = getenv("S4_SYNTH_GPU_MS");
    if (synth_env && synth_env[0]) {
        target_gpu_ms = atof(synth_env);
        if (target_gpu_ms < 0.0) target_gpu_ms = 0.0;
        if (target_gpu_ms > 12.2) target_gpu_ms = 12.2;
    }

    char gpu_metrics_path[512] = "";
    const char *metrics_env = getenv("S4_GUEST_METRICS_JSON");
    if (metrics_env && metrics_env[0]) {
        snprintf(gpu_metrics_path, sizeof(gpu_metrics_path), "%s", metrics_env);
    } else {
        const char *slash = strrchr(sock_path, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - sock_path);
            if (dlen < sizeof(gpu_metrics_path) - 32) {
                memcpy(gpu_metrics_path, sock_path, dlen);
                snprintf(gpu_metrics_path + dlen, sizeof(gpu_metrics_path) - dlen,
                         "/s4_guest_gpu_metrics.json");
            }
        }
    }

    fprintf(stderr, "[hello_xr_guest] Connecting to host IPC %s (S4_SYNTH_GPU_MS=%.2f)\n",
            sock_path, target_gpu_ms);
    int sock_fd = pico_ipc_connect(sock_path, 10000);
    if (sock_fd < 0) {
        fprintf(stderr, "[hello_xr_guest] pico_ipc_connect failed: %d\n", sock_fd);
        return 2;
    }

    /* 1. Receive HELLO + shm fd */
    pico_ipc_ctrl_msg_t msg;
    int rx_fds[16];
    int nfds = 0;
    if (pico_ipc_recv_msg(sock_fd, &msg, rx_fds, 16, &nfds, 0) != 0 ||
        msg.magic != PICO_XR_PROTOCOL_MAGIC || msg.type != PICO_IPC_MSG_HELLO || nfds < 1) {
        fprintf(stderr, "[hello_xr_guest] Bad HELLO handshake\n");
        return 3;
    }
    void *shm_raw = NULL;
    if (pico_shm_map_fd(rx_fds[0], sizeof(pico_xr_shm_t), &shm_raw) != 0) return 4;
    close(rx_fds[0]);
    pico_xr_shm_t *shm = (pico_xr_shm_t *)shm_raw;

    /* 2. Receive 6 AHardwareBuffer DMA-BUF fds */
    int dmabuf_fds[PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT];
    for (int i = 0; i < PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT; ++i) dmabuf_fds[i] = -1;
    if (pico_ipc_recv_msg(sock_fd, &msg, dmabuf_fds, PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT,
                          &nfds, 0) != 0 ||
        msg.type != PICO_IPC_MSG_DMABUF_SLOTS ||
        nfds != PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT) {
        fprintf(stderr, "[hello_xr_guest] Bad DMABUF_SLOTS handshake (nfds=%d)\n", nfds);
        return 5;
    }
    fprintf(stderr, "[hello_xr_guest] Received %d DMA-BUF fds (%ux%u pitch=%u)\n",
            nfds, shm->eye_width, shm->eye_height, shm->dmabufs[0][0].row_pitch_bytes);

    /* 3. Initialize Turnip Vulkan DMA-BUF import + optional synthetic FBM pipeline */
    guest_vk_t vk;
    int vk_ok = init_guest_vulkan(&vk, shm, dmabuf_fds, target_gpu_ms > 0.0);
    void *cpu_maps[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];
    memset(cpu_maps, 0, sizeof(cpu_maps));
    if (!vk_ok) {
        fprintf(stderr, "[hello_xr_guest] WARNING: Falling back to CPU DMA-BUF mmap mode!\n");
        for (int s = 0; s < PICO_SWAPCHAIN_SLOTS; ++s) {
            for (int e = 0; e < PICO_EYE_COUNT; ++e) {
                int fd = dmabuf_fds[s * PICO_EYE_COUNT + e];
                void *p = mmap(NULL, shm->dmabufs[s][e].allocation_size,
                               PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (p != MAP_FAILED) cpu_maps[s][e] = p;
            }
        }
    }

    /* 4. Pre-buffer 2048 audio frames (~42.6 ms = 3 frames @ 72 Hz) BEFORE host AAudio starts -> 0 underruns */
    float audio_buf[1024 * 2];
    memset(audio_buf, 0, sizeof(audio_buf));
    pico_audio_ring_write(&shm->audio, audio_buf, 1024);
    pico_audio_ring_write(&shm->audio, audio_buf, 1024);

    /* 5. Notify host READY */
    pico_ipc_ctrl_msg_t ready;
    memset(&ready, 0, sizeof(ready));
    ready.magic = PICO_XR_PROTOCOL_MAGIC;
    ready.type = PICO_IPC_MSG_GUEST_READY;
    /* Snapshot current host_frame_seq32 BEFORE GUEST_READY so iteration 1 waits cleanly
     * for the next fresh tick instead of grabbing a half-expired mid-frame tick. */
    uint32_t last_seq = pico_atomic_load_u32(&shm->host_frame_seq32);
    ready.param0 = vk_ok ? (vk.synth_ready ? 3u : 1u) : 2u;
    pico_ipc_send_msg(sock_fd, &ready, NULL, 0);
    fprintf(stderr, "[hello_xr_guest] Sent GUEST_READY (mode=%u target_gpu_ms=%.2f start_seq=%u)\n",
            ready.param0, target_gpu_ms, last_seq);

    /* 6. 72 Hz Stereo Frame Loop */
    uint32_t synth_iters = (target_gpu_ms > 0.0) ? 4u : 0u; /* Start low so frame 1 never times out */
    const size_t max_gpu_samples = 30000;
    double *gpu_samples = (double *)malloc(max_gpu_samples * sizeof(double));
    size_t n_gpu_samples = 0;
    double sum_stereo_ms = 0.0, sum_eye0_ms = 0.0, sum_eye1_ms = 0.0;
    uint64_t invalid_ts_cnt = 0;
    uint64_t synth_frame_count = 0;
    double last_gpu_ms = 0.0;

    while (!g_stop) {
        if (pico_atomic_load_u32(&shm->host_flags) & PICO_HOST_SHUTDOWN_REQUESTED) break;
        uint32_t cur_seq = pico_atomic_load_u32(&shm->host_frame_seq32);
        if (cur_seq == last_seq) {
            pico_futex_wait_u32(&shm->host_frame_seq32, last_seq, 50000000LL);
            continue;
        }
        last_seq = cur_seq;

        int64_t t_start = pico_now_ns();
        pico_frame_state_t fs = shm->frame_ring[cur_seq & PICO_RING_MASK];
        uint32_t slot = fs.recommended_slot % PICO_SWAPCHAIN_SLOTS;

        int sync_fds[PICO_EYE_COUNT] = {-1, -1};
        if (vk_ok) {
            render_eye_vk(&vk, slot, 0, &fs, synth_iters, &sync_fds[0]);
            render_eye_vk(&vk, slot, 1, &fs, synth_iters, &sync_fds[1]);

            /* In S4(a) synth_10ms mode, wait for both eye GPU fences so:
             * (1) pose_to_submit reflects real >=10ms GPU render work,
             * (2) VK_QUERY_TYPE_TIMESTAMP harvests immediately on this frame,
             * (3) host_added_latency strictly isolates host submit -> xrEndFrame. */
            if (vk.synth_ready && synth_iters > 0) {
                vk.WaitForFences(vk.dev, 2, vk.fences[slot], VK_TRUE, 20000000ULL);
                uint64_t ts[4] = {0, 0, 0, 0};
                if (vk.GetQueryPoolResults(vk.dev, vk.query_pool, slot * 4u, 4,
                                           sizeof(ts), ts, sizeof(uint64_t),
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
                    uint64_t mask = (vk.timestamp_valid_bits > 0 && vk.timestamp_valid_bits < 64)
                                        ? ((1ULL << vk.timestamp_valid_bits) - 1ULL)
                                        : ~0ULL;
                    uint64_t d0 = (ts[1] - ts[0]) & mask;
                    uint64_t d1 = (ts[3] - ts[2]) & mask;
                    double ms0 = (double)d0 * (double)vk.timestamp_period_ns / 1e6;
                    double ms1 = (double)d1 * (double)vk.timestamp_period_ns / 1e6;
                    double tot = ms0 + ms1;
                    if (tot > 0.01 && tot < 50.0) {
                        last_gpu_ms = tot;
                        synth_frame_count++;
                        /* Closed-loop proportional calibration to lock GPU time in [target, target+0.4] ms */
                        double goal_ms = target_gpu_ms + 0.15;
                        if (tot < target_gpu_ms || tot > target_gpu_ms + 0.55) {
                            double ratio = goal_ms / tot;
                            if (ratio > 2.0) ratio = 2.0;
                            if (ratio < 0.5) ratio = 0.5;
                            double desired = (double)synth_iters * ratio;
                            double delta = (desired - (double)synth_iters) * 0.40;
                            int step = (int)llround(delta);
                            if (step == 0) step = (tot < target_gpu_ms) ? 1 : -1;
                            if (step > 12) step = 12;
                            if (step < -12) step = -12;
                            int next_it = (int)synth_iters + step;
                            if (next_it < 1) next_it = 1;
                            if (next_it > 512) next_it = 512;
                            synth_iters = (uint32_t)next_it;
                        }
                        /* Record steady-state GPU timestamps after 36-frame calibration warmup */
                        if (synth_frame_count > 36 && gpu_samples && n_gpu_samples < max_gpu_samples) {
                            gpu_samples[n_gpu_samples++] = tot;
                            sum_stereo_ms += tot;
                            sum_eye0_ms += ms0;
                            sum_eye1_ms += ms1;
                        }
                    } else {
                        invalid_ts_cnt++;
                    }
                } else {
                    invalid_ts_cnt++;
                }
            }
        } else {
            for (int e = 0; e < PICO_EYE_COUNT; ++e) {
                if (cpu_maps[slot][e]) {
                    uint32_t px = (e == 0) ? 0xFF402814u : 0xFF502010u;
                    uint32_t *row0 = (uint32_t *)cpu_maps[slot][e];
                    for (uint32_t x = 0; x < fs.eye_width; ++x) row0[x] = px;
                }
            }
        }

        /* Keep AAudio consumer ring steadily centered at ~2048 frames (0 underruns, 0 overruns) */
        {
            uint32_t w = pico_atomic_load_u32(&shm->audio.write_frame);
            uint32_t r = pico_atomic_load_u32(&shm->audio.read_frame);
            uint32_t used = w - r;
            const uint32_t target_fill = 2048u;
            if (used < target_fill) {
                uint32_t need = target_fill - used;
                if (need > 1024u) need = 1024u;
                pico_audio_ring_write(&shm->audio, audio_buf, need);
            }
        }

        /* Send sync_file fds via SCM_RIGHTS before waking host */
        int n_sync = 0;
        int tx_fds[2] = {-1, -1};
        if (sync_fds[0] >= 0) tx_fds[n_sync++] = sync_fds[0];
        if (sync_fds[1] >= 0) tx_fds[n_sync++] = sync_fds[1];
        if (n_sync > 0) {
            pico_ipc_ctrl_msg_t sm;
            memset(&sm, 0, sizeof(sm));
            sm.magic = PICO_XR_PROTOCOL_MAGIC;
            sm.type = PICO_IPC_MSG_SUBMIT_SYNC_FD;
            sm.frame_seq = fs.frame_seq;
            sm.slot_idx = slot;
            sm.num_fds = (uint32_t)n_sync;
            pico_ipc_send_msg(sock_fd, &sm, tx_fds, n_sync);
            for (int i = 0; i < n_sync; ++i) close(tx_fds[i]);
        }

        /* Populate submit slot with exact echoed render_views (Submit_TextureWithPose parity) */
        pico_submit_state_t *sub = &shm->submit_ring[cur_seq & PICO_RING_MASK];
        sub->frame_seq = fs.frame_seq;
        sub->predicted_display_time_ns = fs.predicted_display_time_ns;
        sub->guest_render_start_ns = t_start;
        sub->guest_submit_ns = pico_now_ns();
        sub->slot_idx = slot;
        sub->flags = PICO_SUBMIT_VALID | PICO_SUBMIT_POSE_WITH_TEXTURE |
                     (n_sync > 0 ? PICO_SUBMIT_HAS_SYNC_FD : 0u);
        sub->bounds_left[0] = 0.0f; sub->bounds_left[1] = 0.0f;
        sub->bounds_left[2] = 1.0f; sub->bounds_left[3] = 1.0f;
        sub->bounds_right[0] = 0.0f; sub->bounds_right[1] = 0.0f;
        sub->bounds_right[2] = 1.0f; sub->bounds_right[3] = 1.0f;
        sub->render_views[0] = fs.views[0];
        sub->render_views[1] = fs.views[1];

        pico_atomic_store_u64(&shm->guest_submit_seq64, fs.frame_seq);
        pico_atomic_store_u32(&shm->guest_submit_seq32, cur_seq);
        pico_futex_wake_u32(&shm->guest_submit_seq32, 1);

        if ((fs.frame_seq % 72) == 0) {
            fprintf(stderr,
                    "[hello_xr_guest] frame=%llu mode=%u wall=%.2fms gpu_ts=%.2fms iters=%u gaze_valid=%u (%.2f,%.2f)\n",
                    (unsigned long long)fs.frame_seq, ready.param0,
                    (double)(sub->guest_submit_ns - t_start) / 1e6,
                    last_gpu_ms, synth_iters,
                    fs.gaze.valid, fs.gaze.ndc_x[0], fs.gaze.ndc_y[0]);
            fflush(stderr);
            if (vk.synth_ready && n_gpu_samples > 0) {
                write_guest_gpu_metrics(gpu_metrics_path, target_gpu_ms, &vk, synth_iters,
                                        gpu_samples, n_gpu_samples, sum_stereo_ms,
                                        sum_eye0_ms, sum_eye1_ms, invalid_ts_cnt);
            }
        }
    }

    if (vk.synth_ready && n_gpu_samples > 0) {
        write_guest_gpu_metrics(gpu_metrics_path, target_gpu_ms, &vk, synth_iters,
                                gpu_samples, n_gpu_samples, sum_stereo_ms,
                                sum_eye0_ms, sum_eye1_ms, invalid_ts_cnt);
    }
    free(gpu_samples);
    if (vk_ok && vk.DeviceWaitIdle) vk.DeviceWaitIdle(vk.dev);
    for (int i = 0; i < PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT; ++i) {
        if (dmabuf_fds[i] >= 0) close(dmabuf_fds[i]);
    }
    pico_shm_unmap(shm_raw, sizeof(pico_xr_shm_t));
    close(sock_fd);
    return 0;
}
