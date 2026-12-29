# Source selection and provenance

## Decision

Use JimVulkan/mali-panvk as the first driver candidate for the Mate 9, pinned initially to commit:

    f43437501d8cd8c0733327adaf87d818d86ce64b

Reason: its current source README explicitly lists G71 as a Bifrost / Job Manager target. The same README says the listed hardware test runs were on G76, G72 and G52, not G71. This makes it a plausible source tree, not a prevalidated Mate 9 driver.

The revision history includes work specifically described as Huawei Kirin kernel handling, including a 32-byte buffer import and 72-byte job atom layout, and disables newer IMapper gralloc backends for Android builds below Android 12. That is promising for a Huawei device, but the Huawei device named in that change was a P40 Pro, not the Mate 9. The old Kirin 960's exact vendor Kbase ABI still has to be probed.

## Secondary reference

Use zenithblue-oss/panvk-kbase-android as a secondary reference for:
- source pinning and build manifests;
- Kbase profile keys and app-UID access tests;
- Android ICD packaging and binary validation;
- PanPlay / PanProbe architecture and game-runtime integration.

Do not select a driver by marketing GPU name alone. The observed GPU ID and Kbase UAPI are part of the compatibility key.

## Why not start by copying either tree?

The two source trees have different build systems, app integration and validation status. Copying a full Mesa port into this repository before confirming the Mate 9 Kbase ABI would create a large maintenance burden without answering the key unknown: can an unprivileged APK on EMUI 9 open and use this exact kernel driver?

The first deliverable is therefore device evidence and a minimal app-UID Kbase probe. Only then will a small, pinned integration be added. Original copyrights, SPDX headers and third-party licenses must be preserved.

## Relevant upstream references

- Mesa Panfrost/PanVK architecture and API status: https://docs.mesa3d.org/drivers/panfrost.html
- Candidate driver source: https://github.com/JimVulkan/mali-panvk
- Candidate driver history: https://github.com/JimVulkan/mali-panvk/commits/main
- Android app integration reference: https://github.com/zenithblue/panplay
- Kbase / Mesa build and validation reference: https://github.com/zenithblue-oss/panvk-kbase-android
