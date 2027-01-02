# Mate 9 Vulkan Engine — R18

Branch: `bringup/mate9-r18-constant-blend-swapchain`  
Base: R17 handset-accepted baseline `e8c3e259f0a6729d5f45e02132681c96ea131ed8`  
Target: Huawei Mate 9 MHA-AL00, Android 9 / API 28, Mali-G71 MC8, Kbase JM UAPI 11.10.  
Application ID: `com.ddfilho2.mate9vulkan.surfaceprobe.r18constantblend`.

## R18 objective

Preserve every R17 integrated acceptance gate, add numeric validation for Vulkan constant-color blend factors, and exercise swapchain replacement through `VkSwapchainCreateInfoKHR.oldSwapchain`.

R17 source and installed APK remain unchanged. The PanVK ICD binary is unchanged in this step; the R17 API 28 ARM64 ICD is imported into the R18 app's private storage.

## New test A — constant-color blending

The existing R14 alpha blend test remains intact. Two additional graphics pipelines are created for an offscreen render pass:

1. Source color factor `VK_BLEND_FACTOR_CONSTANT_COLOR`, destination color factor `VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR`; alpha factors use `CONSTANT_ALPHA` and `ONE_MINUS_CONSTANT_ALPHA`.
2. The inverse direction: `ONE_MINUS_CONSTANT_COLOR` / `CONSTANT_COLOR`, and the corresponding inverse alpha factors.

Both use static `blendConstants=(0.25, 0.50, 0.75, 0.25)`. The destination attachment is explicitly cleared to non-zero RGBA `(64,96,128,192)`; this is essential because a zero destination would not test the destination blend factor.

For each pipeline, the test samples the existing four texture quadrants and four checker-marker texels. CPU reference values are computed from the Vulkan blend equation, source texel values, the known 0.5 source alpha, the clear color, and the constant factors.

Acceptance:
- 8/8 pixel checks for each factor direction.
- Tolerance is 2/255 per channel.
- Both directions must pass (16/16 total).
- The original R14 8/8 test and its 500/500 presentation counters must still pass.

## New test B — swapchain replacement with oldSwapchain

The R15 depth/presentation path now creates an initial swapchain and then performs two successive replacements on the same live `VkSurfaceKHR` and current extent:

- call `vkCreateSwapchainKHR` with `oldSwapchain` pointing to the currently active swapchain;
- Vulkan retires the old swapchain as part of that call, even if creation of the replacement fails; on success, the application destroys the retired handle before acquiring images from the replacement;
- if replacement creation fails, the integrated test stops and cleanup destroys the retired old handle rather than attempting further acquisition;
- continue image enumeration, view/framebuffer creation, depth readback and 500-frame presentation on the final replacement.

Acceptance:
- both `oldSwapchain` replacement calls return `VK_SUCCESS` and non-null handles;
- retired swapchains are destroyed before any image acquisition from the replacement;
- the final replacement provides valid images and retains the 500/500 R15 presentation/depth checks.

**Scope boundary:** this validates `oldSwapchain` handoff and retirement at the same Surface and resolution. It does not yet prove recreation after a real Surface size change, Activity pause/resume, Surface destruction/recreation, or zero-copy Android WSI. Those remain separate follow-up work.

## Preserved R17 gates

- Kbase JM UAPI 11.10 and GET_GPUPROPS.
- Two full PanVK core initialization/cleanup cycles.
- Normal-image clear control.
- Three AHB RGBA cycles; 3 × 100 same-object AHB reimports and all 15 checkpoints.
- AHB BLOB sizes 64 KiB / 256 KiB / 1 MiB.
- PanVK-owned and raw DMA-BUF controls.
- R17 executable-VA observation.
- R14 alpha blend and R15 depth correctness.
- 300-frame Android Surface CPU-copy BufferQueue test.

## Known limitations carried forward

- `MEM_EXEC_INIT` still returns `err=25`; the driver uses the `SAME_VA` fallback. R18 does not claim to fix this.
- EXEC_VA region auditing is observational only.
- PanVK reports no Android gralloc hardware module and unknown Huawei native-handle layout; the current path uses fallback behavior.
- Tested presentation still copies AHardwareBuffer pixels through CPU to `ANativeWindow`; no zero-copy or system-loader integration is claimed.
- R18 does not modify Huawei `/vendor`, `/system`, kernel, firmware, bootloader, SELinux or system Vulkan/EGL libraries.
- No root is required.

## Required handset report

One TXT report from the R18 integrated battery must show:

- `R18 CONSTANT BLEND CASE 1: pass=8 fail=0 total=8`
- `R18 CONSTANT BLEND CASE 2: pass=8 fail=0 total=8`
- `R18 CONSTANT BLEND ACCEPTANCE: PASS`
- `R18 SWAPCHAIN RECREATE: PASS`
- `R15 DEPTH PIXEL VALIDATION: pass=3 fail=0 total=3`
- 500/500 presentation counters.
- all R17 criteria still passing.
- no device-lost, Kbase job fault or hang.

The integrated final line must be `R18 INTEGRATED ACCEPTANCE: PASS`. Build success alone is not handset acceptance.

## Recommended next work after R18

1. Test actual Surface resize and Activity pause/resume with explicit Surface lifecycle state, avoiding calls on an invalid `ANativeWindow`.
2. Revisit Android gralloc/HAL integration and fence synchronization, while keeping any private Android/VNDK entrypoints fail-closed and runtime-resolved.
3. Investigate `MEM_EXEC_INIT` rejection from the precise ioctl contract and kernel response; do not assume errno 25 means one particular root cause without checking the Kbase kernel source/version.
4. Add a thermal soak and frame-time/FPS measurement with clearly separated GPU, CPU-copy and presentation timing.
