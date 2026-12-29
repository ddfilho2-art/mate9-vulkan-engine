# Device and validation matrix

This file separates public capability claims from tests performed on the actual target.

| Item | Public / source evidence | Mate 9 status |
|---|---|---|
| Model MHA-AL00 | Public device records | Not yet checked by ADB |
| Kirin 960 | Public device records | Not yet checked by ADB |
| Mali-G71 / MP8 | Public device records | Not yet confirmed from runtime GPU ID |
| Bifrost v6 | Mesa architecture documentation classifies G71 as v6 | Expected; verify GPU ID |
| Job Manager frontend | Bifrost v6 PanVK architecture | Expected; verify via Kbase probe |
| Android 9 / API 28 | User-reported system and public MHA-AL00 records | Not yet checked by ADB |
| /dev/mali0 | Expected Android Kbase node | Unknown |
| Kbase UAPI | No trustworthy public value for this handset | Unknown |
| Kbase open from ADB shell | Read-only diagnostic script | Pending |
| Kbase open from app UID | Requires diagnostic APK | Pending |
| PanVK ICD load | No Mate 9 test | Pending |
| Vulkan physical-device enumeration | No Mate 9 test | Pending |
| Offscreen rendering/readback | No Mate 9 test | Pending |
| Android surface presentation | No Mate 9 test | Pending |
| Direct PanVK ICD load | Isolated app process | Pending |
| Instance/device enumeration | Direct ICD entrypoints | Pending |
| GPU compute shader and exact buffer readback | 1x1x1 dispatch -> 0x12345678 | Pending |
| Offscreen triangle pixel readback | RGBA8 render target and expected pixels | Planned |
| Android surface/swapchain | Bounded frame presentation and resize | Planned |
| Synchronization and stability | Fences, queue idle, bounded repeated submits | Planned |
| DXVK / game runtime | Out of scope until Vulkan gates pass | Pending |

## Meaning of results

- **Builds:** compilation completed; says nothing about runtime loading.
- **Loads:** Android linker accepted the library in the target process.
- **Enumerates:** ICD returned a Vulkan physical device.
- **Renders:** deterministic graphics/compute workload completed and readback matched.
- **Presents:** a surface/swapchain rendered correctly.
- **Runs a game:** an identified game completed a repeatable workload with logs.

A pass at one level must not be reported as a pass at a later level.
