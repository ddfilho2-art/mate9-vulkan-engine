#!/usr/bin/env python3
"""Harden the experimental Android AHardwareBuffer WSI port for the Mate 9.

This runs after android-wsi-ahb-swapchain.patch is applied. Every edit is
anchored and fail-closed so a changed Mesa source cannot be silently patched.
"""
from pathlib import Path
import sys

root = Path(sys.argv[1] if len(sys.argv) > 1 else "work/panvk")
wsi = root / "src/panfrost/vulkan/panvk_wsi.c"
source = wsi.read_text(encoding="utf-8")


def replace_once(old: str, new: str, label: str) -> None:
    global source
    count = source.count(old)
    if count != 1:
        raise SystemExit(f"{label}: expected exactly 1 match, found {count}")
    source = source.replace(old, new, 1)


old_support = """{
   *pSupported = VK_TRUE;
   return VK_SUCCESS;
}"""
new_support = """{
   *pSupported = queueFamilyIndex < 64 &&
                (wsi_device->queue_supports_blit & BITFIELD64_BIT(queueFamilyIndex)) != 0;
   return VK_SUCCESS;
}"""
# Anchor to the Android callback rather than replacing another generic function.
marker = "panvk_wsi_android_get_support("
start = source.find(marker)
if start < 0:
    raise SystemExit("Android surface-support callback not found")
brace = source.find(old_support, start)
if brace < 0:
    raise SystemExit("Android surface-support callback body not found")
source = source[:brace] + source[brace:].replace(old_support, new_support, 1)

old_usage = """.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                             VK_IMAGE_USAGE_SAMPLED_BIT,"""
new_usage = """.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT,"""
replace_once(old_usage, new_usage, "surface usage flags")

old_formats = """   static const VkSurfaceFormatKHR formats[] = {
      { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
      { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
      { VK_FORMAT_R8G8B8A8_SRGB,  VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   };"""
new_formats = """   /* The Android window copy path is explicitly RGBA_8888. Do not
    * advertise formats that the AHardwareBuffer allocation/copy path
    * does not implement yet. */
   static const VkSurfaceFormatKHR formats[] = {
      { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   };"""
count = source.count(old_formats)
if count != 2:
    raise SystemExit(f"surface format list: expected 2 matches, found {count}")
source = source.replace(old_formats, new_formats)

old_modes = """   static const VkPresentModeKHR modes[] = {
      VK_PRESENT_MODE_FIFO_KHR,
      VK_PRESENT_MODE_MAILBOX_KHR,
      VK_PRESENT_MODE_IMMEDIATE_KHR,
   };"""
new_modes = """   /* ANativeWindow BufferQueue provides FIFO semantics in this backend. */
   static const VkPresentModeKHR modes[] = {
      VK_PRESENT_MODE_FIFO_KHR,
   };"""
replace_once(old_modes, new_modes, "present modes")

old_present = """static VkResult
panvk_android_swapchain_queue_present(
   struct wsi_swapchain *swapchain,
   uint32_t image_index,
   uint64_t present_id,
   const VkPresentRegionKHR *damage)
{
   struct panvk_android_swapchain *chain = (struct panvk_android_swapchain *)swapchain;
   if (image_index >= chain->base.image_count)
      return VK_ERROR_OUT_OF_DATE_KHR;

   VK_FROM_HANDLE(vk_device, dev, swapchain->device);
   dev->dispatch_table.DeviceWaitIdle(swapchain->device);

   if (chain->window && chain->images[image_index].ahb) {
      ANativeWindow_Buffer win_buf;
      if (ANativeWindow_lock(chain->window, &win_buf, NULL) == 0) {
         void *ahb_data = NULL;
         AHardwareBuffer_Desc desc;
         AHardwareBuffer_describe(chain->images[image_index].ahb, &desc);
         if (AHardwareBuffer_lock(chain->images[image_index].ahb,
                                  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &ahb_data) == 0) {
            uint32_t copy_h = win_buf.height < (int)desc.height ? (uint32_t)win_buf.height : desc.height;
            uint32_t copy_w = win_buf.width < (int)desc.width ? (uint32_t)win_buf.width : desc.width;
            for (uint32_t y = 0; y < copy_h; y++) {
               memcpy((char *)win_buf.bits + y * win_buf.stride * 4,
                      (char *)ahb_data + y * desc.stride * 4,
                      copy_w * 4);
            }
            AHardwareBuffer_unlock(chain->images[image_index].ahb, NULL);
         }
         ANativeWindow_unlockAndPost(chain->window);
      }
   }

   chain->completed_present_id = MAX2(chain->completed_present_id, present_id);

   return VK_SUCCESS;
}"""
new_present = """static VkResult
panvk_android_swapchain_queue_present(
   struct wsi_swapchain *swapchain,
   uint32_t image_index,
   uint64_t present_id,
   const VkPresentRegionKHR *damage)
{
   (void)damage;
   struct panvk_android_swapchain *chain = (struct panvk_android_swapchain *)swapchain;
   if (image_index >= chain->base.image_count)
      return VK_ERROR_OUT_OF_DATE_KHR;
   if (!chain->window || !chain->images[image_index].ahb)
      return VK_ERROR_SURFACE_LOST_KHR;

   VK_FROM_HANDLE(vk_device, dev, swapchain->device);
   VkResult result = dev->dispatch_table.DeviceWaitIdle(swapchain->device);
   if (result != VK_SUCCESS)
      return result;

   ANativeWindow_Buffer win_buf = {0};
   if (ANativeWindow_lock(chain->window, &win_buf, NULL) != 0)
      return VK_ERROR_SURFACE_LOST_KHR;

   AHardwareBuffer_Desc desc = {0};
   AHardwareBuffer_describe(chain->images[image_index].ahb, &desc);
   if (desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
       win_buf.format != WINDOW_FORMAT_RGBA_8888 ||
       win_buf.bits == NULL || win_buf.width <= 0 || win_buf.height <= 0 ||
       win_buf.stride < win_buf.width ||
       (uint32_t)win_buf.width != desc.width ||
       (uint32_t)win_buf.height != desc.height ||
       desc.stride < desc.width) {
      result = VK_ERROR_OUT_OF_DATE_KHR;
      goto post_window_buffer;
   }

   void *ahb_data = NULL;
   if (AHardwareBuffer_lock(chain->images[image_index].ahb,
                            AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                            -1, NULL, &ahb_data) != 0) {
      result = VK_ERROR_MEMORY_MAP_FAILED;
      goto post_window_buffer;
   }
   if (ahb_data == NULL) {
      int release_fence_fd = -1;
      if (AHardwareBuffer_unlock(chain->images[image_index].ahb,
                                 &release_fence_fd) != 0)
         result = VK_ERROR_MEMORY_MAP_FAILED;
      if (release_fence_fd >= 0)
         close(release_fence_fd);
      result = VK_ERROR_MEMORY_MAP_FAILED;
      goto post_window_buffer;
   }

   for (uint32_t y = 0; y < desc.height; y++) {
      memcpy((uint8_t *)win_buf.bits + (size_t)y * (size_t)win_buf.stride * 4u,
             (const uint8_t *)ahb_data + (size_t)y * (size_t)desc.stride * 4u,
             (size_t)desc.width * 4u);
   }

   {
      int release_fence_fd = -1;
      if (AHardwareBuffer_unlock(chain->images[image_index].ahb,
                                 &release_fence_fd) != 0)
         result = VK_ERROR_MEMORY_MAP_FAILED;
      if (release_fence_fd >= 0)
         close(release_fence_fd);
   }

post_window_buffer:
   if (ANativeWindow_unlockAndPost(chain->window) != 0)
      return VK_ERROR_SURFACE_LOST_KHR;
   if (result != VK_SUCCESS)
      return result;

   chain->completed_present_id = MAX2(chain->completed_present_id, present_id);
   return VK_SUCCESS;
}"""
replace_once(old_present, new_present, "Android queue-present error handling")

old_create_count = """    VkResult result;
    uint32_t num_images = pCreateInfo->minImageCount < 2 ? 2 : pCreateInfo->minImageCount;
    if (num_images > 4) num_images = 4;
"""
new_create_count = """    VkResult result;
    const VkImageUsageFlags supported_usage =
       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (pCreateInfo->imageFormat != VK_FORMAT_R8G8B8A8_UNORM ||
        pCreateInfo->imageArrayLayers != 1 ||
        pCreateInfo->imageSharingMode != VK_SHARING_MODE_EXCLUSIVE ||
        pCreateInfo->minImageCount < 2 || pCreateInfo->minImageCount > 4 ||
        pCreateInfo->imageUsage == 0 ||
        (pCreateInfo->imageUsage & ~supported_usage) != 0 ||
        pCreateInfo->presentMode != VK_PRESENT_MODE_FIFO_KHR ||
        pCreateInfo->preTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
        !(pCreateInfo->compositeAlpha &
          (VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)) ||
        pCreateInfo->imageExtent.width == 0 || pCreateInfo->imageExtent.height == 0 ||
        pCreateInfo->imageExtent.width > 4096 || pCreateInfo->imageExtent.height > 4096)
       return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t num_images = pCreateInfo->minImageCount;
"""
replace_once(old_create_count, new_create_count, "swapchain create-info validation")

old_image_init = """   chain->base.image_count = num_images;
   chain->next_image = 0;"""
new_image_init = """   chain->base.image_count = num_images;
   /* wsi_swapchain_init()/wsi_create_image() normally establish these
    * sentinel values. This Android AHB backend builds the images manually,
    * so initialize the FD fields explicitly to prevent fd 0 being mistaken
    * for an exported dma-buf or explicit-sync fence. */
#ifndef _WIN32
   for (uint32_t i = 0; i < num_images; i++) {
      chain->images[i].base.dma_buf_fd = -1;
      for (uint32_t j = 0; j < WSI_ES_COUNT; j++)
         chain->images[i].base.explicit_sync[j].fd = -1;
   }
#endif
   chain->next_image = 0;"""
replace_once(old_image_init, new_image_init, "WSI image FD sentinel initialization")

replace_once("    chain->base.alloc = *pAllocator;",
             "    chain->base.alloc = pAllocator ? *pAllocator : dev->alloc;",
             "optional allocation callbacks")

old_window = """   VkIcdSurfaceAndroid *android_surface = (VkIcdSurfaceAndroid *)surface;
   chain->window = android_surface->window;
   if (chain->window) {
      ANativeWindow_setBuffersGeometry(chain->window,
                                       pCreateInfo->imageExtent.width,
                                       pCreateInfo->imageExtent.height,
                                       WINDOW_FORMAT_RGBA_8888);
   }
"""
new_window = """   VkIcdSurfaceAndroid *android_surface = (VkIcdSurfaceAndroid *)surface;
   chain->window = android_surface->window;
   if (!chain->window) {
      panvk_android_swapchain_destroy(&chain->base, pAllocator);
      return VK_ERROR_SURFACE_LOST_KHR;
   }
   ANativeWindow_acquire(chain->window);
   if (ANativeWindow_setBuffersGeometry(chain->window,
                                        pCreateInfo->imageExtent.width,
                                        pCreateInfo->imageExtent.height,
                                        WINDOW_FORMAT_RGBA_8888) != 0) {
      panvk_android_swapchain_destroy(&chain->base, pAllocator);
      return VK_ERROR_SURFACE_LOST_KHR;
   }
"""
replace_once(old_window, new_window, "swapchain native-window ownership")

old_memory_bits = """      uint32_t chosen_mi = 0;
      for (uint32_t m = 0; m < 32; m++) {
         if (ahb_props.memoryTypeBits & (1u << m)) {
            chosen_mi = m;
            break;
         }
      }
"""
new_memory_bits = """      VkMemoryRequirements image_requirements = {0};
      dev->dispatch_table.GetImageMemoryRequirements(
         device, chain->images[i].base.image, &image_requirements);
      const uint32_t compatible_memory_types =
         ahb_props.memoryTypeBits & image_requirements.memoryTypeBits;
      uint32_t chosen_mi = UINT32_MAX;
      for (uint32_t m = 0; m < 32; m++) {
         if (compatible_memory_types & (1u << m)) {
            chosen_mi = m;
            break;
         }
      }
      if (chosen_mi == UINT32_MAX ||
          ahb_props.allocationSize < image_requirements.size) {
         panvk_android_swapchain_destroy(&chain->base, pAllocator);
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      }
"""
replace_once(old_memory_bits, new_memory_bits, "AHB/image memory-type intersection")

old_destroy_ahb = """      if (chain->images[i].ahb)
         AHardwareBuffer_release(chain->images[i].ahb);
   }

   wsi_swapchain_finish(&chain->base);"""
new_destroy_ahb = """      if (chain->images[i].ahb)
         AHardwareBuffer_release(chain->images[i].ahb);
   }
   if (chain->window)
      ANativeWindow_release(chain->window);

   wsi_swapchain_finish(&chain->base);"""
replace_once(old_destroy_ahb, new_destroy_ahb, "swapchain native-window release")

old_kbase_wsi = """   if (pan_kmod_dev_is_kbase(physical_device->kmod.dev)) {
#if !DETECT_OS_ANDROID
      physical_device->wsi_device.x11_sw_fallback = true;
#endif
      physical_device->wsi_device.wl_sw_fallback = true;
   }"""
new_kbase_wsi = """   if (pan_kmod_dev_is_kbase(physical_device->kmod.dev)) {
#if !DETECT_OS_ANDROID
      physical_device->wsi_device.x11_sw_fallback = true;
#endif
      physical_device->wsi_device.wl_sw_fallback = true;
      /* Keep WSI's empty synchronization submits on the real Kbase queue.
       * The Android backend waits for device idle before copying AHB pixels
       * to ANativeWindow, so presentation must preserve queue ordering. */
      physical_device->wsi_device.disable_unordered_submits = true;
   }"""
replace_once(old_kbase_wsi, new_kbase_wsi, "Kbase ordered WSI submits")

wsi.write_text(source, encoding="utf-8")
print("Hardened Android WSI: RGBA8/FIFO-only, truthful usage, AHB memory intersection,")
print("checked window/lock/post errors, owned ANativeWindow reference, ordered Kbase submits.")
