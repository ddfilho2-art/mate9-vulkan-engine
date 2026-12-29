# Mate 9 Vulkan Diagnostics and Self-Test APK

Android application containing the first device probe and a standalone Vulkan test bench. The tests are designed to run without games, emulators, Wine, DXVK or ADB.

## Compatibility

- minSdk: 28 (Android 9)
- targetSdk: 28
- ABI: arm64-v8a (Java UI plus JNI/C Vulkan test runner)
- Runtime permissions: none
- Network access: none
- Root: not required

## Build

GitHub Actions builds the APK and uploads an artifact named mate9-vulkan-diagnostics-apk.

The build uses JDK 17, Android SDK platform 35, build-tools 35.0.0, Android NDK 29.0.14206865, CMake 3.22.1 and glslangValidator. The native build compiles the SPIR-V compute, vertex and fragment shaders and embeds them in the APK.

Local build:

    gradle --no-daemon :app:assembleDebug

APK output:

    app/build/outputs/apk/debug/app-debug.apk

Debug package id: com.ddfilho2.mate9vulkan.debug.

## Install without ADB (preferred)

1. Download the GitHub Actions artifact mate9-vulkan-diagnostics-apk from the latest successful Build Mate 9 diagnostic APK run.
2. Extract app-debug.apk from the downloaded ZIP.
3. Transfer the APK to the phone, or download it directly on the Mate 9.
4. Open the APK in Files / the file manager / browser and approve Android's package-installer prompt.
5. ADB is optional. No terminal app is required.

## Run the independent tests

1. Open Mate 9 Vulkan Diagnostics.
2. Press Executar bateria de testes. The app checks the Kbase node using the APK UID and performs the documented Kbase JM version/flags/GPU-properties query. This records the negotiated UAPI, raw GPU product ID and GPU revisions without submitting a GPU job.
3. Press Importar driver PanVK (.so ou ZIP) and select a standalone Android/Bionic ARM64 libvulkan_panfrost.so, or a ZIP containing that file. The app checks the ELF64/AArch64 header and SHA-256, then stores it in private app storage. Importing does not activate or replace the system driver.
4. Press Executar bateria de testes again. The test runner loads the imported ICD directly into its own process and performs Vulkan instance/device enumeration, memory checks, ten deterministic compute dispatches and an offscreen graphics test.
5. The compute shader must write exactly 0x12345678 to a GPU buffer. The app waits for a fence and checks the readback.
6. The offscreen graphics test renders a 32x32 triangle and checks the expected center and background pixel values.
7. Press Salvar relatório TXT and choose Downloads or Documents. Copy and Share are also available.

The PanVK .so must be an Android/Bionic ARM64 build. A glibc Linux library is not suitable. Never import a random driver build from another GPU or kernel and assume it is compatible; use a pinned driver package and retain its SHA-256 in the report.

## Result interpretation

- A Kbase PASS confirms the APK can negotiate the JM userspace interface and query GPU properties; it does not prove PanVK works.
- A driver-import PASS confirms file format and SHA-256 only; it does not load the driver.
- A Vulkan PASS must correspond to the imported PanVK ICD, never the factory Vulkan driver.
- Compute readback PASS confirms the exact GPU-written value.
- Offscreen pixel PASS confirms the graphics pipeline produced the expected pixels.
- Android surface/swapchain, resize/recreate and longer stability tests are separate upcoming gates.

No game, emulator, benchmark app, Wine, DXVK or terminal is needed for the implemented tests.
