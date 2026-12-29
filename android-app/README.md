# Mate 9 Vulkan Diagnostics APK

Small Android application for the first on-device bring-up gate.

## Compatibility

- minSdk: 28 (Android 9)
- targetSdk: 28
- ABI: Java-only diagnostic app; no native libraries yet
- Runtime permissions: none
- Network access: none
- Root: not required

## Build

GitHub Actions builds the debug APK and uploads an artifact named mate9-vulkan-diagnostics-apk.

For a local build, use JDK 17, Android SDK platform 35, build-tools 35.0.0 and Gradle 8.11.1. From this directory run:

    gradle --no-daemon :app:assembleDebug

APK output:

    app/build/outputs/apk/debug/app-debug.apk

The debug package id is com.ddfilho2.mate9vulkan.debug.

## Install without ADB (preferred)

1. Download the GitHub Actions artifact `mate9-vulkan-diagnostics-apk` from the latest successful `Build Mate 9 diagnostic APK` workflow run.
2. Extract `app-debug.apk` from the downloaded ZIP.
3. Transfer the APK to the phone, or download it directly on the phone.
4. Open the APK in Files / the file manager / the browser and approve the Android package-installer prompt.
5. The debug package id is `com.ddfilho2.mate9vulkan.debug`.

ADB is optional. For a computer-side install only, use:

    adb install -r app/build/outputs/apk/debug/app-debug.apk

## Run

1. Open Mate 9 Vulkan Diagnostics.
2. Review the device/build, kernel, CPU, memory, graphics-feature, EGL renderer and system-library report.
3. Press Testar abertura do Kbase. The app attempts O_RDONLY and O_RDWR open on /dev/mali0 and closes the file descriptors immediately.
4. Press Salvar relatório TXT and choose Downloads or Documents. Copy and Share remain available too.

The Kbase open test is an explicit user action. It does not run automatically when the app opens.

## Important interpretation

A successful open proves only that this application UID can open the device node. It does not prove that the Kbase ioctl ABI matches, that PanVK will load, or that rendering works. These are separate gates.

The app does not issue any Kbase ioctl, read/write data to the device node, change permissions, load a custom Vulkan driver, or replace the system graphics stack. Its graphics-library listing is read-only. It does not perform a Vulkan test yet.
