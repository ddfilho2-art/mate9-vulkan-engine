# Implementation plan and acceptance gates

The project advances by evidence gates. A later gate cannot be marked passed because an earlier one merely compiled. Testing is performed by the APK itself, not by games or emulators.

## Gate 0 — Android identity and app-UID access

The APK records build/firmware, Android API, ABI, kernel release, CPU, memory summary, EGL/GLES baseline and system graphics library paths.

It attempts O_RDONLY and O_RDWR open/close of /dev/mali0 as its own UID.

**Pass criteria:** Mate 9 MHA-AL00 / arm64 / Android API 28 is confirmed from runtime data and the APK UID can open the Kbase node. The factory graphics renderer is only a baseline.

## Gate 1 — Kbase UAPI and exact GPU identity

The native probe opens a fresh /dev/mali0 descriptor as the APK UID, negotiates the JM UAPI by requesting userspace version 0.0 (the kernel returns the version it implements), sends the documented context-flags handshake, asks GET_GPUPROPS for the serialized blob length with size=0, then allocates and reads the property blob. It records raw product ID, version status, major/minor GPU revision and the negotiated UAPI. The query path does not submit GPU jobs.

**Pass criteria:** the JM handshake and GPU-properties query both succeed, the property blob is structurally valid and identifying properties are present. Use the returned values to build the exact profile key. A shell-UID result is not a substitute.

If the JM handshake fails, do not try arbitrary ioctl numbers or CSF fallback on this expected G71 device. Preserve errno and investigate the exact vendor kernel/API. Do not chmod the node or weaken SELinux.

## Gate 2 — Import and load the candidate PanVK ICD

Import a pinned ARM64 Android/Bionic libvulkan_panfrost.so or a release ZIP containing it. The APK verifies ELF64/AArch64, file size and SHA-256 and stores it in private app storage. It then uses dlopen and the ICD entrypoints in the APK process, without changing Android's system loader or Vulkan HAL.

**Pass criteria:** the library loads, exports the ICD functions, creates an instance, enumerates the physical GPU and reports the expected G71 identity. Native dependencies and Android API 28 compatibility must be checked separately.

## Gate 3 — Vulkan compute and memory test

The built-in deterministic compute test creates a Vulkan device and compute queue, allocates/maps a host-visible storage buffer, builds a SPIR-V compute pipeline and dispatches a 1x1x1 workgroup 300 times, resetting and waiting on a fence for each submission. It waits for fences and reads the buffer back.

**Pass criteria:** all 300 submissions and fence waits succeed and the returned value is exactly 0x12345678. A Vulkan version string is not a pass.

## Gate 4 — Offscreen graphics pixel test

The built-in graphics test creates a 32x32 RGBA8 image, render pass, framebuffer and vertex/fragment pipeline. It draws a green triangle 100 times using sequential submissions of the completed command buffer, copies the final image to host-visible memory and checks a center pixel and a background pixel against known expected colors.

**Pass criteria:** center and outside pixels match within the defined tolerance. This confirms graphics pipeline execution without a window, game or emulator.

## Gate 5 — Android surface and swapchain

Add VK_KHR_android_surface / VK_KHR_swapchain creation against the app's own Surface, bounded presentation, resize/recreate, synchronization and clean shutdown.

**Pass criteria:** at least 300 bounded frames complete and the app can repeat startup/shutdown without device loss or stuck fences.

## Gate 6 — Stability and performance

Run 300 compute dispatches and 100 offscreen draws per cycle, then recreate the Vulkan instance/device and repeat the full test. Record process PSS/native-heap deltas and CPU+GPU wall timings. Record thermal/frequency information when available. Long thermal soak tests remain opt-in.

**Pass criteria:** no hang, GPU reset or app crash across both complete initialization/cleanup cycles; memory deltas are recorded for trend analysis and do not use a single-sample pass threshold.

## Gate 7 — Game runtime integration

Only after compute, offscreen graphics, surface presentation and stability pass:
- integrate PanVK into an isolated runtime;
- test DXVK/D3D9 then D3D10/11;
- investigate Wine/FEX compatibility separately;
- choose lightweight games only as supplemental compatibility tests.

Games and emulators are not acceptance tests for the driver. D3D12 is not an initial target.

## Build/release discipline

Every artifact must have:
- exact source revision and dirty-state record;
- Mesa revision / patch-set hash where applicable;
- NDK version, Android API target, compiler and build flags;
- output SHA-256 and ELF validation;
- device test matrix with PASS/FAIL/BLOCKED/SKIP/PENDING and raw TXT logs.

Never use "works" to describe an untested target. Use "builds", "loads", "enumerates", "computes", "renders offscreen", "presents" or "runs a game" according to the gate actually passed.
