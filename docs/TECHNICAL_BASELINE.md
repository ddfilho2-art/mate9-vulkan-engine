# Technical baseline — Huawei Mate 9 MHA-AL00

**Last reviewed:** 2026-12-29  
**Status:** public-specification baseline; handset-level facts still pending ADB confirmation.

## 1. Hardware and operating system

Public specifications identify the MHA-AL00 as a Huawei Mate 9 based on the HiSilicon Kirin 960, with an ARM Mali-G71 GPU. Public device records also exist for MHA-AL00 running Android 9 / API 28. The project target is EMUI 9.1 / Android 9, as reported for the target handset.

These records do not establish the state of the actual handset in front of us. A regional firmware, a restored build, a different board revision, or a modified ROM can change the kernel, vendor blobs and permissions. The diagnostic report is authoritative for the device.

Expected GPU classification:

| Property | Working hypothesis | Confidence |
|---|---|---|
| GPU | Mali-G71 MP8 | High from public MHA-AL00 specs; confirm with runtime strings / GPU ID |
| Mesa architecture | Bifrost v6 | High; G71 is classified as Bifrost v6 by Mesa |
| PanVK frontend | Job Manager (JM) | High for Bifrost v6 |
| Kernel driver | Arm proprietary mali_kbase | Likely; must confirm |
| Device node | /dev/mali0 | Likely; must confirm |
| Kernel version | Vendor kernel, often reported as 4.9.x for Android 9 Mate 9 records | Not assumed; collect from handset |
| Kbase UAPI | Unknown | Must probe on handset |
| App-UID access to Kbase | Unknown | Must test from a normal APK |

## 2. Why this GPU is a plausible PanVK target

Mesa classifies Mali-G71 and Mali-G72 as Bifrost v6. Its PanVK implementation has a Bifrost/JM backend. The current JimVulkan/mali-panvk port lists G71 in its supported Bifrost family and reports Vulkan 1.3 for the smaller Bifrost configurations. Its own tested-device list, however, names G76, G72 and G52—not G71. Therefore:

- G71 is in the target architecture family and has a model path in the candidate port.
- This is not proof that the current candidate binary works on G71.
- A reported Vulkan version is not a Khronos conformance certificate.
- G71-specific limits, core count, GPU ID/revision, kernel ABI and memory behavior still need to be confirmed.

The current Mesa Panfrost documentation is the reference for the Mesa architecture classification. The candidate port's README and release history are the reference for its Kbase integration and current implementation status.

## 3. The important kernel boundary

This is not a DRM/Panfrost-kernel-driver deployment. The Android device is expected to keep its factory vendor kernel and proprietary Kbase driver. The user-space PanVK port communicates with that kernel driver through Kbase ioctls on /dev/mali0.

The profile must be selected using the observed tuple:

    PAN_ARCH + GPU_ID + frontend (JM/CSF) + Kbase UAPI version

The Android marketing string "Mali-G71" alone is insufficient. Two phones with the same GPU family may ship incompatible Kbase versions, different ioctl layouts, SELinux labels or device-node permissions.

A crucial distinction: a successful ADB shell check only tests the ADB shell UID. It does not prove that a normal application UID can open /dev/mali0. The first report will establish presence, owner/group/mode and shell-level access. A small diagnostic APK will later test the same operation from its own UID, without attempting to modify the node.

## 4. Android 9 / API 28 compatibility

Android 9 is API 28. The upstream PanPlay project currently declares minSdk 28, which is a useful reference for an Android-9-compatible app shell. The companion PanProbe project in the related PanVK tree currently declares minSdk 29, so its present APK is not a suitable first diagnostic for this device.

The driver library has a separate compatibility question from the APK's minSdk. A native library built with a newer NDK platform may refer to symbols absent from Android 9 even when the APK itself installs. Before packaging any driver, we must:

1. inspect its ELF class, machine type, DT_NEEDED entries and imported Android symbols;
2. build against an explicit Android API target and record it;
3. check unresolved symbols on API 28;
4. load it only inside our own process and capture linker / driver logs.

A loader APK installing successfully is not a Vulkan pass.

## 5. Runtime isolation

The system Vulkan driver remains untouched. The project will not replace files in /system, /vendor, EGL directories or the global Vulkan HAL, and will not use Magisk, SELinux policy changes or permission changes as a prerequisite.

The intended path is a private runtime that loads its own PanVK ICD in its own process. This can validate whether the Kbase ABI is usable without interfering with ordinary apps. It does not automatically make the system's existing Android games use PanVK.

## 6. Candidate-source assessment

### Primary driver candidate: JimVulkan/mali-panvk

The current README explicitly lists Mali-G71 in its Bifrost/JM family. Its recent history also includes Huawei Kirin kernel handling (buffer-import and job-atom layout differences) and a change to avoid using newer IMapper gralloc backends on Android builds below Android 12. These are relevant clues for a Huawei target, but the cited Huawei P40 Pro work is not a direct test on the older Kirin 960 / Mate 9.

Candidate revision initially recorded in sources.lock.json: f43437501d8cd8c0733327adaf87d818d86ce64b.

### Secondary integration reference: zenithblue-oss/panvk-kbase-android

This tree provides useful release engineering, profile selection, build validation, PanPlay and PanProbe integration. Its current PanPlay declares API 28, while the current PanProbe declares API 29. Some architecture documentation in that tree is older than the current README/release matrix; we will not treat any single stale page as proof of G71 support.

## 7. Explicit unknowns to resolve

- Exact device build fingerprint and Android API.
- Exact kernel release and configuration details visible without root.
- GPU ID, product/revision and shader-core mask.
- Whether the active Kbase implementation is JM and which UAPI version it exposes.
- /dev/mali0 existence, SELinux label, owner/group/mode and open result from an application UID.
- Whether the vendor Vulkan loader exposes Vulkan 1.0/1.1 and which HAL library is active.
- Whether the candidate PanVK native library links and loads on API 28.
- Whether the vendor Kbase permits the required ioctls and memory-import paths.

No build will be called "Mate 9 compatible" until the device itself passes the required tests.
