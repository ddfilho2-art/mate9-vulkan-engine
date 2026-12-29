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

## Gate 3 — Minimal Vulkan functionality

Run in increasing order:
1. instance and physical-device enumeration;
2. logical-device creation and queue retrieval;
3. offscreen image / buffer allocation;
4. clear + readback / deterministic pixel check;
5. shader compilation and a small draw/compute workload;
6. Android surface + swapchain presentation.

**Pass criteria:** each step has a separate log and deterministic result; no system driver replacement, root or kernel modification. A Vulkan version string alone is not a pass.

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
