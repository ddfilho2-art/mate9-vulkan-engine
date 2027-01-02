# R17 — Integrated Stability and Same-AHB Reimport

Branch: `bringup/mate9-r17-integrated-stability`  
Base: `bringup/mate9-r16-integrated-engine` (R16 handset-accepted snapshot)  
Target: Huawei Mate 9 MHA-AL00, Android 9 / API 28, Mali-G71 MP8, Kbase JM UAPI 11.10.

## Scope

R17 preserves the R16 compute, AHB/BLOB, PanVK-owned DMA-BUF, alpha-blending, depth-readback and graphics-presentation battery. It adds a 100-cycle reimport gate around each AHB allocation and instruments the executable BO address path used when the kernel rejects MEM_EXEC_INIT.

Application package suffix: `.surfaceprobe.r17integrated`. R16 remains unchanged.

## Same-object reimport

For each of the three existing RGBA8 AHB allocations, R17 performs 100 fresh Vulkan import lifecycles against the **same AHardwareBuffer object**:

- query AHB properties;
- create a fresh external-memory VkImage;
- create a dedicated VkDeviceMemory import for that same AHB;
- bind the memory;
- destroy the VkImage and free the imported VkDeviceMemory before the next cycle.

At cycles 1, 25, 50, 75 and 100, the same AHB is reused for five GPU color clears. Each checkpoint checks every pixel in an ordinary Vulkan staging buffer and through direct AHardwareBuffer CPU readback. Expected totals: 300 import/bind/teardown lifecycles and 15 GPU/readback checkpoints across three AHB allocations.

A missing prerequisite is BLOCKED, never PASS.

## Executable VA observation

The PanVK build script emits one `Mate9 EXEC_VA` log per GPU-executable BO, including path (`EXEC_ZONE` or `SAME_VA`), GPU VA, allocation size and the high 32-bit / 4-GiB region identifier.

This is instrumentation only: it does not relocate memory, override the kernel response or claim to fix `MEM_EXEC_INIT`. A single region in captured logs is useful evidence, not a guarantee for future allocations. If the ioctl remains rejected with errno 25, the report says SAME_VA remains the fallback.

## Retained regressions

- Two PanVK initialization cycles, each with 300 compute dispatch/fence cycles and 100 offscreen graphics/fence cycles.
- Three AHB RGBA image cycles, three BLOB sizes (64 KiB, 256 KiB, 1 MiB) per cycle and PanVK-owned DMA-BUF export stress.
- R14 alpha blending: eight numerical pixel checks and 500 successful presentations.
- R15 depth testing: three numerical pixel checks and 500 successful presentations.
- Driver SHA-256 and application/package identity.

## Explicit boundaries

- No changes to Huawei system Vulkan/EGL libraries, kernel, firmware, bootloader or SELinux.
- No claim of Android Vulkan loader integration or zero-copy WSI. The tested presentation path still copies AHardwareBuffer pixels through CPU to ANativeWindow.
- Constant-color blend factors and explicit `oldSwapchain` recreation after resize/pause/resume remain pending.
- R17 executable VA output is observational; it does not resolve a rejected Kbase MEM_EXEC_INIT ioctl.

## Handset acceptance

Accept R17 only when one TXT report shows both core PanVK cycles, all three 100/100 same-AHB reimport tests, all 15 GPU/readback checkpoints, all AHB BLOB and raw/owned DMA-BUF gates, R14/R15 numerical readback and 500/500 presentation, and one observed executable 4-GiB region without device-lost, hang or Kbase job fault.
