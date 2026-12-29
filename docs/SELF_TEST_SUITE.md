# Independent Vulkan self-test suite

The engine must be testable without games, emulators, Wine, DXVK or third-party benchmarks. This suite is the primary technical acceptance path.

## Test principle

The test app imports a specific ARM64 PanVK ICD into its private app storage and invokes the ICD entry points directly. It does not change Android's Vulkan HAL, global loader configuration, vendor driver files, system properties, SELinux policy or device-node permissions.

The test report records the imported driver SHA-256 and the exact app UID. A test against Android's factory Vulkan/GLES driver is a **baseline only** and must never be counted as a PanVK pass.

## Implemented native checks

| Stage | Operation | Acceptance evidence |
|---|---|---|
| A0 | Confirm Android API and arm64-v8a app ABI | API >= 28 and ARM64 |
| A1 | Open /dev/mali0 as the APK UID, O_RDONLY and O_RDWR | Both open/close results and errno/error |
| A2 | Import driver file | ELF64, little-endian AArch64, file size and SHA-256 |
| B0 | dlopen the imported ICD | Native linker accepts the library in the APK process |
| B1 | Resolve vk_icdGetInstanceProcAddr and negotiate loader interface | Required ICD entry point and negotiated interface version |
| B2 | vkCreateInstance | VK_SUCCESS |
| B3 | vkEnumeratePhysicalDevices | At least one physical device; record name, vendor/device ID, API and driver version |
| B4 | Query memory, queue families, features and RGBA8 format | Raw limits/flags recorded; compute-capable queue required |
| C0 | vkCreateDevice and retrieve queue | VK_SUCCESS and non-null compute queue |
| C1 | Create/bind/map a storage buffer | HOST_VISIBLE memory type and successful map |
| C2 | Create SPIR-V shader module and compute pipeline | VK_SUCCESS |
| C3 | Record and submit a 1x1x1 compute dispatch | Successful command-buffer recording, QueueSubmit and fence |
| C4 | Read back GPU-written value | Exact 0x12345678, not merely a successful API call |

The compute workload is intentionally deterministic. The shader writes one 32-bit constant into a Vulkan storage buffer. The app verifies that exact value on the CPU after GPU completion. This exercises the shader compiler, pipeline creation, descriptor binding, command recording, Kbase queue submission, memory visibility and synchronization.

## Next implementation gates

| Stage | Test | Required evidence |
|---|---|---|
| D0 | Offscreen RGBA8 render target | Image allocation, view/framebuffer and render pass |
| D1 | Real triangle draw | Vertex/fragment shaders, graphics pipeline, draw command |
| D2 | Pixel readback | Center pixel matches expected triangle color; outside pixel remains background |
| E0 | Android surface/swapchain | VK_KHR_android_surface and VK_KHR_swapchain created against app Surface |
| E1 | Present/resize/recreate | At least 300 bounded frames, resize/recreate, acquire/present sync and clean shutdown |
| F0 | Synchronization | Fences, binary semaphores, timeline where advertised, queue idle |
| F1 | Stability soak | 10/100/300 repeated dispatches, second initialization, no device lost or hang |
| G0 | Performance baseline | GPU command time, CPU submission time, frame time, throughput, memory and thermals where available |

D0-D2 and E0-E1 are separate gates. A passing compute shader does not prove graphics rendering or window presentation.

## Result semantics

- **PASS:** the named operation completed and its output matched the acceptance condition.
- **FAIL:** the test ran and the API returned an error or the output was incorrect.
- **BLOCKED:** a prerequisite is absent, such as no imported ICD or Kbase access denied.
- **SKIP:** optional functionality is not advertised by this exact driver/device profile.
- **PENDING:** that test implementation is not yet included in the app build.

The summary must not turn BLOCKED, SKIP or PENDING into PASS. The app saves the full report as a TXT file for review.

## Safety limits

- No test writes arbitrary data to /dev/mali0 or issues undocumented Kbase ioctls.
- GPU workloads are tiny, bounded and time-limited.
- No thermal soak or long-running performance test runs automatically.
- The driver is loaded only in the app's own process.
- A failure must not alter or disable the original Huawei graphics stack.
