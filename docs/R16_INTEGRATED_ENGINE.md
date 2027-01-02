# R16 — Integrated Engine and Production Memory Audit

Branch: `bringup/mate9-r16-integrated-engine`  
Base: approved R15 depth-testing snapshot  
Target: Huawei Mate 9 MHA-AL00, Android 9 / API 28, Mali-G71 MP8, Kbase JM UAPI 11.10.

## Why this release exists

R10–R15 proved real Vulkan swapchain operations, graphics pipeline execution, texture sampling, GPU readback, alpha blending and depth testing. R16 stops treating these as separate user-facing micro-tests. One integrated battery now runs the existing core/memory battery and then the alpha/depth graphics regressions.

R13, R14.1 and R15 branches and APKs remain immutable reference points. R16 has its own application ID suffix: `.surfaceprobe.r16integrated`.

## Integrated handset battery

The single R16 battery performs:

1. Android/Kbase identity and app-UID access checks.
2. Two PanVK initialization cycles, each with 300 compute dispatch/fence cycles, 100 offscreen graphics/fence cycles and ordinary-image clear/readback.
3. Three AHardwareBuffer image allocation/import/GPU-access cycles.
4. AHB BLOB / GPU_DATA_BUFFER bidirectional GPU access for 64 KiB, 256 KiB and 1 MiB allocations.
5. PanVK-owned DMA-BUF export stress (4 sizes × 3 lifecycles per AHB probe invocation), including GPU write/readback and teardown.
6. Android Surface/BufferQueue and WSI capability checks.
7. R14 alpha-blending regression: eight exact pixel checks plus 500 acquire/draw/submit/present frames.
8. R15 depth-testing regression: three exact depth/occlusion pixel checks plus 500 acquire/draw/submit/present frames.

The AHB memory audit now uses `PANVK_DEBUG=startup`, without `trace` or `cs`. Those flags force a synchronous traced Kbase path and are not suitable as the only evidence for normal production submission. The report prints the effective mode.

## Driver-side memory safety change

The Android 28 PanVK build patch now fails closed when the imported DMA-BUF cannot be verified:

- `MEM_QUERY_COMMIT_SIZE` is queried using the GPU VA returned by `mmap`, not the import cookie.
- If the query fails, import is aborted.
- If committed pages are zero, `STICKY_RESOURCE_MAP` must succeed.
- The post-map query must succeed and report committed pages.
- If sticky mapping or its verification fails, the sticky mapping is unwound where possible, the anchor mapping is released, and the import is rejected rather than continuing with an unverified mapping.
- Successful imports record whether sticky mapping was actually used.

The allocator/heap and `own=1` diagnostics already present in the build script remain enabled. A handset PASS still requires the resulting Mesa log to show the actual allocator source, discovered ION heap IDs (when ION is used), `KBASE_PLACEABLE available=1`, and `own=1 MEM_IMPORT result=PASS`. Vulkan export success alone is not accepted as proof of the internal path.

## Important boundaries

- This release does not alter Huawei's system Vulkan/EGL driver, kernel, bootloader, or SELinux.
- The custom WSI backend still copies AHardwareBuffer pixels through CPU to ANativeWindow. It is not zero-copy.
- The R16 graphics regression does not implement Android loader integration or prove compatibility with Winlator, DXVK, Wine, or games.
- The R16 app does not yet claim cross-logical-device DMA-BUF reimport or a 100-cycle reuse test of the same AHardwareBuffer.
- Bifrost 4-GB executable-VA enforcement and constant-color blend factors remain separate driver-level work. R14.1 proves SRC_ALPHA / ONE_MINUS_SRC_ALPHA only.

## Acceptance

Build success is not handset success. R16 is accepted on the Mate 9 only when the one integrated TXT report demonstrates:

- no device-lost, hang, or Kbase job fault;
- successful core compute and offscreen graphics in both initialization cycles;
- memory results classified separately as PASS / FAIL / BLOCKED, with allocator/own=1/sticky evidence;
- exact alpha and depth pixel readback results;
- 500/500 frame completion in both alpha and depth WSI regressions;
- driver SHA-256 and package suffix recorded.

A missing prerequisite is BLOCKED, never silently promoted to PASS. Preserve the report and Mesa log for review before selecting the next architecture milestone.
