/* ps5-vk.h - the console has no Vulkan loader. RADV is linked into the title and
 * answers through vk_icdGetInstanceProcAddr (JSRF's nv2a_vk.c and Burnout 3's
 * android_vk.c do the same). ps5-vk.cmake force-includes this into the renderer-vk
 * sources only, so each vkName they call is the pointer ps5vk_Name that ps5-vk.c fills.
 *
 * The list is every vk* entry point renderer-vk/ and integration/cs_vk.c call. A new
 * call stops the compile ("implicit declaration of function 'vkFoo'"): add X(Foo). */
#ifndef CS_PS5_VK_H
#define CS_PS5_VK_H
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES 1
#endif
#include <vulkan/vulkan.h>

#define PS5VK_FNS(X) \
	X(AcquireNextImageKHR) \
	X(AllocateCommandBuffers) \
	X(AllocateDescriptorSets) \
	X(AllocateMemory) \
	X(BeginCommandBuffer) \
	X(BindBufferMemory) \
	X(BindImageMemory) \
	X(CmdBeginQuery) \
	X(CmdBeginRenderPass) \
	X(CmdEndQuery) \
	X(CmdBindDescriptorSets) \
	X(CmdBindPipeline) \
	X(CmdBindVertexBuffers) \
	X(CmdBlitImage) \
	X(CmdClearAttachments) \
	X(CmdClearColorImage) \
	X(CmdCopyBufferToImage) \
	X(CmdCopyImageToBuffer) \
	X(CmdCopyImage) \
	X(DestroyDescriptorPool) \
	X(DestroyDescriptorSetLayout) \
	X(DestroyPipelineLayout) \
	X(DestroySampler) \
	X(DestroyShaderModule) \
	X(GetDeviceProcAddr) \
	X(CmdDispatch) \
	X(CmdDraw) \
	X(CmdEndRenderPass) \
	X(CmdPipelineBarrier) \
	X(CmdPushConstants) \
	X(CmdResetQueryPool) \
	X(CmdSetBlendConstants) \
	X(CmdSetScissor) \
	X(CmdSetStencilCompareMask) \
	X(CmdSetStencilReference) \
	X(CmdSetDepthBias) \
	X(CmdSetStencilWriteMask) \
	X(CmdSetViewport) \
	X(CmdWriteTimestamp) \
	X(CreateBuffer) \
	X(CreateCommandPool) \
	X(CreateComputePipelines) \
	X(CreateDescriptorPool) \
	X(CreateDescriptorSetLayout) \
	X(CreateDevice) \
	X(CreateDisplayPlaneSurfaceKHR) \
	X(CreateFence) \
	X(CreateFramebuffer) \
	X(CreateGraphicsPipelines) \
	X(CreateImage) \
	X(CreateImageView) \
	X(CreateInstance) \
	X(CreatePipelineCache) \
	X(CreatePipelineLayout) \
	X(CreateQueryPool) \
	X(CreateRenderPass) \
	X(CreateSampler) \
	X(CreateSemaphore) \
	X(CreateShaderModule) \
	X(CreateSwapchainKHR) \
	X(DestroyBuffer) \
	X(DestroyCommandPool) \
	X(DestroyDevice) \
	X(DestroyFence) \
	X(DestroyFramebuffer) \
	X(DestroyImage) \
	X(DestroyImageView) \
	X(DestroyInstance) \
	X(DestroyPipeline) \
	X(DestroyRenderPass) \
	X(DestroySemaphore) \
	X(DestroySurfaceKHR) \
	X(DestroySwapchainKHR) \
	X(DeviceWaitIdle) \
	X(EndCommandBuffer) \
	X(EnumerateDeviceExtensionProperties) \
	X(EnumerateInstanceExtensionProperties) \
	X(EnumeratePhysicalDevices) \
	X(FreeCommandBuffers) \
	X(FreeMemory) \
	X(GetBufferMemoryRequirements) \
	X(GetDeviceQueue) \
	X(GetDisplayModePropertiesKHR) \
	X(GetDisplayPlaneSupportedDisplaysKHR) \
	X(GetImageMemoryRequirements) \
	X(GetPhysicalDeviceDisplayPlanePropertiesKHR) \
	X(GetPhysicalDeviceDisplayPropertiesKHR) \
	X(GetPhysicalDeviceFormatProperties) \
	X(GetPhysicalDeviceFeatures) \
	X(GetPhysicalDeviceMemoryProperties) \
	X(GetPhysicalDeviceProperties) \
	X(GetPhysicalDeviceQueueFamilyProperties) \
	X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
	X(GetPhysicalDeviceSurfaceFormatsKHR) \
	X(GetPhysicalDeviceSurfacePresentModesKHR) \
	X(GetPhysicalDeviceSurfaceSupportKHR) \
	X(GetPipelineCacheData) \
	X(GetQueryPoolResults) \
	X(GetSwapchainImagesKHR) \
	X(MapMemory) \
	X(QueuePresentKHR) \
	X(QueueSubmit) \
	X(QueueWaitIdle) \
	X(ResetCommandBuffer) \
	X(ResetDescriptorPool) \
	X(ResetFences) \
	X(UnmapMemory) \
	X(UpdateDescriptorSets) \
	X(WaitForFences)

#define PS5VK_DECL(n) extern PFN_vk##n ps5vk_##n;
PS5VK_FNS(PS5VK_DECL)
#undef PS5VK_DECL

#define vkAcquireNextImageKHR ps5vk_AcquireNextImageKHR
#define vkAllocateCommandBuffers ps5vk_AllocateCommandBuffers
#define vkAllocateDescriptorSets ps5vk_AllocateDescriptorSets
#define vkAllocateMemory ps5vk_AllocateMemory
#define vkBeginCommandBuffer ps5vk_BeginCommandBuffer
#define vkBindBufferMemory ps5vk_BindBufferMemory
#define vkBindImageMemory ps5vk_BindImageMemory
#define vkCmdBeginRenderPass ps5vk_CmdBeginRenderPass
#define vkCmdBindDescriptorSets ps5vk_CmdBindDescriptorSets
#define vkCmdBindPipeline ps5vk_CmdBindPipeline
#define vkCmdBindVertexBuffers ps5vk_CmdBindVertexBuffers
#define vkCmdBlitImage ps5vk_CmdBlitImage
#define vkCmdClearAttachments ps5vk_CmdClearAttachments
#define vkCmdClearColorImage ps5vk_CmdClearColorImage
#define vkCmdCopyBufferToImage ps5vk_CmdCopyBufferToImage
#define vkCmdCopyImageToBuffer ps5vk_CmdCopyImageToBuffer
#define vkCmdCopyImage ps5vk_CmdCopyImage
#define vkDestroyDescriptorPool ps5vk_DestroyDescriptorPool
#define vkDestroyDescriptorSetLayout ps5vk_DestroyDescriptorSetLayout
#define vkDestroyPipelineLayout ps5vk_DestroyPipelineLayout
#define vkDestroySampler ps5vk_DestroySampler
#define vkDestroyShaderModule ps5vk_DestroyShaderModule
#define vkGetDeviceProcAddr ps5vk_GetDeviceProcAddr
#define vkCmdDispatch ps5vk_CmdDispatch
#define vkCmdDraw ps5vk_CmdDraw
#define vkCmdEndRenderPass ps5vk_CmdEndRenderPass
#define vkCmdBeginQuery ps5vk_CmdBeginQuery
#define vkCmdEndQuery ps5vk_CmdEndQuery
#define vkCmdPipelineBarrier ps5vk_CmdPipelineBarrier
#define vkCmdPushConstants ps5vk_CmdPushConstants
#define vkCmdResetQueryPool ps5vk_CmdResetQueryPool
#define vkCmdSetBlendConstants ps5vk_CmdSetBlendConstants
#define vkCmdSetScissor ps5vk_CmdSetScissor
#define vkCmdSetStencilCompareMask ps5vk_CmdSetStencilCompareMask
#define vkCmdSetStencilReference ps5vk_CmdSetStencilReference
#define vkCmdSetDepthBias ps5vk_CmdSetDepthBias
#define vkCmdSetStencilWriteMask ps5vk_CmdSetStencilWriteMask
#define vkCmdSetViewport ps5vk_CmdSetViewport
#define vkCmdWriteTimestamp ps5vk_CmdWriteTimestamp
#define vkCreateBuffer ps5vk_CreateBuffer
#define vkCreateCommandPool ps5vk_CreateCommandPool
#define vkCreateComputePipelines ps5vk_CreateComputePipelines
#define vkCreateDescriptorPool ps5vk_CreateDescriptorPool
#define vkCreateDescriptorSetLayout ps5vk_CreateDescriptorSetLayout
#define vkCreateDevice ps5vk_CreateDevice
#define vkCreateDisplayPlaneSurfaceKHR ps5vk_CreateDisplayPlaneSurfaceKHR
#define vkCreateFence ps5vk_CreateFence
#define vkCreateFramebuffer ps5vk_CreateFramebuffer
#define vkCreateGraphicsPipelines ps5vk_CreateGraphicsPipelines
#define vkCreateImage ps5vk_CreateImage
#define vkCreateImageView ps5vk_CreateImageView
#define vkCreateInstance ps5vk_CreateInstance
#define vkCreatePipelineLayout ps5vk_CreatePipelineLayout
#define vkCreateQueryPool ps5vk_CreateQueryPool
#define vkCreateRenderPass ps5vk_CreateRenderPass
#define vkCreateSampler ps5vk_CreateSampler
#define vkCreateSemaphore ps5vk_CreateSemaphore
#define vkCreateShaderModule ps5vk_CreateShaderModule
#define vkCreateSwapchainKHR ps5vk_CreateSwapchainKHR
#define vkDestroyBuffer ps5vk_DestroyBuffer
#define vkDestroyCommandPool ps5vk_DestroyCommandPool
#define vkDestroyDevice ps5vk_DestroyDevice
#define vkDestroyFence ps5vk_DestroyFence
#define vkDestroyFramebuffer ps5vk_DestroyFramebuffer
#define vkDestroyImage ps5vk_DestroyImage
#define vkDestroyImageView ps5vk_DestroyImageView
#define vkDestroyInstance ps5vk_DestroyInstance
#define vkDestroyPipeline ps5vk_DestroyPipeline
#define vkDestroyRenderPass ps5vk_DestroyRenderPass
#define vkDestroySemaphore ps5vk_DestroySemaphore
#define vkDestroySurfaceKHR ps5vk_DestroySurfaceKHR
#define vkDestroySwapchainKHR ps5vk_DestroySwapchainKHR
#define vkDeviceWaitIdle ps5vk_DeviceWaitIdle
#define vkEndCommandBuffer ps5vk_EndCommandBuffer
#define vkEnumerateDeviceExtensionProperties ps5vk_EnumerateDeviceExtensionProperties
#define vkEnumerateInstanceExtensionProperties ps5vk_EnumerateInstanceExtensionProperties
#define vkEnumeratePhysicalDevices ps5vk_EnumeratePhysicalDevices
#define vkFreeCommandBuffers ps5vk_FreeCommandBuffers
#define vkFreeMemory ps5vk_FreeMemory
#define vkGetBufferMemoryRequirements ps5vk_GetBufferMemoryRequirements
#define vkGetDeviceQueue ps5vk_GetDeviceQueue
#define vkGetDisplayModePropertiesKHR ps5vk_GetDisplayModePropertiesKHR
#define vkGetDisplayPlaneSupportedDisplaysKHR ps5vk_GetDisplayPlaneSupportedDisplaysKHR
#define vkGetImageMemoryRequirements ps5vk_GetImageMemoryRequirements
#define vkGetPhysicalDeviceDisplayPlanePropertiesKHR ps5vk_GetPhysicalDeviceDisplayPlanePropertiesKHR
#define vkGetPhysicalDeviceDisplayPropertiesKHR ps5vk_GetPhysicalDeviceDisplayPropertiesKHR
#define vkGetPhysicalDeviceFormatProperties ps5vk_GetPhysicalDeviceFormatProperties
#define vkGetPhysicalDeviceFeatures ps5vk_GetPhysicalDeviceFeatures
#define vkGetPhysicalDeviceMemoryProperties ps5vk_GetPhysicalDeviceMemoryProperties
#define vkGetPhysicalDeviceProperties ps5vk_GetPhysicalDeviceProperties
#define vkGetPhysicalDeviceQueueFamilyProperties ps5vk_GetPhysicalDeviceQueueFamilyProperties
#define vkGetPhysicalDeviceSurfaceCapabilitiesKHR ps5vk_GetPhysicalDeviceSurfaceCapabilitiesKHR
#define vkGetPhysicalDeviceSurfaceFormatsKHR ps5vk_GetPhysicalDeviceSurfaceFormatsKHR
#define vkGetPhysicalDeviceSurfacePresentModesKHR ps5vk_GetPhysicalDeviceSurfacePresentModesKHR
#define vkGetPhysicalDeviceSurfaceSupportKHR ps5vk_GetPhysicalDeviceSurfaceSupportKHR
#define vkGetQueryPoolResults ps5vk_GetQueryPoolResults
#define vkCreatePipelineCache ps5vk_CreatePipelineCache
#define vkGetPipelineCacheData ps5vk_GetPipelineCacheData
#define vkGetSwapchainImagesKHR ps5vk_GetSwapchainImagesKHR
#define vkMapMemory ps5vk_MapMemory
#define vkQueuePresentKHR ps5vk_QueuePresentKHR
#define vkQueueSubmit ps5vk_QueueSubmit
#define vkQueueWaitIdle ps5vk_QueueWaitIdle
#define vkResetCommandBuffer ps5vk_ResetCommandBuffer
#define vkResetDescriptorPool ps5vk_ResetDescriptorPool
#define vkResetFences ps5vk_ResetFences
#define vkUnmapMemory ps5vk_UnmapMemory
#define vkUpdateDescriptorSets ps5vk_UpdateDescriptorSets
#define vkWaitForFences ps5vk_WaitForFences

#endif /* CS_PS5_VK_H */
