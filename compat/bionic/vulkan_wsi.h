// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Vulkan WSI (VK_KHR_surface, VK_KHR_android_surface, VK_KHR_swapchain)
// bridge from Android ANativeWindow to Windows Win32 surfaces.
#pragma once

#include "abi_types.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>

#include <android/native_window.h>

#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_android.h>
#include <vulkan/vulkan_win32.h>

#include <cstdint>
#include <vector>

namespace gesher::bionic {

// Returns the system vulkan-1.dll handle, or nullptr if unavailable.
HMODULE VulkanHostLoader();

// Returns true if the host Vulkan loader supports both VK_KHR_surface and
// VK_KHR_win32_surface.
bool WsiHostSupportsWin32Surface();

// Returns true if the host physical device supports VK_KHR_swapchain.
bool WsiHostSupportsSwapchain(VkPhysicalDevice physical);

// Validates and translates guest instance extensions (VK_KHR_surface,
// VK_KHR_android_surface -> VK_KHR_win32_surface). Returns VK_SUCCESS on
// success or VK_ERROR_EXTENSION_NOT_PRESENT / VK_ERROR_INITIALIZATION_FAILED.
VkResult WsiTranslateInstanceExtensions(uint32_t count, const char* const* names,
                                        std::vector<const char*>* out_host_names);

// Validates guest device extensions (only VK_KHR_swapchain when supported by
// `physical`).
VkResult WsiValidateDeviceExtensions(VkPhysicalDevice physical, uint32_t count,
                                     const char* const* names);

// Records/removes the VkDevice -> VkPhysicalDevice and queue family mappings
// for child ANativeWindow swapchain readback.
void WsiRegisterDevice(VkDevice device, VkPhysicalDevice physical, uint32_t queue_family_index);
void WsiUnregisterDevice(VkDevice device);
void WsiRegisterQueue(VkDevice device, VkQueue queue, uint32_t queue_family_index);

// Extension enumeration entry points.
VkResult BIONIC_SYSV WsiEnumerateInstanceExtensionProperties(const char* layer, uint32_t* count,
                                                             VkExtensionProperties* props);
VkResult BIONIC_SYSV WsiEnumerateDeviceExtensionProperties(VkPhysicalDevice physical,
                                                           const char* layer, uint32_t* count,
                                                           VkExtensionProperties* props);

// VK_KHR_android_surface
VkResult BIONIC_SYSV WsiCreateAndroidSurfaceKHR(VkInstance instance,
                                                const VkAndroidSurfaceCreateInfoKHR* create_info,
                                                const VkAllocationCallbacks* allocator,
                                                VkSurfaceKHR* surface);

// VK_KHR_surface
void BIONIC_SYSV WsiDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                      const VkAllocationCallbacks* allocator);
VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physical_device,
                                                           uint32_t queue_family_index,
                                                           VkSurfaceKHR surface,
                                                           VkBool32* supported);
VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physical_device, VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR* surface_capabilities);
VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical_device,
                                                           VkSurfaceKHR surface,
                                                           uint32_t* surface_format_count,
                                                           VkSurfaceFormatKHR* surface_formats);
VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice physical_device, VkSurfaceKHR surface, uint32_t* present_mode_count,
    VkPresentModeKHR* present_modes);

// VK_KHR_swapchain
VkResult BIONIC_SYSV WsiCreateSwapchainKHR(VkDevice device,
                                           const VkSwapchainCreateInfoKHR* create_info,
                                           const VkAllocationCallbacks* allocator,
                                           VkSwapchainKHR* swapchain);
void BIONIC_SYSV WsiDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                        const VkAllocationCallbacks* allocator);
VkResult BIONIC_SYSV WsiGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
                                              uint32_t* swapchain_image_count,
                                              VkImage* swapchain_images);
VkResult BIONIC_SYSV WsiAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                            uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                            uint32_t* image_index);
VkResult BIONIC_SYSV WsiQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* present_info);

}  // namespace gesher::bionic
