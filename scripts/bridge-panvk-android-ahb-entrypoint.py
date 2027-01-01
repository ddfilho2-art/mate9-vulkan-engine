#!/usr/bin/env python3
"""Add PanVK's Android AHardwareBuffer entrypoint bridge to the pinned Mesa tree.

The generic runtime implementation exists as
vk_common_GetAndroidHardwareBufferPropertiesANDROID(), but this Mesa revision's
generated ICD dispatch table expects a driver-named panvk_ wrapper. This script
adds only that thin wrapper and fails closed if the source shape changes.
"""
from pathlib import Path
import sys

root = Path(sys.argv[1] if len(sys.argv) > 1 else "work/panvk")
path = root / "src/panfrost/vulkan/panvk_android.c"
source = path.read_text(encoding="utf-8")

signature = "panvk_GetAndroidHardwareBufferPropertiesANDROID("
if signature in source:
    print("AHardwareBuffer entrypoint bridge already exists.")
    raise SystemExit(0)

include = '#include "vk_common_entrypoints.h"'
if include not in source:
    raise SystemExit("vk_common_entrypoints.h include is missing; refusing to add an undeclared call.")

anchor = """#if ANDROID_API_LEVEL >= 26
VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetSwapchainGrallocUsage2ANDROID"""
if source.count(anchor) != 1:
    raise SystemExit("Could not find the unique API-26 Android entrypoint insertion point.")

wrapper = """#if ANDROID_API_LEVEL >= 26
VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetAndroidHardwareBufferPropertiesANDROID(
   VkDevice device, const struct AHardwareBuffer *buffer,
   VkAndroidHardwareBufferPropertiesANDROID *pProperties)
{
   return vk_common_GetAndroidHardwareBufferPropertiesANDROID(
      device, buffer, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetSwapchainGrallocUsage2ANDROID"""

source = source.replace(anchor, wrapper, 1)
path.write_text(source, encoding="utf-8")
print("Added panvk_GetAndroidHardwareBufferPropertiesANDROID() -> vk_common_... bridge.")
