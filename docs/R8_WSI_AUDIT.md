# R8 — Android WSI capability audit

Package: com.ddfilho2.mate9vulkan.surfaceprobe.r8wsi

## What it checks

- The imported PanVK ICD's VK_KHR_surface and VK_KHR_android_surface instance extensions.
- Creation of a real VkSurfaceKHR from the APK's visible SurfaceView, when the extension pair is present.
- Graphics-queue presentation support for that surface.
- Surface capabilities, supported formats, and present modes.
- The ICD's VK_KHR_swapchain device extension and the device-level create/destroy/images/acquire/present entrypoints.

## What it does not do

This build does not create a VkSwapchainKHR, acquire swapchain images, render to a swapchain image or call vkQueuePresentKHR. It is a capability gate. Actual presentation is a later gate and must be independently verified.

## How to run

1. Keep the R7 APK installed as the baseline; R8 uses a separate package identifier.
2. Install the R8 APK and import the same API 28 / ARM64 PanVK driver file that passed R7.
3. Keep the app in the foreground until the SurfaceView is visible.
4. Run BATERIA COMPLETA for the integrated report, or use R8: auditar WSI Vulkan Android to run only this audit.
5. Save 00_RESUMO_MATE9_VULKAN.txt first. The full TXT or split ZIP retains the detailed extension and Vulkan-call results.

## Outcome meanings

- PASS: real VkSurfaceKHR and queue presentation support were queried, and the swapchain entrypoint set was resolved.
- BLOCKED: the direct ICD does not advertise or cannot reach one or more prerequisites. The report names the missing part.
- FAIL: an advertised WSI operation returned an unexpected error or a required function was missing.
- Swapchain creation and frame presentation remain PENDING for every R8 audit result.

The current driver build uses GRALLOC=0 and local hardware/sync stubs that return ENOSYS. The audit intentionally measures the actual device ICD rather than assuming that the CPU-copy Surface bridge implies Vulkan WSI.
