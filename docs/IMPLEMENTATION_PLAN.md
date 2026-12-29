# Implementation plan and acceptance gates

The project advances by evidence gates. A later gate cannot be marked passed because an earlier one merely compiled.

## Gate 0 — Handset identity and read-only inventory

**Status:** waiting for the first ADB report.

Collect:
- model / product / board properties, build fingerprint, Android API and ABI;
- kernel release and CPU architecture;
- memory summary;
- SurfaceFlinger renderer / EGL strings and Android Vulkan feature declarations;
- Kbase module presence, /dev/mali0 metadata, SELinux label and shell-UID read/write-openability indicators;
- candidate system Vulkan / Mali library paths.

**Pass criteria:** report identifies an arm64 Mate 9 on API 28 and confirms the GPU and Kbase node by runtime evidence. Differences from the public specification are documented, not overridden.

## Gate 1 — Kbase profile identification

Run a purpose-built non-root probe from a normal app process. It must:
- report its own UID;
- attempt an O_RDONLY and O_RDWR open of /dev/mali0 (no writes);
- report errno on failure;
- use only documented query/version ioctls from the exact Kbase UAPI header revision;
- identify GPU ID, product/revision, JM/CSF frontend, UAPI and relevant memory/core properties.

**Pass criteria:** app-UID open succeeds and the driver profile tuple is complete. An ADB shell result is not a substitute. If open is denied, stop the PanVK integration path and investigate only supported, non-root options; do not chmod the node or weaken SELinux.

## Gate 2 — Build and load the candidate PanVK ICD

Pin the complete source commit and toolchain. Produce an ARM64 Android/Bionic library with:
- verified ELF64 / AArch64;
- no glibc or X11 dependency;
- required ICD loader exports;
- Android API compatibility checked against API 28;
- a source manifest, build manifest and SHA-256.

**Pass criteria:** the target APK process loads the ICD and enumerates a physical device without linker errors, Kbase ioctl failures or GPU faults. Record the reported device name, driverInfo, Vulkan API version and extensions.

## Gate 3 — Independent Vulkan self-test suite

Run the app's direct-ICD test harness, without a game or emulator:
1. load the exact imported PanVK ICD and verify its SHA-256 / ELF dependencies;
2. negotiate ICD interface and create a Vulkan instance;
3. enumerate the physical GPU and record device ID, API, driver, features, extensions, queue and memory limits;
4. create a logical device and compute-capable queue;
5. allocate, bind and map host-visible storage memory;
6. compile/load a deterministic SPIR-V compute shader, create its descriptor and pipeline;
7. submit a 1x1x1 compute dispatch, wait for a fence and verify the exact 0x12345678 readback.

**Pass criteria:** all implemented checks report PASS and the output matches exactly. A Vulkan version string alone is not a pass. The factory Android Vulkan driver is never counted as a PanVK pass.

## Gate 4 — Offscreen graphics and presentation

1. RGBA8 offscreen render target, render pass and framebuffer;
2. real vertex + fragment shader pipeline and triangle draw;
3. image-to-buffer readback with expected inside/outside pixels;
4. Android surface and swapchain creation;
5. bounded present loop (at least 300 frames), resize/recreate and clean shutdown.

**Pass criteria:** exact pixel validation, stable acquire/submit/present synchronization and clean repeated startup/shutdown.

## Gate 5 — Stability and resource behavior

Run bounded 10/100/300 iteration submissions, reinitialize the device and record device-lost errors, crashes, memory allocation failures, CPU/GPU timing and thermals where available. No long thermal soak runs automatically.

**Pass criteria:** repeated runs complete without hang, progressive memory leak or GPU reset.

## Gate 4 — Stability and resource behavior

Run short tests before long sessions. Track:
- GPU reset / device-lost errors;
- process crashes and tombstones;
- memory allocation failures and system low-memory kills;
- CPU/GPU frequency and temperature where publicly readable;
- frame time, FPS and visual correctness.

**Pass criteria:** repeated short workloads complete, no progressive memory leak, and logs identify the exact binary and source revision.

## Gate 5 — Windows game runtime

Only after Gate 3 and Gate 4 pass:
- integrate the PanVK library into an isolated runtime;
- test Vulkan sample first, then DXVK/D3D9, then D3D10/11;
- investigate Wine / FEX compatibility separately from the graphics driver;
- choose game tests according to the phone's memory and thermal limits.

D3D12 is not an initial target. It requires features and resource behavior that may not be available or performant on Bifrost v6.

## Build/release discipline

Every artifact must have:
- exact source revision and dirty-state record;
- Mesa revision / patch-set hash where applicable;
- NDK version, Android API target, compiler and build flags;
- output SHA-256 and ELF validation;
- device test matrix with pass/fail and raw logs.

Never use "works" to describe an untested target. Use: builds, loads, enumerates, renders, presents, or runs a game according to the gate actually passed.
