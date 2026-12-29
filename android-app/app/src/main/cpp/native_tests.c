#include <jni.h>
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "compute_test_spv.h"

#define REPORT_CAPACITY 32768

typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_vkIcdGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (VKAPI_PTR *PFN_vkIcdNegotiateLoaderICDInterfaceVersion)(uint32_t *);

static char report_buffer[REPORT_CAPACITY];
static size_t report_length;

static void reportf(const char *format, ...) {
    if (report_length >= REPORT_CAPACITY - 2) return;
    va_list args;
    va_start(args, format);
    int written = vsnprintf(report_buffer + report_length,
                            REPORT_CAPACITY - report_length, format, args);
    va_end(args);
    if (written > 0) {
        size_t amount = (size_t)written;
        report_length += amount < REPORT_CAPACITY - report_length
                ? amount : REPORT_CAPACITY - report_length - 1;
    }
}

static const char *vk_result_name(VkResult result) {
    switch (result) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        default: return "VK_RESULT_UNKNOWN";
    }
}

static void *load_symbol(void *library, const char *name) {
    dlerror();
    void *symbol = dlsym(library, name);
    const char *error = dlerror();
    if (error != NULL) {
        reportf("  missing symbol %s: %s\n", name, error);
        return NULL;
    }
    return symbol;
}

#define LOAD_INSTANCE(type, variable, name) \
    type variable = (type)gipa(instance, "vk" name); \
    if (variable == NULL) { reportf("FAIL: missing instance function vk%s\n", name); goto cleanup; }

#define LOAD_DEVICE(type, variable, name) \
    type variable = (type)gdpa(device, "vk" name); \
    if (variable == NULL) { reportf("FAIL: missing device function vk%s\n", name); goto cleanup; }

JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunPanvkTests(
        JNIEnv *env, jclass clazz, jstring driver_path) {
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';

    reportf("\n============================================================\n");
    reportf("PANVK DIRECT ICD SELF-TEST\n");
    reportf("============================================================\n");

    if (driver_path == NULL) {
        reportf("BLOCKED: no driver path supplied. Import a compatible libvulkan_panfrost.so first.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read driver path from Java.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    reportf("Driver path: %s\n", path);
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: dlopen: %s\n", error == NULL ? "unknown linker error" : error);
        (*env)->ReleaseStringUTFChars(env, driver_path, path);
        return (*env)->NewStringUTF(env, report_buffer);
    }
    reportf("PASS: custom ICD shared library loaded into this app process.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
            (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: ICD entry point unavailable.\n");
        goto cleanup_library;
    }
    reportf("PASS: vk_icdGetInstanceProcAddr exported.\n");

    PFN_vkIcdNegotiateLoaderICDInterfaceVersion negotiate =
            (PFN_vkIcdNegotiateLoaderICDInterfaceVersion)
            load_symbol(library, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate != NULL) {
        uint32_t interface_version = 5;
        VkResult negotiation_result = negotiate(&interface_version);
        reportf("ICD loader interface negotiation: %s, version=%u\n",
                vk_result_name(negotiation_result), interface_version);
        if (negotiation_result != VK_SUCCESS) {
            reportf("FAIL: ICD loader interface negotiation failed.\n");
            goto cleanup_library;
        }
    } else {
        reportf("WARN: no loader-interface negotiation symbol; continuing with direct ICD calls.\n");
    }

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkCreateInstance create_instance =
            (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (create_instance == NULL) {
        reportf("FAIL: ICD does not expose vkCreateInstance.\n");
        goto cleanup_library;
    }
    reportf("PASS: vkCreateInstance entry point found.\n");

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine Self-Test",
        .applicationVersion = 1,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info
    };

    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptor_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkExtensionProperties *device_extensions = NULL;
    void *mapped = NULL;
    PFN_vkGetInstanceProcAddr gipa_dispatch = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkGetDeviceProcAddr gdpa = NULL;

    VkResult result = create_instance(&instance_info, NULL, &instance);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateInstance returned %s (%d).\n",
                vk_result_name(result), result);
        goto cleanup_library;
    }
    reportf("PASS: Vulkan instance created.\n");

    LOAD_INSTANCE(PFN_vkEnumeratePhysicalDevices, enumerate_physical_devices, "EnumeratePhysicalDevices");
    LOAD_INSTANCE(PFN_vkGetPhysicalDeviceProperties, get_physical_device_properties, "GetPhysicalDeviceProperties");
    LOAD_INSTANCE(PFN_vkGetPhysicalDeviceMemoryProperties, get_memory_properties, "GetPhysicalDeviceMemoryProperties");
    LOAD_INSTANCE(PFN_vkGetPhysicalDeviceQueueFamilyProperties, get_queue_families, "GetPhysicalDeviceQueueFamilyProperties");
    LOAD_INSTANCE(PFN_vkGetPhysicalDeviceFeatures, get_physical_device_features, "GetPhysicalDeviceFeatures");
    LOAD_INSTANCE(PFN_vkEnumerateDeviceExtensionProperties, enumerate_device_extensions, "EnumerateDeviceExtensionProperties");
    LOAD_INSTANCE(PFN_vkGetPhysicalDeviceFormatProperties, get_format_properties, "GetPhysicalDeviceFormatProperties");
    LOAD_INSTANCE(PFN_vkCreateDevice, create_device, "CreateDevice");
    LOAD_INSTANCE(PFN_vkDestroyInstance, destroy_instance, "DestroyInstance");
    LOAD_INSTANCE(PFN_vkGetDeviceProcAddr, get_device_proc_addr, "GetDeviceProcAddr");
    (void)destroy_instance;
    gdpa = get_device_proc_addr;

    uint32_t physical_count = 0;
    result = enumerate_physical_devices(instance, &physical_count, NULL);
    if (result != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration returned %s, count=%u.\n",
                vk_result_name(result), physical_count);
        goto cleanup;
    }
    if (physical_count > 16) physical_count = 16;
    VkPhysicalDevice physical_devices[16];
    result = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (result != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: could not retrieve physical-device handles (%s).\n", vk_result_name(result));
        goto cleanup;
    }
    reportf("PASS: enumerated %u Vulkan physical device(s).\n", physical_count);

    VkPhysicalDevice physical = physical_devices[0];
    VkPhysicalDeviceProperties properties;
    memset(&properties, 0, sizeof(properties));
    get_physical_device_properties(physical, &properties);
    reportf("GPU: %s\n", properties.deviceName);
    reportf("GPU vendorID=0x%04x deviceID=0x%04x deviceType=%u\n",
            properties.vendorID, properties.deviceID, properties.deviceType);
    reportf("Driver version=%u Vulkan API=%u.%u.%u\\n",
            properties.driverVersion,
            VK_VERSION_MAJOR(properties.apiVersion),
            VK_VERSION_MINOR(properties.apiVersion),
            VK_VERSION_PATCH(properties.apiVersion));
    reportf("Limits: maxImage2D=%u maxStorageBufferRange=%u minStorageBufferOffsetAlignment=%llu timestampPeriod=%.3f ns\\n",
            properties.limits.maxImageDimension2D,
            properties.limits.maxStorageBufferRange,
            (unsigned long long)properties.limits.minStorageBufferOffsetAlignment,
            properties.limits.timestampPeriod);

    VkPhysicalDeviceMemoryProperties memory_properties;
    memset(&memory_properties, 0, sizeof(memory_properties));
    get_memory_properties(physical, &memory_properties);
    reportf("Memory: %u type(s), %u heap(s)\n",
            memory_properties.memoryTypeCount, memory_properties.memoryHeapCount);
    for (uint32_t i = 0; i < memory_properties.memoryHeapCount; i++) {
        reportf("  heap[%u]=%llu MiB flags=0x%x\\n", i,
                (unsigned long long)(memory_properties.memoryHeaps[i].size / (1024u * 1024u)),
                memory_properties.memoryHeaps[i].flags);
    }
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        reportf("  memoryType[%u] heap=%u flags=0x%x\\n", i,
                memory_properties.memoryTypes[i].heapIndex,
                memory_properties.memoryTypes[i].propertyFlags);
    }

    uint32_t extension_count = 0;
    result = enumerate_device_extensions(physical, NULL, &extension_count, NULL);
    if (result == VK_SUCCESS && extension_count > 0) {
        if (extension_count > 192) extension_count = 192;
        device_extensions = (VkExtensionProperties *)calloc(extension_count, sizeof(VkExtensionProperties));
        if (device_extensions != NULL) {
            result = enumerate_device_extensions(physical, NULL, &extension_count, device_extensions);
            if (result == VK_SUCCESS) {
                reportf("Device extensions (%u):\\n", extension_count);
                for (uint32_t i = 0; i < extension_count; i++) {
                    reportf("  %s\\n", device_extensions[i].extensionName);
                }
            } else {
                reportf("WARN: extension enumeration returned %s\\n", vk_result_name(result));
            }
        } else {
            reportf("WARN: could not allocate extension list\\n");
        }
    } else {
        reportf("WARN: device extension enumeration returned %s, count=%u\\n",
                vk_result_name(result), extension_count);
    }

    VkFormatProperties rgba_properties;
    memset(&rgba_properties, 0, sizeof(rgba_properties));
    get_format_properties(physical, VK_FORMAT_R8G8B8A8_UNORM, &rgba_properties);
    reportf("RGBA8 format: optimal=0x%x linear=0x%x buffer=0x%x\n",
            rgba_properties.optimalTilingFeatures,
            rgba_properties.linearTilingFeatures,
            rgba_properties.bufferFeatures);

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: no usable queue families reported (count=%u).\n", family_count);
        goto cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        reportf("Queue family[%u]: flags=0x%x count=%u timestampBits=%u\n",
                i, families[i].queueFlags, families[i].queueCount,
                families[i].timestampValidBits);
        if (queue_family == UINT32_MAX && families[i].queueCount > 0
                && (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
            queue_family = i;
        }
    }
    if (queue_family == UINT32_MAX) {
        reportf("FAIL: no compute-capable queue family.\n");
        goto cleanup;
    }
    reportf("PASS: selected compute queue family %u.\n", queue_family);

    VkPhysicalDeviceFeatures supported_features;
    memset(&supported_features, 0, sizeof(supported_features));
    get_physical_device_features(physical, &supported_features);
    reportf("Features: robustBufferAccess=%u geometryShader=%u tessellationShader=%u shaderInt64=%u shaderFloat64=%u sparseBinding=%u\\n",
            supported_features.robustBufferAccess,
            supported_features.geometryShader,
            supported_features.tessellationShader,
            supported_features.shaderInt64,
            supported_features.shaderFloat64,
            supported_features.sparseBinding);

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_family,
        .queueCount = 1,
        .pQueuePriorities = &priority
    };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info
    };
    result = create_device(physical, &device_info, NULL, &device);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateDevice returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    reportf("PASS: logical Vulkan device created.\n");

    LOAD_DEVICE(PFN_vkDestroyDevice, destroy_device, "DestroyDevice");
    LOAD_DEVICE(PFN_vkGetDeviceQueue, get_device_queue, "GetDeviceQueue");
    LOAD_DEVICE(PFN_vkQueueSubmit, queue_submit, "QueueSubmit");
    LOAD_DEVICE(PFN_vkWaitForFences, wait_for_fences, "WaitForFences");
    LOAD_DEVICE(PFN_vkResetFences, reset_fences, "ResetFences");
    LOAD_DEVICE(PFN_vkCreateFence, create_fence, "CreateFence");
    LOAD_DEVICE(PFN_vkDestroyFence, destroy_fence, "DestroyFence");
    LOAD_DEVICE(PFN_vkCreateBuffer, create_buffer, "CreateBuffer");
    LOAD_DEVICE(PFN_vkGetBufferMemoryRequirements, get_buffer_memory_requirements, "GetBufferMemoryRequirements");
    LOAD_DEVICE(PFN_vkAllocateMemory, allocate_memory, "AllocateMemory");
    LOAD_DEVICE(PFN_vkBindBufferMemory, bind_buffer_memory, "BindBufferMemory");
    LOAD_DEVICE(PFN_vkMapMemory, map_memory, "MapMemory");
    LOAD_DEVICE(PFN_vkUnmapMemory, unmap_memory, "UnmapMemory");
    LOAD_DEVICE(PFN_vkFreeMemory, free_memory, "FreeMemory");
    LOAD_DEVICE(PFN_vkDestroyBuffer, destroy_buffer, "DestroyBuffer");
    LOAD_DEVICE(PFN_vkCreateDescriptorSetLayout, create_descriptor_set_layout, "CreateDescriptorSetLayout");
    LOAD_DEVICE(PFN_vkDestroyDescriptorSetLayout, destroy_descriptor_set_layout, "DestroyDescriptorSetLayout");
    LOAD_DEVICE(PFN_vkCreateDescriptorPool, create_descriptor_pool, "CreateDescriptorPool");
    LOAD_DEVICE(PFN_vkDestroyDescriptorPool, destroy_descriptor_pool, "DestroyDescriptorPool");
    LOAD_DEVICE(PFN_vkAllocateDescriptorSets, allocate_descriptor_sets, "AllocateDescriptorSets");
    LOAD_DEVICE(PFN_vkUpdateDescriptorSets, update_descriptor_sets, "UpdateDescriptorSets");
    LOAD_DEVICE(PFN_vkCreatePipelineLayout, create_pipeline_layout, "CreatePipelineLayout");
    LOAD_DEVICE(PFN_vkDestroyPipelineLayout, destroy_pipeline_layout, "DestroyPipelineLayout");
    LOAD_DEVICE(PFN_vkCreateShaderModule, create_shader_module, "CreateShaderModule");
    LOAD_DEVICE(PFN_vkDestroyShaderModule, destroy_shader_module, "DestroyShaderModule");
    LOAD_DEVICE(PFN_vkCreateComputePipelines, create_compute_pipelines, "CreateComputePipelines");
    LOAD_DEVICE(PFN_vkDestroyPipeline, destroy_pipeline, "DestroyPipeline");
    LOAD_DEVICE(PFN_vkCreateCommandPool, create_command_pool, "CreateCommandPool");
    LOAD_DEVICE(PFN_vkDestroyCommandPool, destroy_command_pool, "DestroyCommandPool");
    LOAD_DEVICE(PFN_vkAllocateCommandBuffers, allocate_command_buffers, "AllocateCommandBuffers");
    LOAD_DEVICE(PFN_vkBeginCommandBuffer, begin_command_buffer, "BeginCommandBuffer");
    LOAD_DEVICE(PFN_vkEndCommandBuffer, end_command_buffer, "EndCommandBuffer");
    LOAD_DEVICE(PFN_vkCmdBindPipeline, cmd_bind_pipeline, "CmdBindPipeline");
    LOAD_DEVICE(PFN_vkCmdBindDescriptorSets, cmd_bind_descriptor_sets, "CmdBindDescriptorSets");
    LOAD_DEVICE(PFN_vkCmdDispatch, cmd_dispatch, "CmdDispatch");
    LOAD_DEVICE(PFN_vkCmdPipelineBarrier, cmd_pipeline_barrier, "CmdPipelineBarrier");

    VkQueue queue = VK_NULL_HANDLE;
    get_device_queue(device, queue_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto cleanup;
    }
    reportf("PASS: compute queue retrieved.\n");

    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(uint32_t),
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    result = create_buffer(device, &buffer_info, NULL, &buffer);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateBuffer returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    VkMemoryRequirements requirements;
    memset(&requirements, 0, sizeof(requirements));
    get_buffer_memory_requirements(device, buffer, &requirements);

    uint32_t memory_type = UINT32_MAX;
    VkMemoryPropertyFlags chosen_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((requirements.memoryTypeBits & (1u << i)) == 0) continue;
        if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) continue;
        if (memory_type == UINT32_MAX
                || ((flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0
                    && (chosen_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)) {
            memory_type = i;
            chosen_flags = flags;
        }
    }
    if (memory_type == UINT32_MAX) {
        reportf("FAIL: no HOST_VISIBLE memory type supports the storage buffer.\n");
        goto cleanup;
    }
    VkMemoryAllocateInfo allocation_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type
    };
    result = allocate_memory(device, &allocation_info, NULL, &memory);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkAllocateMemory returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    result = bind_buffer_memory(device, buffer, memory, 0);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkBindBufferMemory returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    result = map_memory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped);
    if (result != VK_SUCCESS || mapped == NULL) {
        reportf("FAIL: vkMapMemory returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    *(volatile uint32_t *)mapped = 0xa5a5a5a5u;
    reportf("PASS: storage buffer allocated, bound and mapped; memory flags=0x%x.\n", chosen_flags);

    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT
    };
    VkDescriptorSetLayoutCreateInfo descriptor_layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding
    };
    result = create_descriptor_set_layout(device, &descriptor_layout_info, NULL, &descriptor_layout);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateDescriptorSetLayout returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }

    VkDescriptorPoolSize pool_size = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1
    };
    VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size
    };
    result = create_descriptor_pool(device, &pool_info, NULL, &descriptor_pool);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateDescriptorPool returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    VkDescriptorSetAllocateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &descriptor_layout
    };
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    result = allocate_descriptor_sets(device, &set_info, &descriptor_set);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkAllocateDescriptorSets returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    VkDescriptorBufferInfo descriptor_buffer = {
        .buffer = buffer,
        .offset = 0,
        .range = sizeof(uint32_t)
    };
    VkWriteDescriptorSet descriptor_write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = descriptor_set,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &descriptor_buffer
    };
    update_descriptor_sets(device, 1, &descriptor_write, 0, NULL);

    VkPipelineLayoutCreateInfo pipeline_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_layout
    };
    result = create_pipeline_layout(device, &pipeline_layout_info, NULL, &pipeline_layout);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreatePipelineLayout returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }

    VkShaderModuleCreateInfo shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_compute_spv),
        .pCode = mate9_compute_spv
    };
    result = create_shader_module(device, &shader_info, NULL, &shader);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateShaderModule returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }

    VkPipelineShaderStageCreateInfo stage_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
        .module = shader,
        .pName = "main"
    };
    VkComputePipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = stage_info,
        .layout = pipeline_layout
    };
    result = create_compute_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateComputePipelines returned %s (%d).\n",
                vk_result_name(result), result);
        goto cleanup;
    }
    reportf("PASS: compute shader module and pipeline created.\n");

    VkCommandPoolCreateInfo command_pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = queue_family
    };
    result = create_command_pool(device, &command_pool_info, NULL, &command_pool);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateCommandPool returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    VkCommandBufferAllocateInfo command_allocate_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    result = allocate_command_buffers(device, &command_allocate_info, &command_buffer);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkAllocateCommandBuffers returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    VkCommandBufferBeginInfo begin_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 0
    };
    result = begin_command_buffer(command_buffer, &begin_info);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkBeginCommandBuffer returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
            pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
    cmd_dispatch(command_buffer, 1, 1, 1);
    VkBufferMemoryBarrier memory_barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    cmd_pipeline_barrier(command_buffer,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &memory_barrier, 0, NULL);
    result = end_command_buffer(command_buffer);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkEndCommandBuffer returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }

    VkFenceCreateInfo fence_info = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    };
    result = create_fence(device, &fence_info, NULL, &fence);
    if (result != VK_SUCCESS) {
        reportf("FAIL: vkCreateFence returned %s (%d).\n", vk_result_name(result), result);
        goto cleanup;
    }
    VkSubmitInfo submit_info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    struct timespec dispatch_start;
    struct timespec dispatch_end;
    clock_gettime(CLOCK_MONOTONIC, &dispatch_start);
    const uint32_t dispatch_repetitions = 10;
    for (uint32_t iteration = 0; iteration < dispatch_repetitions; iteration++) {
        if (iteration > 0) {
            result = reset_fences(device, 1, &fence);
            if (result != VK_SUCCESS) {
                reportf("FAIL: vkResetFences on iteration %u returned %s (%d).\\n",
                        iteration + 1, vk_result_name(result), result);
                goto cleanup;
            }
        }
        result = queue_submit(queue, 1, &submit_info, fence);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkQueueSubmit on iteration %u returned %s (%d).\\n",
                    iteration + 1, vk_result_name(result), result);
            goto cleanup;
        }
        result = wait_for_fences(device, 1, &fence, VK_TRUE, 10000000000ULL);
        if (result != VK_SUCCESS) {
            reportf("FAIL: GPU fence wait on iteration %u returned %s (%d).\\n",
                    iteration + 1, vk_result_name(result), result);
            goto cleanup;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &dispatch_end);
    double dispatch_ms = (double)(dispatch_end.tv_sec - dispatch_start.tv_sec) * 1000.0
            + (double)(dispatch_end.tv_nsec - dispatch_start.tv_nsec) / 1000000.0;
    reportf("PASS: compute command submitted and fence signalled %u/%u times.\\n",
            dispatch_repetitions, dispatch_repetitions);
    reportf("Compute wall time: %.3f ms total, %.3f ms per dispatch+fence (CPU+GPU).\\n",
            dispatch_ms, dispatch_ms / (double)dispatch_repetitions);

    if ((chosen_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
        PFN_vkInvalidateMappedMemoryRanges invalidate_ranges =
                (PFN_vkInvalidateMappedMemoryRanges)gdpa(device, "vkInvalidateMappedMemoryRanges");
        if (invalidate_ranges == NULL) {
            reportf("FAIL: non-coherent memory selected but invalidate function is absent.\n");
            goto cleanup;
        }
        VkMappedMemoryRange range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        result = invalidate_ranges(device, 1, &range);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkInvalidateMappedMemoryRanges returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
    }

    uint32_t actual = *(volatile uint32_t *)mapped;
    reportf("Compute readback: 0x%08x (expected 0x12345678)\n", actual);
    if (actual != 0x12345678u) {
        reportf("FAIL: GPU compute result mismatch.\n");
        goto cleanup;
    }
    reportf("PASS: GPU compute shader wrote the exact expected value.\n");
    reportf("PASS: PanVK core smoke + compute validation completed.\n");

cleanup:
    free(device_extensions);
    if (device != VK_NULL_HANDLE) {
        if (mapped != NULL) {
            PFN_vkUnmapMemory unmap_fn = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
            if (unmap_fn != NULL && memory != VK_NULL_HANDLE) unmap_fn(device, memory);
        }
        if (fence != VK_NULL_HANDLE) {
            PFN_vkDestroyFence destroy_fn = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");
            if (destroy_fn != NULL) destroy_fn(device, fence, NULL);
        }
        if (command_pool != VK_NULL_HANDLE) {
            PFN_vkDestroyCommandPool destroy_fn =
                    (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
            if (destroy_fn != NULL) destroy_fn(device, command_pool, NULL);
        }
        if (pipeline != VK_NULL_HANDLE) {
            PFN_vkDestroyPipeline destroy_fn = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
            if (destroy_fn != NULL) destroy_fn(device, pipeline, NULL);
        }
        if (shader != VK_NULL_HANDLE) {
            PFN_vkDestroyShaderModule destroy_fn =
                    (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
            if (destroy_fn != NULL) destroy_fn(device, shader, NULL);
        }
        if (pipeline_layout != VK_NULL_HANDLE) {
            PFN_vkDestroyPipelineLayout destroy_fn =
                    (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
            if (destroy_fn != NULL) destroy_fn(device, pipeline_layout, NULL);
        }
        if (descriptor_pool != VK_NULL_HANDLE) {
            PFN_vkDestroyDescriptorPool destroy_fn =
                    (PFN_vkDestroyDescriptorPool)gdpa(device, "vkDestroyDescriptorPool");
            if (destroy_fn != NULL) destroy_fn(device, descriptor_pool, NULL);
        }
        if (descriptor_layout != VK_NULL_HANDLE) {
            PFN_vkDestroyDescriptorSetLayout destroy_fn =
                    (PFN_vkDestroyDescriptorSetLayout)gdpa(device, "vkDestroyDescriptorSetLayout");
            if (destroy_fn != NULL) destroy_fn(device, descriptor_layout, NULL);
        }
        if (buffer != VK_NULL_HANDLE) {
            PFN_vkDestroyBuffer destroy_fn = (PFN_vkDestroyBuffer)gdpa(device, "vkDestroyBuffer");
            if (destroy_fn != NULL) destroy_fn(device, buffer, NULL);
        }
        if (memory != VK_NULL_HANDLE) {
            PFN_vkFreeMemory free_fn = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
            if (free_fn != NULL) free_fn(device, memory, NULL);
        }
        PFN_vkDestroyDevice destroy_fn = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
        if (destroy_fn != NULL) destroy_fn(device, NULL);
    }
    if (instance != VK_NULL_HANDLE) {
        PFN_vkDestroyInstance destroy_fn =
                (PFN_vkDestroyInstance)icd_gipa(instance, "vkDestroyInstance");
        if (destroy_fn != NULL) destroy_fn(instance, NULL);
    }
cleanup_library:
    dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    return (*env)->NewStringUTF(env, report_buffer);
}
