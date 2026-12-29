# Device and validation matrix

This file separates source/build coverage from tests performed on the actual Mate 9.

| Item | Test method | Code state | Mate 9 result |
|---|---|---|---|
| Model MHA-AL00 / Kirin 960 | Android Build properties | Implemented | Pending |
| Android 9 / API 28 / arm64 | Android Build properties | Implemented | Pending |
| Mali GPU identity | Kbase GPU property product ID and revisions | Implemented | Pending |
| Kbase node access | APK UID O_RDONLY / O_RDWR open/close | Implemented | Pending |
| Kbase JM UAPI version | VERSION_CHECK query with userspace version 0.0 | Implemented | Pending |
| Kbase context query setup | Documented SET_FLAGS | Implemented | Pending |
| Kbase GPU property response | Documented GET_GPUPROPS and parser | Implemented | Pending |
| PanVK import | ELF64/AArch64 check and SHA-256 | Implemented | Pending |
| PanVK ICD load | Private-process dlopen and ICD symbols | Implemented | Pending |
| Vulkan device enumeration | Direct ICD entrypoints | Implemented | Pending |
| Vulkan memory/queue/features/extensions | Physical-device queries | Implemented | Pending |
| Compute pipeline | SPIR-V 1x1x1 dispatch x10 | Implemented | Pending |
| Compute output | Buffer readback equals 0x12345678 | Implemented | Pending |
| Offscreen triangle | 32x32 RGBA8 render target and pipeline | Implemented | Pending |
| Offscreen pixel check | Center + background pixel readback | Implemented | Pending |
| Android surface/swapchain | App Surface, bounded frames, resize/recreate | Planned | Pending |
| Synchronization soak | Fences/semaphores/queue idle | Planned | Pending |
| Stability/performance | Bounded repeats, memory and timing | Planned | Pending |
| DXVK / game runtime | Supplemental only after Vulkan gates | Planned | Not started |

## Meaning of results

- **Implemented:** code exists in the APK source; it has not necessarily passed on the handset.
- **Pending:** no on-device result has been supplied.
- **Builds:** compilation completed; says nothing about runtime loading.
- **Loads:** Android linker accepted the specific imported driver in the target process.
- **Enumerates:** the imported ICD returned a Vulkan physical device.
- **Computes:** deterministic shader wrote the exact value.
- **Renders offscreen:** graphics readback matched expected pixels.
- **Presents:** a surface/swapchain rendered correctly on the app surface.
- **Runs a game:** supplemental real-world compatibility only.

A pass at one level must not be reported as a pass at a later level.
