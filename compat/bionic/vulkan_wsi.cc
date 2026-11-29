// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Vulkan WSI (VK_KHR_surface, VK_KHR_android_surface, VK_KHR_swapchain)
// bridge from Android ANativeWindow to Windows Win32 surfaces.

#include "vulkan_wsi.h"

#include "gesher_native_window.h"
#include "window_surface_helper.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace gesher::bionic {

HMODULE VulkanHostLoader() {
  // Windows manages the process-architecture loader. Do not search the app's
  // directories or the current directory for a Windows DLL.
  static const HMODULE module = []() -> HMODULE {
    wchar_t path[MAX_PATH];
    constexpr wchar_t suffix[] = L"\\vulkan-1.dll";
    constexpr size_t suffix_length = sizeof(suffix) / sizeof(suffix[0]);
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (length == 0 || length > MAX_PATH - suffix_length) return nullptr;
    std::copy_n(suffix, suffix_length, path + length);
    return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  }();
  return module;
}

namespace {

template <typename Function>
Function Host(const char* name) {
  if (HMODULE module = VulkanHostLoader()) {
    return reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name)));
  }
  return nullptr;
}

template <typename Function>
Function HostInstance(VkInstance instance, const char* name) {
  static const auto get_proc = Host<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
  if (get_proc == nullptr || instance == VK_NULL_HANDLE) return nullptr;
  return reinterpret_cast<Function>(get_proc(instance, name));
}

template <typename Function>
Function HostDevice(VkDevice device, const char* name) {
  static const auto get_proc = Host<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
  if (get_proc == nullptr || device == VK_NULL_HANDLE) return nullptr;
  return reinterpret_cast<Function>(get_proc(device, name));
}

struct SurfaceEntry {
  VkInstance instance = VK_NULL_HANDLE;
  ANativeWindow* window = nullptr;
  HWND hwnd = nullptr;
  bool is_child = false;
};

struct DeviceEntry {
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  uint32_t queue_family_index = 0;
  VkPhysicalDeviceMemoryProperties mem_props = {};
};

struct QueueEntry {
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family_index = 0;
};

struct ChildSwapchain {
  std::mutex mutex;
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  uint32_t queue_family_index = 0;
  ANativeWindow* window = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  std::vector<VkImage> images;
  VkPhysicalDeviceMemoryProperties mem_props = {};

  VkBuffer staging_buffer = VK_NULL_HANDLE;
  VkDeviceMemory staging_memory = VK_NULL_HANDLE;
  void* mapped = nullptr;
  bool host_coherent = true;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  // One per swapchain image: an image is acquired again only after the
  // presentation engine released it, so its previous present has already
  // waited on (unsignaled) that image's semaphore.
  std::vector<VkSemaphore> present_semaphores;
  bool ready = false;

  ~ChildSwapchain();
};

std::mutex g_wsi_mutex;

std::unordered_map<VkSurfaceKHR, SurfaceEntry>& Surfaces() {
  static auto* map = new std::unordered_map<VkSurfaceKHR, SurfaceEntry>();
  return *map;
}

std::unordered_map<VkDevice, DeviceEntry>& Devices() {
  static auto* map = new std::unordered_map<VkDevice, DeviceEntry>();
  return *map;
}

std::unordered_map<VkQueue, QueueEntry>& Queues() {
  static auto* map = new std::unordered_map<VkQueue, QueueEntry>();
  return *map;
}

std::unordered_map<VkSwapchainKHR, std::shared_ptr<ChildSwapchain>>& ChildSwapchains() {
  static auto* map = new std::unordered_map<VkSwapchainKHR, std::shared_ptr<ChildSwapchain>>();
  return *map;
}

void DestroyChildSwapchainResources(ChildSwapchain* child) {
  if (child->device != VK_NULL_HANDLE) {
    if (child->command_pool != VK_NULL_HANDLE) {
      if (child->command_buffer != VK_NULL_HANDLE) {
        if (auto free_cb =
                HostDevice<PFN_vkFreeCommandBuffers>(child->device, "vkFreeCommandBuffers")) {
          free_cb(child->device, child->command_pool, 1, &child->command_buffer);
        }
        child->command_buffer = VK_NULL_HANDLE;
      }
      if (auto destroy_pool =
              HostDevice<PFN_vkDestroyCommandPool>(child->device, "vkDestroyCommandPool")) {
        destroy_pool(child->device, child->command_pool, nullptr);
      }
      child->command_pool = VK_NULL_HANDLE;
    }
    if (child->fence != VK_NULL_HANDLE) {
      if (auto destroy_fence = HostDevice<PFN_vkDestroyFence>(child->device, "vkDestroyFence")) {
        destroy_fence(child->device, child->fence, nullptr);
      }
      child->fence = VK_NULL_HANDLE;
    }
    if (!child->present_semaphores.empty()) {
      if (auto destroy_sem =
              HostDevice<PFN_vkDestroySemaphore>(child->device, "vkDestroySemaphore")) {
        for (VkSemaphore sem : child->present_semaphores) {
          if (sem != VK_NULL_HANDLE) destroy_sem(child->device, sem, nullptr);
        }
      }
      child->present_semaphores.clear();
    }
    if (child->staging_memory != VK_NULL_HANDLE) {
      if (child->mapped != nullptr) {
        if (auto unmap = HostDevice<PFN_vkUnmapMemory>(child->device, "vkUnmapMemory")) {
          unmap(child->device, child->staging_memory);
        }
        child->mapped = nullptr;
      }
      if (child->staging_buffer != VK_NULL_HANDLE) {
        if (auto destroy_buf =
                HostDevice<PFN_vkDestroyBuffer>(child->device, "vkDestroyBuffer")) {
          destroy_buf(child->device, child->staging_buffer, nullptr);
        }
        child->staging_buffer = VK_NULL_HANDLE;
      }
      if (auto free_mem = HostDevice<PFN_vkFreeMemory>(child->device, "vkFreeMemory")) {
        free_mem(child->device, child->staging_memory, nullptr);
      }
      child->staging_memory = VK_NULL_HANDLE;
    } else if (child->staging_buffer != VK_NULL_HANDLE) {
      if (auto destroy_buf = HostDevice<PFN_vkDestroyBuffer>(child->device, "vkDestroyBuffer")) {
        destroy_buf(child->device, child->staging_buffer, nullptr);
      }
      child->staging_buffer = VK_NULL_HANDLE;
    }
  }
  child->ready = false;
}

ChildSwapchain::~ChildSwapchain() {
  DestroyChildSwapchainResources(this);
  if (window != nullptr) ANativeWindow_release(window);
}

void WriteExtensionProp(VkExtensionProperties* dst, const char* name, uint32_t spec_version) {
  *dst = {};
  const size_t len = std::min(std::strlen(name), static_cast<size_t>(VK_MAX_EXTENSION_NAME_SIZE - 1));
  std::copy_n(name, len, dst->extensionName);
  dst->extensionName[len] = '\0';
  dst->specVersion = spec_version;
}

uint32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties& mem_props, uint32_t type_bits,
                        VkMemoryPropertyFlags required) {
  for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
    if ((type_bits & (1u << i)) != 0 &&
        (mem_props.memoryTypes[i].propertyFlags & required) == required) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool IsSupported4BppSwapchainFormat(VkFormat format) {
  switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
      return true;
    default:
      return false;
  }
}

// HAL_PIXEL_FORMAT_BGRA_8888, which the NDK's window formats do not name.
constexpr int32_t kWindowFormatBgra8888 = 5;

bool IsBgraFormat(VkFormat format) {
  return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
}

bool EnsureChildSwapchainResources(ChildSwapchain* child, VkSwapchainKHR swapchain,
                                   VkQueue present_queue) {
  if (child->images.empty()) {
    auto get_images = HostDevice<PFN_vkGetSwapchainImagesKHR>(child->device, "vkGetSwapchainImagesKHR");
    if (get_images == nullptr) return false;
    uint32_t count = 0;
    if (get_images(child->device, swapchain, &count, nullptr) != VK_SUCCESS || count == 0) {
      return false;
    }
    child->images.resize(count);
    if (get_images(child->device, swapchain, &count, child->images.data()) != VK_SUCCESS) {
      child->images.clear();
      return false;
    }
  }

  if (child->ready) return true;
  if (child->width == 0 || child->height == 0) return false;
  if (!IsSupported4BppSwapchainFormat(child->format)) return false;

  uint32_t queue_family = child->queue_family_index;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    auto it = Queues().find(present_queue);
    if (it != Queues().end()) queue_family = it->second.queue_family_index;
  }

  auto create_buffer = HostDevice<PFN_vkCreateBuffer>(child->device, "vkCreateBuffer");
  auto get_mem_req =
      HostDevice<PFN_vkGetBufferMemoryRequirements>(child->device, "vkGetBufferMemoryRequirements");
  auto alloc_mem = HostDevice<PFN_vkAllocateMemory>(child->device, "vkAllocateMemory");
  auto bind_mem = HostDevice<PFN_vkBindBufferMemory>(child->device, "vkBindBufferMemory");
  auto map_mem = HostDevice<PFN_vkMapMemory>(child->device, "vkMapMemory");
  auto create_pool = HostDevice<PFN_vkCreateCommandPool>(child->device, "vkCreateCommandPool");
  auto alloc_cb =
      HostDevice<PFN_vkAllocateCommandBuffers>(child->device, "vkAllocateCommandBuffers");
  auto create_fence = HostDevice<PFN_vkCreateFence>(child->device, "vkCreateFence");
  auto create_sem = HostDevice<PFN_vkCreateSemaphore>(child->device, "vkCreateSemaphore");
  if (create_buffer == nullptr || get_mem_req == nullptr || alloc_mem == nullptr ||
      bind_mem == nullptr || map_mem == nullptr || create_pool == nullptr || alloc_cb == nullptr ||
      create_fence == nullptr || create_sem == nullptr) {
    return false;
  }

  VkBufferCreateInfo buf_ci = {};
  buf_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buf_ci.size = static_cast<VkDeviceSize>(child->width) * child->height * 4;
  buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (create_buffer(child->device, &buf_ci, nullptr, &child->staging_buffer) != VK_SUCCESS) {
    DestroyChildSwapchainResources(child);
    return false;
  }

  VkMemoryRequirements mem_req = {};
  get_mem_req(child->device, child->staging_buffer, &mem_req);

  uint32_t mem_type = FindMemoryType(
      child->mem_props, mem_req.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  child->host_coherent = true;
  if (mem_type == UINT32_MAX) {
    mem_type = FindMemoryType(child->mem_props, mem_req.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    child->host_coherent = false;
  }
  if (mem_type == UINT32_MAX) {
    DestroyChildSwapchainResources(child);
    return false;
  }

  VkMemoryAllocateInfo alloc_ci = {};
  alloc_ci.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc_ci.allocationSize = mem_req.size;
  alloc_ci.memoryTypeIndex = mem_type;
  if (alloc_mem(child->device, &alloc_ci, nullptr, &child->staging_memory) != VK_SUCCESS ||
      bind_mem(child->device, child->staging_buffer, child->staging_memory, 0) != VK_SUCCESS ||
      map_mem(child->device, child->staging_memory, 0, mem_req.size, 0, &child->mapped) !=
          VK_SUCCESS) {
    DestroyChildSwapchainResources(child);
    return false;
  }

  VkCommandPoolCreateInfo pool_ci = {};
  pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_ci.queueFamilyIndex = queue_family;
  if (create_pool(child->device, &pool_ci, nullptr, &child->command_pool) != VK_SUCCESS) {
    DestroyChildSwapchainResources(child);
    return false;
  }

  VkCommandBufferAllocateInfo cb_ai = {};
  cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cb_ai.commandPool = child->command_pool;
  cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cb_ai.commandBufferCount = 1;
  if (alloc_cb(child->device, &cb_ai, &child->command_buffer) != VK_SUCCESS) {
    DestroyChildSwapchainResources(child);
    return false;
  }

  VkFenceCreateInfo fence_ci = {};
  fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (create_fence(child->device, &fence_ci, nullptr, &child->fence) != VK_SUCCESS) {
    DestroyChildSwapchainResources(child);
    return false;
  }

  VkSemaphoreCreateInfo sem_ci = {};
  sem_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  child->present_semaphores.assign(child->images.size(), VK_NULL_HANDLE);
  for (VkSemaphore& sem : child->present_semaphores) {
    if (create_sem(child->device, &sem_ci, nullptr, &sem) != VK_SUCCESS) {
      sem = VK_NULL_HANDLE;
      DestroyChildSwapchainResources(child);
      return false;
    }
  }

  child->ready = true;
  return true;
}

enum class ChildFrame {
  kNotSubmitted,        // nothing reached the queue; the present's waits are untouched
  kSubmittedNotPosted,  // the copy consumed the waits and signals the image's semaphore
  kPosted,              // as above, and the frame reached the ANativeWindow
};

ChildFrame ReadbackAndPostChildFrame(ChildSwapchain* child, VkSwapchainKHR swapchain,
                                     uint32_t image_index, VkQueue queue,
                                     uint32_t wait_semaphore_count,
                                     const VkSemaphore* wait_semaphores,
                                     VkSemaphore* out_signal_semaphore) {
  constexpr ChildFrame kNotSubmitted = ChildFrame::kNotSubmitted;
  std::lock_guard<std::mutex> lock(child->mutex);
  if (!EnsureChildSwapchainResources(child, swapchain, queue)) return kNotSubmitted;
  if (image_index >= child->images.size() || image_index >= child->present_semaphores.size()) {
    return kNotSubmitted;
  }
  const VkSemaphore signal_semaphore = child->present_semaphores[image_index];

  auto reset_cb = HostDevice<PFN_vkResetCommandBuffer>(child->device, "vkResetCommandBuffer");
  auto begin_cb = HostDevice<PFN_vkBeginCommandBuffer>(child->device, "vkBeginCommandBuffer");
  auto cmd_barrier = HostDevice<PFN_vkCmdPipelineBarrier>(child->device, "vkCmdPipelineBarrier");
  auto cmd_copy =
      HostDevice<PFN_vkCmdCopyImageToBuffer>(child->device, "vkCmdCopyImageToBuffer");
  auto end_cb = HostDevice<PFN_vkEndCommandBuffer>(child->device, "vkEndCommandBuffer");
  auto queue_submit = HostDevice<PFN_vkQueueSubmit>(child->device, "vkQueueSubmit");
  auto wait_fences = HostDevice<PFN_vkWaitForFences>(child->device, "vkWaitForFences");
  auto reset_fences = HostDevice<PFN_vkResetFences>(child->device, "vkResetFences");
  if (reset_cb == nullptr || begin_cb == nullptr || cmd_barrier == nullptr ||
      cmd_copy == nullptr || end_cb == nullptr || queue_submit == nullptr ||
      wait_fences == nullptr || reset_fences == nullptr) {
    return kNotSubmitted;
  }

  if (reset_cb(child->command_buffer, 0) != VK_SUCCESS) return kNotSubmitted;

  VkCommandBufferBeginInfo begin_info = {};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (begin_cb(child->command_buffer, &begin_info) != VK_SUCCESS) return kNotSubmitted;

  const VkImage image = child->images[image_index];

  VkImageMemoryBarrier to_transfer = {};
  to_transfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_transfer.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
  to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  to_transfer.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_transfer.image = image;
  to_transfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  to_transfer.subresourceRange.baseMipLevel = 0;
  to_transfer.subresourceRange.levelCount = 1;
  to_transfer.subresourceRange.baseArrayLayer = 0;
  to_transfer.subresourceRange.layerCount = 1;
  cmd_barrier(child->command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_transfer);

  VkBufferImageCopy region = {};
  region.bufferOffset = 0;
  region.bufferRowLength = 0;
  region.bufferImageHeight = 0;
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = 0;
  region.imageSubresource.baseArrayLayer = 0;
  region.imageSubresource.layerCount = 1;
  region.imageOffset = {0, 0, 0};
  region.imageExtent = {child->width, child->height, 1};
  cmd_copy(child->command_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
           child->staging_buffer, 1, &region);

  VkImageMemoryBarrier to_present = to_transfer;
  to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  to_present.dstAccessMask = 0;
  to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  cmd_barrier(child->command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_present);

  // A fence wait alone does not make device writes visible to the host.
  VkBufferMemoryBarrier to_host = {};
  to_host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  to_host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_host.buffer = child->staging_buffer;
  to_host.offset = 0;
  to_host.size = VK_WHOLE_SIZE;
  cmd_barrier(child->command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
              0, 0, nullptr, 1, &to_host, 0, nullptr);

  if (end_cb(child->command_buffer) != VK_SUCCESS) return kNotSubmitted;

  const uint32_t valid_wait_count =
      (wait_semaphore_count > 0 && wait_semaphores != nullptr) ? wait_semaphore_count : 0;
  std::vector<VkPipelineStageFlags> wait_stages(valid_wait_count,
                                                VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkSubmitInfo submit_info = {};
  submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit_info.waitSemaphoreCount = valid_wait_count;
  submit_info.pWaitSemaphores = valid_wait_count > 0 ? wait_semaphores : nullptr;
  submit_info.pWaitDstStageMask = valid_wait_count > 0 ? wait_stages.data() : nullptr;
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &child->command_buffer;
  submit_info.signalSemaphoreCount = 1;
  submit_info.pSignalSemaphores = &signal_semaphore;

  if (queue_submit(queue, 1, &submit_info, child->fence) != VK_SUCCESS) return kNotSubmitted;
  // From here the submission owns the present's waits and signals the image's
  // semaphore, which the host present must wait on even if no frame is posted.
  *out_signal_semaphore = signal_semaphore;
  if (wait_fences(child->device, 1, &child->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
    return ChildFrame::kSubmittedNotPosted;
  }
  reset_fences(child->device, 1, &child->fence);

  if (!child->host_coherent) {
    if (auto inv = HostDevice<PFN_vkInvalidateMappedMemoryRanges>(
            child->device, "vkInvalidateMappedMemoryRanges")) {
      VkMappedMemoryRange range = {};
      range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
      range.memory = child->staging_memory;
      range.offset = 0;
      range.size = VK_WHOLE_SIZE;
      inv(child->device, 1, &range);
    }
  }

  ANativeWindow_Buffer buf = {};
  if (ANativeWindow_lock(child->window, &buf, nullptr) != 0) {
    return ChildFrame::kSubmittedNotPosted;
  }
  bool posted = false;
  if (buf.bits != nullptr && buf.width > 0 && buf.height > 0 && buf.stride > 0) {
    const uint32_t copy_w = std::min(child->width, static_cast<uint32_t>(buf.width));
    const uint32_t copy_h = std::min(child->height, static_cast<uint32_t>(buf.height));
    const bool dst_is_rgba =
        (buf.format == WINDOW_FORMAT_RGBA_8888 || buf.format == WINDOW_FORMAT_RGBX_8888);
    const bool dst_is_bgra = (buf.format == kWindowFormatBgra8888);
    if ((dst_is_rgba || dst_is_bgra) && copy_w <= static_cast<uint32_t>(buf.stride)) {
      const bool swizzle = (IsBgraFormat(child->format) != dst_is_bgra);
      const uint32_t* src_base = static_cast<const uint32_t*>(child->mapped);
      uint32_t* dst_base = static_cast<uint32_t*>(buf.bits);
      for (uint32_t y = 0; y < copy_h; ++y) {
        const uint32_t* src = src_base + static_cast<size_t>(y) * child->width;
        uint32_t* dst = dst_base + static_cast<size_t>(y) * static_cast<uint32_t>(buf.stride);
        if (swizzle) {
          for (uint32_t x = 0; x < copy_w; ++x) {
            const uint32_t px = src[x];
            dst[x] = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) |
                     ((px & 0x000000FFu) << 16);
          }
        } else {
          std::memcpy(dst, src, static_cast<size_t>(copy_w) * 4);
        }
      }
      posted = true;
    }
  }
  ANativeWindow_unlockAndPost(child->window);
  return posted ? ChildFrame::kPosted : ChildFrame::kSubmittedNotPosted;
}

bool IsChildSurface(VkSurfaceKHR surface) {
  std::lock_guard<std::mutex> lock(g_wsi_mutex);
  auto it = Surfaces().find(surface);
  return it != Surfaces().end() && it->second.is_child;
}

}  // namespace

bool WsiHostSupportsWin32Surface() {
  static const bool supported = []() -> bool {
    auto fn = Host<PFN_vkEnumerateInstanceExtensionProperties>(
        "vkEnumerateInstanceExtensionProperties");
    if (fn == nullptr) return false;
    uint32_t count = 0;
    if (fn(nullptr, &count, nullptr) != VK_SUCCESS || count == 0) return false;
    std::vector<VkExtensionProperties> props(count);
    VkResult res = fn(nullptr, &count, props.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) return false;
    bool has_surface = false;
    bool has_win32 = false;
    for (uint32_t i = 0; i < count; ++i) {
      if (std::strcmp(props[i].extensionName, VK_KHR_SURFACE_EXTENSION_NAME) == 0) {
        has_surface = true;
      } else if (std::strcmp(props[i].extensionName, VK_KHR_WIN32_SURFACE_EXTENSION_NAME) == 0) {
        has_win32 = true;
      }
    }
    return has_surface && has_win32;
  }();
  return supported;
}

bool WsiHostSupportsSwapchain(VkPhysicalDevice physical) {
  if (physical == VK_NULL_HANDLE) return false;
  auto fn = Host<PFN_vkEnumerateDeviceExtensionProperties>(
      "vkEnumerateDeviceExtensionProperties");
  if (fn == nullptr) return false;
  uint32_t count = 0;
  if (fn(physical, nullptr, &count, nullptr) != VK_SUCCESS || count == 0) return false;
  std::vector<VkExtensionProperties> props(count);
  VkResult res = fn(physical, nullptr, &count, props.data());
  if (res != VK_SUCCESS && res != VK_INCOMPLETE) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (std::strcmp(props[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
      return true;
    }
  }
  return false;
}

VkResult WsiTranslateInstanceExtensions(uint32_t count, const char* const* names,
                                        std::vector<const char*>* out_host_names) {
  out_host_names->clear();
  if (count == 0) return VK_SUCCESS;
  if (names == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (!WsiHostSupportsWin32Surface()) return VK_ERROR_EXTENSION_NOT_PRESENT;

  out_host_names->reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const char* ext = names[i];
    if (ext == nullptr) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (std::strcmp(ext, VK_KHR_SURFACE_EXTENSION_NAME) == 0) {
      out_host_names->push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    } else if (std::strcmp(ext, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME) == 0) {
      out_host_names->push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
    } else {
      return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
  }
  return VK_SUCCESS;
}

VkResult WsiValidateDeviceExtensions(VkPhysicalDevice physical, uint32_t count,
                                     const char* const* names) {
  if (count == 0) return VK_SUCCESS;
  if (names == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (!WsiHostSupportsSwapchain(physical)) return VK_ERROR_EXTENSION_NOT_PRESENT;

  for (uint32_t i = 0; i < count; ++i) {
    const char* ext = names[i];
    if (ext == nullptr || std::strcmp(ext, VK_KHR_SWAPCHAIN_EXTENSION_NAME) != 0) {
      return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
  }
  return VK_SUCCESS;
}

void WsiRegisterDevice(VkDevice device, VkPhysicalDevice physical, uint32_t queue_family_index) {
  if (device == VK_NULL_HANDLE || physical == VK_NULL_HANDLE) return;
  DeviceEntry entry = {};
  entry.physical = physical;
  entry.queue_family_index = queue_family_index;
  if (auto get_mem =
          Host<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")) {
    get_mem(physical, &entry.mem_props);
  }
  std::lock_guard<std::mutex> lock(g_wsi_mutex);
  Devices()[device] = entry;
}

void WsiUnregisterDevice(VkDevice device) {
  if (device == VK_NULL_HANDLE) return;
  std::lock_guard<std::mutex> lock(g_wsi_mutex);
  Devices().erase(device);
  auto& queues = Queues();
  for (auto it = queues.begin(); it != queues.end();) {
    if (it->second.device == device) {
      it = queues.erase(it);
    } else {
      ++it;
    }
  }
}

void WsiRegisterQueue(VkDevice device, VkQueue queue, uint32_t queue_family_index) {
  if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE) return;
  std::lock_guard<std::mutex> lock(g_wsi_mutex);
  Queues()[queue] = {device, queue_family_index};
}

VkResult BIONIC_SYSV WsiEnumerateInstanceExtensionProperties(const char* layer, uint32_t* count,
                                                             VkExtensionProperties* props) {
  if (layer != nullptr) return VK_ERROR_LAYER_NOT_PRESENT;
  if (count == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (!WsiHostSupportsWin32Surface()) {
    *count = 0;
    return VK_SUCCESS;
  }
  constexpr uint32_t kTotal = 2;
  if (props == nullptr) {
    *count = kTotal;
    return VK_SUCCESS;
  }
  const uint32_t to_copy = std::min(*count, kTotal);
  if (to_copy >= 1) {
    WriteExtensionProp(&props[0], VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION);
  }
  if (to_copy >= 2) {
    WriteExtensionProp(&props[1], VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
                       VK_KHR_ANDROID_SURFACE_SPEC_VERSION);
  }
  const VkResult res = (*count < kTotal) ? VK_INCOMPLETE : VK_SUCCESS;
  *count = to_copy;
  return res;
}

VkResult BIONIC_SYSV WsiEnumerateDeviceExtensionProperties(VkPhysicalDevice physical,
                                                           const char* layer, uint32_t* count,
                                                           VkExtensionProperties* props) {
  if (layer != nullptr) return VK_ERROR_LAYER_NOT_PRESENT;
  if (count == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (!WsiHostSupportsSwapchain(physical)) {
    *count = 0;
    return VK_SUCCESS;
  }
  if (props == nullptr) {
    *count = 1;
    return VK_SUCCESS;
  }
  if (*count == 0) return VK_INCOMPLETE;
  WriteExtensionProp(&props[0], VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION);
  *count = 1;
  return VK_SUCCESS;
}

VkResult BIONIC_SYSV WsiCreateAndroidSurfaceKHR(VkInstance instance,
                                                const VkAndroidSurfaceCreateInfoKHR* create_info,
                                                const VkAllocationCallbacks* allocator,
                                                VkSurfaceKHR* surface) {
  if (allocator != nullptr) return VK_ERROR_OUT_OF_HOST_MEMORY;
  if (create_info == nullptr || surface == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (create_info->sType != VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR ||
      create_info->pNext != nullptr || create_info->flags != 0) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  ANativeWindow* window = create_info->window;
  if (window == nullptr) return VK_ERROR_INITIALIZATION_FAILED;

  auto create_win32 =
      HostInstance<PFN_vkCreateWin32SurfaceKHR>(instance, "vkCreateWin32SurfaceKHR");
  if (create_win32 == nullptr) return VK_ERROR_EXTENSION_NOT_PRESENT;

  HWND hwnd = static_cast<HWND>(gesher_window_hwnd(window));
  const bool is_child = (hwnd == nullptr);
  if (is_child) {
    hwnd = CreateChildHelperWindow(window);
    if (hwnd == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  }

  ANativeWindow_acquire(window);

  VkWin32SurfaceCreateInfoKHR win32_info = {};
  win32_info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
  win32_info.hinstance = GetModuleHandleW(nullptr);
  win32_info.hwnd = hwnd;

  const VkResult res = create_win32(instance, &win32_info, nullptr, surface);
  if (res != VK_SUCCESS) {
    ANativeWindow_release(window);
    if (is_child) DestroyChildHelperWindow(hwnd);
    return res;
  }

  if (!is_child) TakeOverPainting(hwnd);

  SurfaceEntry entry = {};
  entry.instance = instance;
  entry.window = window;
  entry.hwnd = hwnd;
  entry.is_child = is_child;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    Surfaces()[*surface] = entry;
  }
  return VK_SUCCESS;
}

void BIONIC_SYSV WsiDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                      const VkAllocationCallbacks* allocator) {
  if (allocator != nullptr || surface == VK_NULL_HANDLE) return;

  SurfaceEntry entry = {};
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    auto it = Surfaces().find(surface);
    if (it != Surfaces().end()) {
      entry = it->second;
      found = true;
      Surfaces().erase(it);
    }
  }

  if (auto destroy_surface =
          HostInstance<PFN_vkDestroySurfaceKHR>(instance, "vkDestroySurfaceKHR")) {
    destroy_surface(instance, surface, nullptr);
  }

  if (found) {
    if (entry.is_child) {
      DestroyChildHelperWindow(entry.hwnd);
    } else {
      GiveBackPainting(entry.hwnd);
    }
    if (entry.window != nullptr) ANativeWindow_release(entry.window);
  }
}

VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physical_device,
                                                           uint32_t queue_family_index,
                                                           VkSurfaceKHR surface,
                                                           VkBool32* supported) {
  auto fn = Host<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
      "vkGetPhysicalDeviceSurfaceSupportKHR");
  return fn != nullptr ? fn(physical_device, queue_family_index, surface, supported)
                       : VK_ERROR_INITIALIZATION_FAILED;
}

VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physical_device, VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR* surface_capabilities) {
  auto fn = Host<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
      "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
  if (fn == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  ANativeWindow* window = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    auto it = Surfaces().find(surface);
    if (it != Surfaces().end() && it->second.is_child) {
      window = it->second.window;
      ANativeWindow_acquire(window);
    }
  }
  const VkResult res = fn(physical_device, surface, surface_capabilities);
  if (window == nullptr) return res;
  if (res == VK_SUCCESS && surface_capabilities != nullptr) {
    // As on Android, a child window's swap chain may take any extent: the
    // window's buffers are sized to it (vkCreateSwapchainKHR) and its consumer
    // scales them. The host surface is the hidden helper window, which is
    // resized to the swap chain's extent, so its own min = max = current is not
    // the window's limit. currentExtent is the window's own size.
    int32_t ww = ANativeWindow_getWidth(window);
    int32_t wh = ANativeWindow_getHeight(window);
    surface_capabilities->currentExtent = {static_cast<uint32_t>(ww > 0 ? ww : 1),
                                           static_cast<uint32_t>(wh > 0 ? wh : 1)};
    surface_capabilities->minImageExtent = {1, 1};
    uint32_t max_dimension = 4096;
    if (auto props_fn = Host<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")) {
      VkPhysicalDeviceProperties props = {};
      props_fn(physical_device, &props);
      if (props.limits.maxImageDimension2D > 0) max_dimension = props.limits.maxImageDimension2D;
    }
    // The helper window cannot grow beyond kMaxChildHelperExtent.
    max_dimension = std::min(max_dimension, static_cast<uint32_t>(kMaxChildHelperExtent));
    surface_capabilities->maxImageExtent = {max_dimension, max_dimension};
  }
  ANativeWindow_release(window);
  return res;
}

VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical_device,
                                                           VkSurfaceKHR surface,
                                                           uint32_t* surface_format_count,
                                                           VkSurfaceFormatKHR* surface_formats) {
  auto fn = Host<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(
      "vkGetPhysicalDeviceSurfaceFormatsKHR");
  if (fn == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (!IsChildSurface(surface)) {
    return fn(physical_device, surface, surface_format_count, surface_formats);
  }
  if (surface_format_count == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  // A child ANativeWindow is fed by the CPU readback of 4-byte RGBA/BGRA
  // pixels: only the formats that path can post are offered.
  uint32_t host_count = 0;
  VkResult res = fn(physical_device, surface, &host_count, nullptr);
  if (res != VK_SUCCESS) return res;
  std::vector<VkSurfaceFormatKHR> host_formats(host_count);
  if (host_count > 0) {
    res = fn(physical_device, surface, &host_count, host_formats.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
    host_formats.resize(host_count);
  }
  std::vector<VkSurfaceFormatKHR> formats;
  for (const VkSurfaceFormatKHR& f : host_formats) {
    if (IsSupported4BppSwapchainFormat(f.format)) formats.push_back(f);
  }
  const uint32_t total = static_cast<uint32_t>(formats.size());
  if (surface_formats == nullptr) {
    *surface_format_count = total;
    return VK_SUCCESS;
  }
  const uint32_t to_copy = std::min(*surface_format_count, total);
  std::copy_n(formats.begin(), to_copy, surface_formats);
  *surface_format_count = to_copy;
  return to_copy < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult BIONIC_SYSV WsiGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice physical_device, VkSurfaceKHR surface, uint32_t* present_mode_count,
    VkPresentModeKHR* present_modes) {
  auto fn = Host<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
      "vkGetPhysicalDeviceSurfacePresentModesKHR");
  return fn != nullptr ? fn(physical_device, surface, present_mode_count, present_modes)
                       : VK_ERROR_INITIALIZATION_FAILED;
}

VkResult BIONIC_SYSV WsiCreateSwapchainKHR(VkDevice device,
                                           const VkSwapchainCreateInfoKHR* create_info,
                                           const VkAllocationCallbacks* allocator,
                                           VkSwapchainKHR* swapchain) {
  if (allocator != nullptr) return VK_ERROR_OUT_OF_HOST_MEMORY;
  if (create_info == nullptr || swapchain == nullptr) return VK_ERROR_INITIALIZATION_FAILED;

  auto create_sw = HostDevice<PFN_vkCreateSwapchainKHR>(device, "vkCreateSwapchainKHR");
  if (create_sw == nullptr) return VK_ERROR_EXTENSION_NOT_PRESENT;

  SurfaceEntry surface_entry = {};
  bool is_child = false;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    auto it = Surfaces().find(create_info->surface);
    if (it != Surfaces().end() && it->second.is_child) {
      surface_entry = it->second;
      is_child = true;
      ANativeWindow_acquire(surface_entry.window);
    }
  }

  if (!is_child) {
    return create_sw(device, create_info, nullptr, swapchain);
  }

  // The host swap chain renders into the hidden helper window, sized to the
  // requested extent; the window's buffers take that size below.
  const uint32_t extent_w = create_info->imageExtent.width;
  const uint32_t extent_h = create_info->imageExtent.height;
  if (extent_w == 0 || extent_h == 0 || extent_w > 0x7fffffffu || extent_h > 0x7fffffffu) {
    ANativeWindow_release(surface_entry.window);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  SetChildHelperWindowSize(surface_entry.hwnd, static_cast<int>(extent_w),
                           static_cast<int>(extent_h));

  DeviceEntry dev_entry = {};
  bool has_dev = false;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    auto it = Devices().find(device);
    if (it != Devices().end()) {
      dev_entry = it->second;
      has_dev = true;
    }
  }
  if (!has_dev) {
    ANativeWindow_release(surface_entry.window);
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  // The readback copies each presented image into 4-byte pixels: the images
  // need TRANSFER_SRC and one of the formats offered for this surface.
  if (!IsSupported4BppSwapchainFormat(create_info->imageFormat)) {
    ANativeWindow_release(surface_entry.window);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSwapchainCreateInfoKHR host_ci = *create_info;
  bool host_usable = false;
  if (auto get_caps = Host<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
          "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) {
    VkSurfaceCapabilitiesKHR caps = {};
    host_usable = get_caps(dev_entry.physical, create_info->surface, &caps) == VK_SUCCESS &&
                   (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    // The host surface is the helper: if Windows did not give it the
    // requested size, the host swap chain cannot take that extent.
    if (host_usable && caps.currentExtent.width != UINT32_MAX &&
        (caps.currentExtent.width != extent_w || caps.currentExtent.height != extent_h)) {
      host_usable = false;
    }
  }
  if (!host_usable) {
    ANativeWindow_release(surface_entry.window);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  host_ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

  const VkResult res = create_sw(device, &host_ci, nullptr, swapchain);
  if (res != VK_SUCCESS) {
    ANativeWindow_release(surface_entry.window);
    return res;
  }

  // As Android's swapchain does, the window's buffers take the swap chain's
  // extent (the consumer scales them to the window) and a format the frames
  // can be written in (a SurfaceView defaults to RGB_565, which the readback
  // cannot post). A window that refuses keeps its buffers; the readback then
  // copies the part that fits.
  int32_t window_format = ANativeWindow_getFormat(surface_entry.window);
  if (window_format != WINDOW_FORMAT_RGBA_8888 && window_format != WINDOW_FORMAT_RGBX_8888 &&
      window_format != kWindowFormatBgra8888) {
    window_format = WINDOW_FORMAT_RGBA_8888;
  }
  if (ANativeWindow_setBuffersGeometry(surface_entry.window, static_cast<int32_t>(extent_w),
                                       static_cast<int32_t>(extent_h), window_format) != 0) {
    ANativeWindow_setBuffersGeometry(surface_entry.window, 0, 0, window_format);
  }

  auto child = std::make_shared<ChildSwapchain>();
  child->device = device;
  child->physical_device = dev_entry.physical;
  child->queue_family_index = dev_entry.queue_family_index;
  child->window = surface_entry.window;  // ownership transferred from acquire above
  child->width = host_ci.imageExtent.width;
  child->height = host_ci.imageExtent.height;
  child->format = host_ci.imageFormat;
  child->mem_props = dev_entry.mem_props;

  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    ChildSwapchains()[*swapchain] = std::move(child);
  }
  return VK_SUCCESS;
}

void BIONIC_SYSV WsiDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                        const VkAllocationCallbacks* allocator) {
  if (allocator != nullptr || swapchain == VK_NULL_HANDLE) return;

  std::shared_ptr<ChildSwapchain> child;
  bool reset_window = true;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    auto it = ChildSwapchains().find(swapchain);
    if (it != ChildSwapchains().end()) {
      child = std::move(it->second);
      ChildSwapchains().erase(it);
    }
    // The last swap chain of a window gives its buffers back their own size, as
    // Android's disconnect does (a replacement made with oldSwapchain keeps its
    // extent).
    if (child != nullptr) {
      for (const auto& entry : ChildSwapchains()) {
        if (entry.second->window == child->window) {
          reset_window = false;
          break;
        }
      }
    }
  }
  if (child != nullptr && reset_window) {
    ANativeWindow_setBuffersGeometry(child->window, 0, 0, ANativeWindow_getFormat(child->window));
  }
  child.reset();

  if (auto destroy_sw = HostDevice<PFN_vkDestroySwapchainKHR>(device, "vkDestroySwapchainKHR")) {
    destroy_sw(device, swapchain, nullptr);
  }
}

VkResult BIONIC_SYSV WsiGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
                                              uint32_t* swapchain_image_count,
                                              VkImage* swapchain_images) {
  auto fn = HostDevice<PFN_vkGetSwapchainImagesKHR>(device, "vkGetSwapchainImagesKHR");
  return fn != nullptr ? fn(device, swapchain, swapchain_image_count, swapchain_images)
                       : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult BIONIC_SYSV WsiAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                            uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                            uint32_t* image_index) {
  auto fn = HostDevice<PFN_vkAcquireNextImageKHR>(device, "vkAcquireNextImageKHR");
  return fn != nullptr ? fn(device, swapchain, timeout, semaphore, fence, image_index)
                       : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult BIONIC_SYSV WsiQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* present_info) {
  auto fn = Host<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
  if (fn == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
  if (present_info == nullptr || present_info->swapchainCount == 0 ||
      present_info->pSwapchains == nullptr || present_info->pImageIndices == nullptr) {
    return fn(queue, present_info);
  }

  std::vector<std::shared_ptr<ChildSwapchain>> children(present_info->swapchainCount);
  bool any_child = false;
  {
    std::lock_guard<std::mutex> lock(g_wsi_mutex);
    for (uint32_t i = 0; i < present_info->swapchainCount; ++i) {
      auto it = ChildSwapchains().find(present_info->pSwapchains[i]);
      if (it != ChildSwapchains().end()) {
        children[i] = it->second;
        any_child = true;
      }
    }
  }

  if (!any_child) return fn(queue, present_info);

  // Every swapchain still goes to the host present, so each image is released
  // and the present's waits are consumed whatever happens to a readback, as
  // VK_ERROR_SURFACE_LOST_KHR requires.
  std::vector<VkSemaphore> host_wait_sems;
  std::vector<bool> lost(present_info->swapchainCount, false);
  bool any_lost = false;
  bool waits_consumed = false;
  for (uint32_t i = 0; i < present_info->swapchainCount; ++i) {
    if (!children[i]) continue;
    const uint32_t wait_count = waits_consumed ? 0 : present_info->waitSemaphoreCount;
    const VkSemaphore* wait_sems = waits_consumed ? nullptr : present_info->pWaitSemaphores;
    VkSemaphore signal_sem = VK_NULL_HANDLE;
    const ChildFrame frame = ReadbackAndPostChildFrame(
        children[i].get(), present_info->pSwapchains[i], present_info->pImageIndices[i], queue,
        wait_count, wait_sems, &signal_sem);
    if (frame != ChildFrame::kNotSubmitted) {
      waits_consumed = true;
      host_wait_sems.push_back(signal_sem);
    }
    if (frame != ChildFrame::kPosted) {
      lost[i] = true;
      any_lost = true;
    }
  }
  if (!waits_consumed && present_info->waitSemaphoreCount > 0 &&
      present_info->pWaitSemaphores != nullptr) {
    host_wait_sems.insert(host_wait_sems.end(), present_info->pWaitSemaphores,
                          present_info->pWaitSemaphores + present_info->waitSemaphoreCount);
  }

  VkPresentInfoKHR host_info = *present_info;
  host_info.waitSemaphoreCount = static_cast<uint32_t>(host_wait_sems.size());
  host_info.pWaitSemaphores = host_wait_sems.empty() ? nullptr : host_wait_sems.data();
  const VkResult res = fn(queue, &host_info);
  if (!any_lost) return res;
  // A frame that never reached its ANativeWindow is not reported as presented.
  if (present_info->pResults != nullptr) {
    for (uint32_t i = 0; i < present_info->swapchainCount; ++i) {
      if (lost[i]) present_info->pResults[i] = VK_ERROR_SURFACE_LOST_KHR;
    }
  }
  return res < 0 ? res : VK_ERROR_SURFACE_LOST_KHR;
}

}  // namespace gesher::bionic
