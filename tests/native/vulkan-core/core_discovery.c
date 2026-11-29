// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Public Vulkan loader, dispatch pointers, headless queue operation, and WSI contract.
#include <android/native_window.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_android.h>

static int checks;

#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        fprintf(stderr, "Vulkan core check failed at line %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

static int fill_buffer(VkDevice device, uint32_t queue_family,
                       const VkPhysicalDeviceMemoryProperties* memory_props,
                       PFN_vkGetDeviceProcAddr device_proc) {
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, queue_family, 0, &queue);
    CHECK(queue != VK_NULL_HANDLE);
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 256,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    CHECK(vkCreateBuffer(device, &bi, NULL, &buffer) == VK_SUCCESS);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    uint32_t mem = 0;
    const VkMemoryPropertyFlags flags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    while (mem < memory_props->memoryTypeCount &&
           (!(req.memoryTypeBits & (1u << mem)) ||
            (memory_props->memoryTypes[mem].propertyFlags & flags) != flags)) {
        ++mem;
    }
    if (mem == memory_props->memoryTypeCount) {
        vkDestroyBuffer(device, buffer, NULL);
        puts("Vulkan queue check unavailable: buffer has no host-visible coherent memory type");
        return 0;
    }
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = mem,
    };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    CHECK(vkAllocateMemory(device, &ai, NULL, &memory) == VK_SUCCESS);
    CHECK(vkBindBufferMemory(device, buffer, memory, 0) == VK_SUCCESS);
    VkCommandPoolCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = queue_family,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    CHECK(vkCreateCommandPool(device, &pi, NULL, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    CHECK(vkAllocateCommandBuffers(device, &ci, &cmd) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin) == VK_SUCCESS);
    const uint32_t pattern = 0x47736872;
    PFN_vkCmdFillBuffer cmd_fill = (PFN_vkCmdFillBuffer)device_proc(device, "vkCmdFillBuffer");
    CHECK(cmd_fill != NULL);
    cmd_fill(cmd, buffer, 0, 256, pattern);
    VkMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &barrier, 0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS);
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    CHECK(vkCreateFence(device, &fi, NULL, &fence) == VK_SUCCESS);
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)device_proc(device, "vkQueueSubmit");
    CHECK(queue_submit != NULL);
    CHECK(queue_submit(queue, 1, &submit, fence) == VK_SUCCESS);
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(5000000000)) == VK_SUCCESS);
    void* map = NULL;
    CHECK(vkMapMemory(device, memory, 0, 256, 0, &map) == VK_SUCCESS);
    CHECK(map != NULL);
    for (unsigned i = 0; i < 64; ++i) {
        CHECK(((const uint32_t*)map)[i] == pattern);
    }
    vkUnmapMemory(device, memory);
    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    puts("Vulkan queue wrote exact pattern to mapped buffer");
    return 0;
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int test_wsi(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                    uint32_t queue_family, PFN_vkGetInstanceProcAddr instance_proc,
                    PFN_vkGetDeviceProcAddr device_proc, int has_wsi, ANativeWindow* window) {
    if (!has_wsi) {
        puts("Vulkan WSI unavailable: surface/swapchain extensions not present");
        return 0;
    }
    if (window == NULL) {
        puts("Vulkan WSI unavailable: no ANativeWindow provided");
        return 0;
    }

    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)instance_proc(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkDestroySurfaceKHR destroy_surface =
        (PFN_vkDestroySurfaceKHR)instance_proc(instance, "vkDestroySurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)instance_proc(
            instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_caps =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)instance_proc(
            instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)instance_proc(
            instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)instance_proc(
            instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");

    CHECK(create_android_surface != NULL);
    CHECK(destroy_surface != NULL);
    CHECK(get_surface_support != NULL);
    CHECK(get_surface_caps != NULL);
    CHECK(get_surface_formats != NULL);
    CHECK(get_present_modes != NULL);

    PFN_vkCreateSwapchainKHR create_swapchain =
        (PFN_vkCreateSwapchainKHR)device_proc(device, "vkCreateSwapchainKHR");
    PFN_vkDestroySwapchainKHR destroy_swapchain =
        (PFN_vkDestroySwapchainKHR)device_proc(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images =
        (PFN_vkGetSwapchainImagesKHR)device_proc(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image =
        (PFN_vkAcquireNextImageKHR)device_proc(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present =
        (PFN_vkQueuePresentKHR)device_proc(device, "vkQueuePresentKHR");

    CHECK(create_swapchain != NULL);
    CHECK(destroy_swapchain != NULL);
    CHECK(get_swapchain_images != NULL);
    CHECK(acquire_next_image != NULL);
    CHECK(queue_present != NULL);

    // Error handling: invalid sType and NULL window.
    VkSurfaceKHR bad_surface = VK_NULL_HANDLE;
    VkAndroidSurfaceCreateInfoKHR bad_stype = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .window = window,
    };
    CHECK(create_android_surface(instance, &bad_stype, NULL, &bad_surface) != VK_SUCCESS);
    CHECK(bad_surface == VK_NULL_HANDLE);

    VkAndroidSurfaceCreateInfoKHR null_window = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
        .window = NULL,
    };
    CHECK(create_android_surface(instance, &null_window, NULL, &bad_surface) != VK_SUCCESS);
    CHECK(bad_surface == VK_NULL_HANDLE);

    VkAndroidSurfaceCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
        .window = window,
    };
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    CHECK(create_android_surface(instance, &sci, NULL, &surface) == VK_SUCCESS);
    CHECK(surface != VK_NULL_HANDLE);

    VkBool32 supported = VK_FALSE;
    CHECK(get_surface_support(physical, queue_family, surface, &supported) == VK_SUCCESS);
    CHECK(supported == VK_TRUE);

    VkSurfaceCapabilitiesKHR caps;
    CHECK(get_surface_caps(physical, surface, &caps) == VK_SUCCESS);
    CHECK(caps.minImageCount >= 1);
    CHECK(caps.maxImageCount == 0 || caps.maxImageCount >= caps.minImageCount);

    uint32_t format_count = 0;
    CHECK(get_surface_formats(physical, surface, &format_count, NULL) == VK_SUCCESS);
    CHECK(format_count > 0);
    VkSurfaceFormatKHR* formats = calloc(format_count, sizeof(*formats));
    CHECK(formats != NULL);
    CHECK(get_surface_formats(physical, surface, &format_count, formats) == VK_SUCCESS);
    VkSurfaceFormatKHR chosen_format = formats[0];
    for (uint32_t i = 0; i < format_count; ++i) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM ||
            formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) {
            chosen_format = formats[i];
            break;
        }
    }
    free(formats);

    uint32_t mode_count = 0;
    CHECK(get_present_modes(physical, surface, &mode_count, NULL) == VK_SUCCESS);
    CHECK(mode_count > 0);
    VkPresentModeKHR* modes = calloc(mode_count, sizeof(*modes));
    CHECK(modes != NULL);
    CHECK(get_present_modes(physical, surface, &mode_count, modes) == VK_SUCCESS);
    VkPresentModeKHR present_mode = modes[0];
    for (uint32_t i = 0; i < mode_count; ++i) {
        if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) {
            present_mode = VK_PRESENT_MODE_FIFO_KHR;
            break;
        }
    }
    free(modes);

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        extent.width = clamp_u32(64, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = clamp_u32(64, caps.minImageExtent.height, caps.maxImageExtent.height);
    }

    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
        image_count = caps.maxImageCount;
    }

    VkSurfaceTransformFlagBitsKHR pre_transform =
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : caps.currentTransform;

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    for (size_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); ++i) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            break;
        }
    }

    const int can_transfer_dst =
        (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (can_transfer_dst) {
        usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    } else if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        usage = caps.supportedUsageFlags;
    }

    VkSwapchainCreateInfoKHR sw_ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = chosen_format.format,
        .imageColorSpace = chosen_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = usage,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = pre_transform,
        .compositeAlpha = composite_alpha,
        .presentMode = present_mode,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE,
    };
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    CHECK(create_swapchain(device, &sw_ci, NULL, &swapchain) == VK_SUCCESS);
    CHECK(swapchain != VK_NULL_HANDLE);

    uint32_t sw_image_count = 0;
    CHECK(get_swapchain_images(device, swapchain, &sw_image_count, NULL) == VK_SUCCESS);
    CHECK(sw_image_count >= image_count);
    VkImage* sw_images = calloc(sw_image_count, sizeof(*sw_images));
    CHECK(sw_images != NULL);
    CHECK(get_swapchain_images(device, swapchain, &sw_image_count, sw_images) == VK_SUCCESS);
    for (uint32_t i = 0; i < sw_image_count; ++i) {
        CHECK(sw_images[i] != VK_NULL_HANDLE);
    }

    VkSemaphoreCreateInfo sem_ci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore acquire_sem = VK_NULL_HANDLE;
    VkSemaphore render_sem = VK_NULL_HANDLE;
    CHECK(vkCreateSemaphore(device, &sem_ci, NULL, &acquire_sem) == VK_SUCCESS);
    CHECK(vkCreateSemaphore(device, &sem_ci, NULL, &render_sem) == VK_SUCCESS);

    uint32_t image_index = UINT32_MAX;
    VkResult acq = acquire_next_image(device, swapchain, UINT64_C(5000000000),
                                      acquire_sem, VK_NULL_HANDLE, &image_index);
    CHECK(acq == VK_SUCCESS || acq == VK_SUBOPTIMAL_KHR);
    CHECK(image_index < sw_image_count);

    VkCommandPoolCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = queue_family,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    CHECK(vkCreateCommandPool(device, &pi, NULL, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    CHECK(vkAllocateCommandBuffers(device, &cbi, &cmd) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin) == VK_SUCCESS);

    VkImageSubresourceRange range = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    if (can_transfer_dst) {
        VkImageMemoryBarrier to_clear = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sw_images[image_index],
            .subresourceRange = range,
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, NULL, 0, NULL, 1, &to_clear);
        VkClearColorValue clear_color = {.float32 = {0.1f, 0.4f, 0.8f, 1.0f}};
        vkCmdClearColorImage(cmd, sw_images[image_index],
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_color, 1, &range);
        VkImageMemoryBarrier to_present = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sw_images[image_index],
            .subresourceRange = range,
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                             0, NULL, 0, NULL, 1, &to_present);
    } else {
        VkImageMemoryBarrier to_present = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sw_images[image_index],
            .subresourceRange = range,
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                             0, NULL, 0, NULL, 1, &to_present);
    }
    CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, queue_family, 0, &queue);
    CHECK(queue != VK_NULL_HANDLE);

    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    CHECK(vkCreateFence(device, &fi, NULL, &fence) == VK_SUCCESS);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &acquire_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &render_sem,
    };
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)device_proc(device, "vkQueueSubmit");
    CHECK(queue_submit != NULL);
    CHECK(queue_submit(queue, 1, &submit, fence) == VK_SUCCESS);
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(5000000000)) == VK_SUCCESS);

    VkPresentInfoKHR present_info = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &render_sem,
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };
    VkResult pres = queue_present(queue, &present_info);
    CHECK(pres == VK_SUCCESS || pres == VK_SUBOPTIMAL_KHR);
    CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroySemaphore(device, render_sem, NULL);
    vkDestroySemaphore(device, acquire_sem, NULL);
    free(sw_images);
    destroy_swapchain(device, swapchain, NULL);
    destroy_surface(instance, surface, NULL);
    puts("Vulkan WSI presented swapchain image");
    return 0;
}

static int run_vulkan_core(int limited, ANativeWindow* window) {
    void* vulkan = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    CHECK(vulkan != NULL);
    PFN_vkGetInstanceProcAddr get_instance_proc =
        (PFN_vkGetInstanceProcAddr)dlsym(vulkan, "vkGetInstanceProcAddr");
    CHECK(get_instance_proc != NULL);
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)get_instance_proc(NULL, "vkCreateInstance");
    CHECK(create != NULL && dlsym(vulkan, "vkCreateInstance") != NULL);
    CHECK(dlsym(vulkan, "vkCreateAndroidSurfaceKHR") != NULL);
    CHECK(get_instance_proc(NULL, "vkQueueSubmit") == NULL);
    CHECK(get_instance_proc(NULL, "vkDefinitelyNotAnApi") == NULL);
    uint32_t layer_count = UINT32_MAX;
    uint32_t extension_count = UINT32_MAX;
    CHECK(vkEnumerateInstanceLayerProperties(&layer_count, NULL) == VK_SUCCESS);
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &extension_count, NULL) == VK_SUCCESS);
    if (limited) {
        CHECK(layer_count == 0);
    }

    int has_surface = 0;
    int has_android_surface = 0;
    if (extension_count > 0) {
        VkExtensionProperties* exts = calloc(extension_count, sizeof(*exts));
        CHECK(exts != NULL);
        CHECK(vkEnumerateInstanceExtensionProperties(NULL, &extension_count, exts) == VK_SUCCESS);
        for (uint32_t i = 0; i < extension_count; ++i) {
            if (strcmp(exts[i].extensionName, VK_KHR_SURFACE_EXTENSION_NAME) == 0) {
                has_surface = 1;
            } else if (strcmp(exts[i].extensionName, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME) == 0) {
                has_android_surface = 1;
            } else if (limited) {
                fprintf(stderr, "Unexpected instance extension in limited mode: %s\n",
                        exts[i].extensionName);
                free(exts);
                return 1;
            }
        }
        free(exts);
        if (limited) {
            CHECK(extension_count == 2 && has_surface && has_android_surface);
        }
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Gesher Vulkan core contract",
        .apiVersion = VK_API_VERSION_1_0,
    };
    const char* instance_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
    };
    VkInstanceCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance = VK_NULL_HANDLE;
    if (limited) {
        const char* missing = "VK_GESHER_unavailable_contract_fixture";
        ii.enabledExtensionCount = 1;
        ii.ppEnabledExtensionNames = &missing;
        CHECK(create(&ii, NULL, &instance) == VK_ERROR_EXTENSION_NOT_PRESENT);
        ii.enabledExtensionCount = 0;
        ii.ppEnabledExtensionNames = NULL;
        app.apiVersion = VK_API_VERSION_1_1;
        CHECK(create(&ii, NULL, &instance) == VK_ERROR_INCOMPATIBLE_DRIVER);
        app.apiVersion = VK_API_VERSION_1_0;
    }
    if (has_surface && has_android_surface) {
        ii.enabledExtensionCount = 2;
        ii.ppEnabledExtensionNames = instance_exts;
    }
    VkResult result = create(&ii, NULL, &instance);
    if (result == VK_ERROR_INCOMPATIBLE_DRIVER || result == VK_ERROR_INITIALIZATION_FAILED) {
        CHECK(instance == VK_NULL_HANDLE);
        CHECK(dlclose(vulkan) == 0);
        printf("Vulkan core unavailable (vkCreateInstance=%d): %d checks passed\n", result, checks);
        return 0;
    }
    CHECK(result == VK_SUCCESS && instance != VK_NULL_HANDLE);
    if (has_android_surface) {
        CHECK(get_instance_proc(instance, "vkCreateAndroidSurfaceKHR") != NULL);
    }

    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)get_instance_proc(instance, "vkEnumeratePhysicalDevices");
    CHECK(enumerate != NULL);
    uint32_t physical_count = 0;
    result = enumerate(instance, &physical_count, NULL);
    // Some loaders fail enumeration when no ICD can supply a device.
    CHECK(result == VK_SUCCESS || result == VK_ERROR_INITIALIZATION_FAILED);
    if (result == VK_ERROR_INITIALIZATION_FAILED || physical_count == 0) {
        vkDestroyInstance(instance, NULL);
        CHECK(dlclose(vulkan) == 0);
        printf("Vulkan core no physical device (enumeration=%d): %d checks passed\n", result, checks);
        return 0;
    }
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    uint32_t capacity = 1;
    result = enumerate(instance, &capacity, &physical);
    CHECK((result == VK_SUCCESS || result == VK_INCOMPLETE)
          && capacity == 1 && physical != VK_NULL_HANDLE);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    CHECK(props.deviceName[0] != '\0');
    CHECK(props.limits.maxMemoryAllocationCount != 0);
    if (limited) CHECK(props.apiVersion == VK_API_VERSION_1_0);
    printf("Vulkan physical device: %s vendor=%x driver=%x api=%x\n",
           props.deviceName, props.vendorID, props.driverVersion, props.apiVersion);

    uint32_t dev_ext_count = 0;
    CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &dev_ext_count, NULL) == VK_SUCCESS);
    int has_swapchain = 0;
    if (dev_ext_count > 0) {
        VkExtensionProperties* dev_exts = calloc(dev_ext_count, sizeof(*dev_exts));
        CHECK(dev_exts != NULL);
        CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &dev_ext_count, dev_exts) == VK_SUCCESS);
        for (uint32_t i = 0; i < dev_ext_count; ++i) {
            if (strcmp(dev_exts[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
                has_swapchain = 1;
            } else if (limited) {
                fprintf(stderr, "Unexpected device extension in limited mode: %s\n",
                        dev_exts[i].extensionName);
                free(dev_exts);
                return 1;
            }
        }
        free(dev_exts);
        if (limited) {
            CHECK(dev_ext_count == 1 && has_swapchain);
        }
    }

    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    CHECK(memory.memoryTypeCount > 0 && memory.memoryTypeCount <= VK_MAX_MEMORY_TYPES);
    uint32_t queue_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, NULL);
    CHECK(queue_count > 0);
    VkQueueFamilyProperties* queues = calloc(queue_count, sizeof(*queues));
    CHECK(queues != NULL);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, queues);
    uint32_t family = 0;
    const VkQueueFlags supported = VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    while (family < queue_count &&
           (!(queues[family].queueFlags & supported) || queues[family].queueCount == 0)) ++family;
    free(queues);
    CHECK(family < queue_count);
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qi,
    };
    if (has_swapchain) {
        di.enabledExtensionCount = 1;
        di.ppEnabledExtensionNames = dev_exts;
    }
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)get_instance_proc(instance, "vkCreateDevice");
    CHECK(create_device != NULL);
    VkDevice device = VK_NULL_HANDLE;
    CHECK(create_device(physical, &di, NULL, &device) == VK_SUCCESS);
    PFN_vkGetDeviceProcAddr get_device_proc =
        (PFN_vkGetDeviceProcAddr)get_instance_proc(instance, "vkGetDeviceProcAddr");
    CHECK(get_device_proc != NULL);
    CHECK(get_device_proc(device, "vkEnumeratePhysicalDevices") == NULL);
    CHECK(fill_buffer(device, family, &memory, get_device_proc) == 0);
    CHECK(test_wsi(instance, physical, device, family, get_instance_proc, get_device_proc,
                   has_surface && has_android_surface && has_swapchain, window) == 0);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    CHECK(dlclose(vulkan) == 0);
    printf("Vulkan core: %d checks passed\n", checks);
    return 0;
}

#ifdef GESHER_VULKAN_JNI
#include <jni.h>
#include <android/native_window_jni.h>
JNIEXPORT jint JNICALL Java_gesher_VulkanCoreTest_run(JNIEnv* env, jclass cls, jboolean limited) {
    (void)env;
    (void)cls;
    return run_vulkan_core(limited, NULL);
}

JNIEXPORT jint JNICALL Java_gesher_VulkanCoreTest_runWithSurface(
    JNIEnv* env, jclass cls, jboolean limited, jobject surface) {
    (void)cls;
    ANativeWindow* window = surface != NULL ? ANativeWindow_fromSurface(env, surface) : NULL;
    int rc = run_vulkan_core(limited, window);
    if (window != NULL) ANativeWindow_release(window);
    return rc;
}
#else
int main(int argc, char** argv) {
    return run_vulkan_core(argc == 2 && strcmp(argv[1], "core-only") == 0, NULL);
}
#endif
