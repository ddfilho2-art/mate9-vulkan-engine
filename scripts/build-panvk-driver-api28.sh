#!/usr/bin/env bash
set -euo pipefail

PANVK_DIR="${1:-}"
NDK="${2:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
OUT_DIR="${3:-${GITHUB_WORKSPACE:-$PWD}/out/panvk-api28}"
EXPECTED_COMMIT="${PANVK_EXPECTED_COMMIT:-f43437501d8cd8c0733327adaf87d818d86ce64b}"

die() {
    echo "ERROR: $*" >&2
    exit 1
}

[[ -n "$PANVK_DIR" && -d "$PANVK_DIR/.git" ]] || die "PANVK_DIR must point to a checked-out PanVK Git repository."
[[ -n "$NDK" && -d "$NDK" ]] || die "Pass the Android NDK path as argument 2 or set ANDROID_NDK_HOME."

ACTUAL_COMMIT="$(git -C "$PANVK_DIR" rev-parse HEAD)"
[[ "$ACTUAL_COMMIT" == "$EXPECTED_COMMIT" ]] || die "Unexpected PanVK source commit: $ACTUAL_COMMIT (expected $EXPECTED_COMMIT)."

BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[[ -x "$BIN/aarch64-linux-android28-clang" ]] || die "NDK does not provide the API 28 ARM64 compiler."
[[ -x "$BIN/llvm-strip" && -x "$BIN/llvm-readelf" && -x "$BIN/llvm-nm" ]] || die "NDK LLVM tools are incomplete."

mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

cd "$PANVK_DIR"

# Upstream currently builds its Android package for API 31. For this bring-up
# we make the target explicit and lower the compile/platform metadata to API 28.
# This is an experimental compatibility build; device runtime validation is still required.
sed -i 's/aarch64-linux-android31/aarch64-linux-android28/g' build.sh
sed -i 's/platform-sdk-version=31/platform-sdk-version=28/g' build.sh
sed -i "s/'minApi': 31/'minApi': 28/" android/package.py

grep -q 'aarch64-linux-android28-clang' build.sh || die "API 28 compiler substitution did not apply."
grep -q 'platform-sdk-version=28' build.sh || die "API 28 Meson platform substitution did not apply."
grep -q "'minApi': 28" android/package.py || die "API 28 package metadata substitution did not apply."

# API 28 app-process bring-up: Mesa's android-stub target normally emits private
# libhardware.so/libsync.so DT_NEEDED entries. These are not public NDK libraries
# and cannot be loaded from an ordinary Android app namespace. Fold only those two
# fallback functions into the ICD; they return ENOSYS so WSI/sync-fence paths fail
# explicitly instead of pretending to work. Offscreen Vulkan does not use them.
python3 - "$PANVK_DIR/src/android_stub/meson.build" \
          "$PANVK_DIR/src/android_stub/hardware_stub.cpp" \
          "$PANVK_DIR/src/android_stub/sync_stub.cpp" <<'PY'
import pathlib
import sys

meson_path, hardware_path, sync_path = map(pathlib.Path, sys.argv[1:])
meson = meson_path.read_text(encoding="utf-8")
old = """  foreach lib : lib_names
    stub_libs += shared_library(
      lib,
      files(lib + '_stub.cpp'),
      include_directories : inc_include,
      install : false,
    )
  endforeach
"""
new = """  foreach lib : lib_names
    if lib == 'hardware' or lib == 'sync'
      stub_libs += static_library(
        lib,
        files(lib + '_stub.cpp'),
        include_directories : inc_include,
        install : false,
      )
    else
      stub_libs += shared_library(
        lib,
        files(lib + '_stub.cpp'),
        include_directories : inc_include,
        install : false,
      )
    endif
  endforeach
"""
if old not in meson:
    raise SystemExit("Could not find expected android_stub Meson loop; refusing an ambiguous patch.")
meson_path.write_text(meson.replace(old, new, 1), encoding="utf-8")

hardware = """#include <hardware/hardware.h>
#include <errno.h>

extern "C" {

int hw_get_module(const char *id, const struct hw_module_t **module)
{
   (void)id;
   if (module)
      *module = nullptr;
   errno = ENOSYS;
   return -ENOSYS;
}

}
"""
hardware_path.write_text(hardware, encoding="utf-8")

sync = """#include <sync/sync.h>
#include <errno.h>

extern "C" {

int sync_wait(int fd, int timeout)
{
   (void)fd;
   (void)timeout;
   errno = ENOSYS;
   return -1;
}

int sync_merge(const char *name, int fd, int fd2)
{
   (void)name;
   (void)fd;
   (void)fd2;
   errno = ENOSYS;
   return -1;
}

struct sync_file_info* sync_file_info(int32_t fd)
{
   (void)fd;
   errno = ENOSYS;
   return nullptr;
}

void sync_file_info_free(struct sync_file_info* info)
{
   (void)info;
}

}
"""
sync_path.write_text(sync, encoding="utf-8")
print("Patched android-stub: hardware/sync fallbacks are static and fail closed.")
PY

export PATH="/usr/lib/llvm-20/bin:$PATH"
export BUILD_DIR="build-android-api28"

echo "Building PanVK source $ACTUAL_COMMIT for Android API 28 / arm64-v8a (app-process offscreen profile)."
ANDROID_NDK_HOME="$NDK" BUILD_DIR="$BUILD_DIR" GRALLOC=0 sh ./build.sh "$NDK"

shopt -s nullglob
packages=(dist/mali-panvk-*.zip)
[[ ${#packages[@]} -gt 0 ]] || die "PanVK build produced no package ZIP."
package="${packages[-1]}"
unzip -t "$package"

driver="$OUT_DIR/libvulkan_panfrost.so"
unzip -p "$package" libvulkan_panfrost.so > "$driver"
[[ -s "$driver" ]] || die "Packaged Vulkan driver is empty."

"$BIN/llvm-readelf" -h "$driver" > "$OUT_DIR/elf-header.txt"
grep -q 'ELF64' "$OUT_DIR/elf-header.txt" || die "Driver is not ELF64."
grep -q 'AArch64' "$OUT_DIR/elf-header.txt" || die "Driver is not AArch64."

"$BIN/llvm-readelf" -d "$driver" > "$OUT_DIR/dynamic-dependencies.txt"
if grep -q 'libc.so.6' "$OUT_DIR/dynamic-dependencies.txt"; then
    die "Android driver unexpectedly depends on glibc."
fi
if grep -qi 'libX11' "$OUT_DIR/dynamic-dependencies.txt"; then
    die "Android driver unexpectedly depends on X11."
fi
if grep -Eq 'Shared library: \\[(libhardware|libsync)\\.so\\]' "$OUT_DIR/dynamic-dependencies.txt"; then
    die "Android app-process driver still has private libhardware/libsync DT_NEEDED dependencies."
fi

"$BIN/llvm-nm" -D --defined-only "$driver" > "$OUT_DIR/exports.txt"
grep -q 'vk_icdGetInstanceProcAddr' "$OUT_DIR/exports.txt" || die "Missing vk_icdGetInstanceProcAddr."
if ! grep -q 'vk_icdNegotiateLoaderICDInterfaceVersion' "$OUT_DIR/exports.txt"; then
    echo "WARNING: ICD negotiation export was not found; APK harness can still test direct ICD entrypoints."
fi

unzip -p "$package" meta.json > "$OUT_DIR/driver-meta.json"
python3 - "$OUT_DIR/driver-meta.json" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="utf-8") as stream:
    metadata = json.load(stream)
if metadata.get("minApi") != 28:
    raise SystemExit(f"metadata minApi is {metadata.get('minApi')!r}, expected 28")
if metadata.get("libraryName") != "libvulkan_panfrost.so":
    raise SystemExit("unexpected libraryName in PanVK package metadata")
print("Package metadata: minApi 28, ARM64 Vulkan driver")
PY

cp "$package" "$OUT_DIR/$(basename "$package")"
sha256sum "$driver" "$OUT_DIR/$(basename "$package")" > "$OUT_DIR/SHA256SUMS.txt"

MESA_VERSION="$(cat VERSION)"
NDK_VERSION="$(basename "$NDK")"
export ACTUAL_COMMIT MESA_VERSION NDK_VERSION
export DRIVER_PACKAGE="$(basename "$package")"
DRIVER_SHA256="$(sha256sum "$driver" | awk '{print $1}')"
export DRIVER_SHA256

python3 - "$OUT_DIR/build-manifest.json" <<'PY'
import json
import os
import sys
from datetime import datetime, timezone
manifest = {
    "project": "Mate 9 Vulkan Engine",
    "driver": "Mesa PanVK for Mali kbase",
    "sourceRepository": "https://github.com/JimVulkan/mali-panvk",
    "sourceCommit": os.environ["ACTUAL_COMMIT"],
    "mesaVersion": os.environ["MESA_VERSION"],
    "androidApiTarget": 28,
    "abi": "arm64-v8a",
    "ndk": os.environ["NDK_VERSION"],
    "package": os.environ["DRIVER_PACKAGE"],
    "driverSha256": os.environ["DRIVER_SHA256"],
    "buildTimestampUtc": datetime.now(timezone.utc).isoformat(),
    "status": "compiled and statically checked; handset runtime not yet validated"
}
with open(sys.argv[1], "w", encoding="utf-8") as stream:
    json.dump(manifest, stream, indent=2)
    stream.write("\n")
PY

echo "PanVK API 28 build and static checks completed."
echo "Output: $OUT_DIR"
