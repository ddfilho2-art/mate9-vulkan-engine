# Independent Vulkan self-test suite

The engine must be testable without games, emulators, Wine, DXVK or third-party benchmarks. This suite is the primary technical acceptance path.

## Test principle

The APK imports one ARM64 PanVK ICD into its private app storage and invokes the ICD entry points directly. It never replaces Android's Vulkan HAL, global loader configuration, vendor libraries, system properties, SELinux policy or device-node permissions.

The report records the APK UID, imported driver SHA-256, raw Vulkan/Kbase responses, timing and per-stage status. Android's factory Vulkan/EGL driver is a baseline only; it cannot count as a PanVK pass.

## Implemented checks

| Stage | Operation | Acceptance evidence |
|---|---|---|
| A0 | Confirm Android API and arm64-v8a ABI | API >= 28 and ARM64 |
| A1 | Open /dev/mali0 as the APK UID | O_RDONLY and O_RDWR open/close; errno when denied |
| A2 | Kbase JM VERSION_CHECK | Negotiated JM UAPI version; requests version 0.0 to query the kernel implementation |
| A3 | Kbase SET_FLAGS + GET_GPUPROPS | Documented query handshake; raw product ID, version status, major/minor GPU revision |
| A4 | Import driver file or release ZIP | ELF64, little-endian AArch64, size and SHA-256; stored in private app storage |
| B0 | dlopen the imported ICD | Android linker accepts the library in the APK process |
| B1 | Resolve vk_icdGetInstanceProcAddr and negotiate ICD interface | Required entry point and negotiated interface version |
| B2 | vkCreateInstance | VK_SUCCESS |
| B3 | vkEnumeratePhysicalDevices | At least one physical device; record name, vendor/device ID, API and driver version |
| B4 | Query memory, queue families, features, extensions and RGBA8 format | Raw limits/flags recorded; compute-capable queue required |
| C0 | vkCreateDevice and retrieve queue | VK_SUCCESS and non-null compute queue |
| C1 | Create/bind/map a storage buffer | HOST_VISIBLE memory type and successful map |
| C2 | Create SPIR-V compute shader module and pipeline | VK_SUCCESS |
| C3 | Submit a 1x1x1 compute dispatch 300 times | 300 successful queue submissions and fence completions |
| C4 | Read back GPU-written value | Exact 0x12345678, not merely a successful API call |
| D0 | Create 32x32 RGBA8 offscreen image, view, render pass and framebuffer | Vulkan image/render-target resources created |
| D1 | Create vertex/fragment graphics pipeline and submit the offscreen triangle 100 times | 100 successful graphics queue submissions and fence completions |
| D2 | Copy offscreen image to host-visible buffer and inspect pixels | Center approx RGBA(26,204,51,255), outside RGBA(0,0,0,255) |

The Kbase identity query follows the Arm Kbase JM UAPI sequence: version negotiation (userspace version 0.0 requests the kernel's implementation value), context flags, a zero-size GPU-property length query, then allocation and retrieval of the serialized property blob. It does not submit a job or modify node permissions. The property response is parsed as the documented key/size/value stream. The result is still treated as a probe, not as proof that the PanVK driver accepts that exact kernel ABI.

The compute shader writes one 32-bit constant into a Vulkan storage buffer. The app submits the dispatch 300 times, waits for a fence after every submission, invalidates non-coherent host memory when needed and compares the exact CPU readback. This exercises the shader compiler, descriptor binding, pipeline creation, command recording, Kbase queue submission, memory visibility and synchronization.

The offscreen graphics test submits the same small green triangle 100 times into a 32x32 RGBA8 image, waiting for each fence before the next submission. It then copies the final image into a host-visible buffer and compares one pixel inside the triangle and one outside it. This proves a real graphics pipeline and pixel output without requiring an Android window, a game or an emulator.

**Implementation status is not device test status:** these checks are in the APK source, but they remain pending on the actual Mate 9 until the APK is installed, a matching PanVK binary is imported and a TXT report confirms the results.

## Next implementation gates

| Stage | Test | Required evidence |
|---|---|---|
| E0 | Android surface/swapchain | VK_KHR_android_surface and VK_KHR_swapchain created against app Surface |
| E1 | Present/resize/recreate | At least 300 bounded frames, resize/recreate, acquire/present sync and clean shutdown |
| F0 | Extended offscreen synchronization | 300 compute and 100 graphics fence completions in each of two full initialization/cleanup cycles |
| F1 | Stability and reinitialization | Two complete instance/device create-test-destroy cycles; record PSS/native heap and CPU+GPU wall time, with no device lost or hang |
| G0 | Performance baseline | GPU command time, CPU submission time, frame time, throughput, memory and thermals where available |

Offscreen rendering and on-screen presentation are separate gates. Passing the offscreen triangle does not prove Android swapchain presentation.

## Result semantics

- **PASS:** the named operation completed and its output matched the acceptance condition.
- **FAIL:** the test ran and the API returned an error or the output was incorrect.
- **BLOCKED:** a prerequisite is absent, such as no imported ICD or Kbase access denied.
- **SKIP:** optional functionality is not advertised by this exact driver/device profile.
- **PENDING:** that test implementation is not yet included in the APK.

The report must not turn BLOCKED, SKIP or PENDING into PASS. It is saved as a TXT file directly from the phone.

## Safety limits

- The Kbase identity probe uses only documented JM version, context-flags and GPU-properties ioctls. It does not submit work or write arbitrary bytes to /dev/mali0.
- Vulkan compute and graphics tests use the imported PanVK ICD, which may naturally submit bounded GPU work through Kbase.
- GPU workloads are tiny and bounded; the compute probe is ten dispatches and the triangle is 32x32 pixels.
- No thermal soak or long-running performance test runs automatically.
- The driver is loaded only in the app's own process.
- A failure must not alter or disable the original Huawei graphics stack.


## R7 — PanVK-owned DMA-BUF repeat / size stress

The R7 APK preserves all R6 checks and expands the own-export battery into a bounded lifecycle matrix:

- Four allocation sizes: 64 KiB, 256 KiB, 1 MiB and 4 MiB.
- Three repetitions per size, in a fixed order: 12 independent Vulkan device/allocation/export/test/teardown cycles.
- Every case requests `VkExportMemoryAllocateInfo(DMA_BUF)`, obtains a fresh FD with `vkGetMemoryFdKHR`, binds the PanVK-owned buffer, verifies GPU fill through an ordinary Vulkan staging buffer, and verifies CPU write → GPU copy → staging readback when the selected exportable memory is host-visible.
- Every case destroys its Vulkan resources and closes its exported FD before the next case. The workload is bounded and is not a thermal soak.
- Acceptance requires 12/12 PASS. BLOCKED and SKIP are not silently promoted to PASS.

This round measures repeatability of the already-proven same-device own-allocation path and catches failures that appear only after repeated device/FD allocation and teardown. It does **not** claim cross-device DMA-BUF import, Android gralloc integration, or Vulkan WSI; those remain separate gates.


## R8 — Android WSI capability audit

The R8 APK adds an app-process audit against the imported PanVK ICD and the live Android SurfaceView.

The audit enumerates the ICD's instance and device extensions. When VK_KHR_surface and VK_KHR_android_surface are both advertised, it attempts to create a real VkSurfaceKHR, then queries presentation support for graphics queue families, surface capabilities, formats and present modes. It also checks VK_KHR_swapchain, creates a device with that extension when the prerequisites are satisfied, and resolves the swapchain function set.

This gate does not create a swapchain, acquire images, render to a swapchain image or call vkQueuePresentKHR. These are the next gate only after the direct ICD demonstrates the required WSI path.

The current API 28 PanVK build sets GRALLOC=0; the local libhardware / libsync fallbacks return ENOSYS. A successful offscreen or CPU-copy Surface test must not be interpreted as proof of Vulkan WSI. The R8 result must identify missing extensions or functions explicitly.

The R8 APK is side-by-side (.surfaceprobe.r8wsi) and retains the existing R7 stress/report controls. Run the integrated battery to get the full memory/runtime/Surface/WSI picture, or use the dedicated R8 WSI audit button to repeat only the capability check.
