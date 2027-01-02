#include <jni.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/hardware_buffer.h>
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "compute_test_spv.h"
#include "offscreen_vert_spv.h"
#include "offscreen_frag_spv.h"
#include "r12_texture_vert_spv.h"
#include "r12_texture_frag_spv.h"
#include "r14_blend_frag_spv.h"
#include "r15_depth_vert_spv.h"
#include "r15_depth_frag_spv.h"

#define REPORT_CAPACITY (1024 * 1024)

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


static void append_mesa_log_tail(const char *path) {
    if (path == NULL || path[0] == 0) return;
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        reportf("MESA driver log: file was not created or could not be opened.\n");
        return;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        reportf("MESA driver log: could not seek to end.\n");
        fclose(file);
        return;
    }
    long file_size = ftell(file);
    if (file_size < 0) {
        reportf("MESA driver log: could not determine file size.\n");
        fclose(file);
        return;
    }

    const long max_tail = 24L * 1024L;
    long start = file_size > max_tail ? file_size - max_tail : 0;
    if (fseek(file, start, SEEK_SET) != 0) {
        reportf("MESA driver log: could not seek to log tail.\n");
        fclose(file);
        return;
    }

    reportf("\n============================================================\n");
    reportf("MESA / PANVK INTERNAL DRIVER LOG (last %ld bytes)\n", file_size - start);
    reportf("============================================================\n");
    if (start > 0) reportf("[Earlier log lines omitted; report contains final 48 KiB.]\n");

    char line[512];
    while (fgets(line, sizeof(line), file) != NULL) {
        reportf("%s", line);
        if (report_length >= REPORT_CAPACITY - 1024) {
            reportf("\n[Report capacity reached; remaining Mesa log omitted.]\n");
            break;
        }
    }
    if (file_size == 0) reportf("[Log file is empty.]\n");
    fclose(file);
}


/*
 * Diagnostic presentation bridge for app-owned Android SurfaceView.
 *
 * PanVK is still rendered offscreen through its private ICD handle. We then copy
 * the GPU-produced RGBA readback into an ANativeWindow CPU-locked buffer and post
 * it to SurfaceFlinger. This deliberately does NOT claim VK_KHR_swapchain or
 * Android native-buffer import; it isolates BufferQueue/Surface access from WSI.
 */
static int present_panvk_pixels_to_surface(JNIEnv *env, jobject surface,
                                           const uint8_t *pixels,
                                           uint32_t source_width,
                                           uint32_t source_height,
                                           int requested_frames) {
    if (surface == NULL || pixels == NULL || source_width == 0 || source_height == 0) {
        reportf("FAIL: Android Surface presentation received a null surface or pixel buffer.\n");
        return 0;
    }
    if (requested_frames < 1 || requested_frames > 600) {
        reportf("FAIL: Android Surface presentation frame count must be between 1 and 600.\n");
        return 0;
    }

    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        return 0;
    }

    int32_t window_width = ANativeWindow_getWidth(window);
    int32_t window_height = ANativeWindow_getHeight(window);
    int32_t original_format = ANativeWindow_getFormat(window);
    reportf("Android Surface window: %d x %d, initial format=%d.\n",
            window_width, window_height, original_format);

    if (window_width <= 0 || window_height <= 0) {
        reportf("FAIL: Android Surface has invalid dimensions.\n");
        ANativeWindow_release(window);
        return 0;
    }

    /*
     * SurfaceView.setFormat(RGBA_8888) already configured this BufferQueue.
     * Avoid reconfiguring geometry on every probe invocation: some vendor
     * BufferQueue implementations invalidate the producer after a repeated
     * geometry negotiation even when the requested format is unchanged.
     */
    if (original_format != WINDOW_FORMAT_RGBA_8888) {
        int32_t geometry_result = ANativeWindow_setBuffersGeometry(
                window, 0, 0, WINDOW_FORMAT_RGBA_8888);
        if (geometry_result != 0) {
            reportf("FAIL: ANativeWindow_setBuffersGeometry(RGBA_8888) returned %d.\n",
                    geometry_result);
            ANativeWindow_release(window);
            return 0;
        }
        int32_t configured_format = ANativeWindow_getFormat(window);
        reportf("Surface format after geometry request: %d.\n", configured_format);
        if (configured_format != WINDOW_FORMAT_RGBA_8888) {
            reportf("FAIL: Surface did not accept RGBA_8888 format.\n");
            ANativeWindow_release(window);
            return 0;
        }
    } else {
        reportf("Surface already RGBA_8888; leaving BufferQueue geometry unchanged.\n");
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int completed = 0;
    for (int frame = 0; frame < requested_frames; frame++) {
        ANativeWindow_Buffer buffer;
        memset(&buffer, 0, sizeof(buffer));
        int32_t lock_result = ANativeWindow_lock(window, &buffer, NULL);
        if (lock_result != 0) {
            reportf("FAIL: ANativeWindow_lock on frame %d returned %d.\n",
                    frame + 1, lock_result);
            reportf("Surface state at lock failure: %dx%d format=%d.\n",
                    ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
                    ANativeWindow_getFormat(window));
            break;
        }

        if (buffer.bits == NULL || buffer.width <= 0 || buffer.height <= 0
                || buffer.stride < buffer.width
                || buffer.format != WINDOW_FORMAT_RGBA_8888) {
            reportf("FAIL: locked Surface buffer invalid (bits=%s size=%dx%d stride=%d format=%d).\n",
                    buffer.bits == NULL ? "NULL" : "valid",
                    buffer.width, buffer.height, buffer.stride, buffer.format);
            int32_t post_result = ANativeWindow_unlockAndPost(window);
            if (post_result != 0)
                reportf("WARN: unlock after invalid Surface buffer returned %d.\n", post_result);
            break;
        }

        uint8_t *destination = (uint8_t *)buffer.bits;
        for (int32_t y = 0; y < buffer.height; y++) {
            uint32_t source_y = (uint32_t)(((uint64_t)y * source_height)
                                           / (uint32_t)buffer.height);
            uint8_t *destination_row = destination
                    + (size_t)y * (size_t)buffer.stride * 4u;
            const uint8_t *source_row = pixels
                    + (size_t)source_y * source_width * 4u;
            for (int32_t x = 0; x < buffer.width; x++) {
                uint32_t source_x = (uint32_t)(((uint64_t)x * source_width)
                                               / (uint32_t)buffer.width);
                memcpy(destination_row + (size_t)x * 4u,
                       source_row + (size_t)source_x * 4u, 4u);
            }
        }

        int32_t post_result = ANativeWindow_unlockAndPost(window);
        if (post_result != 0) {
            reportf("FAIL: ANativeWindow_unlockAndPost on frame %d returned %d.\n",
                    frame + 1, post_result);
            reportf("Surface state at post failure: %dx%d format=%d; locked buffer=%dx%d stride=%d format=%d.\n",
                    ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
                    ANativeWindow_getFormat(window), buffer.width, buffer.height,
                    buffer.stride, buffer.format);
            reportf("Surface progress at failure: %d/%d buffers already posted.\n",
                    completed, requested_frames);
            break;
        }
        completed++;
        if ((completed % 30) == 0) {
            reportf("Surface progress: %d/%d; window=%dx%d format=%d.\n",
                    completed, requested_frames, ANativeWindow_getWidth(window),
                    ANativeWindow_getHeight(window), ANativeWindow_getFormat(window));
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &end);

    double elapsed_ms = (double)(end.tv_sec - start.tv_sec) * 1000.0
            + (double)(end.tv_nsec - start.tv_nsec) / 1000000.0;
    reportf("Surface CPU-copy presentation: %d/%d buffers posted.\n",
            completed, requested_frames);
    reportf("Surface presentation wall time: %.3f ms total, %.3f ms per posted buffer.\n",
            elapsed_ms, completed > 0 ? elapsed_ms / (double)completed : 0.0);
    if (completed == requested_frames)
        reportf("PASS: all %d GPU-rendered readback frames were posted to Android Surface.\n",
                completed);
    else
        reportf("FAIL: Android Surface presentation stopped after %d of %d frames.\n",
                completed, requested_frames);

    ANativeWindow_release(window);
    return completed;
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
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        default: return "VK_RESULT_UNKNOWN";
    }
}


/* AHB image roundtrip with two independent readback paths:
 * 1) GPU image -> ordinary HOST_VISIBLE VkBuffer -> CPU
 * 2) GPU image -> AHardwareBuffer_lock -> CPU
 * The first path does not depend on Android's CPU mapping of the AHB. */
static int run_ahb_gpu_write_readback(
        VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
        VkPhysicalDevice physical,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        VkImage image, AHardwareBuffer *ahb,
        const AHardwareBuffer_Desc *desc, uint32_t queue_family) {
    PFN_vkGetDeviceQueue get_queue=(PFN_vkGetDeviceQueue)gdpa(device,"vkGetDeviceQueue");
    PFN_vkCreateCommandPool create_pool=(PFN_vkCreateCommandPool)gdpa(device,"vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroy_pool=(PFN_vkDestroyCommandPool)gdpa(device,"vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers alloc=(PFN_vkAllocateCommandBuffers)gdpa(device,"vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_cmd=(PFN_vkResetCommandBuffer)gdpa(device,"vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_cmd=(PFN_vkBeginCommandBuffer)gdpa(device,"vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_cmd=(PFN_vkEndCommandBuffer)gdpa(device,"vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier=(PFN_vkCmdPipelineBarrier)gdpa(device,"vkCmdPipelineBarrier");
    PFN_vkCmdClearColorImage clear=(PFN_vkCmdClearColorImage)gdpa(device,"vkCmdClearColorImage");
    PFN_vkCmdCopyImageToBuffer copy_image_to_buffer=(PFN_vkCmdCopyImageToBuffer)gdpa(device,"vkCmdCopyImageToBuffer");
    PFN_vkQueueSubmit submit=(PFN_vkQueueSubmit)gdpa(device,"vkQueueSubmit");
    PFN_vkCreateBuffer create_buffer=(PFN_vkCreateBuffer)gdpa(device,"vkCreateBuffer");
    PFN_vkDestroyBuffer destroy_buffer=(PFN_vkDestroyBuffer)gdpa(device,"vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_requirements=(PFN_vkGetBufferMemoryRequirements)gdpa(device,"vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory=(PFN_vkAllocateMemory)gdpa(device,"vkAllocateMemory");
    PFN_vkFreeMemory free_memory=(PFN_vkFreeMemory)gdpa(device,"vkFreeMemory");
    PFN_vkBindBufferMemory bind_buffer_memory=(PFN_vkBindBufferMemory)gdpa(device,"vkBindBufferMemory");
    PFN_vkMapMemory map_memory=(PFN_vkMapMemory)gdpa(device,"vkMapMemory");
    PFN_vkUnmapMemory unmap_memory=(PFN_vkUnmapMemory)gdpa(device,"vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_memory=(PFN_vkFlushMappedMemoryRanges)gdpa(device,"vkFlushMappedMemoryRanges");
    PFN_vkInvalidateMappedMemoryRanges invalidate_memory=(PFN_vkInvalidateMappedMemoryRanges)gdpa(device,"vkInvalidateMappedMemoryRanges");
    PFN_vkCreateFence create_fence=(PFN_vkCreateFence)gdpa(device,"vkCreateFence");
    PFN_vkWaitForFences wait_fence=(PFN_vkWaitForFences)gdpa(device,"vkWaitForFences");
    PFN_vkResetFences reset_fence=(PFN_vkResetFences)gdpa(device,"vkResetFences");
    PFN_vkDestroyFence destroy_fence=(PFN_vkDestroyFence)gdpa(device,"vkDestroyFence");
    PFN_vkDeviceWaitIdle wait_idle=(PFN_vkDeviceWaitIdle)gdpa(device,"vkDeviceWaitIdle");

    if(!get_queue||!create_pool||!destroy_pool||!alloc||!reset_cmd||!begin_cmd||!end_cmd
       ||!barrier||!clear||!copy_image_to_buffer||!submit||!create_buffer||!destroy_buffer
       ||!get_buffer_requirements||!allocate_memory||!free_memory||!bind_buffer_memory
       ||!map_memory||!unmap_memory||!create_fence||!wait_fence||!reset_fence
       ||!destroy_fence||!get_memory_properties||!flush_memory||!invalidate_memory) {
        reportf("FAIL: missing Vulkan entrypoint in dual-readback AHB image test.\n");
        return 0;
    }
    if(!desc || !ahb || desc->format!=AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM
       || desc->layers!=1 || desc->width==0 || desc->height==0
       || desc->stride<desc->width) {
        reportf("FAIL: invalid AHB descriptor passed to dual-readback image test.\n");
        return 0;
    }

    const VkDeviceSize readback_size=(VkDeviceSize)desc->width*(VkDeviceSize)desc->height*4u;
    if(readback_size==0 || readback_size>SIZE_MAX) {
        reportf("FAIL: AHB image readback size overflow.\n");
        return 0;
    }

    VkQueue queue=VK_NULL_HANDLE;
    get_queue(device,queue_family,0,&queue);
    if(queue==VK_NULL_HANDLE) {
        reportf("FAIL: AHB graphics queue is NULL.\n");
        return 0;
    }

    VkCommandPool pool=VK_NULL_HANDLE;
    VkCommandBuffer cmd=VK_NULL_HANDLE;
    VkFence fence=VK_NULL_HANDLE;
    VkBuffer readback_buffer=VK_NULL_HANDLE;
    VkDeviceMemory readback_memory=VK_NULL_HANDLE;
    void *readback_map=NULL;
    VkMemoryPropertyFlags readback_flags=0;
    int staging_ok=0;
    int ahb_cpu_ok=0;
    int mapped=0;

    VkCommandPoolCreateInfo pci={
        .sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex=queue_family
    };
    VkResult vr=create_pool(device,&pci,NULL,&pool);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB dual-readback command pool: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkCommandBufferAllocateInfo cai={
        .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1
    };
    vr=alloc(device,&cai,&cmd);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB dual-readback command buffer: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }

    VkBufferCreateInfo readback_info={
        .sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size=readback_size,
        .usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode=VK_SHARING_MODE_EXCLUSIVE
    };
    vr=create_buffer(device,&readback_info,NULL,&readback_buffer);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB staging VkBuffer creation: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkMemoryRequirements readback_req={0};
    get_buffer_requirements(device,readback_buffer,&readback_req);
    VkPhysicalDeviceMemoryProperties memory_properties={0};
    get_memory_properties(physical,&memory_properties);
    uint32_t readback_type=UINT32_MAX;
    for(uint32_t i=0;i<memory_properties.memoryTypeCount;i++) {
        VkMemoryPropertyFlags flags=memory_properties.memoryTypes[i].propertyFlags;
        if(!(readback_req.memoryTypeBits&(1u<<i)) ||
           !(flags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        if(readback_type==UINT32_MAX ||
           ((flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
            !(readback_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))) {
            readback_type=i;
            readback_flags=flags;
        }
    }
    if(readback_type==UINT32_MAX) {
        reportf("FAIL: no HOST_VISIBLE memory type for independent AHB image readback.\n");
        goto done;
    }
    VkMemoryAllocateInfo readback_alloc={
        .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=readback_req.size,
        .memoryTypeIndex=readback_type
    };
    vr=allocate_memory(device,&readback_alloc,NULL,&readback_memory);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB staging memory allocation: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=bind_buffer_memory(device,readback_buffer,readback_memory,0);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB staging memory bind: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=map_memory(device,readback_memory,0,VK_WHOLE_SIZE,0,&readback_map);
    if(vr!=VK_SUCCESS || !readback_map) {
        reportf("FAIL: AHB staging memory map: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    mapped=1;
    reportf("AHB independent readback staging: size=%llu memoryType=%u flags=0x%x.\n",
            (unsigned long long)readback_size,readback_type,readback_flags);

    VkFenceCreateInfo fci={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vr=create_fence(device,&fci,NULL,&fence);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB dual-readback fence: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }

    static const float rgba[5][4]={{0,1,0,1},{1,0,0,1},{0,0,1,1},{1,1,1,1},{0,0,0,1}};
    static const uint8_t expected[5][4]={{0,255,0,255},{255,0,0,255},{0,0,255,255},{255,255,255,255},{0,0,0,255}};
    static const char *names[5]={"GREEN","RED","BLUE","WHITE","BLACK"};
    VkImageSubresourceRange range={
        .aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.baseMipLevel=0,
        .levelCount=1,.baseArrayLayer=0,.layerCount=1
    };
    VkBufferImageCopy copy_region={
        .bufferOffset=0,.bufferRowLength=0,.bufferImageHeight=0,
        .imageSubresource={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.mipLevel=0,
                           .baseArrayLayer=0,.layerCount=1},
        .imageOffset={0,0,0},
        .imageExtent={desc->width,desc->height,1}
    };
    int staging_all=1, cpu_all=1;
    reportf("AHB GPU write stress: 5 image clears; each clear is copied to an ordinary HOST_VISIBLE VkBuffer before CPU verification.\n");

    for(uint32_t n=0;n<5;n++) {
        vr=reset_cmd(cmd,0);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: reset AHB command buffer %u: %s (%d).\n",n+1,vk_result_name(vr),vr);
            staging_all=0; cpu_all=0; break;
        }
        if(n) {
            vr=reset_fence(device,1,&fence);
            if(vr!=VK_SUCCESS) {
                reportf("FAIL: reset AHB fence %u: %s (%d).\n",n+1,vk_result_name(vr),vr);
                staging_all=0; cpu_all=0; break;
            }
        }
        memset(readback_map,0xcd,(size_t)readback_size);
        if(!(readback_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            VkMappedMemoryRange flush_range={
                .sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory=readback_memory,.offset=0,.size=VK_WHOLE_SIZE
            };
            vr=flush_memory(device,1,&flush_range);
            if(vr!=VK_SUCCESS) {
                reportf("FAIL: flush AHB staging sentinel: %s (%d).\n",vk_result_name(vr),vr);
                staging_all=0; cpu_all=0; break;
            }
        }
        VkCommandBufferBeginInfo bi={
            .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
        };
        vr=begin_cmd(cmd,&bi);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: begin AHB command buffer %u: %s (%d).\n",n+1,vk_result_name(vr),vr);
            staging_all=0; cpu_all=0; break;
        }

        VkImageMemoryBarrier acquire={
            .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask=0,.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout=n?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT,
            .dstQueueFamilyIndex=queue_family,
            .image=image,.subresourceRange=range
        };
        barrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                0,0,NULL,0,NULL,1,&acquire);

        VkClearColorValue color;
        memcpy(color.float32,rgba[n],sizeof(rgba[n]));
        clear(cmd,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&color,1,&range);

        VkImageMemoryBarrier to_read={
            .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .image=image,.subresourceRange=range
        };
        barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                0,0,NULL,0,NULL,1,&to_read);
        copy_image_to_buffer(cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             readback_buffer,1,&copy_region);

        VkBufferMemoryBarrier host_barrier={
            .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask=VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .buffer=readback_buffer,.offset=0,.size=VK_WHOLE_SIZE
        };
        barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
                0,0,NULL,1,&host_barrier,0,NULL);

        VkImageMemoryBarrier release={
            .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT,.dstAccessMask=0,
            .oldLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout=VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex=queue_family,
            .dstQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT,
            .image=image,.subresourceRange=range
        };
        barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                0,0,NULL,0,NULL,1,&release);

        vr=end_cmd(cmd);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: end AHB command buffer %u: %s (%d).\n",n+1,vk_result_name(vr),vr);
            staging_all=0; cpu_all=0; break;
        }
        VkSubmitInfo si={
            .sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount=1,.pCommandBuffers=&cmd
        };
        vr=submit(queue,1,&si,fence);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: AHB queue submit %u: %s (%d).\n",n+1,vk_result_name(vr),vr);
            staging_all=0; cpu_all=0; break;
        }
        vr=wait_fence(device,1,&fence,VK_TRUE,10000000000ULL);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: AHB GPU fence %u: %s (%d).\n",n+1,vk_result_name(vr),vr);
            staging_all=0; cpu_all=0; break;
        }
        reportf("INFO: AHB image fence signalled for %s; byte/pixel readback remains the pass criterion.\n",names[n]);

        if(!(readback_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            VkMappedMemoryRange invalidate_range={
                .sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory=readback_memory,.offset=0,.size=VK_WHOLE_SIZE
            };
            vr=invalidate_memory(device,1,&invalidate_range);
            if(vr!=VK_SUCCESS) {
                reportf("FAIL: invalidate AHB staging memory: %s (%d).\n",vk_result_name(vr),vr);
                staging_all=0;
            }
        }

        const uint8_t *gpu_pixels=(const uint8_t *)readback_map;
        size_t gpu_bad_pixels=0, first_gpu_bad=SIZE_MAX;
        for(uint32_t y=0;y<desc->height;y++) {
            for(uint32_t x=0;x<desc->width;x++) {
                const uint8_t *px=gpu_pixels+((size_t)y*desc->width+x)*4u;
                if(memcmp(px,expected[n],4u)!=0) {
                    if(first_gpu_bad==SIZE_MAX) first_gpu_bad=(size_t)y*desc->width+x;
                    gpu_bad_pixels++;
                }
            }
        }
        if(gpu_bad_pixels) {
            reportf("FAIL: AHB GPU->Vulkan-staging %s: mismatched pixels=%llu/%llu first=%llu RGBA=(%u,%u,%u,%u); expected=(%u,%u,%u,%u).\n",
                    names[n],(unsigned long long)gpu_bad_pixels,
                    (unsigned long long)((size_t)desc->width*desc->height),
                    (unsigned long long)first_gpu_bad,
                    gpu_pixels[first_gpu_bad*4u],gpu_pixels[first_gpu_bad*4u+1],
                    gpu_pixels[first_gpu_bad*4u+2],gpu_pixels[first_gpu_bad*4u+3],
                    expected[n][0],expected[n][1],expected[n][2],expected[n][3]);
            staging_all=0;
        } else {
            reportf("PASS: AHB GPU->Vulkan-staging %s readback matched every pixel (%ux%u).\n",
                    names[n],desc->width,desc->height);
        }

        void *cpu=NULL;
        int ar=AHardwareBuffer_lock(ahb,AHARDWAREBUFFER_USAGE_CPU_READ_RARELY,-1,NULL,&cpu);
        if(ar!=0 || !cpu) {
            reportf("FAIL: AHB direct CPU read lock %u returned %d.\n",n+1,ar);
            cpu_all=0;
            continue;
        }
        const uint8_t *cpu_bytes=(const uint8_t *)cpu;
        size_t cpu_bad_pixels=0, first_cpu_bad=SIZE_MAX;
        uint8_t first_cpu_rgba[4]={0,0,0,0};
        for(uint32_t y=0;y<desc->height;y++) {
            for(uint32_t x=0;x<desc->width;x++) {
                const uint8_t *px=cpu_bytes+((size_t)y*desc->stride+x)*4u;
                if(memcmp(px,expected[n],4u)!=0) {
                    if(first_cpu_bad==SIZE_MAX) {
                        first_cpu_bad=(size_t)y*desc->width+x;
                        memcpy(first_cpu_rgba,px,4u);
                    }
                    cpu_bad_pixels++;
                }
            }
        }
        ar=AHardwareBuffer_unlock(ahb,NULL);
        if(ar!=0) {
            reportf("FAIL: AHB CPU unlock %u returned %d.\n",n+1,ar);
            cpu_all=0;
        }
        if(cpu_bad_pixels) {
            const uint32_t first_x=(uint32_t)(first_cpu_bad%desc->width);
            const uint32_t first_y=(uint32_t)(first_cpu_bad/desc->width);
            reportf("FAIL: AHB direct CPU %s readback mismatches=%llu/%llu first=(%u,%u) RGBA=(%u,%u,%u,%u).\n",
                    names[n],(unsigned long long)cpu_bad_pixels,
                    (unsigned long long)((size_t)desc->width*desc->height),
                    first_x,first_y,first_cpu_rgba[0],first_cpu_rgba[1],
                    first_cpu_rgba[2],first_cpu_rgba[3]);
            cpu_all=0;
        } else {
            reportf("PASS: AHB direct CPU %s readback matched every pixel.\n",names[n]);
        }
    }

    staging_ok=staging_all;
    ahb_cpu_ok=cpu_all;
    reportf("AHB GPU WRITE/VULKAN READBACK RESULT: %s (5/5 full-image checks).\n",
            staging_ok?"PASS":"FAIL");
    reportf("AHB GPU WRITE/AHB-CPU READBACK RESULT: %s (5/5 full-image checks).\n",
            ahb_cpu_ok?"PASS":"FAIL");
    reportf("AHB GPU WRITE/CPU READBACK RESULT: %s (Vulkan staging=%s, AHB lock=%s).\n",
            staging_ok&&ahb_cpu_ok?"PASS":"FAIL",
            staging_ok?"PASS":"FAIL",ahb_cpu_ok?"PASS":"FAIL");

done:
    if(wait_idle) (void)wait_idle(device);
    if(mapped && readback_memory!=VK_NULL_HANDLE) unmap_memory(device,readback_memory);
    if(fence!=VK_NULL_HANDLE) destroy_fence(device,fence,NULL);
    if(pool!=VK_NULL_HANDLE) destroy_pool(device,pool,NULL);
    if(readback_buffer!=VK_NULL_HANDLE) destroy_buffer(device,readback_buffer,NULL);
    if(readback_memory!=VK_NULL_HANDLE) free_memory(device,readback_memory,NULL);
    return staging_ok && ahb_cpu_ok;
}


/* Re-import one unchanged Android allocation through fresh Vulkan image/memory
 * objects. The AHardwareBuffer itself is never replaced or released in this loop. */
static int
run_ahb_same_object_reimport_stress(
        VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
        VkPhysicalDevice physical,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_ahb_properties,
        PFN_vkCreateImage create_image, PFN_vkDestroyImage destroy_image,
        PFN_vkGetImageMemoryRequirements get_image_memory_requirements,
        PFN_vkAllocateMemory allocate_memory,
        PFN_vkBindImageMemory bind_image_memory,
        PFN_vkFreeMemory free_memory, PFN_vkDeviceWaitIdle wait_idle,
        const VkImageCreateInfo *image_info, AHardwareBuffer *ahb,
        const AHardwareBuffer_Desc *desc, uint32_t queue_family,
        uint32_t cycles)
{
    if (!device || !gdpa || !physical || !get_memory_properties
            || !get_ahb_properties || !create_image || !destroy_image
            || !get_image_memory_requirements || !allocate_memory
            || !bind_image_memory || !free_memory || !wait_idle
            || !image_info || !ahb || !desc || cycles == 0) {
        reportf("BLOCKED: AHB same-object reimport prerequisites are incomplete.\n");
        reportf("AHB SAME-OBJECT REIMPORT RESULT: BLOCKED\n");
        return 0;
    }

    uint32_t completed = 0;
    uint32_t gpu_checkpoints = 0;
    const uint32_t expected_checkpoints = 1u + cycles / 25u;
    uint32_t failed_cycle = 0;
    reportf("\nAHB SAME-OBJECT REIMPORT STRESS: %u fresh VkImage/VkDeviceMemory import lifecycles on one unchanged AHardwareBuffer.\n",
            cycles);

    for (uint32_t cycle = 0; cycle < cycles; cycle++) {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        int cycle_ok = 1;
        VkAndroidHardwareBufferPropertiesANDROID properties = {
            .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        };
        VkResult vr = get_ahb_properties(device, ahb, &properties);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: same-AHB reimport cycle %u property query: %s (%d).\n",
                    cycle + 1, vk_result_name(vr), vr);
            cycle_ok = 0;
        }

        if (cycle_ok) {
            vr = create_image(device, image_info, NULL, &image);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: same-AHB reimport cycle %u vkCreateImage: %s (%d).\n",
                        cycle + 1, vk_result_name(vr), vr);
                cycle_ok = 0;
            }
        }

        uint32_t memory_type = UINT32_MAX;
        VkMemoryRequirements requirements = {0};
        if (cycle_ok) {
            get_image_memory_requirements(device, image, &requirements);
            const uint32_t compatible = requirements.memoryTypeBits & properties.memoryTypeBits;
            for (uint32_t i = 0; i < 32; i++) {
                if (compatible & (1u << i)) {
                    memory_type = i;
                    break;
                }
            }
            if (memory_type == UINT32_MAX || properties.allocationSize < requirements.size) {
                reportf("FAIL: same-AHB reimport cycle %u incompatible memory type/size (req=0x%x AHB=0x%x alloc=%llu reqSize=%llu).\n",
                        cycle + 1, requirements.memoryTypeBits, properties.memoryTypeBits,
                        (unsigned long long)properties.allocationSize,
                        (unsigned long long)requirements.size);
                cycle_ok = 0;
            }
        }

        if (cycle_ok) {
            VkImportAndroidHardwareBufferInfoANDROID import_info = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
                .buffer = ahb,
            };
            VkMemoryDedicatedAllocateInfo dedicated_info = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                .pNext = &import_info,
                .image = image,
            };
            VkMemoryAllocateInfo allocation_info = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .pNext = &dedicated_info,
                .allocationSize = properties.allocationSize,
                .memoryTypeIndex = memory_type,
            };
            vr = allocate_memory(device, &allocation_info, NULL, &memory);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: same-AHB reimport cycle %u vkAllocateMemory: %s (%d).\n",
                        cycle + 1, vk_result_name(vr), vr);
                cycle_ok = 0;
            }
        }

        if (cycle_ok) {
            vr = bind_image_memory(device, image, memory, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: same-AHB reimport cycle %u vkBindImageMemory: %s (%d).\n",
                        cycle + 1, vk_result_name(vr), vr);
                cycle_ok = 0;
            }
        }

        if (cycle_ok && (cycle == 0 || ((cycle + 1u) % 25u) == 0u)) {
            if (run_ahb_gpu_write_readback(device, gdpa, physical,
                    get_memory_properties, image, ahb, desc, queue_family)) {
                gpu_checkpoints++;
                reportf("PASS: same-AHB GPU/readback checkpoint %u/%u after reimport cycle %u.\n",
                        gpu_checkpoints, expected_checkpoints, cycle + 1);
            } else {
                reportf("FAIL: same-AHB GPU/readback checkpoint %u after reimport cycle %u.\n",
                        gpu_checkpoints + 1, cycle + 1);
                cycle_ok = 0;
            }
        }

        vr = wait_idle(device);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: same-AHB reimport cycle %u vkDeviceWaitIdle: %s (%d).\n",
                    cycle + 1, vk_result_name(vr), vr);
            cycle_ok = 0;
        }
        if (image != VK_NULL_HANDLE) destroy_image(device, image, NULL);
        if (memory != VK_NULL_HANDLE) free_memory(device, memory, NULL);

        if (!cycle_ok) {
            failed_cycle = cycle + 1;
            break;
        }
        completed++;
    }

    reportf("AHB SAME-OBJECT REIMPORT SUMMARY: %u/%u imports completed; GPU/readback checkpoints=%u/%u; failedCycle=%u.\n",
            completed, cycles, gpu_checkpoints, expected_checkpoints, failed_cycle);
    const int passed = completed == cycles && gpu_checkpoints == expected_checkpoints;
    reportf("AHB SAME-OBJECT REIMPORT RESULT: %s (same Android Hardware Buffer reused; no replacement allocation between cycles).\n",
            passed ? "PASS" : "FAIL");
    return passed;
}

struct mate9_native_handle_view {
    int version;
    int numFds;
    int numInts;
    int data[];
};
typedef const void *(*PFN_mate9_get_ahb_native_handle)(const AHardwareBuffer *);
static const struct mate9_native_handle_view *
mate9_get_ahb_native_handle(void *icd_library, AHardwareBuffer *ahb)
{
    PFN_mate9_get_ahb_native_handle get_handle =
            (PFN_mate9_get_ahb_native_handle)dlsym(icd_library, "AHardwareBuffer_getNativeHandle");
    if (!get_handle)
        get_handle = (PFN_mate9_get_ahb_native_handle)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle");
    return get_handle ? (const struct mate9_native_handle_view *)get_handle(ahb) : NULL;
}
static void
report_ahb_fd_diagnostics(int fd, int index)
{
    struct stat st;
    if (fstat(fd,&st)==0) {
        reportf("  fd[%d] fstat: dev=%llu ino=%llu mode=0%o size=%lld.\n",
                index,(unsigned long long)st.st_dev,(unsigned long long)st.st_ino,
                (unsigned)st.st_mode,(long long)st.st_size);
    } else {
        reportf("  fd[%d] fstat failed: errno=%d (%s).\n",index,errno,strerror(errno));
    }

    char link_path[64], link_target[256];
    snprintf(link_path,sizeof(link_path),"/proc/self/fd/%d",fd);
    ssize_t link_len=readlink(link_path,link_target,sizeof(link_target)-1);
    if(link_len>=0) {
        link_target[link_len]='\0';
        reportf("  fd[%d] link: %s.\n",index,link_target);
    } else {
        reportf("  fd[%d] readlink failed: errno=%d (%s).\n",index,errno,strerror(errno));
    }

    char info_path[64];
    snprintf(info_path,sizeof(info_path),"/proc/self/fdinfo/%d",fd);
    FILE *info=fopen(info_path,"r");
    if(!info) {
        reportf("  fd[%d] fdinfo unavailable: errno=%d (%s).\n",index,errno,strerror(errno));
        return;
    }
    char line[256];
    unsigned count=0;
    while(count<24 && fgets(line,sizeof(line),info)) {
        reportf("  fd[%d] fdinfo: %s",index,line);
        count++;
    }
    if(!count) reportf("  fd[%d] fdinfo is empty.\n",index);
    fclose(info);
}

static int
report_ahb_native_handle_layout(void *icd_library, AHardwareBuffer *ahb)
{
    const struct mate9_native_handle_view *handle = mate9_get_ahb_native_handle(icd_library, ahb);
    if (!handle) {
        reportf("INFO: AHardwareBuffer_getNativeHandle is not visible in this linker namespace; native-handle details unavailable.\n");
        return -1;
    }
    if (handle->numFds < 0 || handle->numFds > 16 || handle->numInts < 0 || handle->numInts > 128) {
        reportf("WARN: native_handle dimensions rejected (fds=%d ints=%d).\n", handle->numFds, handle->numInts);
        return -1;
    }
    reportf("AHB native_handle: version=%d numFds=%d numInts=%d.\n",
            handle->version, handle->numFds, handle->numInts);
    off_t largest_size = -1;
    int largest_index = -1;
    for (int i = 0; i < handle->numFds; i++) {
        int fd = handle->data[i];
        if (fd < 0) {
            reportf("AHB native_handle fd[%d] is invalid (%d).\n", i, fd);
            continue;
        }
        off_t saved = lseek(fd, 0, SEEK_CUR);
        errno = 0;
        off_t size = lseek(fd, 0, SEEK_END);
        int seek_error = errno;
        if (saved >= 0) (void)lseek(fd, saved, SEEK_SET);
        else (void)lseek(fd, 0, SEEK_SET);
        reportf("AHB native_handle fd[%d]=%d size=%lld lseek_errno=%d.\n",
                i, fd, (long long)size, seek_error);
        report_ahb_fd_diagnostics(fd,i);
        if (size > largest_size) { largest_size = size; largest_index = i; }
    }
    if (largest_index >= 0)
        reportf("AHB largest-FD fallback candidate: index=%d size=%lld (Mesa ARM fallback selects the largest buffer FD when it cannot parse the layout).\n",
                largest_index, (long long)largest_size);
    reportf("AHB native_handle integer payload (%d ints):", handle->numInts);
    for (int i = 0; i < handle->numInts; i++) {
        if ((i % 8) == 0) reportf("\n  [%02d]", i);
        reportf(" %08x", (unsigned)handle->data[handle->numFds + i]);
    }
    reportf("\n");
    return largest_index >= 0 ? handle->data[largest_index] : -1;
}
static void
report_rgba8_drm_modifiers(PFN_vkGetPhysicalDeviceFormatProperties2 get_format_properties2,
                           VkPhysicalDevice physical)
{
    if (!get_format_properties2) {
        reportf("DRM modifier query: vkGetPhysicalDeviceFormatProperties2 unavailable.\n");
        return;
    }
    VkDrmFormatModifierPropertiesListEXT list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &list,
    };
    get_format_properties2(physical, VK_FORMAT_R8G8B8A8_UNORM, &props);
    uint32_t count = list.drmFormatModifierCount;
    reportf("RGBA8 DRM format modifier count=%u.\n", count);
    if (!count) return;
    if (count > 128) { reportf("WARN: DRM modifier list capped at 128 entries.\n"); count = 128; }
    VkDrmFormatModifierPropertiesEXT *items =
            (VkDrmFormatModifierPropertiesEXT *)calloc(count, sizeof(*items));
    if (!items) { reportf("WARN: DRM modifier list allocation failed.\n"); return; }
    list.drmFormatModifierCount = count;
    list.pDrmFormatModifierProperties = items;
    get_format_properties2(physical, VK_FORMAT_R8G8B8A8_UNORM, &props);
    const VkFormatFeatureFlags required =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    int linear_found = 0;
    for (uint32_t i = 0; i < list.drmFormatModifierCount && i < count; i++) {
        reportf("RGBA8 DRM modifier[%u]=0x%llx planes=%u features=0x%x%s.\n",
                i, (unsigned long long)items[i].drmFormatModifier,
                items[i].drmFormatModifierPlaneCount, items[i].drmFormatModifierTilingFeatures,
                items[i].drmFormatModifier == 0 ? " (LINEAR)" : "");
        if (items[i].drmFormatModifier == 0) {
            linear_found = 1;
            reportf("RGBA8 LINEAR modifier feature check: required=0x%x available=0x%x result=%s.\n",
                    required, items[i].drmFormatModifierTilingFeatures,
                    (items[i].drmFormatModifierTilingFeatures & required) == required ? "PASS" : "FAIL");
        }
    }
    if (!linear_found) reportf("WARN: RGBA8 LINEAR DRM modifier is not advertised by PanVK.\n");
    free(items);
}


/*
 * R4 differential control: import the very same Android BLOB allocation through
 * VK_EXT_external_memory_dma_buf / VK_KHR_external_memory_fd, bypassing the
 * VK_ANDROID_external_memory_android_hardware_buffer import path.
 *
 * A separate VkDevice is used so a failed raw-FD submission cannot poison the
 * AHB-extension test device. The source FD is duplicated because Vulkan takes
 * ownership of the duplicate only after a successful vkAllocateMemory call.
 */
static int
run_raw_dmabuf_buffer_probe(
        PFN_vkCreateDevice create_device_fn,
        PFN_vkGetDeviceProcAddr get_device_proc_addr,
        PFN_vkGetPhysicalDeviceExternalBufferProperties get_external_buffer_properties,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        VkPhysicalDevice physical, uint32_t queue_family, void *icd_library,
        AHardwareBuffer *ahb, uint32_t byte_size, uint32_t case_index)
{
    reportf("\n--- RAW DMA-BUF FD CONTROL %u: %u bytes ---\n", case_index, byte_size);
    reportf("Path: VK_EXT_external_memory_dma_buf + VK_KHR_external_memory_fd; no AHB Vulkan import chain.\n");

    const struct mate9_native_handle_view *handle =
            mate9_get_ahb_native_handle(icd_library, ahb);
    if (!handle || handle->numFds <= 0 || handle->numFds > 16) {
        reportf("BLOCKED: AHardwareBuffer native handle/FD list is unavailable.\n");
        reportf("RAW DMA-BUF FD CONTROL RESULT: BLOCKED\n");
        return 0;
    }

    int source_fd = -1;
    off_t source_size = -1;
    for (int i = 0; i < handle->numFds; i++) {
        int candidate = handle->data[i];
        if (candidate < 0)
            continue;
        char path[64], target[256];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", candidate);
        ssize_t n = readlink(path, target, sizeof(target) - 1);
        if (n < 0)
            continue;
        target[n] = '\0';
        if (!strstr(target, "dmabuf"))
            continue;

        off_t old_offset = lseek(candidate, 0, SEEK_CUR);
        errno = 0;
        off_t measured = lseek(candidate, 0, SEEK_END);
        int seek_errno = errno;
        if (old_offset >= 0)
            (void)lseek(candidate, old_offset, SEEK_SET);
        reportf("RAW DMA-BUF candidate: fd_index=%d fd=%d link=%s lseek_size=%lld errno=%d.\n",
                i, candidate, target, (long long)measured, seek_errno);
        if (measured >= 0 && measured > source_size) {
            source_fd = candidate;
            source_size = measured;
        } else if (source_fd < 0) {
            source_fd = candidate;
        }
    }

    if (source_fd < 0) {
        reportf("BLOCKED: no native-handle FD was identified as an anon_inode:dmabuf.\n");
        reportf("RAW DMA-BUF FD CONTROL RESULT: BLOCKED\n");
        return 0;
    }
    struct stat source_stat;
    if (fstat(source_fd, &source_stat) == 0) {
        reportf("RAW DMA-BUF source: dev=%llu ino=%llu mode=0%o st_size=%lld requested=%u.\n",
                (unsigned long long)source_stat.st_dev,
                (unsigned long long)source_stat.st_ino,
                (unsigned)source_stat.st_mode,
                (long long)source_stat.st_size, byte_size);
    }
    if (source_size >= 0 && (uint64_t)source_size < byte_size) {
        reportf("BLOCKED: DMA-BUF reported size %lld is smaller than requested %u bytes.\n",
                (long long)source_size, byte_size);
        reportf("RAW DMA-BUF FD CONTROL RESULT: BLOCKED\n");
        return 0;
    }

    const char *extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
        VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME
    };
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_family,
        .queueCount = 1,
        .pQueuePriorities = &priority
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = (uint32_t)(sizeof(extensions) / sizeof(extensions[0])),
        .ppEnabledExtensionNames = extensions
    };
    VkDevice device = VK_NULL_HANDLE;
    VkResult vr = create_device_fn(physical, &dci, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("BLOCKED: raw DMA-BUF VkDevice creation: %s (%d).\n",
                vk_result_name(vr), vr);
        reportf("RAW DMA-BUF FD CONTROL RESULT: BLOCKED\n");
        return 0;
    }

    PFN_vkDestroyDevice destroy_device =
            (PFN_vkDestroyDevice)get_device_proc_addr(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_queue =
            (PFN_vkGetDeviceQueue)get_device_proc_addr(device, "vkGetDeviceQueue");
    PFN_vkGetMemoryFdPropertiesKHR get_fd_properties =
            (PFN_vkGetMemoryFdPropertiesKHR)get_device_proc_addr(device, "vkGetMemoryFdPropertiesKHR");
    PFN_vkCreateBuffer create_buffer =
            (PFN_vkCreateBuffer)get_device_proc_addr(device, "vkCreateBuffer");
    PFN_vkDestroyBuffer destroy_buffer =
            (PFN_vkDestroyBuffer)get_device_proc_addr(device, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_requirements =
            (PFN_vkGetBufferMemoryRequirements)get_device_proc_addr(device, "vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory =
            (PFN_vkAllocateMemory)get_device_proc_addr(device, "vkAllocateMemory");
    PFN_vkFreeMemory free_memory =
            (PFN_vkFreeMemory)get_device_proc_addr(device, "vkFreeMemory");
    PFN_vkBindBufferMemory bind_buffer_memory =
            (PFN_vkBindBufferMemory)get_device_proc_addr(device, "vkBindBufferMemory");
    PFN_vkCreateCommandPool create_pool =
            (PFN_vkCreateCommandPool)get_device_proc_addr(device, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroy_pool =
            (PFN_vkDestroyCommandPool)get_device_proc_addr(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_cmds =
            (PFN_vkAllocateCommandBuffers)get_device_proc_addr(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_cmd =
            (PFN_vkResetCommandBuffer)get_device_proc_addr(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_cmd =
            (PFN_vkBeginCommandBuffer)get_device_proc_addr(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_cmd =
            (PFN_vkEndCommandBuffer)get_device_proc_addr(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier =
            (PFN_vkCmdPipelineBarrier)get_device_proc_addr(device, "vkCmdPipelineBarrier");
    PFN_vkCmdFillBuffer fill =
            (PFN_vkCmdFillBuffer)get_device_proc_addr(device, "vkCmdFillBuffer");
    PFN_vkCmdCopyBuffer copy_buffer =
            (PFN_vkCmdCopyBuffer)get_device_proc_addr(device, "vkCmdCopyBuffer");
    PFN_vkQueueSubmit submit =
            (PFN_vkQueueSubmit)get_device_proc_addr(device, "vkQueueSubmit");
    PFN_vkCreateFence create_fence =
            (PFN_vkCreateFence)get_device_proc_addr(device, "vkCreateFence");
    PFN_vkWaitForFences wait_fence =
            (PFN_vkWaitForFences)get_device_proc_addr(device, "vkWaitForFences");
    PFN_vkResetFences reset_fence =
            (PFN_vkResetFences)get_device_proc_addr(device, "vkResetFences");
    PFN_vkDestroyFence destroy_fence =
            (PFN_vkDestroyFence)get_device_proc_addr(device, "vkDestroyFence");
    PFN_vkDeviceWaitIdle wait_idle =
            (PFN_vkDeviceWaitIdle)get_device_proc_addr(device, "vkDeviceWaitIdle");
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props = get_memory_properties;
    PFN_vkMapMemory map_memory =
            (PFN_vkMapMemory)get_device_proc_addr(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap_memory =
            (PFN_vkUnmapMemory)get_device_proc_addr(device, "vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_memory =
            (PFN_vkFlushMappedMemoryRanges)get_device_proc_addr(device, "vkFlushMappedMemoryRanges");
    PFN_vkInvalidateMappedMemoryRanges invalidate_memory =
            (PFN_vkInvalidateMappedMemoryRanges)get_device_proc_addr(device, "vkInvalidateMappedMemoryRanges");

    int outcome = -1;
    int imported_fd = -1;
    int staging_mapped = 0;
    int submitted = 0;
    void *staging_map = NULL;
    VkBuffer imported_buffer = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory imported_memory = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkMemoryPropertyFlags staging_flags = 0;
    int gpu_write_pass = 0;
    int gpu_read_pass = 0;
    int ordinary_control_pass = 0;

    if (!destroy_device || !get_queue || !get_fd_properties || !create_buffer
            || !destroy_buffer || !get_buffer_requirements || !allocate_memory
            || !free_memory || !bind_buffer_memory || !create_pool || !destroy_pool
            || !allocate_cmds || !reset_cmd || !begin_cmd || !end_cmd || !barrier
            || !fill || !copy_buffer || !submit || !create_fence || !wait_fence
            || !reset_fence || !destroy_fence || !wait_idle || !get_mem_props
            || !map_memory || !unmap_memory || !flush_memory || !invalidate_memory) {
        reportf("BLOCKED: one or more raw DMA-BUF Vulkan entrypoints are unavailable.\n");
        outcome = 0;
        goto done;
    }

    /* Query the DMA-BUF FD itself before querying buffer usage compatibility.
     * This separates FD acceptance from Vulkan buffer import requirements. */
    VkMemoryFdPropertiesKHR fd_props = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR
    };
    vr = get_fd_properties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                           source_fd, &fd_props);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetMemoryFdPropertiesKHR(DMA_BUF): %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    reportf("RAW DMA-BUF FD property query: PASS; memoryTypeBits=0x%x.\n",
            fd_props.memoryTypeBits);

    VkPhysicalDeviceExternalBufferInfo external_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .flags = 0
    };
    VkExternalBufferProperties external_props = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES
    };
    get_external_buffer_properties(physical, &external_info, &external_props);
    VkExternalMemoryProperties extmem = external_props.externalMemoryProperties;
    reportf("RAW DMA-BUF external VkBuffer properties: features=0x%x compatibleHandleTypes=0x%x.\n",
            extmem.externalMemoryFeatures, extmem.compatibleHandleTypes);
    if (!(extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
            || !(extmem.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)) {
        reportf("BLOCKED: PanVK does not advertise importable DMA_BUF memory for this VkBuffer usage.\n");
        outcome = 0;
        goto done;
    }

    VkExternalMemoryBufferCreateInfo external_create = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_create,
        .size = byte_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &buffer_info, NULL, &imported_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }

    VkMemoryRequirements req = {0};
    get_buffer_requirements(device, imported_buffer, &req);
    uint32_t compatible_bits = req.memoryTypeBits & fd_props.memoryTypeBits;
    reportf("RAW DMA-BUF memory: fdMemoryTypeBits=0x%x bufferReqBits=0x%x compatible=0x%x reqSize=%llu fdSize=%lld.\n",
            fd_props.memoryTypeBits, req.memoryTypeBits, compatible_bits,
            (unsigned long long)req.size, (long long)source_size);
    if (!compatible_bits || (source_size >= 0 && req.size > (VkDeviceSize)source_size)) {
        reportf("BLOCKED: no compatible memory type or VkBuffer requirement exceeds the DMA-BUF size.\n");
        outcome = 0;
        goto done;
    }
    uint32_t memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < 32; i++) {
        if (compatible_bits & (1u << i)) {
            memory_type = i;
            break;
        }
    }
    if (memory_type == UINT32_MAX) {
        reportf("BLOCKED: no VkMemoryType is compatible with the raw DMA-BUF FD.\n");
        outcome = 0;
        goto done;
    }

    imported_fd = dup(source_fd);
    if (imported_fd < 0) {
        reportf("FAIL: dup(DMA-BUF fd=%d) failed: errno=%d (%s).\n",
                source_fd, errno, strerror(errno));
        goto done;
    }
    VkMemoryDedicatedAllocateInfo dedicated_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .buffer = imported_buffer
    };
    VkImportMemoryFdInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = (extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)
                ? &dedicated_info : NULL,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = imported_fd
    };
    VkMemoryAllocateInfo import_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = req.size,
        .memoryTypeIndex = memory_type
    };
    vr = allocate_memory(device, &import_alloc, NULL, &imported_memory);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkAllocateMemory(import raw DMA-BUF): %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    imported_fd = -1; /* Ownership transferred to Vulkan on successful import. */
    reportf("PASS: Vulkan imported the AHB's DMA-BUF FD directly, without the AHB import chain.\n");
    vr = bind_buffer_memory(device, imported_buffer, imported_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkBindBufferMemory(raw DMA-BUF): %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    reportf("PASS: raw DMA-BUF VkBuffer memory bound at offset 0.\n");

    VkBufferCreateInfo staging_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = byte_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &staging_info, NULL, &staging_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF staging VkBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkMemoryRequirements staging_req = {0};
    get_buffer_requirements(device, staging_buffer, &staging_req);
    VkPhysicalDeviceMemoryProperties mem_props = {0};
    get_mem_props(physical, &mem_props);
    uint32_t staging_type = UINT32_MAX;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = mem_props.memoryTypes[i].propertyFlags;
        if (!(staging_req.memoryTypeBits & (1u << i))
                || !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            continue;
        if (staging_type == UINT32_MAX
                || ((flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                    && !(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))) {
            staging_type = i;
            staging_flags = flags;
        }
    }
    if (staging_type == UINT32_MAX) {
        reportf("BLOCKED: no HOST_VISIBLE memory type for raw DMA-BUF readback.\n");
        outcome = 0;
        goto done;
    }
    VkMemoryAllocateInfo staging_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = staging_req.size,
        .memoryTypeIndex = staging_type
    };
    vr = allocate_memory(device, &staging_alloc, NULL, &staging_memory);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF staging memory allocation: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    vr = bind_buffer_memory(device, staging_buffer, staging_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF staging memory bind: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    vr = map_memory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &staging_map);
    if (vr != VK_SUCCESS || !staging_map) {
        reportf("FAIL: raw DMA-BUF staging memory map: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    staging_mapped = 1;
    reportf("RAW DMA-BUF staging: size=%u memoryType=%u flags=0x%x.\n",
            byte_size, staging_type, staging_flags);

    get_queue(device, queue_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: raw DMA-BUF graphics queue is NULL.\n");
        goto done;
    }
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = queue_family
    };
    vr = create_pool(device, &pool_info, NULL, &pool);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF command pool: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkCommandBufferAllocateInfo cmd_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_cmds(device, &cmd_info, &cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vr = create_fence(device, &fence_info, NULL, &fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF fence: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }

    /*
     * Same-device control: before touching the imported allocation, prove that
     * this second VkDevice can submit an ordinary GPU write to its own
     * HOST_VISIBLE staging buffer and read the result back. This isolates
     * generic job-chain/queue failures from external-memory import failures.
     */
    reportf("RAW DMA-BUF SAME-DEVICE ORDINARY BUFFER CONTROL: starting (no external memory, no FOREIGN ownership transfer).\n");
    memset(staging_map, 0xcd, byte_size);
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange control_flush = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_memory(device, 1, &control_flush);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: ordinary-control staging flush: %s (%d).\n", vk_result_name(vr), vr);
            goto done;
        }
    }
    vr = begin_cmd(cmd, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    });
    if (vr != VK_SUCCESS) {
        reportf("FAIL: ordinary-control begin: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    const uint32_t ordinary_pattern = 0x2468ace0u;
    fill(cmd, staging_buffer, 0, VK_WHOLE_SIZE, ordinary_pattern);
    VkBufferMemoryBarrier ordinary_to_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = staging_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &ordinary_to_host, 0, NULL);
    vr = end_cmd(cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: ordinary-control command end: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkSubmitInfo ordinary_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd
    };
    vr = submit(queue, 1, &ordinary_submit, fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: ordinary-control queue submit: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    submitted = 1;
    vr = wait_fence(device, 1, &fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: ordinary-control fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange control_invalidate = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_memory(device, 1, &control_invalidate);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: ordinary-control staging invalidate: %s (%d).\n", vk_result_name(vr), vr);
            goto done;
        }
    }
    const uint32_t *ordinary_data = (const uint32_t *)staging_map;
    size_t ordinary_bad = 0;
    for (size_t i = 0; i < (size_t)byte_size / 4u; i++) {
        if (ordinary_data[i] != ordinary_pattern)
            ordinary_bad++;
    }
    ordinary_control_pass = (ordinary_bad == 0);
    reportf("RAW DMA-BUF SAME-DEVICE ORDINARY BUFFER CONTROL: %s; badWords=%llu/%u.\n",
            ordinary_control_pass ? "PASS" : "FAIL",
            (unsigned long long)ordinary_bad, byte_size / 4u);

    vr = reset_cmd(cmd, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: reset command buffer after ordinary control: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    vr = reset_fence(device, 1, &fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: reset fence after ordinary control: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }

    /* Direction A: independent GPU write to the raw-FD import, then GPU copy to staging. */
    void *cpu = NULL;
    int ar = AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
                                  -1, NULL, &cpu);
    if (ar != 0 || !cpu) {
        reportf("FAIL: raw DMA-BUF CPU prefill lock returned %d.\n", ar);
        goto done;
    }
    memset(cpu, 0x5a, byte_size);
    ar = AHardwareBuffer_unlock(ahb, NULL);
    if (ar != 0) {
        reportf("FAIL: raw DMA-BUF CPU prefill unlock returned %d.\n", ar);
        goto done;
    }

    memset(staging_map, 0xcd, byte_size);
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange flush_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_memory(device, 1, &flush_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: raw DMA-BUF staging sentinel flush: %s (%d).\n",
                    vk_result_name(vr), vr);
            goto done;
        }
    }
    vr = begin_cmd(cmd, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    });
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-write begin: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkBufferMemoryBarrier acquire_write = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .dstQueueFamilyIndex = queue_family,
        .buffer = imported_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 1, &acquire_write, 0, NULL);
    const uint32_t write_pattern = 0x13579bdfu;
    fill(cmd, imported_buffer, 0, VK_WHOLE_SIZE, write_pattern);
    VkBufferMemoryBarrier fill_to_copy = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = imported_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 1, &fill_to_copy, 0, NULL);
    VkBufferCopy copy_region = {.srcOffset = 0, .dstOffset = 0, .size = byte_size};
    copy_buffer(cmd, imported_buffer, staging_buffer, 1, &copy_region);
    VkBufferMemoryBarrier staging_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = staging_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &staging_host, 0, NULL);
    VkBufferMemoryBarrier release_write = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = 0,
        .srcQueueFamilyIndex = queue_family,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .buffer = imported_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, NULL, 1, &release_write, 0, NULL);
    vr = end_cmd(cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-write end: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkSubmitInfo submit_info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd
    };
    vr = submit(queue, 1, &submit_info, fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-write submit: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    submitted = 1;
    vr = wait_fence(device, 1, &fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-write fence: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange invalidate_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_memory(device, 1, &invalidate_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: raw DMA-BUF GPU-write staging invalidate: %s (%d).\n",
                    vk_result_name(vr), vr);
            goto done;
        }
    }
    const uint32_t *write_data = (const uint32_t *)staging_map;
    size_t write_bad = 0, write_first = SIZE_MAX;
    for (size_t i = 0; i < (size_t)byte_size / 4u; i++) {
        if (write_data[i] != write_pattern) {
            if (write_first == SIZE_MAX)
                write_first = i;
            write_bad++;
        }
    }
    gpu_write_pass = (write_bad == 0);
    reportf("RAW DMA-BUF GPU FILL -> VULKAN STAGING: %s; badWords=%llu/%u.\n",
            gpu_write_pass ? "PASS" : "FAIL",
            (unsigned long long)write_bad, byte_size / 4u);
    if (write_bad && write_first != SIZE_MAX)
        reportf("RAW DMA-BUF GPU-write first mismatch: word=%llu observed=%08x expected=%08x.\n",
                (unsigned long long)write_first, write_data[write_first], write_pattern);

    /* Direction B: CPU writes and verifies the AHB, then GPU reads the raw-FD import. */
    ar = AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
                              -1, NULL, &cpu);
    if (ar != 0 || !cpu) {
        reportf("FAIL: raw DMA-BUF CPU pattern lock returned %d.\n", ar);
        goto done;
    }
    uint8_t *input = (uint8_t *)cpu;
    for (uint32_t i = 0; i < byte_size; i++)
        input[i] = (uint8_t)((i * 37u + (i >> 8) + 0x29u) & 0xffu);
    ar = AHardwareBuffer_unlock(ahb, NULL);
    if (ar != 0) {
        reportf("FAIL: raw DMA-BUF CPU pattern unlock returned %d.\n", ar);
        goto done;
    }
    ar = AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_RARELY,
                              -1, NULL, &cpu);
    if (ar != 0 || !cpu) {
        reportf("FAIL: raw DMA-BUF CPU preflight-read lock returned %d.\n", ar);
        goto done;
    }
    const uint8_t *cpu_bytes = (const uint8_t *)cpu;
    size_t cpu_bad = 0;
    for (uint32_t i = 0; i < byte_size; i++) {
        uint8_t expected = (uint8_t)((i * 37u + (i >> 8) + 0x29u) & 0xffu);
        if (cpu_bytes[i] != expected)
            cpu_bad++;
    }
    ar = AHardwareBuffer_unlock(ahb, NULL);
    if (ar != 0) {
        reportf("FAIL: raw DMA-BUF CPU preflight-read unlock returned %d.\n", ar);
        goto done;
    }
    reportf("RAW DMA-BUF CPU WRITE -> CPU READ PREFLIGHT: %s; badBytes=%llu/%u.\n",
            cpu_bad ? "FAIL" : "PASS", (unsigned long long)cpu_bad, byte_size);
    if (cpu_bad)
        goto done;

    memset(staging_map, 0xcd, byte_size);
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange flush_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_memory(device, 1, &flush_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: raw DMA-BUF GPU-read staging sentinel flush: %s (%d).\n",
                    vk_result_name(vr), vr);
            goto done;
        }
    }
    vr = reset_cmd(cmd, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF command-buffer reset: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    vr = reset_fence(device, 1, &fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF fence reset: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    vr = begin_cmd(cmd, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    });
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-read begin: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkBufferMemoryBarrier acquire_read = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .dstQueueFamilyIndex = queue_family,
        .buffer = imported_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 1, &acquire_read, 0, NULL);
    copy_buffer(cmd, imported_buffer, staging_buffer, 1, &copy_region);
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &staging_host, 0, NULL);
    VkBufferMemoryBarrier release_read = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = 0,
        .srcQueueFamilyIndex = queue_family,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .buffer = imported_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, NULL, 1, &release_read, 0, NULL);
    vr = end_cmd(cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-read end: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    submit_info.pCommandBuffers = &cmd;
    vr = submit(queue, 1, &submit_info, fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-read submit: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    submitted = 1;
    vr = wait_fence(device, 1, &fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: raw DMA-BUF GPU-read fence: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange invalidate_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_memory(device, 1, &invalidate_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: raw DMA-BUF GPU-read staging invalidate: %s (%d).\n",
                    vk_result_name(vr), vr);
            goto done;
        }
    }
    const uint8_t *read_data = (const uint8_t *)staging_map;
    size_t read_bad = 0, read_first = SIZE_MAX;
    uint8_t read_first_value = 0;
    for (uint32_t i = 0; i < byte_size; i++) {
        uint8_t expected = (uint8_t)((i * 37u + (i >> 8) + 0x29u) & 0xffu);
        if (read_data[i] != expected) {
            if (read_first == SIZE_MAX) {
                read_first = i;
                read_first_value = read_data[i];
            }
            read_bad++;
        }
    }
    gpu_read_pass = (read_bad == 0);
    reportf("RAW DMA-BUF CPU WRITE -> GPU COPY -> VULKAN STAGING: %s; badBytes=%llu/%u.\n",
            gpu_read_pass ? "PASS" : "FAIL", (unsigned long long)read_bad, byte_size);
    if (read_bad && read_first != SIZE_MAX)
        reportf("RAW DMA-BUF GPU-read first mismatch: offset=%llu observed=%02x expected=%02x.\n",
                (unsigned long long)read_first, read_first_value,
                (unsigned)((read_first * 37u + (read_first >> 8) + 0x29u) & 0xffu));

done:
    if (submitted && wait_idle)
        (void)wait_idle(device);
    if (staging_mapped && staging_memory != VK_NULL_HANDLE)
        unmap_memory(device, staging_memory);
    if (fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, fence, NULL);
    if (pool != VK_NULL_HANDLE && destroy_pool)
        destroy_pool(device, pool, NULL);
    if (staging_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, staging_buffer, NULL);
    if (imported_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, imported_buffer, NULL);
    if (staging_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, staging_memory, NULL);
    if (imported_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, imported_memory, NULL);
    if (imported_fd >= 0)
        close(imported_fd);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);

    int passed = gpu_write_pass && gpu_read_pass;
    if (passed) {
        reportf("RAW DMA-BUF FD CONTROL RESULT: PASS (GPU write and GPU read independently verified).\n");
        return 1;
    }
    if (outcome == 0) {
        reportf("RAW DMA-BUF FD CONTROL RESULT: BLOCKED.\n");
        return 0;
    }
    reportf("RAW DMA-BUF FD CONTROL RESULT: FAIL (GPU write=%s, GPU read=%s).\n",
            gpu_write_pass ? "PASS" : "FAIL", gpu_read_pass ? "PASS" : "FAIL");
    return -1;
}


/* Valid Android/Vulkan external-buffer test. Unlike the old raw-FD probe,
 * this allocates AHARDWAREBUFFER_FORMAT_BLOB with GPU_DATA_BUFFER and imports it
 * through VK_ANDROID_external_memory_android_hardware_buffer. No dedicated
 * allocation is used, as required for AHB-backed VkBuffer resources. */
static int
run_ahb_blob_buffer_case(
        PFN_vkCreateDevice create_device_fn,
        PFN_vkGetDeviceProcAddr get_device_proc_addr,
        PFN_vkGetPhysicalDeviceExternalBufferProperties get_external_buffer_properties,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        VkPhysicalDevice physical, uint32_t queue_family, void *icd_library,
        const char *mesa_log_path, uint32_t byte_size, uint32_t case_index)
{
    reportf("\n--- AHB BLOB GPU BUFFER CASE %u: %u bytes ---\n",case_index,byte_size);
    if(!create_device_fn || !get_device_proc_addr || !get_external_buffer_properties
       || !get_memory_properties || queue_family==UINT32_MAX || byte_size<16
       || (byte_size&3u)!=0) {
        reportf("BLOCKED: invalid prerequisites/size for AHB BLOB buffer case.\n");
        reportf("AHB BLOB BUFFER CASE RESULT: BLOCKED\n");
        return 0;
    }

    AHardwareBuffer_Desc desc={
        .width=byte_size,
        .height=1,
        .layers=1,
        .format=AHARDWAREBUFFER_FORMAT_BLOB,
        .usage=AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER |
               AHARDWAREBUFFER_USAGE_CPU_READ_RARELY |
               AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY
    };
    AHardwareBuffer *ahb=NULL;
    int ar=AHardwareBuffer_allocate(&desc,&ahb);
    if(ar!=0 || !ahb) {
        reportf("BLOCKED: Android AHardwareBuffer_allocate(BLOB,GPU_DATA_BUFFER) returned %d.\n",ar);
        reportf("AHB BLOB BUFFER CASE RESULT: BLOCKED\n");
        return 0;
    }

    AHardwareBuffer_Desc actual={0};
    AHardwareBuffer_describe(ahb,&actual);
    reportf("AHB BLOB actual: width=%u height=%u layers=%u format=0x%x stride=%u usage=0x%llx.\n",
            actual.width,actual.height,actual.layers,actual.format,actual.stride,
            (unsigned long long)actual.usage);
    if(actual.width!=byte_size || actual.height!=1 || actual.layers!=1
       || actual.format!=AHARDWAREBUFFER_FORMAT_BLOB
       || !(actual.usage&AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER)) {
        reportf("BLOCKED: Android returned a BLOB descriptor incompatible with Vulkan buffer requirements.\n");
        reportf("AHB BLOB BUFFER CASE RESULT: BLOCKED\n");
        AHardwareBuffer_release(ahb);
        return 0;
    }
    report_ahb_native_handle_layout(icd_library,ahb);
    (void)run_raw_dmabuf_buffer_probe(create_device_fn, get_device_proc_addr,
            get_external_buffer_properties, get_memory_properties,
            physical, queue_family, icd_library, ahb, byte_size, case_index);
    if (mesa_log_path && mesa_log_path[0]) {
        reportf("\nMESA LOG SNAPSHOT: immediately after RAW DMA-BUF FD control %u (%u bytes).\n",
                case_index, byte_size);
        append_mesa_log_tail(mesa_log_path);
    }

    const char *enabled_extensions[]={
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME
    };
    float priority=1.0f;
    VkDeviceQueueCreateInfo qci={
        .sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex=queue_family,.queueCount=1,.pQueuePriorities=&priority
    };
    VkDeviceCreateInfo dci={
        .sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount=1,.pQueueCreateInfos=&qci,
        .enabledExtensionCount=2,.ppEnabledExtensionNames=enabled_extensions
    };
    VkDevice device=VK_NULL_HANDLE;
    VkResult vr=create_device_fn(physical,&dci,NULL,&device);
    if(vr!=VK_SUCCESS) {
        reportf("BLOCKED: AHB BLOB vkCreateDevice: %s (%d).\n",vk_result_name(vr),vr);
        reportf("AHB BLOB BUFFER CASE RESULT: BLOCKED\n");
        AHardwareBuffer_release(ahb);
        return 0;
    }

    PFN_vkDestroyDevice destroy_device=(PFN_vkDestroyDevice)get_device_proc_addr(device,"vkDestroyDevice");
    PFN_vkGetDeviceQueue get_queue=(PFN_vkGetDeviceQueue)get_device_proc_addr(device,"vkGetDeviceQueue");
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_ahb_properties=
            (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)get_device_proc_addr(device,"vkGetAndroidHardwareBufferPropertiesANDROID");
    PFN_vkCreateBuffer create_buffer=(PFN_vkCreateBuffer)get_device_proc_addr(device,"vkCreateBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_requirements=(PFN_vkGetBufferMemoryRequirements)get_device_proc_addr(device,"vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory=(PFN_vkAllocateMemory)get_device_proc_addr(device,"vkAllocateMemory");
    PFN_vkBindBufferMemory bind_buffer_memory=(PFN_vkBindBufferMemory)get_device_proc_addr(device,"vkBindBufferMemory");
    PFN_vkDestroyBuffer destroy_buffer=(PFN_vkDestroyBuffer)get_device_proc_addr(device,"vkDestroyBuffer");
    PFN_vkFreeMemory free_memory=(PFN_vkFreeMemory)get_device_proc_addr(device,"vkFreeMemory");
    PFN_vkMapMemory map_memory=(PFN_vkMapMemory)get_device_proc_addr(device,"vkMapMemory");
    PFN_vkUnmapMemory unmap_memory=(PFN_vkUnmapMemory)get_device_proc_addr(device,"vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_memory=(PFN_vkFlushMappedMemoryRanges)get_device_proc_addr(device,"vkFlushMappedMemoryRanges");
    PFN_vkInvalidateMappedMemoryRanges invalidate_memory=(PFN_vkInvalidateMappedMemoryRanges)get_device_proc_addr(device,"vkInvalidateMappedMemoryRanges");
    PFN_vkCreateCommandPool create_pool=(PFN_vkCreateCommandPool)get_device_proc_addr(device,"vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroy_pool=(PFN_vkDestroyCommandPool)get_device_proc_addr(device,"vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_cmds=(PFN_vkAllocateCommandBuffers)get_device_proc_addr(device,"vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_cmd=(PFN_vkResetCommandBuffer)get_device_proc_addr(device,"vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_cmd=(PFN_vkBeginCommandBuffer)get_device_proc_addr(device,"vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_cmd=(PFN_vkEndCommandBuffer)get_device_proc_addr(device,"vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier=(PFN_vkCmdPipelineBarrier)get_device_proc_addr(device,"vkCmdPipelineBarrier");
    PFN_vkCmdFillBuffer fill=(PFN_vkCmdFillBuffer)get_device_proc_addr(device,"vkCmdFillBuffer");
    PFN_vkCmdCopyBuffer copy_buffer=(PFN_vkCmdCopyBuffer)get_device_proc_addr(device,"vkCmdCopyBuffer");
    PFN_vkQueueSubmit submit=(PFN_vkQueueSubmit)get_device_proc_addr(device,"vkQueueSubmit");
    PFN_vkCreateFence create_fence=(PFN_vkCreateFence)get_device_proc_addr(device,"vkCreateFence");
    PFN_vkWaitForFences wait_fence=(PFN_vkWaitForFences)get_device_proc_addr(device,"vkWaitForFences");
    PFN_vkResetFences reset_fence=(PFN_vkResetFences)get_device_proc_addr(device,"vkResetFences");
    PFN_vkDestroyFence destroy_fence=(PFN_vkDestroyFence)get_device_proc_addr(device,"vkDestroyFence");
    PFN_vkDeviceWaitIdle wait_idle=(PFN_vkDeviceWaitIdle)get_device_proc_addr(device,"vkDeviceWaitIdle");
    int outcome=-1;

    VkBuffer ahb_buffer=VK_NULL_HANDLE;
    VkBuffer gpu_read_buffer=VK_NULL_HANDLE;
    VkBuffer staging_buffer=VK_NULL_HANDLE;
    VkDeviceMemory ahb_memory=VK_NULL_HANDLE;
    VkDeviceMemory gpu_read_memory=VK_NULL_HANDLE;
    VkDeviceMemory staging_memory=VK_NULL_HANDLE;
    AHardwareBuffer *gpu_read_ahb=NULL;
    VkCommandPool pool=VK_NULL_HANDLE;
    VkCommandBuffer cmd=VK_NULL_HANDLE;
    VkFence fence=VK_NULL_HANDLE;
    VkQueue queue=VK_NULL_HANDLE;
    void *staging_map=NULL;
    int staging_mapped=0;
    int ahb_cpu_locked=0;
    AHardwareBuffer *locked_ahb=NULL;
    int submitted=0;
    void *ahb_cpu=NULL;
    int gpu_write_pass=0;
    int gpu_read_pass=0;
    VkMemoryPropertyFlags staging_flags=0;

    if(!destroy_device||!get_queue||!get_ahb_properties||!create_buffer
       ||!get_buffer_requirements||!allocate_memory||!bind_buffer_memory
       ||!destroy_buffer||!free_memory||!map_memory||!unmap_memory
       ||!flush_memory||!invalidate_memory||!create_pool||!destroy_pool
       ||!allocate_cmds||!reset_cmd||!begin_cmd||!end_cmd||!barrier
       ||!fill||!copy_buffer||!submit||!create_fence||!wait_fence
       ||!reset_fence||!destroy_fence||!wait_idle) {
        reportf("FAIL: required AHB BLOB Vulkan entrypoint missing.\n");
        goto done;
    }

    VkPhysicalDeviceExternalBufferInfo external_info={
        .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
        .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .flags=0
    };
    VkExternalBufferProperties external_props={
        .sType=VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES
    };
    get_external_buffer_properties(physical,&external_info,&external_props);
    VkExternalMemoryProperties extmem=external_props.externalMemoryProperties;
    reportf("AHB BLOB external VkBuffer properties: features=0x%x compatibleHandleTypes=0x%x.\n",
            extmem.externalMemoryFeatures,extmem.compatibleHandleTypes);
    if(!(extmem.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
       || !(extmem.compatibleHandleTypes&VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID)) {
        reportf("BLOCKED: PanVK does not advertise importable Android hardware-buffer memory for this VkBuffer usage.\n");
        outcome=0;
        goto done;
    }

    VkAndroidHardwareBufferPropertiesANDROID ahb_props={
        .sType=VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
    };
    vr=get_ahb_properties(device,ahb,&ahb_props);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkGetAndroidHardwareBufferPropertiesANDROID(BLOB): %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    reportf("AHB BLOB Vulkan memory: allocationSize=%llu memoryTypeBits=0x%x.\n",
            (unsigned long long)ahb_props.allocationSize,ahb_props.memoryTypeBits);
    if(ahb_props.allocationSize<byte_size || ahb_props.memoryTypeBits==0) {
        reportf("BLOCKED: AHB BLOB allocation size/type mask is insufficient for requested byte range.\n");
        outcome=0;
        goto done;
    }

    VkExternalMemoryBufferCreateInfo external_create={
        .sType=VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID
    };
    VkBufferCreateInfo buffer_info={
        .sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext=&external_create,
        .size=byte_size,
        .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode=VK_SHARING_MODE_EXCLUSIVE
    };
    vr=create_buffer(device,&buffer_info,NULL,&ahb_buffer);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkCreateBuffer(AHB BLOB): %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkMemoryRequirements ahb_req={0};
    get_buffer_requirements(device,ahb_buffer,&ahb_req);
    uint32_t compatible_bits=ahb_req.memoryTypeBits&ahb_props.memoryTypeBits;
    uint32_t ahb_type=UINT32_MAX;
    for(uint32_t i=0;i<32;i++) if(compatible_bits&(1u<<i)) { ahb_type=i; break; }
    reportf("AHB BLOB buffer requirements: size=%llu alignment=%llu reqBits=0x%x AHBbits=0x%x compatible=0x%x.\n",
            (unsigned long long)ahb_req.size,(unsigned long long)ahb_req.alignment,
            ahb_req.memoryTypeBits,ahb_props.memoryTypeBits,compatible_bits);
    if(ahb_type==UINT32_MAX || ahb_req.size>ahb_props.allocationSize) {
        reportf("BLOCKED: AHB BLOB has no compatible memory type or allocationSize is smaller than VkBuffer requirements.\n");
        outcome=0;
        goto done;
    }

    /* BLOB-backed VkBuffer imports are not dedicated allocations. */
    VkImportAndroidHardwareBufferInfoANDROID import_ahb={
        .sType=VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .buffer=ahb
    };
    VkMemoryAllocateInfo ahb_alloc={
        .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext=&import_ahb,
        .allocationSize=ahb_props.allocationSize,
        .memoryTypeIndex=ahb_type
    };
    vr=allocate_memory(device,&ahb_alloc,NULL,&ahb_memory);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkAllocateMemory(import AHB BLOB without dedicated allocation): %s (%d).\n",
                vk_result_name(vr),vr);
        goto done;
    }
    reportf("PASS: Vulkan imported the valid AHB BLOB through VK_ANDROID_external_memory_android_hardware_buffer.\n");
    vr=bind_buffer_memory(device,ahb_buffer,ahb_memory,0);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkBindBufferMemory(AHB BLOB): %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    reportf("PASS: AHB BLOB VkBuffer memory bound at offset 0.\n");

    /* Separate fresh BLOB allocation for the CPU->GPU read direction. A failed
     * write job on the first object cannot contaminate queue ownership for this
     * independent direction. */
    AHardwareBuffer_Desc gpu_read_desc=desc;
    ar=AHardwareBuffer_allocate(&gpu_read_desc,&gpu_read_ahb);
    if(ar!=0 || !gpu_read_ahb) {
        reportf("BLOCKED: second AHardwareBuffer_allocate(BLOB,GPU_DATA_BUFFER) for GPU-read direction returned %d.\n",ar);
        outcome=0;
        goto done;
    }
    AHardwareBuffer_Desc gpu_read_actual={0};
    AHardwareBuffer_describe(gpu_read_ahb,&gpu_read_actual);
    reportf("AHB BLOB GPU-read allocation: width=%u height=%u layers=%u format=0x%x stride=%u usage=0x%llx.\n",
            gpu_read_actual.width,gpu_read_actual.height,gpu_read_actual.layers,
            gpu_read_actual.format,gpu_read_actual.stride,
            (unsigned long long)gpu_read_actual.usage);
    if(gpu_read_actual.width!=byte_size || gpu_read_actual.height!=1
       || gpu_read_actual.layers!=1 || gpu_read_actual.format!=AHARDWAREBUFFER_FORMAT_BLOB
       || !(gpu_read_actual.usage&AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER)) {
        reportf("BLOCKED: second AHB BLOB descriptor incompatible with GPU-read direction.\n");
        outcome=0;
        goto done;
    }
    report_ahb_native_handle_layout(icd_library,gpu_read_ahb);
    VkAndroidHardwareBufferPropertiesANDROID gpu_read_props={
        .sType=VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
    };
    vr=get_ahb_properties(device,gpu_read_ahb,&gpu_read_props);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkGetAndroidHardwareBufferPropertiesANDROID(second BLOB): %s (%d).\n",
                vk_result_name(vr),vr);
        goto done;
    }
    VkBufferCreateInfo gpu_read_buffer_info=buffer_info;
    vr=create_buffer(device,&gpu_read_buffer_info,NULL,&gpu_read_buffer);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkCreateBuffer(second AHB BLOB): %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkMemoryRequirements gpu_read_req={0};
    get_buffer_requirements(device,gpu_read_buffer,&gpu_read_req);
    uint32_t gpu_read_compatible=gpu_read_req.memoryTypeBits&gpu_read_props.memoryTypeBits;
    uint32_t gpu_read_type=UINT32_MAX;
    for(uint32_t i=0;i<32;i++) if(gpu_read_compatible&(1u<<i)) { gpu_read_type=i; break; }
    reportf("AHB BLOB GPU-read buffer requirements: size=%llu alignment=%llu reqBits=0x%x AHBbits=0x%x compatible=0x%x.\n",
            (unsigned long long)gpu_read_req.size,(unsigned long long)gpu_read_req.alignment,
            gpu_read_req.memoryTypeBits,gpu_read_props.memoryTypeBits,gpu_read_compatible);
    if(gpu_read_type==UINT32_MAX || gpu_read_props.allocationSize<byte_size
       || gpu_read_req.size>gpu_read_props.allocationSize) {
        reportf("BLOCKED: second AHB BLOB has no compatible memory type or allocationSize is smaller than VkBuffer requirements.\n");
        outcome=0;
        goto done;
    }
    VkImportAndroidHardwareBufferInfoANDROID gpu_read_import={
        .sType=VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .buffer=gpu_read_ahb
    };
    VkMemoryAllocateInfo gpu_read_alloc={
        .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext=&gpu_read_import,
        .allocationSize=gpu_read_props.allocationSize,
        .memoryTypeIndex=gpu_read_type
    };
    vr=allocate_memory(device,&gpu_read_alloc,NULL,&gpu_read_memory);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkAllocateMemory(second AHB BLOB): %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=bind_buffer_memory(device,gpu_read_buffer,gpu_read_memory,0);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: vkBindBufferMemory(second AHB BLOB): %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    reportf("PASS: second independent AHB BLOB was imported and bound for CPU->GPU read direction.\n");

    VkBufferCreateInfo staging_info={
        .sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size=byte_size,
        .usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode=VK_SHARING_MODE_EXCLUSIVE
    };
    vr=create_buffer(device,&staging_info,NULL,&staging_buffer);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB GPU-read staging buffer creation: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkMemoryRequirements staging_req={0};
    get_buffer_requirements(device,staging_buffer,&staging_req);
    VkPhysicalDeviceMemoryProperties mem_props={0};
    get_memory_properties(physical,&mem_props);
    uint32_t staging_type=UINT32_MAX;
    for(uint32_t i=0;i<mem_props.memoryTypeCount;i++) {
        VkMemoryPropertyFlags flags=mem_props.memoryTypes[i].propertyFlags;
        if(!(staging_req.memoryTypeBits&(1u<<i))
           || !(flags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        if(staging_type==UINT32_MAX ||
           ((flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            && !(staging_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))) {
            staging_type=i;
            staging_flags=flags;
        }
    }
    if(staging_type==UINT32_MAX) {
        reportf("FAIL: no HOST_VISIBLE staging memory type for AHB BLOB GPU-read test.\n");
        goto done;
    }
    VkMemoryAllocateInfo staging_alloc={
        .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=staging_req.size,.memoryTypeIndex=staging_type
    };
    vr=allocate_memory(device,&staging_alloc,NULL,&staging_memory);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB staging memory allocation: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=bind_buffer_memory(device,staging_buffer,staging_memory,0);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB staging memory bind: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=map_memory(device,staging_memory,0,VK_WHOLE_SIZE,0,&staging_map);
    if(vr!=VK_SUCCESS || !staging_map) {
        reportf("FAIL: AHB BLOB staging memory map: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    staging_mapped=1;
    reportf("AHB BLOB staging: memoryType=%u flags=0x%x mappedSize=%u.\n",
            staging_type,staging_flags,byte_size);

    get_queue(device,queue_family,0,&queue);
    if(queue==VK_NULL_HANDLE) {
        reportf("FAIL: AHB BLOB graphics queue is NULL.\n");
        goto done;
    }
    VkCommandPoolCreateInfo pool_info={
        .sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex=queue_family
    };
    vr=create_pool(device,&pool_info,NULL,&pool);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB command pool: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkCommandBufferAllocateInfo cmd_info={
        .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1
    };
    vr=allocate_cmds(device,&cmd_info,&cmd);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB command buffer: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkFenceCreateInfo fence_info={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vr=create_fence(device,&fence_info,NULL,&fence);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB fence: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }

    /* Direction A: CPU writes initial bytes, GPU fills the imported BLOB, CPU verifies all words. */
    vr=AHardwareBuffer_lock(ahb,AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,-1,NULL,&ahb_cpu);
    if(vr!=0 || !ahb_cpu) {
        reportf("FAIL: AHB BLOB CPU prefill lock returned %d.\n",vr);
        goto done;
    }
    ahb_cpu_locked=1;
    locked_ahb=ahb;
    memset(ahb_cpu,0x5a,byte_size);
    ar=AHardwareBuffer_unlock(locked_ahb,NULL);
    ahb_cpu_locked=0;
    locked_ahb=NULL;
    ahb_cpu=NULL;
    if(ar!=0) {
        reportf("FAIL: AHB BLOB CPU prefill unlock returned %d.\n",ar);
        goto done;
    }
    memset(staging_map,0xcd,byte_size);
    if(!(staging_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange flush_range={
            .sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory=staging_memory,.offset=0,.size=VK_WHOLE_SIZE
        };
        vr=flush_memory(device,1,&flush_range);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: flush AHB BLOB GPU-write staging sentinel: %s (%d).\n",vk_result_name(vr),vr);
            goto done;
        }
    }
    vr=begin_cmd(cmd,&(VkCommandBufferBeginInfo){
        .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    });
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: begin AHB BLOB GPU-write command: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkBufferMemoryBarrier acquire_write={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=0,.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT,
        .dstQueueFamilyIndex=queue_family,
        .buffer=ahb_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
            0,0,NULL,1,&acquire_write,0,NULL);
    const uint32_t write_pattern=0xa55a3cc3u;
    fill(cmd,ahb_buffer,0,VK_WHOLE_SIZE,write_pattern);
    VkBufferMemoryBarrier fill_to_copy={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=ahb_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
            0,0,NULL,1,&fill_to_copy,0,NULL);
    VkBufferCopy write_copy_region={.srcOffset=0,.dstOffset=0,.size=byte_size};
    copy_buffer(cmd,ahb_buffer,staging_buffer,1,&write_copy_region);
    VkBufferMemoryBarrier staging_write_host={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask=VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=staging_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
            0,0,NULL,1,&staging_write_host,0,NULL);
    VkBufferMemoryBarrier release_write={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT,.dstAccessMask=0,
        .srcQueueFamilyIndex=queue_family,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT,
        .buffer=ahb_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0,0,NULL,1,&release_write,0,NULL);
    vr=end_cmd(cmd);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: end AHB BLOB GPU-write command: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkSubmitInfo submit_info={
        .sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount=1,.pCommandBuffers=&cmd
    };
    vr=submit(queue,1,&submit_info,fence);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB GPU-write queue submit: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    submitted=1;
    vr=wait_fence(device,1,&fence,VK_TRUE,10000000000ULL);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB GPU-write fence: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    reportf("INFO: AHB BLOB GPU-write fence signalled; validating ordinary Vulkan staging bytes and then AHB CPU mapping.\n");
    if(!(staging_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange invalidate_range={
            .sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory=staging_memory,.offset=0,.size=VK_WHOLE_SIZE
        };
        vr=invalidate_memory(device,1,&invalidate_range);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: invalidate AHB BLOB GPU-write staging memory: %s (%d).\n",vk_result_name(vr),vr);
            goto done;
        }
    }
    size_t staging_bad_words=0,staging_first_bad=SIZE_MAX;
    const uint8_t *write_stage=(const uint8_t *)staging_map;
    for(size_t i=0;i<(size_t)byte_size/4u;i++) {
        uint32_t observed=0;
        memcpy(&observed,write_stage+i*4u,4u);
        if(observed!=0xa55a3cc3u) {
            if(staging_first_bad==SIZE_MAX) staging_first_bad=i;
            staging_bad_words++;
        }
    }
    gpu_write_pass=(staging_bad_words==0);
    reportf("AHB BLOB GPU fill -> Vulkan staging: %s; badWords=%llu/%u.\n",
            gpu_write_pass?"PASS":"FAIL",
            (unsigned long long)staging_bad_words,byte_size/4u);
    if(staging_bad_words && staging_first_bad!=SIZE_MAX) {
        uint32_t first_value=0;
        memcpy(&first_value,write_stage+staging_first_bad*4u,4u);
        reportf("AHB BLOB Vulkan-staging first mismatch: word=%llu offset=%llu observed=%08x expected=%08x.\n",
                (unsigned long long)staging_first_bad,
                (unsigned long long)(staging_first_bad*4u),first_value,write_pattern);
    }
    vr=AHardwareBuffer_lock(ahb,AHARDWAREBUFFER_USAGE_CPU_READ_RARELY,-1,NULL,&ahb_cpu);
    if(vr!=0 || !ahb_cpu) {
        reportf("FAIL: AHB BLOB CPU read lock after GPU fill returned %d.\n",vr);
        goto done;
    }
    ahb_cpu_locked=1;
    locked_ahb=ahb;
    size_t bad_words=0,first_bad_word=SIZE_MAX;
    uint32_t first_cpu_value=0;
    for(size_t i=0;i<(size_t)byte_size/4u;i++) {
        uint32_t observed=0;
        memcpy(&observed,(const uint8_t *)ahb_cpu+i*4u,4u);
        if(observed!=write_pattern) {
            if(first_bad_word==SIZE_MAX) {
                first_bad_word=i;
                first_cpu_value=observed;
            }
            bad_words++;
        }
    }
    uint32_t sample0=0,sample1=0,sample2=0,sample3=0;
    memcpy(&sample0,ahb_cpu,4);
    memcpy(&sample1,(const uint8_t *)ahb_cpu+byte_size/4u,4);
    memcpy(&sample2,(const uint8_t *)ahb_cpu+byte_size/2u,4);
    memcpy(&sample3,(const uint8_t *)ahb_cpu+byte_size-4u,4);
    ar=AHardwareBuffer_unlock(locked_ahb,NULL);
    ahb_cpu_locked=0;
    locked_ahb=NULL;
    ahb_cpu=NULL;
    if(ar!=0) {
        reportf("FAIL: AHB BLOB CPU unlock after GPU fill returned %d.\n",ar);
        goto done;
    }
    reportf("AHB BLOB GPU-fill samples: %08x %08x %08x %08x expected=%08x; badWords=%llu/%u.\n",
            sample0,sample1,sample2,sample3,write_pattern,
            (unsigned long long)bad_words,byte_size/4u);
    int ahb_cpu_write_visible=(bad_words==0);
    reportf("AHB BLOB GPU WRITE -> AHB CPU READBACK: %s; badWords=%llu/%u.\n",
            ahb_cpu_write_visible?"PASS":"FAIL",
            (unsigned long long)bad_words,byte_size/4u);
    if(bad_words && first_bad_word!=SIZE_MAX) {
        reportf("AHB BLOB CPU-mapping first mismatch: word=%llu offset=%llu observed=%08x expected=%08x.\n",
                (unsigned long long)first_bad_word,
                (unsigned long long)(first_bad_word*4u),first_cpu_value,write_pattern);
    }
    reportf("AHB BLOB GPU WRITE -> Vulkan staging is the authoritative GPU-write result; direct CPU-lock result is recorded separately.\n");

    /* Direction B: CPU writes a nontrivial byte sequence, GPU copies it into a normal
     * HOST_VISIBLE buffer. This proves GPU reads the AHB, not only that it can import it. */
    vr=AHardwareBuffer_lock(gpu_read_ahb,AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,-1,NULL,&ahb_cpu);
    if(vr!=0 || !ahb_cpu) {
        reportf("FAIL: second AHB BLOB CPU pattern lock returned %d.\n",vr);
        goto done;
    }
    ahb_cpu_locked=1;
    locked_ahb=gpu_read_ahb;
    uint8_t *input=(uint8_t *)ahb_cpu;
    for(uint32_t i=0;i<byte_size;i++)
        input[i]=(uint8_t)((i*37u+(i>>8)+0x29u)&0xffu);
    ar=AHardwareBuffer_unlock(locked_ahb,NULL);
    ahb_cpu_locked=0;
    locked_ahb=NULL;
    ahb_cpu=NULL;
    if(ar!=0) {
        reportf("FAIL: AHB BLOB CPU pattern unlock returned %d.\n",ar);
        goto done;
    }
    /* Verify the CPU-produced source pattern before asking the GPU to read it.
     * This makes a later GPU-copy mismatch attributable to the GPU/import path,
     * rather than an unverified CPU write or mapper operation. */
    vr=AHardwareBuffer_lock(gpu_read_ahb,AHARDWAREBUFFER_USAGE_CPU_READ_RARELY,
            -1,NULL,&ahb_cpu);
    if(vr!=0 || !ahb_cpu) {
        reportf("FAIL: second AHB BLOB CPU preflight-read lock returned %d.\n",vr);
        goto done;
    }
    ahb_cpu_locked=1;
    locked_ahb=gpu_read_ahb;
    size_t cpu_preflight_bad=0,cpu_preflight_first=SIZE_MAX;
    uint8_t cpu_preflight_observed=0;
    const uint8_t *cpu_preflight_bytes=(const uint8_t *)ahb_cpu;
    for(uint32_t i=0;i<byte_size;i++) {
        uint8_t expected=(uint8_t)((i*37u+(i>>8)+0x29u)&0xffu);
        if(cpu_preflight_bytes[i]!=expected) {
            if(cpu_preflight_first==SIZE_MAX) {
                cpu_preflight_first=i;
                cpu_preflight_observed=cpu_preflight_bytes[i];
            }
            cpu_preflight_bad++;
        }
    }
    ar=AHardwareBuffer_unlock(locked_ahb,NULL);
    ahb_cpu_locked=0;
    locked_ahb=NULL;
    ahb_cpu=NULL;
    if(ar!=0) {
        reportf("FAIL: second AHB BLOB CPU preflight-read unlock returned %d.\n",ar);
        goto done;
    }
    reportf("AHB BLOB CPU WRITE -> CPU READ PREFLIGHT: %s; badBytes=%llu/%u.\n",
            cpu_preflight_bad?"FAIL":"PASS",
            (unsigned long long)cpu_preflight_bad,byte_size);
    if(cpu_preflight_bad) {
        reportf("AHB BLOB CPU preflight first mismatch: offset=%llu expected=%02x observed=%02x; GPU-read direction skipped to avoid misattribution.\n",
                (unsigned long long)cpu_preflight_first,
                (unsigned)((cpu_preflight_first*37u+(cpu_preflight_first>>8)+0x29u)&0xffu),
                cpu_preflight_observed);
        goto done;
    }
    memset(staging_map,0xcd,byte_size);
    if(!(staging_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange flush_range={
            .sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory=staging_memory,.offset=0,.size=VK_WHOLE_SIZE
        };
        vr=flush_memory(device,1,&flush_range);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: flush AHB BLOB staging sentinel: %s (%d).\n",vk_result_name(vr),vr);
            goto done;
        }
    }
    vr=reset_cmd(cmd,0);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: reset AHB BLOB command buffer: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=reset_fence(device,1,&fence);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: reset AHB BLOB fence: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=begin_cmd(cmd,&(VkCommandBufferBeginInfo){
        .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    });
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: begin AHB BLOB GPU-read command: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    VkBufferMemoryBarrier acquire_read={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=0,.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT,
        .dstQueueFamilyIndex=queue_family,
        .buffer=gpu_read_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
            0,0,NULL,1,&acquire_read,0,NULL);
    VkBufferCopy copy_region={.srcOffset=0,.dstOffset=0,.size=byte_size};
    copy_buffer(cmd,gpu_read_buffer,staging_buffer,1,&copy_region);
    VkBufferMemoryBarrier staging_host_barrier={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask=VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=staging_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
            0,0,NULL,1,&staging_host_barrier,0,NULL);
    VkBufferMemoryBarrier release_read={
        .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT,.dstAccessMask=0,
        .srcQueueFamilyIndex=queue_family,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT,
        .buffer=gpu_read_buffer,.offset=0,.size=VK_WHOLE_SIZE
    };
    barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0,0,NULL,1,&release_read,0,NULL);
    vr=end_cmd(cmd);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: end AHB BLOB GPU-read command: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    vr=submit(queue,1,&submit_info,fence);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB GPU-read queue submit: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    submitted=1;
    vr=wait_fence(device,1,&fence,VK_TRUE,10000000000ULL);
    if(vr!=VK_SUCCESS) {
        reportf("FAIL: AHB BLOB GPU-read fence: %s (%d).\n",vk_result_name(vr),vr);
        goto done;
    }
    if(!(staging_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange invalidate_range={
            .sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory=staging_memory,.offset=0,.size=VK_WHOLE_SIZE
        };
        vr=invalidate_memory(device,1,&invalidate_range);
        if(vr!=VK_SUCCESS) {
            reportf("FAIL: invalidate AHB BLOB staging memory: %s (%d).\n",vk_result_name(vr),vr);
            goto done;
        }
    }
    size_t bad_bytes=0,first_bad_byte=SIZE_MAX;
    const uint8_t *copied=(const uint8_t *)staging_map;
    for(uint32_t i=0;i<byte_size;i++) {
        uint8_t expected=(uint8_t)((i*37u+(i>>8)+0x29u)&0xffu);
        if(copied[i]!=expected) {
            if(first_bad_byte==SIZE_MAX) first_bad_byte=i;
            bad_bytes++;
        }
    }
    uint32_t read0=0,read1=0,read2=0,read3=0;
    memcpy(&read0,copied,4);
    memcpy(&read1,copied+byte_size/4u,4);
    memcpy(&read2,copied+byte_size/2u,4);
    memcpy(&read3,copied+byte_size-4u,4);
    reportf("AHB BLOB GPU-copy samples: %08x %08x %08x %08x; badBytes=%llu/%u.\n",
            read0,read1,read2,read3,(unsigned long long)bad_bytes,byte_size);
    if(bad_bytes && first_bad_byte!=SIZE_MAX)
        reportf("AHB BLOB first GPU-copy mismatch: offset=%llu expected=%02x observed=%02x.\n",
                (unsigned long long)first_bad_byte,
                (unsigned)((first_bad_byte*37u+(first_bad_byte>>8)+0x29u)&0xffu),
                copied[first_bad_byte]);
    gpu_read_pass=(bad_bytes==0);
    reportf("AHB BLOB CPU WRITE -> GPU COPY -> CPU READBACK: %s.\n",gpu_read_pass?"PASS":"FAIL");

done:
    if(ahb_cpu_locked && ahb_cpu && locked_ahb)
        (void)AHardwareBuffer_unlock(locked_ahb,NULL);
    if(submitted && wait_idle) (void)wait_idle(device);
    if(staging_mapped && staging_memory!=VK_NULL_HANDLE) unmap_memory(device,staging_memory);
    if(fence!=VK_NULL_HANDLE && destroy_fence) destroy_fence(device,fence,NULL);
    if(pool!=VK_NULL_HANDLE && destroy_pool) destroy_pool(device,pool,NULL);
    if(staging_buffer!=VK_NULL_HANDLE && destroy_buffer) destroy_buffer(device,staging_buffer,NULL);
    if(gpu_read_buffer!=VK_NULL_HANDLE && destroy_buffer) destroy_buffer(device,gpu_read_buffer,NULL);
    if(ahb_buffer!=VK_NULL_HANDLE && destroy_buffer) destroy_buffer(device,ahb_buffer,NULL);
    if(staging_memory!=VK_NULL_HANDLE && free_memory) free_memory(device,staging_memory,NULL);
    if(gpu_read_memory!=VK_NULL_HANDLE && free_memory) free_memory(device,gpu_read_memory,NULL);
    if(ahb_memory!=VK_NULL_HANDLE && free_memory) free_memory(device,ahb_memory,NULL);
    if(device!=VK_NULL_HANDLE && destroy_device) destroy_device(device,NULL);
    if(gpu_read_ahb) AHardwareBuffer_release(gpu_read_ahb);
    AHardwareBuffer_release(ahb);
    if(mesa_log_path && mesa_log_path[0]) {
        reportf("\nMESA LOG SNAPSHOT: after AHB BLOB case %u (%u bytes).\n",
                case_index,byte_size);
        append_mesa_log_tail(mesa_log_path);
    }

    int passed=gpu_write_pass && gpu_read_pass;
    if(passed) {
        reportf("AHB BLOB BUFFER CASE RESULT: PASS (GPU write and GPU read independently verified).\n");
        return 1;
    }
    if(outcome==0) {
        reportf("AHB BLOB BUFFER CASE RESULT: BLOCKED (API/format/driver prerequisite unavailable).\n");
        return 0;
    }
    reportf("AHB BLOB BUFFER CASE RESULT: FAIL (GPU write=%s, GPU read=%s).\n",
            gpu_write_pass?"PASS":"FAIL",gpu_read_pass?"PASS":"FAIL");
    return -1;
}

static void
run_ahb_blob_buffer_battery(
        PFN_vkCreateDevice create_device_fn,
        PFN_vkGetDeviceProcAddr get_device_proc_addr,
        PFN_vkGetPhysicalDeviceExternalBufferProperties get_external_buffer_properties,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        VkPhysicalDevice physical, uint32_t queue_family, void *icd_library,
        const char *mesa_log_path)
{
    const uint32_t sizes[]={64u*1024u,256u*1024u,1024u*1024u};
    uint32_t passed=0,failed=0,blocked=0;
    reportf("\n============================================================\n");
    reportf("VALID AHB BLOB / GPU_DATA_BUFFER IMPORT AND BIDIRECTIONAL GPU ACCESS\n");
    reportf("============================================================\n");
    reportf("This suite uses the Android AHB import extension, not raw DMA-BUF FD import.\n");
    for(uint32_t i=0;i<sizeof(sizes)/sizeof(sizes[0]);i++) {
        int result=run_ahb_blob_buffer_case(create_device_fn,get_device_proc_addr,
                get_external_buffer_properties,get_memory_properties,
                physical,queue_family,icd_library,mesa_log_path,sizes[i],i+1);
        if(result>0) passed++;
        else if(result==0) blocked++;
        else failed++;
    }
    reportf("AHB BLOB BUFFER BATTERY SUMMARY: %u/%u passed; %u failed; %u blocked.\n",
            passed,(unsigned)(sizeof(sizes)/sizeof(sizes[0])),failed,blocked);
}


/*
 * R6 own=true validation:
 * Allocate an exportable DMA-BUF through PanVK itself, export its FD, then
 * prove GPU write/read access. Unlike the AHB/raw-import controls above, this
 * must enter kbase_kmod_bo_alloc()'s KBASE_PLACEABLE path and call
 * kbase_import_dmabuf(..., own=true, ...).
 */
static int
run_driver_owned_dmabuf_export_case(
        PFN_vkCreateDevice create_device_fn,
        PFN_vkGetDeviceProcAddr get_device_proc_addr,
        PFN_vkGetPhysicalDeviceExternalBufferProperties get_external_buffer_properties,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        VkPhysicalDevice physical, uint32_t queue_family,
        const char *mesa_log_path, uint32_t byte_size, uint32_t case_index)
{
    reportf("\n--- PANVK-OWNED DMA-BUF EXPORT CASE %u: %u bytes ---\n",
            case_index, byte_size);
    reportf("Intent: VkExportMemoryAllocateInfo(DMA_BUF) -> vkGetMemoryFdKHR; "
            "no Android AHB allocation or external import.\n");

    if (!create_device_fn || !get_device_proc_addr ||
        !get_external_buffer_properties || !get_memory_properties ||
        queue_family == UINT32_MAX || byte_size < 16 || (byte_size & 3u)) {
        reportf("BLOCKED: prerequisites or buffer size invalid for PanVK-owned export.\n");
        reportf("PANVK-OWNED DMA-BUF CASE RESULT: BLOCKED\n");
        return 0;
    }

    VkPhysicalDeviceExternalBufferInfo external_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .flags = 0
    };
    VkExternalBufferProperties external_props = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES
    };
    get_external_buffer_properties(physical, &external_info, &external_props);
    VkExternalMemoryProperties extmem = external_props.externalMemoryProperties;
    reportf("DMA_BUF external VkBuffer properties: features=0x%x compatibleHandleTypes=0x%x "
            "exportable=%u importable=%u dedicatedOnly=%u.\n",
            extmem.externalMemoryFeatures, extmem.compatibleHandleTypes,
            !!(extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT),
            !!(extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT),
            !!(extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT));
    if (!(extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) ||
        !(extmem.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)) {
        reportf("BLOCKED: PanVK does not advertise exportable DMA_BUF for this VkBuffer usage.\n");
        reportf("PANVK-OWNED DMA-BUF CASE RESULT: BLOCKED\n");
        return 0;
    }

    const char *extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
        VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME
    };
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_family,
        .queueCount = 1,
        .pQueuePriorities = &priority
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = (uint32_t)(sizeof(extensions) / sizeof(extensions[0])),
        .ppEnabledExtensionNames = extensions
    };
    VkDevice device = VK_NULL_HANDLE;
    VkResult vr = create_device_fn(physical, &dci, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("BLOCKED: export-test VkDevice creation: %s (%d).\n",
                vk_result_name(vr), vr);
        reportf("PANVK-OWNED DMA-BUF CASE RESULT: BLOCKED\n");
        return 0;
    }

    PFN_vkDestroyDevice destroy_device =
            (PFN_vkDestroyDevice)get_device_proc_addr(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_queue =
            (PFN_vkGetDeviceQueue)get_device_proc_addr(device, "vkGetDeviceQueue");
    PFN_vkCreateBuffer create_buffer =
            (PFN_vkCreateBuffer)get_device_proc_addr(device, "vkCreateBuffer");
    PFN_vkDestroyBuffer destroy_buffer =
            (PFN_vkDestroyBuffer)get_device_proc_addr(device, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_requirements =
            (PFN_vkGetBufferMemoryRequirements)get_device_proc_addr(device, "vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory =
            (PFN_vkAllocateMemory)get_device_proc_addr(device, "vkAllocateMemory");
    PFN_vkFreeMemory free_memory =
            (PFN_vkFreeMemory)get_device_proc_addr(device, "vkFreeMemory");
    PFN_vkBindBufferMemory bind_buffer_memory =
            (PFN_vkBindBufferMemory)get_device_proc_addr(device, "vkBindBufferMemory");
    PFN_vkGetMemoryFdKHR get_memory_fd =
            (PFN_vkGetMemoryFdKHR)get_device_proc_addr(device, "vkGetMemoryFdKHR");
    PFN_vkCreateCommandPool create_pool =
            (PFN_vkCreateCommandPool)get_device_proc_addr(device, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroy_pool =
            (PFN_vkDestroyCommandPool)get_device_proc_addr(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_cmds =
            (PFN_vkAllocateCommandBuffers)get_device_proc_addr(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_cmd =
            (PFN_vkResetCommandBuffer)get_device_proc_addr(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_cmd =
            (PFN_vkBeginCommandBuffer)get_device_proc_addr(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_cmd =
            (PFN_vkEndCommandBuffer)get_device_proc_addr(device, "vkEndCommandBuffer");
    PFN_vkCmdFillBuffer fill =
            (PFN_vkCmdFillBuffer)get_device_proc_addr(device, "vkCmdFillBuffer");
    PFN_vkCmdCopyBuffer copy_buffer =
            (PFN_vkCmdCopyBuffer)get_device_proc_addr(device, "vkCmdCopyBuffer");
    PFN_vkCmdPipelineBarrier barrier =
            (PFN_vkCmdPipelineBarrier)get_device_proc_addr(device, "vkCmdPipelineBarrier");
    PFN_vkQueueSubmit submit =
            (PFN_vkQueueSubmit)get_device_proc_addr(device, "vkQueueSubmit");
    PFN_vkCreateFence create_fence =
            (PFN_vkCreateFence)get_device_proc_addr(device, "vkCreateFence");
    PFN_vkWaitForFences wait_fence =
            (PFN_vkWaitForFences)get_device_proc_addr(device, "vkWaitForFences");
    PFN_vkResetFences reset_fence =
            (PFN_vkResetFences)get_device_proc_addr(device, "vkResetFences");
    PFN_vkDestroyFence destroy_fence =
            (PFN_vkDestroyFence)get_device_proc_addr(device, "vkDestroyFence");
    PFN_vkDeviceWaitIdle wait_idle =
            (PFN_vkDeviceWaitIdle)get_device_proc_addr(device, "vkDeviceWaitIdle");
    PFN_vkMapMemory map_memory =
            (PFN_vkMapMemory)get_device_proc_addr(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap_memory =
            (PFN_vkUnmapMemory)get_device_proc_addr(device, "vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_memory =
            (PFN_vkFlushMappedMemoryRanges)get_device_proc_addr(device, "vkFlushMappedMemoryRanges");
    PFN_vkInvalidateMappedMemoryRanges invalidate_memory =
            (PFN_vkInvalidateMappedMemoryRanges)get_device_proc_addr(device, "vkInvalidateMappedMemoryRanges");

    int outcome = -1;
    int exported_fd = -1;
    int submitted = 0;
    int staging_mapped = 0;
    int exported_mapped = 0;
    int gpu_write_pass = 0;
    int gpu_read_pass = 0;
    int host_visible_export = 0;
    void *staging_map = NULL;
    void *exported_map = NULL;
    VkBuffer exported_buffer = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory exported_memory = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkMemoryPropertyFlags exported_flags = 0;
    VkMemoryPropertyFlags staging_flags = 0;

    if (!destroy_device || !get_queue || !create_buffer || !destroy_buffer ||
        !get_buffer_requirements || !allocate_memory || !free_memory ||
        !bind_buffer_memory || !get_memory_fd || !create_pool || !destroy_pool ||
        !allocate_cmds || !reset_cmd || !begin_cmd || !end_cmd || !fill ||
        !copy_buffer || !barrier || !submit || !create_fence || !wait_fence ||
        !reset_fence || !destroy_fence || !wait_idle || !map_memory ||
        !unmap_memory || !flush_memory || !invalidate_memory) {
        reportf("BLOCKED: one or more export-test Vulkan entrypoints are unavailable.\n");
        outcome = 0;
        goto done;
    }

    VkExternalMemoryBufferCreateInfo external_create = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_create,
        .size = byte_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &buffer_info, NULL, &exported_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: exportable vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }

    VkMemoryRequirements requirements = {0};
    get_buffer_requirements(device, exported_buffer, &requirements);
    VkPhysicalDeviceMemoryProperties mem_props = {0};
    get_memory_properties(physical, &mem_props);
    uint32_t memory_type = UINT32_MAX;
    int best_score = -1;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if (!(requirements.memoryTypeBits & (1u << i)))
            continue;
        VkMemoryPropertyFlags flags = mem_props.memoryTypes[i].propertyFlags;
        int score = ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? 2 : 0) +
                    ((flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? 1 : 0);
        if (score > best_score) {
            best_score = score;
            memory_type = i;
            exported_flags = flags;
        }
    }
    if (memory_type == UINT32_MAX) {
        reportf("BLOCKED: no Vulkan memory type supports the exportable buffer.\n");
        outcome = 0;
        goto done;
    }
    host_visible_export = !!(exported_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    reportf("PanVK-owned allocation: reqSize=%llu alignment=%llu memoryType=%u flags=0x%x "
            "hostVisible=%u.\n",
            (unsigned long long)requirements.size,
            (unsigned long long)requirements.alignment,
            memory_type, exported_flags, host_visible_export);

    VkMemoryDedicatedAllocateInfo dedicated_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .buffer = exported_buffer
    };
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = (extmem.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)
                ? &dedicated_info : NULL,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    VkMemoryAllocateInfo allocation_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &export_info,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type
    };
    vr = allocate_memory(device, &allocation_info, NULL, &exported_memory);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkAllocateMemory(VkExportMemoryAllocateInfo DMA_BUF): %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    reportf("PASS: PanVK-owned VkDeviceMemory allocated with DMA_BUF export requested.\n");

    VkMemoryGetFdInfoKHR fd_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = exported_memory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    vr = get_memory_fd(device, &fd_info, &exported_fd);
    if (vr != VK_SUCCESS || exported_fd < 0) {
        reportf("FAIL: vkGetMemoryFdKHR(DMA_BUF): %s (%d), fd=%d.\n",
                vk_result_name(vr), vr, exported_fd);
        goto done;
    }
    struct stat exported_stat;
    memset(&exported_stat, 0, sizeof(exported_stat));
    int stat_ok = fstat(exported_fd, &exported_stat) == 0;
    char fd_path[64], fd_target[256] = {0};
    snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", exported_fd);
    ssize_t target_len = readlink(fd_path, fd_target, sizeof(fd_target) - 1);
    if (target_len >= 0)
        fd_target[target_len] = '\0';
    reportf("PASS: vkGetMemoryFdKHR returned fd=%d; fstat=%s st_size=%lld link=%s.\n",
            exported_fd, stat_ok ? "PASS" : "FAIL",
            (long long)exported_stat.st_size,
            target_len >= 0 ? fd_target : "(readlink unavailable)");

    vr = bind_buffer_memory(device, exported_buffer, exported_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: bind PanVK-owned exportable buffer: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    reportf("PASS: PanVK-owned exportable VkBuffer bound at offset 0.\n");

    VkBufferCreateInfo staging_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = byte_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &staging_info, NULL, &staging_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: export-test staging buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkMemoryRequirements staging_req = {0};
    get_buffer_requirements(device, staging_buffer, &staging_req);
    uint32_t staging_type = UINT32_MAX;
    int staging_score = -1;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if (!(staging_req.memoryTypeBits & (1u << i)))
            continue;
        VkMemoryPropertyFlags flags = mem_props.memoryTypes[i].propertyFlags;
        if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            continue;
        int score = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? 1 : 0;
        if (score > staging_score) {
            staging_score = score;
            staging_type = i;
            staging_flags = flags;
        }
    }
    if (staging_type == UINT32_MAX) {
        reportf("BLOCKED: no HOST_VISIBLE memory type for export-test staging readback.\n");
        outcome = 0;
        goto done;
    }
    VkMemoryAllocateInfo staging_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = staging_req.size,
        .memoryTypeIndex = staging_type
    };
    vr = allocate_memory(device, &staging_alloc, NULL, &staging_memory);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: export-test staging allocation: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    vr = bind_buffer_memory(device, staging_buffer, staging_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: export-test staging bind: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    vr = map_memory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &staging_map);
    if (vr != VK_SUCCESS || !staging_map) {
        reportf("FAIL: export-test staging map: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    staging_mapped = 1;

    get_queue(device, queue_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: export-test queue is NULL.\n");
        goto done;
    }
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = queue_family
    };
    vr = create_pool(device, &pool_info, NULL, &pool);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: export-test command pool: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkCommandBufferAllocateInfo cmd_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_cmds(device, &cmd_info, &cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: export-test command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vr = create_fence(device, &fence_info, NULL, &fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: export-test fence: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }

    const uint32_t gpu_pattern = 0x6d39a5c7u;
    memset(staging_map, 0xcd, byte_size);
    vr = begin_cmd(cmd, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    });
    if (vr != VK_SUCCESS) {
        reportf("FAIL: own DMA-BUF GPU-write begin: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    fill(cmd, exported_buffer, 0, VK_WHOLE_SIZE, gpu_pattern);
    VkBufferMemoryBarrier own_fill_to_copy = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = exported_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 1, &own_fill_to_copy, 0, NULL);
    VkBufferCopy copy_region = {.srcOffset = 0, .dstOffset = 0, .size = byte_size};
    copy_buffer(cmd, exported_buffer, staging_buffer, 1, &copy_region);
    VkBufferMemoryBarrier staging_to_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = staging_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &staging_to_host, 0, NULL);
    vr = end_cmd(cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: own DMA-BUF GPU-write end: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    VkSubmitInfo submit_info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd
    };
    vr = submit(queue, 1, &submit_info, fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: own DMA-BUF GPU-write submit: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    submitted = 1;
    vr = wait_fence(device, 1, &fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: own DMA-BUF GPU-write fence: %s (%d).\n", vk_result_name(vr), vr);
        goto done;
    }
    submitted = 0;
    if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange invalidate = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_memory(device, 1, &invalidate);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: own DMA-BUF staging invalidate: %s (%d).\n", vk_result_name(vr), vr);
            goto done;
        }
    }
    const uint32_t *gpu_data = (const uint32_t *)staging_map;
    size_t gpu_bad = 0, gpu_first_bad = SIZE_MAX;
    for (size_t i = 0; i < byte_size / 4u; i++) {
        if (gpu_data[i] != gpu_pattern) {
            if (gpu_first_bad == SIZE_MAX) gpu_first_bad = i;
            gpu_bad++;
        }
    }
    gpu_write_pass = gpu_bad == 0;
    reportf("OWN DMA-BUF GPU FILL -> STAGING READBACK: %s; badWords=%llu/%u.\n",
            gpu_write_pass ? "PASS" : "FAIL",
            (unsigned long long)gpu_bad, byte_size / 4u);
    if (gpu_first_bad != SIZE_MAX)
        reportf("OWN DMA-BUF first mismatch: word=%llu observed=%08x expected=%08x.\n",
                (unsigned long long)gpu_first_bad, gpu_data[gpu_first_bad], gpu_pattern);

    if (host_visible_export) {
        vr = map_memory(device, exported_memory, 0, VK_WHOLE_SIZE, 0, &exported_map);
        if (vr != VK_SUCCESS || !exported_map) {
            reportf("WARN: exportable memory is HOST_VISIBLE but CPU mapping failed: %s (%d); "
                    "GPU write test remains independent.\n", vk_result_name(vr), vr);
        } else {
            exported_mapped = 1;
            const uint32_t cpu_pattern = 0x92e71b4du;
            uint32_t *cpu_words = (uint32_t *)exported_map;
            for (size_t i = 0; i < byte_size / 4u; i++)
                cpu_words[i] = cpu_pattern;
            if (!(exported_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                VkMappedMemoryRange flush = {
                    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                    .memory = exported_memory,
                    .offset = 0,
                    .size = VK_WHOLE_SIZE
                };
                vr = flush_memory(device, 1, &flush);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: own DMA-BUF CPU-write flush: %s (%d).\n",
                            vk_result_name(vr), vr);
                    goto done;
                }
            }
            unmap_memory(device, exported_memory);
            exported_mapped = 0;

            vr = reset_cmd(cmd, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: own DMA-BUF command reset: %s (%d).\n", vk_result_name(vr), vr);
                goto done;
            }
            vr = reset_fence(device, 1, &fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: own DMA-BUF fence reset: %s (%d).\n", vk_result_name(vr), vr);
                goto done;
            }
            vr = begin_cmd(cmd, &(VkCommandBufferBeginInfo){
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            });
            if (vr != VK_SUCCESS) {
                reportf("FAIL: own DMA-BUF GPU-read begin: %s (%d).\n", vk_result_name(vr), vr);
                goto done;
            }
            VkBufferMemoryBarrier host_to_copy = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = exported_buffer,
                .offset = 0,
                .size = VK_WHOLE_SIZE
            };
            barrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, NULL, 1, &host_to_copy, 0, NULL);
            copy_buffer(cmd, exported_buffer, staging_buffer, 1, &copy_region);
            barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                    0, 0, NULL, 1, &staging_to_host, 0, NULL);
            vr = end_cmd(cmd);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: own DMA-BUF GPU-read end: %s (%d).\n", vk_result_name(vr), vr);
                goto done;
            }
            vr = submit(queue, 1, &submit_info, fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: own DMA-BUF GPU-read submit: %s (%d).\n", vk_result_name(vr), vr);
                goto done;
            }
            submitted = 1;
            vr = wait_fence(device, 1, &fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: own DMA-BUF GPU-read fence: %s (%d).\n", vk_result_name(vr), vr);
                goto done;
            }
            submitted = 0;
            if (!(staging_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                VkMappedMemoryRange invalidate = {
                    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                    .memory = staging_memory,
                    .offset = 0,
                    .size = VK_WHOLE_SIZE
                };
                vr = invalidate_memory(device, 1, &invalidate);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: own DMA-BUF GPU-read staging invalidate: %s (%d).\n",
                            vk_result_name(vr), vr);
                    goto done;
                }
            }
            const uint32_t *read_data = (const uint32_t *)staging_map;
            size_t read_bad = 0;
            for (size_t i = 0; i < byte_size / 4u; i++)
                if (read_data[i] != cpu_pattern) read_bad++;
            gpu_read_pass = read_bad == 0;
            reportf("OWN DMA-BUF CPU WRITE -> GPU COPY -> STAGING READBACK: %s; "
                    "badWords=%llu/%u.\n",
                    gpu_read_pass ? "PASS" : "FAIL",
                    (unsigned long long)read_bad, byte_size / 4u);
        }
    } else {
        reportf("OWN DMA-BUF CPU->GPU direction: SKIP (exportable memory type is not HOST_VISIBLE).\n");
        gpu_read_pass = 1; /* Explicitly skipped; the GPU-write/export gate remains valid. */
    }

    if (gpu_write_pass && gpu_read_pass) {
        outcome = 1;
        reportf("PANVK-OWNED DMA-BUF CASE RESULT: PASS (DMA_BUF FD exported; "
                "GPU write and available read direction verified).\n");
    } else {
        outcome = -1;
        reportf("PANVK-OWNED DMA-BUF CASE RESULT: FAIL (export=%s gpuWrite=%s gpuRead=%s).\n",
                exported_fd >= 0 ? "PASS" : "FAIL",
                gpu_write_pass ? "PASS" : "FAIL",
                gpu_read_pass ? "PASS" : (host_visible_export ? "FAIL" : "SKIP"));
    }

done:
    if (submitted && wait_idle)
        (void)wait_idle(device);
    if (exported_mapped && exported_memory != VK_NULL_HANDLE)
        unmap_memory(device, exported_memory);
    if (staging_mapped && staging_memory != VK_NULL_HANDLE)
        unmap_memory(device, staging_memory);
    if (fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, fence, NULL);
    if (pool != VK_NULL_HANDLE && destroy_pool)
        destroy_pool(device, pool, NULL);
    if (staging_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, staging_buffer, NULL);
    if (exported_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, exported_buffer, NULL);
    if (staging_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, staging_memory, NULL);
    if (exported_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, exported_memory, NULL);
    if (exported_fd >= 0)
        close(exported_fd);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);

    if (mesa_log_path && mesa_log_path[0]) {
        reportf("MESA LOG SNAPSHOT: after PanVK-owned DMA-BUF export case %u.\n", case_index);
        append_mesa_log_tail(mesa_log_path);
    }
    return outcome;
}

static void
run_driver_owned_dmabuf_export_battery(
        PFN_vkCreateDevice create_device_fn,
        PFN_vkGetDeviceProcAddr get_device_proc_addr,
        PFN_vkGetPhysicalDeviceExternalBufferProperties get_external_buffer_properties,
        PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties,
        VkPhysicalDevice physical, uint32_t queue_family,
        const char *mesa_log_path)
{
    /*
     * R7 stress matrix: repeat complete VkDevice -> export -> GPU-write/read ->
     * teardown cycles at four sizes. Each case owns and closes a fresh DMA-BUF
     * FD and destroys its Vulkan objects before the next case. Total GPU traffic
     * is bounded (~15.9 MiB of fill plus readback), with no thermal soak.
     */
    const uint32_t sizes[] = {
        64u * 1024u, 256u * 1024u, 1024u * 1024u, 4u * 1024u * 1024u
    };
    const uint32_t repetitions = 3;
    uint32_t passed = 0, failed = 0, blocked = 0, total = 0;
    reportf("\n============================================================\n");
    reportf("R7 PANVK-OWNED DMA-BUF REPEAT / SIZE STRESS BATTERY\n");
    reportf("============================================================\n");
    reportf("Matrix: %u sizes x %u repetitions = %u independent device/allocation lifecycles.\n",
            (uint32_t)(sizeof(sizes) / sizeof(sizes[0])), repetitions,
            (uint32_t)(sizeof(sizes) / sizeof(sizes[0])) * repetitions);
    reportf("Each case exports a fresh PanVK-owned DMA_BUF FD, verifies GPU fill and CPU->GPU copy, "
            "then destroys Vulkan objects and closes the FD.\n");
    reportf("This is a bounded same-device export/reinitialization stress test; it does not claim "
            "cross-device import or Android WSI.\n");
    for (uint32_t repeat = 0; repeat < repetitions; repeat++) {
        for (uint32_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            uint32_t case_index = repeat * (uint32_t)(sizeof(sizes) / sizeof(sizes[0])) + i + 1;
            int result = run_driver_owned_dmabuf_export_case(
                    create_device_fn, get_device_proc_addr,
                    get_external_buffer_properties, get_memory_properties,
                    physical, queue_family, mesa_log_path, sizes[i], case_index);
            total++;
            if (result > 0) passed++;
            else if (result == 0) blocked++;
            else failed++;
        }
    }
    reportf("R7 PANVK-OWNED DMA-BUF STRESS SUMMARY: %u/%u passed; %u failed; %u blocked.\n",
            passed, total, failed, blocked);
    reportf("R7 acceptance: PASS only when all %u cases pass; BLOCKED cases are not counted as passes.\n",
            total);
}

static void
report_ahb_rgba8_usage_matrix(
        PFN_vkGetPhysicalDeviceImageFormatProperties2 get_image_format_properties2,
        VkPhysicalDevice physical)
{
    reportf("\n============================================================\n");
    reportf("RGBA8 / AHB EXTERNAL IMAGE USAGE-CAPABILITY MATRIX\n");
    reportf("============================================================\n");
    if(!get_image_format_properties2) {
        reportf("BLOCKED: vkGetPhysicalDeviceImageFormatProperties2 is unavailable.\n");
        return;
    }
    static const struct {
        const char *name;
        VkImageUsageFlags usage;
    } cases[]={
        {"TRANSFER_ONLY",VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT},
        {"SAMPLED_TRANSFER",VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT},
        {"STORAGE_TRANSFER",VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT},
        {"COLOR_ATTACHMENT_TRANSFER",VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT},
        {"SAMPLED_COLOR_ATTACHMENT",VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT}
    };
    for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);i++) {
        VkPhysicalDeviceExternalImageFormatInfo external_info={
            .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID
        };
        VkPhysicalDeviceImageFormatInfo2 image_info={
            .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext=&external_info,
            .format=VK_FORMAT_R8G8B8A8_UNORM,
            .type=VK_IMAGE_TYPE_2D,
            .tiling=VK_IMAGE_TILING_OPTIMAL,
            .usage=cases[i].usage,
            .flags=0
        };
        VkAndroidHardwareBufferUsageANDROID android_usage={
            .sType=VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_USAGE_ANDROID
        };
        VkExternalImageFormatProperties external_props={
            .sType=VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
            .pNext=&android_usage
        };
        VkImageFormatProperties2 output={
            .sType=VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            .pNext=&external_props
        };
        VkResult vr=get_image_format_properties2(physical,&image_info,&output);
        if(vr!=VK_SUCCESS) {
            reportf("AHB usage[%s] usageMask=0x%x result=%s (%d).\n",
                    cases[i].name,cases[i].usage,vk_result_name(vr),vr);
            continue;
        }
        VkExternalMemoryProperties *memory=&external_props.externalMemoryProperties;
        reportf("AHB usage[%s] usageMask=0x%x result=PASS androidUsage=0x%llx externalFeatures=0x%x compatible=0x%x max=%ux%u.\n",
                cases[i].name,cases[i].usage,
                (unsigned long long)android_usage.androidHardwareBufferUsage,
                memory->externalMemoryFeatures,memory->compatibleHandleTypes,
                output.imageFormatProperties.maxExtent.width,
                output.imageFormatProperties.maxExtent.height);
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


/*
 * Minimal Arm Kbase userspace query ABI.
 * Layout and ioctl numbers follow Arm's mali_kbase_ioctl.h UAPI
 * (GPL-2.0 WITH Linux-syscall-note; declarations only).
 * JM VERSION_CHECK is ioctl nr 0; SET_FLAGS nr 1; GET_GPUPROPS nr 3.
 * This probe creates no GPU jobs and does not write data to the device.
 */
#define MATE9_KBASE_IOCTL_TYPE 0x80
struct mate9_kbase_version_check {
    uint16_t major;
    uint16_t minor;
};
struct mate9_kbase_set_flags {
    uint32_t create_flags;
};
struct mate9_kbase_get_gpuprops {
    uint64_t buffer_ptr;
    uint32_t size;
    uint32_t flags;
};
_Static_assert(sizeof(struct mate9_kbase_version_check) == 4, "Kbase version-check ABI size");
_Static_assert(sizeof(struct mate9_kbase_set_flags) == 4, "Kbase set-flags ABI size");
_Static_assert(sizeof(struct mate9_kbase_get_gpuprops) == 16, "Kbase get-gpuprops ABI size");
#define MATE9_KBASE_VERSION_CHECK_JM \
    _IOWR(MATE9_KBASE_IOCTL_TYPE, 0, struct mate9_kbase_version_check)
#define MATE9_KBASE_SET_FLAGS \
    _IOW(MATE9_KBASE_IOCTL_TYPE, 1, struct mate9_kbase_set_flags)
#define MATE9_KBASE_GET_GPUPROPS \
    _IOW(MATE9_KBASE_IOCTL_TYPE, 3, struct mate9_kbase_get_gpuprops)
#define MATE9_BASE_CONTEXT_SYSTEM_MONITOR_SUBMIT_DISABLED (1u << 1)
#define MATE9_KBASE_GPUPROP_PRODUCT_ID 1u
#define MATE9_KBASE_GPUPROP_VERSION_STATUS 2u
#define MATE9_KBASE_GPUPROP_MINOR_REVISION 3u
#define MATE9_KBASE_GPUPROP_MAJOR_REVISION 4u
#define MATE9_KBASE_GPUPROP_GPU_FREQ_KHZ_MAX 6u
#define MATE9_KBASE_GPUPROP_GPU_AVAILABLE_MEMORY_SIZE 12u
#define MATE9_KBASE_GPUPROP_RAW_SHADER_PRESENT 25u
#define MATE9_KBASE_GPUPROP_RAW_TILER_PRESENT 26u
#define MATE9_KBASE_GPUPROP_RAW_L2_PRESENT 27u
#define MATE9_KBASE_GPUPROP_RAW_JS_PRESENT 34u
#define MATE9_KBASE_GPUPROP_RAW_GPU_ID 55u
#define MATE9_KBASE_GPUPROP_RAW_COHERENCY_MODE 60u
#define MATE9_KBASE_GPUPROP_COHERENCY_NUM_GROUPS 61u
#define MATE9_KBASE_KNOWN_PROPS_SIZE 4096u

static uint32_t read_le_u32(const uint8_t *p) {
    return (uint32_t)p[0]
            | ((uint32_t)p[1] << 8)
            | ((uint32_t)p[2] << 16)
            | ((uint32_t)p[3] << 24);
}

static uint64_t read_le_value(const uint8_t *p, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; i++) value |= ((uint64_t)p[i]) << (8u * i);
    return value;
}

static int find_kbase_gpu_property(const uint8_t *data, size_t length,
                                   uint32_t wanted_key, uint64_t *value_out) {
    size_t offset = 0;
    while (offset + 4u <= length) {
        uint32_t encoded_key = read_le_u32(data + offset);
        if (encoded_key == 0) break;
        offset += 4u;
        uint32_t key = encoded_key >> 2;
        uint32_t size_code = encoded_key & 3u;
        size_t value_size = (size_t)1u << size_code;
        if (offset + value_size > length) return -1;
        if (key == wanted_key) {
            *value_out = read_le_value(data + offset, value_size);
            return 1;
        }
        offset += value_size;
    }
    return 0;
}

JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeProbeKbase(JNIEnv *env, jclass clazz) {
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("KBASE JM UAPI / GPU PROPERTIES PROBE\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());

    int fd = open("/dev/mali0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        reportf("BLOCKED: open(/dev/mali0, O_RDWR) failed: errno=%d (%s)\n",
                errno, strerror(errno));
        return (*env)->NewStringUTF(env, report_buffer);
    }
    reportf("PASS: opened /dev/mali0 as the APK UID.\n");

    int status = -1;
    struct mate9_kbase_version_check version = { .major = 0, .minor = 0 };
    if (ioctl(fd, MATE9_KBASE_VERSION_CHECK_JM, &version) < 0) {
        reportf("FAIL: Kbase JM VERSION_CHECK ioctl failed: errno=%d (%s)\n",
                errno, strerror(errno));
        reportf("No CSF fallback is attempted: the target Mali-G71 is expected to use JM.\n");
        goto kbase_probe_done;
    }
    reportf("PASS: JM VERSION_CHECK; negotiated Kbase JM UAPI=%u.%u (userspace requested version 0.0).\n",
            version.major, version.minor);

    struct mate9_kbase_set_flags flags = {
        .create_flags = MATE9_BASE_CONTEXT_SYSTEM_MONITOR_SUBMIT_DISABLED
    };
    if (ioctl(fd, MATE9_KBASE_SET_FLAGS, &flags) < 0) {
        reportf("FAIL: Kbase SET_FLAGS handshake failed: errno=%d (%s)\n",
                errno, strerror(errno));
        goto kbase_probe_done;
    }
    reportf("PASS: Kbase context flags initialized (system hardware-counter submission disabled).\n");

    /* Arm UAPI: first ask for the serialized property blob length. */
    struct mate9_kbase_get_gpuprops size_request = {
        .buffer_ptr = 0,
        .size = 0,
        .flags = 0
    };
    int required_bytes = ioctl(fd, MATE9_KBASE_GET_GPUPROPS, &size_request);
    if (required_bytes < 0) {
        reportf("FAIL: Kbase GET_GPUPROPS size query failed: errno=%d (%s)\n",
                errno, strerror(errno));
        goto kbase_probe_done;
    }
    if (required_bytes <= 0 || required_bytes > 65536) {
        reportf("FAIL: Kbase GET_GPUPROPS returned invalid required size %d (accepted range 1..65536).\n",
                required_bytes);
        goto kbase_probe_done;
    }
    reportf("PASS: GET_GPUPROPS reports a %d-byte property blob.\n", required_bytes);

    uint8_t *properties = (uint8_t *)calloc(1, (size_t)required_bytes);
    if (properties == NULL) {
        reportf("FAIL: could not allocate %d-byte GPU property buffer.\n", required_bytes);
        goto kbase_probe_done;
    }
    struct mate9_kbase_get_gpuprops request = {
        .buffer_ptr = (uint64_t)(uintptr_t)properties,
        .size = (uint32_t)required_bytes,
        .flags = 0
    };
    int property_result = ioctl(fd, MATE9_KBASE_GET_GPUPROPS, &request);
    if (property_result < 0) {
        reportf("FAIL: Kbase GET_GPUPROPS data query failed: errno=%d (%s)\n",
                errno, strerror(errno));
        free(properties);
        goto kbase_probe_done;
    }
    size_t property_bytes = property_result > 0
            && property_result <= required_bytes
            ? (size_t)property_result : (size_t)required_bytes;
    reportf("PASS: GET_GPUPROPS data query completed (%zu bytes parsed).\n",
            property_bytes);

    struct {
        uint32_t key;
        const char *name;
        int hexadecimal;
    } wanted[] = {
        { MATE9_KBASE_GPUPROP_PRODUCT_ID, "GPU product ID", 1 },
        { MATE9_KBASE_GPUPROP_VERSION_STATUS, "GPU version status", 0 },
        { MATE9_KBASE_GPUPROP_MINOR_REVISION, "GPU minor revision", 0 },
        { MATE9_KBASE_GPUPROP_MAJOR_REVISION, "GPU major revision", 0 },
        { MATE9_KBASE_GPUPROP_RAW_GPU_ID, "Raw GPU ID", 1 },
        { MATE9_KBASE_GPUPROP_RAW_SHADER_PRESENT, "Raw shader/core mask", 1 },
        { MATE9_KBASE_GPUPROP_RAW_TILER_PRESENT, "Raw tiler mask", 1 },
        { MATE9_KBASE_GPUPROP_RAW_L2_PRESENT, "Raw L2 mask", 1 },
        { MATE9_KBASE_GPUPROP_RAW_JS_PRESENT, "Raw job-slot mask", 1 },
        { MATE9_KBASE_GPUPROP_RAW_COHERENCY_MODE, "Raw coherency mode", 1 },
        { MATE9_KBASE_GPUPROP_COHERENCY_NUM_GROUPS, "Coherency groups", 0 },
        { MATE9_KBASE_GPUPROP_GPU_FREQ_KHZ_MAX, "Max GPU frequency kHz", 0 },
        { MATE9_KBASE_GPUPROP_GPU_AVAILABLE_MEMORY_SIZE, "GPU available memory", 0 }
    };
    int found_count = 0;
    int malformed_blob = 0;
    int identity_found = 0;
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        uint64_t value = 0;
        int found = find_kbase_gpu_property(properties, property_bytes, wanted[i].key, &value);
        if (found > 0) {
            if (wanted[i].hexadecimal) {
                reportf("GPU property %-24s = 0x%llx (%llu)\n", wanted[i].name,
                        (unsigned long long)value, (unsigned long long)value);
            } else {
                reportf("GPU property %-24s = %llu\n", wanted[i].name,
                        (unsigned long long)value);
            }
            found_count++;
            if (wanted[i].key == MATE9_KBASE_GPUPROP_PRODUCT_ID
                    || wanted[i].key == MATE9_KBASE_GPUPROP_RAW_GPU_ID) {
                identity_found = 1;
            }
        } else if (found == 0) {
            reportf("GPU property %-24s = not present in this driver response\n", wanted[i].name);
        } else {
            reportf("FAIL: malformed Kbase GPU properties blob while parsing %s.\n",
                    wanted[i].name);
            malformed_blob = 1;
            break;
        }
    }
    if (malformed_blob || !identity_found) {
        size_t dump_size = property_bytes < 96u ? property_bytes : 96u;
        reportf("Raw GPU property response (first %zu bytes):", dump_size);
        for (size_t i = 0; i < dump_size; i++) reportf(" %02x", properties[i]);
        reportf("\n");
    }
    if (identity_found && !malformed_blob) {
        reportf("PASS: parsed GPU identity from %d Kbase property/properties.\n", found_count);
    } else {
        reportf("WARN: Kbase property query completed, but no usable product/raw GPU ID was parsed.\n");
    }
    free(properties);
    status = (!malformed_blob && identity_found) ? 0 : -1;

kbase_probe_done:
    close(fd);
    if (status == 0) reportf("KBASE PROBE RESULT: PASS\n");
    else reportf("KBASE PROBE RESULT: FAIL/BLOCKED\n");
    return (*env)->NewStringUTF(env, report_buffer);
}

JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeProbeAhb(
        JNIEnv *env, jclass clazz, jstring driver_path) {
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("ANDROID HARDWARE BUFFER / PANVK IMPORT PROBE\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());

    if (driver_path == NULL) {
        reportf("BLOCKED: import the PanVK ICD before running this probe.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read driver path from Java.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    char mesa_log_path[1024];
    int log_len = snprintf(mesa_log_path, sizeof(mesa_log_path), "%s.ahb.mesa.log", path);
    if (log_len > 0 && (size_t)log_len < sizeof(mesa_log_path)) {
        unlink(mesa_log_path);
        setenv("MESA_LOG_FILE", mesa_log_path, 1);
        /* Production-path audit: trace/cs forces synchronous Kbase submission and
         * can hide the normal asynchronous path. Keep this battery representative. */
        setenv("MESA_LOG_LEVEL", "info", 1);
        setenv("PANVK_DEBUG", "startup", 1);
        reportf("PANVK_DEBUG effective mode: startup (production path; trace/cs disabled).\n");
    } else {
        mesa_log_path[0] = '\0';
    }

    reportf("Driver path: %s\n", path);
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: ICD dlopen: %s\n", error ? error : "unknown linker error");
        goto ahb_probe_return;
    }
    reportf("PASS: PanVK ICD loaded in app UID.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
            (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr unavailable.\n");
        goto ahb_probe_close_library;
    }
    PFN_vkCreateInstance create_instance =
            (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (create_instance == NULL) {
        reportf("FAIL: vkCreateInstance entrypoint unavailable.\n");
        goto ahb_probe_close_library;
    }

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 AHardwareBuffer Probe",
        .applicationVersion = 1,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
    };
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    AHardwareBuffer *ahb = NULL;
    int ahb_dma_buf_fd = -1;
    int device_created = 0;
    int physical_ready = 0;
    uint32_t physical_count = 0;
    VkPhysicalDevice physicals[8] = {VK_NULL_HANDLE};
    uint32_t queue_family = UINT32_MAX;
    int ahb_extension_found = 0;
    int drm_modifier_extension_found = 0;
    int dma_buf_extension_found = 0;
    int external_memory_fd_extension_found = 0;
    int foreign_queue_extension_found = 0;
    VkResult vk_result = create_instance(&instance_info, NULL, &instance);
    if (vk_result != VK_SUCCESS) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vk_result), vk_result);
        goto ahb_probe_close_library;
    }
    reportf("PASS: Vulkan instance created.\n");

    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
            (PFN_vkEnumeratePhysicalDevices)icd_gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
            (PFN_vkGetPhysicalDeviceQueueFamilyProperties)icd_gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
            (PFN_vkEnumerateDeviceExtensionProperties)icd_gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
            (PFN_vkCreateDevice)icd_gipa(instance, "vkCreateDevice");
    PFN_vkDestroyInstance destroy_instance =
            (PFN_vkDestroyInstance)icd_gipa(instance, "vkDestroyInstance");
    PFN_vkGetDeviceProcAddr get_device_proc_addr =
            (PFN_vkGetDeviceProcAddr)icd_gipa(instance, "vkGetDeviceProcAddr");
    PFN_vkGetPhysicalDeviceExternalBufferProperties get_external_buffer_properties =
            (PFN_vkGetPhysicalDeviceExternalBufferProperties)icd_gipa(
                    instance, "vkGetPhysicalDeviceExternalBufferProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties =
            (PFN_vkGetPhysicalDeviceMemoryProperties)icd_gipa(
                    instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions
            || !create_device || !destroy_instance || !get_device_proc_addr
            || !get_memory_properties) {
        reportf("FAIL: required Vulkan instance entrypoint missing.\n");
        goto ahb_probe_cleanup;
    }

    vk_result = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vk_result != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s, count=%u.\n",
                vk_result_name(vk_result), physical_count);
        goto ahb_probe_cleanup;
    }
    if (physical_count > 8) physical_count = 8;
    vk_result = enumerate_physical_devices(instance, &physical_count, physicals);
    if (vk_result != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device handles unavailable.\n");
        goto ahb_probe_cleanup;
    }
    PFN_vkGetPhysicalDeviceProperties get_properties =
            (PFN_vkGetPhysicalDeviceProperties)icd_gipa(instance, "vkGetPhysicalDeviceProperties");
    if (!get_properties) {
        reportf("FAIL: vkGetPhysicalDeviceProperties unavailable.\n");
        goto ahb_probe_cleanup;
    }
    VkPhysicalDeviceProperties gpu_properties;
    memset(&gpu_properties, 0, sizeof(gpu_properties));
    get_properties(physicals[0], &gpu_properties);
    reportf("GPU: %s (deviceID=0x%08x)\n",
            gpu_properties.deviceName, gpu_properties.deviceID);

    uint32_t extension_count = 0;
    vk_result = enumerate_device_extensions(physicals[0], NULL, &extension_count, NULL);
    if (vk_result != VK_SUCCESS || extension_count == 0 || extension_count > 512) {
        reportf("FAIL: device extension query: %s, count=%u.\n",
                vk_result_name(vk_result), extension_count);
        goto ahb_probe_cleanup;
    }
    VkExtensionProperties *extensions =
            (VkExtensionProperties *)calloc(extension_count, sizeof(*extensions));
    if (!extensions) {
        reportf("FAIL: extension-list allocation failed.\n");
        goto ahb_probe_cleanup;
    }
    vk_result = enumerate_device_extensions(physicals[0], NULL, &extension_count, extensions);
    if (vk_result == VK_SUCCESS) {
        for (uint32_t i = 0; i < extension_count; i++) {
            if (strcmp(extensions[i].extensionName,
                    VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) == 0) {
                ahb_extension_found = 1;
            } else if (strcmp(extensions[i].extensionName,
                    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0) {
                drm_modifier_extension_found = 1;
            } else if (strcmp(extensions[i].extensionName,
                    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0) {
                dma_buf_extension_found = 1;
            } else if (strcmp(extensions[i].extensionName,
                    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0) {
                external_memory_fd_extension_found = 1;
            } else if (strcmp(extensions[i].extensionName,
                    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) == 0) {
                foreign_queue_extension_found = 1;
            }
        }
    }
    reportf("DMA-BUF diagnostic extension availability: dma_buf=%d external_memory_fd=%d foreign_queue=%d.\n",
            dma_buf_extension_found, external_memory_fd_extension_found, foreign_queue_extension_found);
    free(extensions);
    uint32_t family_count = 0;
    get_queue_families(physicals[0], &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: no usable Vulkan queue families.\n");
        goto ahb_probe_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physicals[0], &family_count, families);
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount > 0
                && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            queue_family = i;
            break;
        }
    }
    if (queue_family == UINT32_MAX) {
        reportf("FAIL: no graphics queue family.\n");
        goto ahb_probe_cleanup;
    }
    physical_ready = 1;
    if (!ahb_extension_found) {
        reportf("BLOCKED: device does not advertise %s; independent DMA-BUF export tests may still run.\n",
                VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: %s advertised.\n",
            VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);

    const char *enabled_extensions[] = {
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    };
    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority,
    };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = enabled_extensions,
    };
    vk_result = create_device(physicals[0], &device_info, NULL, &device);
    if (vk_result != VK_SUCCESS) {
        reportf("FAIL: vkCreateDevice with AHB extension: %s (%d).\n",
                vk_result_name(vk_result), vk_result);
        goto ahb_probe_cleanup;
    }
    device_created = 1;
    reportf("PASS: Vulkan graphics device created with AHB extension.\n");

    PFN_vkDestroyDevice destroy_device =
            (PFN_vkDestroyDevice)get_device_proc_addr(device, "vkDestroyDevice");
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_ahb_properties =
            (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)get_device_proc_addr(
                    device, "vkGetAndroidHardwareBufferPropertiesANDROID");
    PFN_vkCreateImage create_image =
            (PFN_vkCreateImage)get_device_proc_addr(device, "vkCreateImage");
    PFN_vkGetImageMemoryRequirements get_image_memory_requirements =
            (PFN_vkGetImageMemoryRequirements)get_device_proc_addr(device, "vkGetImageMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory =
            (PFN_vkAllocateMemory)get_device_proc_addr(device, "vkAllocateMemory");
    PFN_vkBindImageMemory bind_image_memory =
            (PFN_vkBindImageMemory)get_device_proc_addr(device, "vkBindImageMemory");
    PFN_vkDestroyImage destroy_image =
            (PFN_vkDestroyImage)get_device_proc_addr(device, "vkDestroyImage");
    PFN_vkFreeMemory free_memory =
            (PFN_vkFreeMemory)get_device_proc_addr(device, "vkFreeMemory");
    PFN_vkDeviceWaitIdle device_wait_idle =
            (PFN_vkDeviceWaitIdle)get_device_proc_addr(device, "vkDeviceWaitIdle");
    if (!destroy_device || !get_ahb_properties || !create_image
            || !get_image_memory_requirements || !allocate_memory
            || !bind_image_memory || !destroy_image || !free_memory) {
        reportf("FAIL: required Vulkan AHB/image entrypoint missing.\n");
        goto ahb_probe_cleanup;
    }

    PFN_vkGetPhysicalDeviceFormatProperties2 get_format_properties2 =
            (PFN_vkGetPhysicalDeviceFormatProperties2)icd_gipa(
                    instance, "vkGetPhysicalDeviceFormatProperties2");
    PFN_vkGetPhysicalDeviceImageFormatProperties2 get_image_format_properties2 =
            (PFN_vkGetPhysicalDeviceImageFormatProperties2)icd_gipa(
                    instance, "vkGetPhysicalDeviceImageFormatProperties2");
    if (!get_format_properties2 || !get_image_format_properties2) {
        reportf("BLOCKED: Vulkan 1.1 format-properties2 entrypoints are unavailable.\n");
        goto ahb_probe_cleanup;
    }
    report_ahb_rgba8_usage_matrix(get_image_format_properties2,physicals[0]);

    VkFormatProperties2 rgba8_properties2 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
    };
    get_format_properties2(physicals[0], VK_FORMAT_R8G8B8A8_UNORM, &rgba8_properties2);
    VkFormatFeatureFlags required_format_features =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
            | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT
            | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    VkFormatFeatureFlags actual_format_features =
            rgba8_properties2.formatProperties.optimalTilingFeatures;
    reportf("RGBA8 optimal tiling features: 0x%x; required mask=0x%x.\n",
            actual_format_features, required_format_features);
    if ((actual_format_features & required_format_features) != required_format_features) {
        reportf("BLOCKED: RGBA8 optimal tiling lacks one or more required color/transfer features.\n");
        goto ahb_probe_cleanup;
    }

    VkPhysicalDeviceExternalImageFormatInfo external_format_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkPhysicalDeviceImageFormatInfo2 image_format_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &external_format_info,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .type = VK_IMAGE_TYPE_2D,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
               | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
               | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .flags = 0,
    };
    VkAndroidHardwareBufferUsageANDROID android_usage = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_USAGE_ANDROID,
    };
    VkExternalImageFormatProperties external_image_properties = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
        .pNext = &android_usage,
    };
    VkImageFormatProperties2 image_format_properties = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        .pNext = &external_image_properties,
    };
    vk_result = get_image_format_properties2(
            physicals[0], &image_format_info, &image_format_properties);
    if (vk_result != VK_SUCCESS) {
        reportf("BLOCKED: RGBA8 external AHB image format query returned %s (%d).\n",
                vk_result_name(vk_result), vk_result);
        goto ahb_probe_cleanup;
    }
    VkExternalMemoryProperties external_memory_properties =
            external_image_properties.externalMemoryProperties;
    reportf("AHB recommended Android usage for the queried VkImageCreateInfo=0x%llx.\n",
            (unsigned long long)android_usage.androidHardwareBufferUsage);
    if ((android_usage.androidHardwareBufferUsage &
                AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT) == 0) {
        reportf("BLOCKED: Vulkan usage query did not return GPU_COLOR_OUTPUT required by COLOR_ATTACHMENT.\n");
        goto ahb_probe_cleanup;
    }
    reportf("AHB external image properties: features=0x%x compatibleHandleTypes=0x%x exportFromImported=0x%x; maxExtent=%ux%u.\n",
            external_memory_properties.externalMemoryFeatures,
            external_memory_properties.compatibleHandleTypes,
            external_memory_properties.exportFromImportedHandleTypes,
            image_format_properties.imageFormatProperties.maxExtent.width,
            image_format_properties.imageFormatProperties.maxExtent.height);
    if ((external_memory_properties.externalMemoryFeatures
                & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0
            || (external_memory_properties.compatibleHandleTypes
                & VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID) == 0) {
        reportf("BLOCKED: RGBA8 optimal image is not reported importable from AHardwareBuffer.\n");
        goto ahb_probe_cleanup;
    }

    AHardwareBuffer_Desc ahb_desc = {
        .width = 64,
        .height = 64,
        .layers = 1,
        .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        .usage = android_usage.androidHardwareBufferUsage
               | AHARDWAREBUFFER_USAGE_CPU_READ_RARELY
               | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
    };
    reportf("AHB allocation request: Vulkan usage=0x%llx plus CPU read/write; total usage=0x%llx.\n",
            (unsigned long long)android_usage.androidHardwareBufferUsage,
            (unsigned long long)ahb_desc.usage);
    int ahb_result = AHardwareBuffer_allocate(&ahb_desc, &ahb);
    if (ahb_result != 0 || ahb == NULL) {
        reportf("FAIL: AHardwareBuffer_allocate returned %d.\n", ahb_result);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: Android allocated a 64x64 RGBA8 AHardwareBuffer.\n");

    AHardwareBuffer_Desc actual_desc;
    memset(&actual_desc, 0, sizeof(actual_desc));
    AHardwareBuffer_describe(ahb, &actual_desc);
    reportf("AHB description: %ux%u layers=%u format=%u stride=%u usage=0x%llx.\n",
            actual_desc.width, actual_desc.height, actual_desc.layers,
            actual_desc.format, actual_desc.stride,
            (unsigned long long)actual_desc.usage);
    uint64_t missing_usage = android_usage.androidHardwareBufferUsage & ~actual_desc.usage;
    reportf("AHB usage verification: required=0x%llx actual=0x%llx missing=0x%llx.\n",
            (unsigned long long)android_usage.androidHardwareBufferUsage,
            (unsigned long long)actual_desc.usage,
            (unsigned long long)missing_usage);
    ahb_dma_buf_fd = report_ahb_native_handle_layout(library, ahb);
    if (drm_modifier_extension_found) {
        report_rgba8_drm_modifiers(
                (PFN_vkGetPhysicalDeviceFormatProperties2)icd_gipa(
                        instance, "vkGetPhysicalDeviceFormatProperties2"),
                physicals[0]);
    } else {
        reportf("DRM modifier query BLOCKED: VK_EXT_image_drm_format_modifier is not advertised.\n");
    }
    if (missing_usage != 0) {
        reportf("BLOCKED: allocated AHardwareBuffer omitted Vulkan-recommended usage flags.\n");
        goto ahb_probe_cleanup;
    }
    if (actual_desc.width != 64 || actual_desc.height != 64
            || actual_desc.layers != 1
            || actual_desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM
            || actual_desc.stride < actual_desc.width) {
        reportf("FAIL: Android returned an unexpected AHardwareBuffer layout.\n");
        goto ahb_probe_cleanup;
    }

    void *cpu_pixels = NULL;
    ahb_result = AHardwareBuffer_lock(ahb,
            AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY, -1, NULL, &cpu_pixels);
    if (ahb_result != 0 || cpu_pixels == NULL) {
        reportf("FAIL: AHardwareBuffer_lock(CPU_WRITE) returned %d.\n", ahb_result);
        goto ahb_probe_cleanup;
    }
    uint8_t *pixel_bytes = (uint8_t *)cpu_pixels;
    for (uint32_t y = 0; y < actual_desc.height; y++) {
        uint8_t *row = pixel_bytes + (size_t)y * actual_desc.stride * 4u;
        memset(row, 0, (size_t)actual_desc.width * 4u);
    }
    uint8_t *center = pixel_bytes
            + ((size_t)(actual_desc.height / 2u) * actual_desc.stride
               + actual_desc.width / 2u) * 4u;
    center[0] = 26; center[1] = 204; center[2] = 51; center[3] = 255;
    ahb_result = AHardwareBuffer_unlock(ahb, NULL);
    if (ahb_result != 0) {
        reportf("FAIL: AHardwareBuffer_unlock after CPU write returned %d.\n", ahb_result);
        goto ahb_probe_cleanup;
    }
    ahb_result = AHardwareBuffer_lock(ahb,
            AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, -1, NULL, &cpu_pixels);
    if (ahb_result != 0 || cpu_pixels == NULL) {
        reportf("FAIL: AHardwareBuffer_lock(CPU_READ) returned %d.\n", ahb_result);
        goto ahb_probe_cleanup;
    }
    pixel_bytes = (uint8_t *)cpu_pixels;
    center = pixel_bytes
            + ((size_t)(actual_desc.height / 2u) * actual_desc.stride
               + actual_desc.width / 2u) * 4u;
    uint8_t actual_rgba[4] = {center[0], center[1], center[2], center[3]};
    int pixel_match = actual_rgba[0] == 26 && actual_rgba[1] == 204
            && actual_rgba[2] == 51 && actual_rgba[3] == 255;
    ahb_result = AHardwareBuffer_unlock(ahb, NULL);
    if (ahb_result != 0 || !pixel_match) {
        reportf("FAIL: AHB CPU readback: unlock=%d RGBA=(%u,%u,%u,%u).\n",
                ahb_result, actual_rgba[0], actual_rgba[1], actual_rgba[2], actual_rgba[3]);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: AHB CPU write/readback matched RGBA=(26,204,51,255).\n");

    VkAndroidHardwareBufferFormatPropertiesANDROID ahb_format_properties = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
    };
    VkAndroidHardwareBufferPropertiesANDROID ahb_properties = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &ahb_format_properties,
    };
    vk_result = get_ahb_properties(device, ahb, &ahb_properties);
    if (vk_result != VK_SUCCESS) {
        reportf("FAIL: vkGetAndroidHardwareBufferPropertiesANDROID: %s (%d).\n",
                vk_result_name(vk_result), vk_result);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: PanVK queried AHB properties: allocationSize=%llu memoryTypeBits=0x%x.\n",
            (unsigned long long)ahb_properties.allocationSize,
            ahb_properties.memoryTypeBits);
    reportf("AHB Vulkan format properties: format=%d externalFormat=0x%llx externalFormatFeatures=0x%x.\n",
            (int)ahb_format_properties.format,
            (unsigned long long)ahb_format_properties.externalFormat,
            ahb_format_properties.formatFeatures);
    if (ahb_format_properties.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: AHB format is not the expected native RGBA8 UNORM format.\n");
        goto ahb_probe_cleanup;
    }

    VkExternalMemoryImageCreateInfo external_image = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &external_image,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {64, 64, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    vk_result = create_image(device, &image_info, NULL, &image);
    if (vk_result != VK_SUCCESS) {
        reportf("FAIL: vkCreateImage for external AHB: %s (%d).\n",
                vk_result_name(vk_result), vk_result);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: PanVK created an external-memory RGBA8 VkImage.\n");

    VkMemoryRequirements memory_requirements;
    memset(&memory_requirements, 0, sizeof(memory_requirements));
    get_image_memory_requirements(device, image, &memory_requirements);
    uint32_t compatible_bits = memory_requirements.memoryTypeBits
            & ahb_properties.memoryTypeBits;
    uint32_t memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < 32; i++) {
        if (compatible_bits & (1u << i)) {
            memory_type = i;
            break;
        }
    }
    reportf("AHB image memory requirements: size=%llu alignment=%llu reqBits=0x%x compatibleBits=0x%x.\n",
            (unsigned long long)memory_requirements.size,
            (unsigned long long)memory_requirements.alignment,
            memory_requirements.memoryTypeBits, compatible_bits);
    if (memory_type == UINT32_MAX) {
        reportf("FAIL: no common Vulkan memory type for the AHB and image.\n");
        goto ahb_probe_cleanup;
    }

    VkImportAndroidHardwareBufferInfoANDROID import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .buffer = ahb,
    };
    VkMemoryDedicatedAllocateInfo dedicated_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &import_info,
        .image = image,
    };
    VkMemoryAllocateInfo allocation_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated_info,
        .allocationSize = ahb_properties.allocationSize,
        .memoryTypeIndex = memory_type,
    };
    vk_result = allocate_memory(device, &allocation_info, NULL, &image_memory);
    if (vk_result != VK_SUCCESS) {
        reportf("FAIL: vkAllocateMemory(import AHB): %s (%d).\n",
                vk_result_name(vk_result), vk_result);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: PanVK imported the Android AHardwareBuffer into VkDeviceMemory.\n");

    vk_result = bind_image_memory(device, image, image_memory, 0);
    if (vk_result != VK_SUCCESS) {
        reportf("FAIL: vkBindImageMemory(AHB): %s (%d).\n",
                vk_result_name(vk_result), vk_result);
        goto ahb_probe_cleanup;
    }
    reportf("PASS: AHB-backed VkImage memory bound successfully.\n");
    int ahb_image_gpu_ok=run_ahb_gpu_write_readback(device, get_device_proc_addr, physicals[0],
            get_memory_properties, image, ahb, &actual_desc, queue_family);
    reportf("\nMESA LOG SNAPSHOT: after AHB RGBA image GPU readback.\n");
    append_mesa_log_tail(mesa_log_path);
    if (!ahb_image_gpu_ok) {
        reportf("AHB IMPORT + GPU ACCESS PROBE RESULT: FAIL (independent Vulkan staging readback did not match).\n");
        goto ahb_probe_cleanup;
    }
    reportf("AHB IMPORT + GPU ACCESS PROBE RESULT: PASS (GPU writes verified through ordinary Vulkan staging buffer).\n");
    if (device_wait_idle) (void)device_wait_idle(device);
    if (image != VK_NULL_HANDLE) {
        destroy_image(device, image, NULL);
        image = VK_NULL_HANDLE;
    }
    if (image_memory != VK_NULL_HANDLE) {
        free_memory(device, image_memory, NULL);
        image_memory = VK_NULL_HANDLE;
    }
    (void)run_ahb_same_object_reimport_stress(
            device, get_device_proc_addr, physicals[0], get_memory_properties,
            get_ahb_properties, create_image, destroy_image,
            get_image_memory_requirements, allocate_memory, bind_image_memory,
            free_memory, device_wait_idle, &image_info, ahb, &actual_desc,
            queue_family, 100);

ahb_probe_cleanup:
    if (device_created && device_wait_idle) device_wait_idle(device);
    if (image != VK_NULL_HANDLE && destroy_image) {
        destroy_image(device, image, NULL);
        image = VK_NULL_HANDLE;
    }
    if (image_memory != VK_NULL_HANDLE && free_memory) {
        free_memory(device, image_memory, NULL);
        image_memory = VK_NULL_HANDLE;
    }
    if (device_created && destroy_device) {
        destroy_device(device, NULL);
        device = VK_NULL_HANDLE;
        device_created = 0;
    }
    if (ahb != NULL) {
        reportf("AHB image largest-FD fallback candidate=%d (image import result above is independent of BLOB test).\n",
                ahb_dma_buf_fd);
        run_ahb_blob_buffer_battery(
                create_device, get_device_proc_addr, get_external_buffer_properties,
                get_memory_properties, physicals[0], queue_family, library, mesa_log_path);
    }
    if (physical_ready && dma_buf_extension_found &&
        external_memory_fd_extension_found && get_memory_properties) {
        run_driver_owned_dmabuf_export_battery(
                create_device, get_device_proc_addr, get_external_buffer_properties,
                get_memory_properties, physicals[0], queue_family, mesa_log_path);
    } else {
        reportf("\nPANVK-OWNED DMA-BUF EXPORT BATTERY: BLOCKED (physical device/queue or DMA_BUF external-memory prerequisites unavailable).\n");
    }
    if (instance != VK_NULL_HANDLE && destroy_instance) destroy_instance(instance, NULL);
    if (ahb != NULL) AHardwareBuffer_release(ahb);
ahb_probe_close_library:
    if (library != NULL) {
        append_mesa_log_tail(mesa_log_path);
        dlclose(library);
        library = NULL;
    }
    if (mesa_log_path[0]) {
        unsetenv("MESA_LOG_FILE");
        unsetenv("MESA_LOG_LEVEL");
        unsetenv("PANVK_DEBUG");
    }
ahb_probe_return:
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    return (*env)->NewStringUTF(env, report_buffer);
}


static int
run_normal_image_clear_control(VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
                               VkQueue queue, uint32_t queue_family, VkImage image,
                               VkBuffer readback_buffer, VkDeviceMemory readback_memory,
                               void *readback_mapped, VkMemoryPropertyFlags readback_flags,
                               uint32_t width, uint32_t height)
{
    PFN_vkCreateCommandPool create_pool =
            (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroy_pool =
            (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate =
            (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer begin =
            (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end =
            (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier =
            (PFN_vkCmdPipelineBarrier)gdpa(device, "vkCmdPipelineBarrier");
    PFN_vkCmdClearColorImage clear =
            (PFN_vkCmdClearColorImage)gdpa(device, "vkCmdClearColorImage");
    PFN_vkCmdCopyImageToBuffer copy =
            (PFN_vkCmdCopyImageToBuffer)gdpa(device, "vkCmdCopyImageToBuffer");
    PFN_vkQueueSubmit submit =
            (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkCreateFence create_fence =
            (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    PFN_vkWaitForFences wait_fence =
            (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkDestroyFence destroy_fence =
            (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");
    PFN_vkDeviceWaitIdle wait_idle =
            (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    if (!queue || !image || !readback_buffer || !readback_memory || !readback_mapped ||
            !create_pool || !destroy_pool || !allocate || !begin || !end ||
            !barrier || !clear || !copy || !submit || !create_fence ||
            !wait_fence || !destroy_fence) {
        reportf("FAIL: normal-image clear control missing Vulkan handle or entrypoint.\n");
        return 0;
    }

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    int submitted = 0;
    int ok = 0;
    VkResult vr;
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = queue_family,
    };
    vr = create_pool(device, &pool_info, NULL, &pool);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear create command pool: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }

    VkCommandBufferAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    vr = allocate(device, &allocation, &cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear allocate command buffer: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    vr = create_fence(device, &fence_info, NULL, &fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear create fence: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }

    VkCommandBufferBeginInfo begin_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vr = begin(cmd, &begin_info);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear begin command buffer: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }

    VkImageSubresourceRange range = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    VkImageMemoryBarrier to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &to_dst);
    VkClearColorValue magenta = { .float32 = {1.0f, 0.0f, 1.0f, 1.0f} };
    clear(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1, &range);

    VkImageMemoryBarrier to_src = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &to_src);

    VkBufferImageCopy copy_region = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    copy(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_buffer,
            1, &copy_region);
    VkBufferMemoryBarrier host_read = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = readback_buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &host_read, 0, NULL);
    vr = end(cmd);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear end command buffer: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }

    VkSubmitInfo submit_info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    vr = submit(queue, 1, &submit_info, fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear vkQueueSubmit: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    submitted = 1;
    vr = wait_fence(device, 1, &fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: normal-image clear fence wait: %s (%d).\n",
                vk_result_name(vr), vr);
        goto done;
    }
    reportf("INFO: normal-image clear fence signalled; Kbase callback logs remain the authoritative job-completion evidence.\n");

    if ((readback_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
        PFN_vkInvalidateMappedMemoryRanges invalidate =
                (PFN_vkInvalidateMappedMemoryRanges)gdpa(device, "vkInvalidateMappedMemoryRanges");
        if (!invalidate) {
            reportf("FAIL: normal-image clear requires invalidate but entrypoint is unavailable.\n");
            goto done;
        }
        VkMappedMemoryRange memory_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = readback_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        vr = invalidate(device, 1, &memory_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: normal-image clear invalidate: %s (%d).\n",
                    vk_result_name(vr), vr);
            goto done;
        }
    }

    const uint8_t *pixels = (const uint8_t *)readback_mapped;
    const uint32_t xs[5] = {0, width / 2u, width - 1u, 0, width - 1u};
    const uint32_t ys[5] = {0, height / 2u, 0, height - 1u, height - 1u};
    int match = 1;
    for (uint32_t i = 0; i < 5; i++) {
        const uint8_t *pixel = pixels + ((size_t)ys[i] * width + xs[i]) * 4u;
        if (pixel[0] != 255 || pixel[1] != 0 || pixel[2] != 255 || pixel[3] != 255)
            match = 0;
    }
    if (match) {
        reportf("PASS: normal-image CmdClearColorImage readback matched RGBA=(255,0,255,255) at 5/5 sample pixels.\n");
        ok = 1;
    } else {
        const uint8_t *center = pixels + ((size_t)(height / 2u) * width + width / 2u) * 4u;
        reportf("FAIL: normal-image CmdClearColorImage readback center=(%u,%u,%u,%u), expected=(255,0,255,255).\n",
                center[0], center[1], center[2], center[3]);
    }

done:
    if (submitted && wait_idle)
        wait_idle(device);
    if (fence != VK_NULL_HANDLE)
        destroy_fence(device, fence, NULL);
    if (pool != VK_NULL_HANDLE)
        destroy_pool(device, pool, NULL);
    return ok;
}

JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunPanvkTests(
        JNIEnv *env, jclass clazz, jstring driver_path,
        jobject surface, jint presentation_frames) {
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
    char mesa_log_path[1024];
    int mesa_log_path_len = snprintf(mesa_log_path, sizeof(mesa_log_path),
                                     "%s.mesa.log", path);
    if (mesa_log_path_len > 0 && (size_t)mesa_log_path_len < sizeof(mesa_log_path)) {
        unlink(mesa_log_path);
        if (setenv("MESA_LOG_FILE", mesa_log_path, 1) == 0) {
            reportf("MESA_LOG_FILE enabled: %s\n", mesa_log_path);
        } else {
            reportf("WARN: could not set MESA_LOG_FILE (errno=%d).\n", errno);
            mesa_log_path[0] = 0;
        }
    } else {
        reportf("WARN: Mesa log path is too long; internal log capture disabled.\n");
        mesa_log_path[0] = 0;
    }
    setenv("MESA_LOG_LEVEL", "debug", 1);
    setenv("PANVK_DEBUG", "startup", 1);

    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: dlopen: %s\n", error == NULL ? "unknown linker error" : error);
        append_mesa_log_tail(mesa_log_path);
        unsetenv("MESA_LOG_FILE");
        unsetenv("MESA_LOG_LEVEL");
        unsetenv("PANVK_DEBUG");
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
    VkImage offscreen_image = VK_NULL_HANDLE;
    VkDeviceMemory offscreen_image_memory = VK_NULL_HANDLE;
    VkImageView offscreen_image_view = VK_NULL_HANDLE;
    VkRenderPass offscreen_render_pass = VK_NULL_HANDLE;
    VkFramebuffer offscreen_framebuffer = VK_NULL_HANDLE;
    VkPipelineLayout graphics_pipeline_layout = VK_NULL_HANDLE;
    VkShaderModule offscreen_vertex_shader = VK_NULL_HANDLE;
    VkShaderModule offscreen_fragment_shader = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkBuffer readback_buffer = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    void *readback_mapped = NULL;
    void *mapped = NULL;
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
    reportf("Driver version=%u Vulkan API=%u.%u.%u\n",
            properties.driverVersion,
            VK_VERSION_MAJOR(properties.apiVersion),
            VK_VERSION_MINOR(properties.apiVersion),
            VK_VERSION_PATCH(properties.apiVersion));
    reportf("Limits: maxImage2D=%u maxStorageBufferRange=%u minStorageBufferOffsetAlignment=%llu timestampPeriod=%.3f ns\n",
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
        reportf("  heap[%u]=%llu MiB flags=0x%x\n", i,
                (unsigned long long)(memory_properties.memoryHeaps[i].size / (1024u * 1024u)),
                memory_properties.memoryHeaps[i].flags);
    }
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        reportf("  memoryType[%u] heap=%u flags=0x%x\n", i,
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
                reportf("Device extensions (%u):\n", extension_count);
                for (uint32_t i = 0; i < extension_count; i++) {
                    reportf("  %s\n", device_extensions[i].extensionName);
                }
            } else {
                reportf("WARN: extension enumeration returned %s\n", vk_result_name(result));
            }
        } else {
            reportf("WARN: could not allocate extension list\n");
        }
    } else {
        reportf("WARN: device extension enumeration returned %s, count=%u\n",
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
        if (families[i].queueCount > 0
                && (families[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT))
                    == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) {
            queue_family = i;
            break;
        }
    }
    if (queue_family == UINT32_MAX) {
        reportf("FAIL: no compute-capable queue family.\n");
        goto cleanup;
    }
    reportf("PASS: selected compute queue family %u (flags=0x%x).\n",
            queue_family, families[queue_family].queueFlags);
    VkBool32 graphics_queue_supported =
            (families[queue_family].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;

    VkPhysicalDeviceFeatures supported_features;
    memset(&supported_features, 0, sizeof(supported_features));
    get_physical_device_features(physical, &supported_features);
    reportf("Features: robustBufferAccess=%u geometryShader=%u tessellationShader=%u shaderInt64=%u shaderFloat64=%u sparseBinding=%u\n",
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
    LOAD_DEVICE(PFN_vkCreateImage, create_image, "CreateImage");
    LOAD_DEVICE(PFN_vkGetImageMemoryRequirements, get_image_memory_requirements, "GetImageMemoryRequirements");
    LOAD_DEVICE(PFN_vkBindImageMemory, bind_image_memory, "BindImageMemory");
    LOAD_DEVICE(PFN_vkDestroyImage, destroy_image, "DestroyImage");
    LOAD_DEVICE(PFN_vkCreateImageView, create_image_view, "CreateImageView");
    LOAD_DEVICE(PFN_vkDestroyImageView, destroy_image_view, "DestroyImageView");
    LOAD_DEVICE(PFN_vkCreateRenderPass, create_render_pass, "CreateRenderPass");
    LOAD_DEVICE(PFN_vkDestroyRenderPass, destroy_render_pass, "DestroyRenderPass");
    LOAD_DEVICE(PFN_vkCreateFramebuffer, create_framebuffer, "CreateFramebuffer");
    LOAD_DEVICE(PFN_vkDestroyFramebuffer, destroy_framebuffer, "DestroyFramebuffer");
    LOAD_DEVICE(PFN_vkCreateGraphicsPipelines, create_graphics_pipelines, "CreateGraphicsPipelines");
    LOAD_DEVICE(PFN_vkCmdBeginRenderPass, cmd_begin_render_pass, "CmdBeginRenderPass");
    LOAD_DEVICE(PFN_vkCmdEndRenderPass, cmd_end_render_pass, "CmdEndRenderPass");
    LOAD_DEVICE(PFN_vkCmdDraw, cmd_draw, "CmdDraw");
    LOAD_DEVICE(PFN_vkCmdCopyImageToBuffer, cmd_copy_image_to_buffer, "CmdCopyImageToBuffer");
    LOAD_DEVICE(PFN_vkResetCommandBuffer, reset_command_buffer, "ResetCommandBuffer");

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
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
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
    const uint32_t dispatch_repetitions = 300;
    for (uint32_t iteration = 0; iteration < dispatch_repetitions; iteration++) {
        if (iteration > 0) {
            result = reset_fences(device, 1, &fence);
            if (result != VK_SUCCESS) {
                reportf("FAIL: vkResetFences on iteration %u returned %s (%d).\n",
                        iteration + 1, vk_result_name(result), result);
                goto cleanup;
            }
        }
        result = queue_submit(queue, 1, &submit_info, fence);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkQueueSubmit on iteration %u returned %s (%d).\n",
                    iteration + 1, vk_result_name(result), result);
            goto cleanup;
        }
        result = wait_for_fences(device, 1, &fence, VK_TRUE, 10000000000ULL);
        if (result != VK_SUCCESS) {
            reportf("FAIL: GPU fence wait on iteration %u returned %s (%d).\n",
                    iteration + 1, vk_result_name(result), result);
            goto cleanup;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &dispatch_end);
    double dispatch_ms = (double)(dispatch_end.tv_sec - dispatch_start.tv_sec) * 1000.0
            + (double)(dispatch_end.tv_nsec - dispatch_start.tv_nsec) / 1000000.0;
    reportf("PASS: compute command submitted and fence signalled %u/%u times.\n",
            dispatch_repetitions, dispatch_repetitions);
    reportf("Compute wall time: %.3f ms total, %.3f ms per dispatch+fence (CPU+GPU).\n",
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

    if (!graphics_queue_supported) {
        reportf("SKIP: selected Vulkan queue family has no GRAPHICS capability; offscreen rendering not run.\n");
    } else if ((rgba_properties.optimalTilingFeatures
                & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT
                   | VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
                != (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT
                    | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
        reportf("SKIP: RGBA8 optimal image does not advertise COLOR_ATTACHMENT + TRANSFER_SRC + TRANSFER_DST.\n");
    } else {
        const uint32_t render_width = 32;
        const uint32_t render_height = 32;
        const VkDeviceSize readback_size = (VkDeviceSize)render_width * render_height * 4u;

        VkImageCreateInfo image_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = { render_width, render_height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                   | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
        };
        result = create_image(device, &image_info, NULL, &offscreen_image);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen vkCreateImage returned %s (%d).\n", vk_result_name(result), result);
            goto cleanup;
        }

        VkMemoryRequirements image_requirements;
        memset(&image_requirements, 0, sizeof(image_requirements));
        get_image_memory_requirements(device, offscreen_image, &image_requirements);
        uint32_t image_memory_type = UINT32_MAX;
        VkMemoryPropertyFlags image_memory_flags = 0;
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((image_requirements.memoryTypeBits & (1u << i)) == 0) continue;
            if (image_memory_type == UINT32_MAX
                    || ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0
                        && (image_memory_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0)) {
                image_memory_type = i;
                image_memory_flags = flags;
            }
        }
        if (image_memory_type == UINT32_MAX) {
            reportf("FAIL: no memory type supports the RGBA8 image.\n");
            goto cleanup;
        }
        VkMemoryAllocateInfo image_allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = image_requirements.size,
            .memoryTypeIndex = image_memory_type
        };
        result = allocate_memory(device, &image_allocation, NULL, &offscreen_image_memory);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen image memory allocation returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        result = bind_image_memory(device, offscreen_image, offscreen_image_memory, 0);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkBindImageMemory returned %s (%d).\n", vk_result_name(result), result);
            goto cleanup;
        }

        VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = offscreen_image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        result = create_image_view(device, &view_info, NULL, &offscreen_image_view);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkCreateImageView returned %s (%d).\n", vk_result_name(result), result);
            goto cleanup;
        }

        VkAttachmentDescription attachment = {
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
        };
        VkAttachmentReference color_reference = {
            .attachment = 0,
            .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
        };
        VkSubpassDescription subpass = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_reference
        };
        VkSubpassDependency dependencies[2] = {
            {
                .srcSubpass = VK_SUBPASS_EXTERNAL,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
            },
            {
                .srcSubpass = 0,
                .dstSubpass = VK_SUBPASS_EXTERNAL,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT
            }
        };
        VkRenderPassCreateInfo render_pass_info = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &attachment,
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = 2,
            .pDependencies = dependencies
        };
        result = create_render_pass(device, &render_pass_info, NULL, &offscreen_render_pass);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkCreateRenderPass returned %s (%d).\n", vk_result_name(result), result);
            goto cleanup;
        }

        VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = offscreen_render_pass,
            .attachmentCount = 1,
            .pAttachments = &offscreen_image_view,
            .width = render_width,
            .height = render_height,
            .layers = 1
        };
        result = create_framebuffer(device, &framebuffer_info, NULL, &offscreen_framebuffer);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkCreateFramebuffer returned %s (%d).\n", vk_result_name(result), result);
            goto cleanup;
        }

        VkShaderModuleCreateInfo vertex_shader_info = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(mate9_offscreen_vert_spv),
            .pCode = mate9_offscreen_vert_spv
        };
        result = create_shader_module(device, &vertex_shader_info, NULL, &offscreen_vertex_shader);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen vertex shader module returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        VkShaderModuleCreateInfo fragment_shader_info = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(mate9_offscreen_frag_spv),
            .pCode = mate9_offscreen_frag_spv
        };
        result = create_shader_module(device, &fragment_shader_info, NULL, &offscreen_fragment_shader);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen fragment shader module returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }

        VkPipelineShaderStageCreateInfo shader_stages[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = offscreen_vertex_shader,
                .pName = "main"
            },
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .module = offscreen_fragment_shader,
                .pName = "main"
            }
        };
        VkPipelineVertexInputStateCreateInfo vertex_input = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
        };
        VkPipelineInputAssemblyStateCreateInfo input_assembly = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            .primitiveRestartEnable = VK_FALSE
        };
        VkViewport viewport = {
            .x = 0.0f, .y = 0.0f,
            .width = (float)render_width,
            .height = (float)render_height,
            .minDepth = 0.0f, .maxDepth = 1.0f
        };
        VkRect2D scissor = {
            .offset = { 0, 0 },
            .extent = { render_width, render_height }
        };
        VkPipelineViewportStateCreateInfo viewport_state = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1,
            .pViewports = &viewport,
            .scissorCount = 1,
            .pScissors = &scissor
        };
        VkPipelineRasterizationStateCreateInfo rasterization = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
            .lineWidth = 1.0f
        };
        VkPipelineMultisampleStateCreateInfo multisample = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
        };
        VkPipelineColorBlendAttachmentState blend_attachment = {
            .blendEnable = VK_FALSE,
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                    | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
        };
        VkPipelineColorBlendStateCreateInfo color_blend = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &blend_attachment
        };
        VkPipelineLayoutCreateInfo graphics_layout_info = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
        };
        result = create_pipeline_layout(device, &graphics_layout_info, NULL,
                &graphics_pipeline_layout);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen graphics pipeline layout returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        VkGraphicsPipelineCreateInfo graphics_pipeline_info = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = 2,
            .pStages = shader_stages,
            .pVertexInputState = &vertex_input,
            .pInputAssemblyState = &input_assembly,
            .pViewportState = &viewport_state,
            .pRasterizationState = &rasterization,
            .pMultisampleState = &multisample,
            .pColorBlendState = &color_blend,
            .layout = graphics_pipeline_layout,
            .renderPass = offscreen_render_pass,
            .subpass = 0,
            .basePipelineIndex = -1
        };
        result = create_graphics_pipelines(device, VK_NULL_HANDLE, 1,
                &graphics_pipeline_info, NULL, &graphics_pipeline);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkCreateGraphicsPipelines returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }

        VkBufferCreateInfo readback_info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = readback_size,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE
        };
        result = create_buffer(device, &readback_info, NULL, &readback_buffer);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen readback buffer creation returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        VkMemoryRequirements readback_requirements;
        memset(&readback_requirements, 0, sizeof(readback_requirements));
        get_buffer_memory_requirements(device, readback_buffer, &readback_requirements);
        uint32_t readback_type = UINT32_MAX;
        VkMemoryPropertyFlags readback_flags = 0;
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((readback_requirements.memoryTypeBits & (1u << i)) == 0
                    || (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) continue;
            if (readback_type == UINT32_MAX
                    || ((flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0
                        && (readback_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)) {
                readback_type = i;
                readback_flags = flags;
            }
        }
        if (readback_type == UINT32_MAX) {
            reportf("FAIL: no HOST_VISIBLE memory type supports offscreen readback.\n");
            goto cleanup;
        }
        VkMemoryAllocateInfo readback_allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = readback_requirements.size,
            .memoryTypeIndex = readback_type
        };
        result = allocate_memory(device, &readback_allocation, NULL, &readback_memory);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen readback memory allocation returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        result = bind_buffer_memory(device, readback_buffer, readback_memory, 0);
        if (result != VK_SUCCESS) {
            reportf("FAIL: offscreen readback bind returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        result = map_memory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &readback_mapped);
        if (result != VK_SUCCESS || readback_mapped == NULL) {
            reportf("FAIL: offscreen readback map returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }

        result = reset_command_buffer(command_buffer, 0);
        if (result != VK_SUCCESS) {
            reportf("FAIL: vkResetCommandBuffer before offscreen draw returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        result = begin_command_buffer(command_buffer, &begin_info);
        if (result != VK_SUCCESS) {
            reportf("FAIL: begin offscreen command buffer returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        VkClearValue clear_value;
        memset(&clear_value, 0, sizeof(clear_value));
        clear_value.color.float32[3] = 1.0f;
        VkRenderPassBeginInfo render_begin = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = offscreen_render_pass,
            .framebuffer = offscreen_framebuffer,
            .renderArea = { .offset = { 0, 0 }, .extent = { render_width, render_height } },
            .clearValueCount = 1,
            .pClearValues = &clear_value
        };
        cmd_begin_render_pass(command_buffer, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
        cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
        cmd_draw(command_buffer, 3, 1, 0, 0);
        cmd_end_render_pass(command_buffer);

        VkBufferImageCopy copy_region = {
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1
            },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { render_width, render_height, 1 }
        };
        cmd_copy_image_to_buffer(command_buffer, offscreen_image,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_buffer, 1, &copy_region);
        VkBufferMemoryBarrier readback_barrier = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = readback_buffer,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        cmd_pipeline_barrier(command_buffer,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                0, 0, NULL, 1, &readback_barrier, 0, NULL);
        result = end_command_buffer(command_buffer);
        if (result != VK_SUCCESS) {
            reportf("FAIL: end offscreen command buffer returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }

        result = reset_fences(device, 1, &fence);
        if (result != VK_SUCCESS) {
            reportf("FAIL: reset fence before offscreen draw returned %s (%d).\n",
                    vk_result_name(result), result);
            goto cleanup;
        }
        VkSubmitInfo graphics_submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &command_buffer
        };
        const uint32_t graphics_repetitions = 100;
        struct timespec graphics_start;
        struct timespec graphics_end;
        clock_gettime(CLOCK_MONOTONIC, &graphics_start);
        for (uint32_t iteration = 0; iteration < graphics_repetitions; iteration++) {
            if (iteration > 0) {
                result = reset_fences(device, 1, &fence);
                if (result != VK_SUCCESS) {
                    reportf("FAIL: reset offscreen fence on iteration %u returned %s (%d).\n",
                            iteration + 1, vk_result_name(result), result);
                    goto cleanup;
                }
            }
            result = queue_submit(queue, 1, &graphics_submit, fence);
            if (result != VK_SUCCESS) {
                reportf("FAIL: offscreen graphics QueueSubmit on iteration %u returned %s (%d).\n",
                        iteration + 1, vk_result_name(result), result);
                goto cleanup;
            }
            result = wait_for_fences(device, 1, &fence, VK_TRUE, 10000000000ULL);
            if (result != VK_SUCCESS) {
                reportf("FAIL: offscreen graphics fence on iteration %u returned %s (%d).\n",
                        iteration + 1, vk_result_name(result), result);
                goto cleanup;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &graphics_end);
        double graphics_ms = (double)(graphics_end.tv_sec - graphics_start.tv_sec) * 1000.0
                + (double)(graphics_end.tv_nsec - graphics_start.tv_nsec) / 1000000.0;
        reportf("PASS: offscreen graphics command submitted and fence signalled %u/%u times.\n",
                graphics_repetitions, graphics_repetitions);
        reportf("Offscreen graphics wall time: %.3f ms total, %.3f ms per draw+fence (CPU+GPU).\n",
                graphics_ms, graphics_ms / (double)graphics_repetitions);

        if ((readback_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
            PFN_vkInvalidateMappedMemoryRanges invalidate_readback =
                    (PFN_vkInvalidateMappedMemoryRanges)gdpa(device, "vkInvalidateMappedMemoryRanges");
            if (invalidate_readback == NULL) {
                reportf("FAIL: offscreen memory is non-coherent and invalidate API is absent.\n");
                goto cleanup;
            }
            VkMappedMemoryRange readback_range = {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = readback_memory,
                .offset = 0,
                .size = VK_WHOLE_SIZE
            };
            result = invalidate_readback(device, 1, &readback_range);
            if (result != VK_SUCCESS) {
                reportf("FAIL: offscreen readback invalidate returned %s (%d).\n",
                        vk_result_name(result), result);
                goto cleanup;
            }
        }

        const uint8_t *pixels = (const uint8_t *)readback_mapped;
        size_t center_offset = ((size_t)(render_height / 2) * render_width
                + (render_width / 2)) * 4u;
        size_t outside_offset = ((size_t)1 * render_width + 1u) * 4u;
        const uint8_t *center = pixels + center_offset;
        const uint8_t *outside = pixels + outside_offset;
        reportf("Offscreen center pixel RGBA=(%u,%u,%u,%u), expected approx (26,204,51,255).\n",
                center[0], center[1], center[2], center[3]);
        reportf("Offscreen outside pixel RGBA=(%u,%u,%u,%u), expected (0,0,0,255).\n",
                outside[0], outside[1], outside[2], outside[3]);
        int center_ok = abs((int)center[0] - 26) <= 3
                && abs((int)center[1] - 204) <= 3
                && abs((int)center[2] - 51) <= 3
                && center[3] >= 252;
        int outside_ok = outside[0] <= 2 && outside[1] <= 2
                && outside[2] <= 2 && outside[3] >= 252;
        if (!center_ok || !outside_ok) {
            reportf("FAIL: offscreen triangle pixel readback mismatch.\n");
            goto cleanup;
        }
        reportf("PASS: offscreen triangle rendered; center and background pixels matched.\n");

        if (presentation_frames > 0) {
            reportf("\nANDROID SURFACE PRESENTATION BRIDGE\n");
            reportf("Mode: PanVK offscreen rendering + CPU copy to ANativeWindow; no VkSwapchain used.\n");
            int presented = present_panvk_pixels_to_surface(
                    env, surface, pixels, render_width, render_height, presentation_frames);
            if (presented != presentation_frames)
                reportf("Surface presentation gate: FAIL/BLOCKED (%d/%d).\n",
                        presented, presentation_frames);
        }
        if (!run_normal_image_clear_control(device, gdpa, queue, queue_family,
                offscreen_image, readback_buffer, readback_memory, readback_mapped,
                readback_flags, render_width, render_height)) {
            reportf("NORMAL-IMAGE CmdClearColorImage CONTROL: FAIL.\n");
        }
    }

cleanup:
    free(device_extensions);
    if (device != VK_NULL_HANDLE) {
        if (readback_mapped != NULL && readback_memory != VK_NULL_HANDLE) {
            PFN_vkUnmapMemory unmap_fn = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
            if (unmap_fn != NULL) unmap_fn(device, readback_memory);
        }
        if (graphics_pipeline != VK_NULL_HANDLE) {
            PFN_vkDestroyPipeline destroy_fn = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
            if (destroy_fn != NULL) destroy_fn(device, graphics_pipeline, NULL);
        }
        if (offscreen_framebuffer != VK_NULL_HANDLE) {
            PFN_vkDestroyFramebuffer destroy_fn = (PFN_vkDestroyFramebuffer)gdpa(device, "vkDestroyFramebuffer");
            if (destroy_fn != NULL) destroy_fn(device, offscreen_framebuffer, NULL);
        }
        if (offscreen_render_pass != VK_NULL_HANDLE) {
            PFN_vkDestroyRenderPass destroy_fn = (PFN_vkDestroyRenderPass)gdpa(device, "vkDestroyRenderPass");
            if (destroy_fn != NULL) destroy_fn(device, offscreen_render_pass, NULL);
        }
        if (offscreen_image_view != VK_NULL_HANDLE) {
            PFN_vkDestroyImageView destroy_fn = (PFN_vkDestroyImageView)gdpa(device, "vkDestroyImageView");
            if (destroy_fn != NULL) destroy_fn(device, offscreen_image_view, NULL);
        }
        if (offscreen_vertex_shader != VK_NULL_HANDLE) {
            PFN_vkDestroyShaderModule destroy_fn = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
            if (destroy_fn != NULL) destroy_fn(device, offscreen_vertex_shader, NULL);
        }
        if (offscreen_fragment_shader != VK_NULL_HANDLE) {
            PFN_vkDestroyShaderModule destroy_fn = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
            if (destroy_fn != NULL) destroy_fn(device, offscreen_fragment_shader, NULL);
        }
        if (graphics_pipeline_layout != VK_NULL_HANDLE) {
            PFN_vkDestroyPipelineLayout destroy_fn = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
            if (destroy_fn != NULL) destroy_fn(device, graphics_pipeline_layout, NULL);
        }
        if (readback_buffer != VK_NULL_HANDLE) {
            PFN_vkDestroyBuffer destroy_fn = (PFN_vkDestroyBuffer)gdpa(device, "vkDestroyBuffer");
            if (destroy_fn != NULL) destroy_fn(device, readback_buffer, NULL);
        }
        if (offscreen_image != VK_NULL_HANDLE) {
            PFN_vkDestroyImage destroy_fn = (PFN_vkDestroyImage)gdpa(device, "vkDestroyImage");
            if (destroy_fn != NULL) destroy_fn(device, offscreen_image, NULL);
        }
        if (readback_memory != VK_NULL_HANDLE) {
            PFN_vkFreeMemory free_fn = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
            if (free_fn != NULL) free_fn(device, readback_memory, NULL);
        }
        if (offscreen_image_memory != VK_NULL_HANDLE) {
            PFN_vkFreeMemory free_fn = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
            if (free_fn != NULL) free_fn(device, offscreen_image_memory, NULL);
        }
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
    append_mesa_log_tail(mesa_log_path);
    unsetenv("MESA_LOG_FILE");
    unsetenv("MESA_LOG_LEVEL");
    unsetenv("PANVK_DEBUG");
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    return (*env)->NewStringUTF(env, report_buffer);
}


/* R8 Android WSI capability audit.
 * This probe uses only the imported ICD in this app process. It never loads or
 * changes Android's system Vulkan HAL. It creates a VkSurfaceKHR only when the
 * ICD advertises both required instance extensions. No swapchain is created
 * and no image is presented in this capability-only stage.
 */
static int
mate9_wsi_has_extension(const VkExtensionProperties *properties,
                        uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(properties[i].extensionName, name) == 0)
            return 1;
    }
    return 0;
}

JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeProbeAndroidWsi(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R8 ANDROID VULKAN WSI CAPABILITY AUDIT\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Scope: direct imported PanVK ICD; no system Vulkan HAL changes.\n");
    reportf("This audit does not create a swapchain or present frames.\n");

    if (driver_path == NULL) {
        reportf("BLOCKED: no imported PanVK ICD path supplied.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (java_surface == NULL) {
        reportf("BLOCKED: Android Surface object is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    int result_code = 0;
    void *library = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    ANativeWindow *window = NULL;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;

    reportf("Driver path: %s\n", path);
    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r8_wsi_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded in this APK process.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr is unavailable.\n");
        goto r8_wsi_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: ICD does not expose instance-extension enumeration/create entrypoints.\n");
        goto r8_wsi_cleanup;
    }

    uint32_t instance_extension_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_extension_count, NULL);
    if (vr != VK_SUCCESS || instance_extension_count > 256) {
        reportf("FAIL: vkEnumerateInstanceExtensionProperties count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_extension_count);
        goto r8_wsi_cleanup;
    }

    VkExtensionProperties *instance_extensions = NULL;
    if (instance_extension_count > 0) {
        instance_extensions = (VkExtensionProperties *)calloc(
            instance_extension_count, sizeof(VkExtensionProperties));
        if (instance_extensions == NULL) {
            reportf("FAIL: could not allocate instance-extension list.\n");
            goto r8_wsi_cleanup;
        }
        vr = enumerate_instance_extensions(NULL, &instance_extension_count, instance_extensions);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: instance-extension enumeration returned %s (%d).\n",
                    vk_result_name(vr), vr);
            free(instance_extensions);
            goto r8_wsi_cleanup;
        }
    }

    int has_surface_ext = mate9_wsi_has_extension(
        instance_extensions, instance_extension_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface_ext = mate9_wsi_has_extension(
        instance_extensions, instance_extension_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    reportf("ICD instance extensions (%u):\n", instance_extension_count);
    for (uint32_t i = 0; i < instance_extension_count; i++)
        reportf("  %s (specVersion=%u)\n",
                instance_extensions[i].extensionName, instance_extensions[i].specVersion);
    reportf("%s: VK_KHR_surface %s.\n",
            has_surface_ext ? "PASS" : "BLOCKED",
            has_surface_ext ? "advertised" : "not advertised by direct ICD");
    reportf("%s: VK_KHR_android_surface %s.\n",
            has_android_surface_ext ? "PASS" : "BLOCKED",
            has_android_surface_ext ? "advertised" : "not advertised by direct ICD");

    const char *enabled_instance_extensions[2];
    uint32_t enabled_instance_extension_count = 0;
    if (has_surface_ext && has_android_surface_ext) {
        enabled_instance_extensions[enabled_instance_extension_count++] =
            VK_KHR_SURFACE_EXTENSION_NAME;
        enabled_instance_extensions[enabled_instance_extension_count++] =
            VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    }

    VkApplicationInfo application_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R8 WSI Audit",
        .applicationVersion = 1,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 8,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application_info,
        .enabledExtensionCount = enabled_instance_extension_count,
        .ppEnabledExtensionNames = enabled_instance_extensions
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: audit vkCreateInstance returned %s (%d).\n", vk_result_name(vr), vr);
        free(instance_extensions);
        goto r8_wsi_cleanup;
    }
    reportf("PASS: audit Vulkan instance created; enabled WSI instance extensions=%u.\n",
            enabled_instance_extension_count);

    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)icd_gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
        icd_gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)
        icd_gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)icd_gipa(instance, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr get_device_proc_addr =
        (PFN_vkGetDeviceProcAddr)icd_gipa(instance, "vkGetDeviceProcAddr");
    destroy_instance = (PFN_vkDestroyInstance)icd_gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)icd_gipa(instance, "vkDestroySurfaceKHR");

    if (enumerate_physical_devices == NULL || get_queue_families == NULL
        || enumerate_device_extensions == NULL || create_device == NULL
        || get_device_proc_addr == NULL || destroy_instance == NULL) {
        reportf("FAIL: required Vulkan instance entrypoint missing during WSI audit.\n");
        free(instance_extensions);
        goto r8_wsi_cleanup;
    }

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device enumeration returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        free(instance_extensions);
        goto r8_wsi_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device handles unavailable (%s).\n", vk_result_name(vr));
        free(instance_extensions);
        goto r8_wsi_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];
    reportf("PASS: PanVK physical device enumerated for WSI audit.\n");

    uint32_t device_extension_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_extension_count, NULL);
    if (vr != VK_SUCCESS || device_extension_count > 512) {
        reportf("FAIL: device-extension count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_extension_count);
        free(instance_extensions);
        goto r8_wsi_cleanup;
    }
    VkExtensionProperties *device_extensions = NULL;
    if (device_extension_count > 0) {
        device_extensions = (VkExtensionProperties *)calloc(
            device_extension_count, sizeof(VkExtensionProperties));
        if (device_extensions == NULL) {
            reportf("FAIL: could not allocate device-extension list.\n");
            free(instance_extensions);
            goto r8_wsi_cleanup;
        }
        vr = enumerate_device_extensions(physical, NULL, &device_extension_count,
                                         device_extensions);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: device-extension enumeration returned %s (%d).\n",
                    vk_result_name(vr), vr);
            free(device_extensions);
            free(instance_extensions);
            goto r8_wsi_cleanup;
        }
    }

    int has_swapchain_ext = mate9_wsi_has_extension(
        device_extensions, device_extension_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    int has_native_buffer_ext = mate9_wsi_has_extension(
        device_extensions, device_extension_count, "VK_ANDROID_native_buffer");
    int has_ahb_ext = mate9_wsi_has_extension(
        device_extensions, device_extension_count,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    reportf("ICD device extensions relevant to WSI (%u total):\n", device_extension_count);
    reportf("  %s: VK_KHR_swapchain %s.\n",
            has_swapchain_ext ? "PASS" : "BLOCKED",
            has_swapchain_ext ? "advertised" : "not advertised by direct ICD");
    reportf("  %s: VK_ANDROID_native_buffer %s.\n",
            has_native_buffer_ext ? "PASS" : "not advertised",
            has_native_buffer_ext ? "advertised" : "not advertised");
    reportf("  %s: VK_ANDROID_external_memory_android_hardware_buffer %s.\n",
            has_ahb_ext ? "PASS" : "not advertised",
            has_ahb_ext ? "advertised" : "not advertised");

    int surface_created = 0;
    int present_supported = 0;
    int surface_capabilities_ok = 0;
    int surface_formats_ok = 0;
    int surface_present_modes_ok = 0;
    uint32_t present_family = UINT32_MAX;
    uint32_t graphics_family = UINT32_MAX;
    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: no usable queue-family list returned.\n");
        free(device_extensions);
        free(instance_extensions);
        goto r8_wsi_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount > 0
            && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            && graphics_family == UINT32_MAX)
            graphics_family = i;
    }
    if (graphics_family == UINT32_MAX)
        reportf("BLOCKED: PanVK exposes no graphics-capable queue family.\n");
    else
        reportf("PASS: graphics queue family=%u.\n", graphics_family);

    if (has_surface_ext && has_android_surface_ext) {
        PFN_vkCreateAndroidSurfaceKHR create_android_surface =
            (PFN_vkCreateAndroidSurfaceKHR)
            icd_gipa(instance, "vkCreateAndroidSurfaceKHR");
        PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
            (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)
            icd_gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
        PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
            (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
            icd_gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
            (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)
            icd_gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
            (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)
            icd_gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");

        if (create_android_surface == NULL || get_surface_support == NULL
            || get_surface_capabilities == NULL || get_surface_formats == NULL
            || get_present_modes == NULL || destroy_surface == NULL) {
            reportf("FAIL: Android surface extensions are advertised but one or more WSI entrypoints are missing.\n");
        } else {
            window = ANativeWindow_fromSurface(env, java_surface);
            if (window == NULL) {
                reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
            } else {
                reportf("Android native window: %dx%d format=%d.\n",
                        ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
                        ANativeWindow_getFormat(window));
                VkAndroidSurfaceCreateInfoKHR surface_info = {
                    .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
                    .window = window
                };
                vr = create_android_surface(instance, &surface_info, NULL, &surface);
                if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
                    reportf("FAIL: vkCreateAndroidSurfaceKHR returned %s (%d).\n",
                            vk_result_name(vr), vr);
                } else {
                    surface_created = 1;
                    reportf("PASS: real VkSurfaceKHR created from the app SurfaceView.\n");
                    for (uint32_t i = 0; i < family_count; i++) {
                        if (families[i].queueCount == 0
                            || !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                            continue;
                        VkBool32 supported = VK_FALSE;
                        vr = get_surface_support(physical, i, surface, &supported);
                        reportf("Surface support family[%u]: %s (%d), supported=%u.\n",
                                i, vk_result_name(vr), vr, supported);
                        if (vr == VK_SUCCESS && supported) {
                            present_supported = 1;
                            present_family = i;
                            break;
                        }
                    }
                    if (!present_supported)
                        reportf("BLOCKED: no graphics queue family can present to this Android Surface.\n");

                    VkSurfaceCapabilitiesKHR capabilities;
                    memset(&capabilities, 0, sizeof(capabilities));
                    vr = get_surface_capabilities(physical, surface, &capabilities);
                    if (vr == VK_SUCCESS) {
                        surface_capabilities_ok = 1;
                        reportf("PASS: surface capabilities: minImages=%u maxImages=%u currentExtent=%ux%u minExtent=%ux%u maxExtent=%ux%u usage=0x%x transforms=0x%x compositeAlpha=0x%x.\n",
                                capabilities.minImageCount, capabilities.maxImageCount,
                                capabilities.currentExtent.width, capabilities.currentExtent.height,
                                capabilities.minImageExtent.width, capabilities.minImageExtent.height,
                                capabilities.maxImageExtent.width, capabilities.maxImageExtent.height,
                                capabilities.supportedUsageFlags, capabilities.supportedTransforms,
                                capabilities.supportedCompositeAlpha);
                    } else {
                        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR returned %s (%d).\n",
                                vk_result_name(vr), vr);
                    }

                    uint32_t format_count = 0;
                    vr = get_surface_formats(physical, surface, &format_count, NULL);
                    if (vr == VK_SUCCESS && format_count > 0 && format_count <= 128) {
                        VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)calloc(
                            format_count, sizeof(VkSurfaceFormatKHR));
                        if (formats != NULL) {
                            vr = get_surface_formats(physical, surface, &format_count, formats);
                            surface_formats_ok = (vr == VK_SUCCESS && format_count > 0);
                            reportf("%s: surface formats query returned %u format(s), VkResult=%s.\n",
                                    vr == VK_SUCCESS ? "PASS" : "FAIL", format_count,
                                    vk_result_name(vr));
                            if (vr == VK_SUCCESS) {
                                for (uint32_t i = 0; i < format_count; i++)
                                    reportf("  surfaceFormat[%u]: format=%d colorSpace=%d.\n",
                                            i, formats[i].format, formats[i].colorSpace);
                            }
                            free(formats);
                        } else {
                            reportf("FAIL: surface-format list allocation failed.\n");
                        }
                    } else {
                        reportf("FAIL: surface-format count query returned %s (%d), count=%u.\n",
                                vk_result_name(vr), vr, format_count);
                    }

                    uint32_t mode_count = 0;
                    vr = get_present_modes(physical, surface, &mode_count, NULL);
                    if (vr == VK_SUCCESS && mode_count > 0 && mode_count <= 128) {
                        VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(
                            mode_count, sizeof(VkPresentModeKHR));
                        if (modes != NULL) {
                            vr = get_present_modes(physical, surface, &mode_count, modes);
                            surface_present_modes_ok = (vr == VK_SUCCESS && mode_count > 0);
                            reportf("%s: present-mode query returned %u mode(s), VkResult=%s.\n",
                                    vr == VK_SUCCESS ? "PASS" : "FAIL", mode_count,
                                    vk_result_name(vr));
                            if (vr == VK_SUCCESS) {
                                for (uint32_t i = 0; i < mode_count; i++)
                                    reportf("  presentMode[%u]=%d.\n", i, modes[i]);
                            }
                            free(modes);
                        } else {
                            reportf("FAIL: present-mode list allocation failed.\n");
                        }
                    } else {
                        reportf("FAIL: present-mode count query returned %s (%d), count=%u.\n",
                                vk_result_name(vr), vr, mode_count);
                    }
                }
            }
        }
    } else {
        reportf("BLOCKED: direct ICD cannot attempt Android VkSurfaceKHR creation because the required instance-extension pair is incomplete.\n");
    }

    int swapchain_entrypoints = 0;
    if (surface_created && present_supported && has_swapchain_ext
        && graphics_family != UINT32_MAX) {
        float priority = 1.0f;
        VkDeviceQueueCreateInfo queue_info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = present_family,
            .queueCount = 1,
            .pQueuePriorities = &priority
        };
        const char *device_extension_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkDeviceCreateInfo device_info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queue_info,
            .enabledExtensionCount = 1,
            .ppEnabledExtensionNames = device_extension_names
        };
        vr = create_device(physical, &device_info, NULL, &device);
        if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
            reportf("FAIL: vkCreateDevice with VK_KHR_swapchain returned %s (%d).\n",
                    vk_result_name(vr), vr);
        } else {
            destroy_device = (PFN_vkDestroyDevice)get_device_proc_addr(device, "vkDestroyDevice");
            if (destroy_device == NULL) {
                reportf("FAIL: WSI device was created but vkDestroyDevice could not be resolved.\n");
            } else {
                reportf("PASS: logical device created with VK_KHR_swapchain enabled.\n");
            }
            PFN_vkCreateSwapchainKHR create_swapchain =
                (PFN_vkCreateSwapchainKHR)get_device_proc_addr(device, "vkCreateSwapchainKHR");
            PFN_vkDestroySwapchainKHR destroy_swapchain =
                (PFN_vkDestroySwapchainKHR)get_device_proc_addr(device, "vkDestroySwapchainKHR");
            PFN_vkGetSwapchainImagesKHR get_swapchain_images =
                (PFN_vkGetSwapchainImagesKHR)get_device_proc_addr(device, "vkGetSwapchainImagesKHR");
            PFN_vkAcquireNextImageKHR acquire_next_image =
                (PFN_vkAcquireNextImageKHR)get_device_proc_addr(device, "vkAcquireNextImageKHR");
            PFN_vkQueuePresentKHR queue_present =
                (PFN_vkQueuePresentKHR)get_device_proc_addr(device, "vkQueuePresentKHR");
            swapchain_entrypoints = destroy_device && create_swapchain && destroy_swapchain
                && get_swapchain_images && acquire_next_image && queue_present;
            reportf("%s: VK_KHR_swapchain function set: deviceDestroy=%s create=%s destroy=%s images=%s acquire=%s present=%s.\n",
                    swapchain_entrypoints ? "PASS" : "FAIL",
                    destroy_device ? "yes" : "no",
                    create_swapchain ? "yes" : "no",
                    destroy_swapchain ? "yes" : "no",
                    get_swapchain_images ? "yes" : "no",
                    acquire_next_image ? "yes" : "no",
                    queue_present ? "yes" : "no");
        }
    } else {
        reportf("BLOCKED: swapchain device probe requires a created VkSurfaceKHR, a present-capable graphics queue and VK_KHR_swapchain.\n");
    }

    reportf("WSI surface query summary: capabilities=%s formats=%s presentModes=%s presentQueue=%s.\n",
            surface_capabilities_ok ? "PASS" : "FAIL",
            surface_formats_ok ? "PASS" : "FAIL",
            surface_present_modes_ok ? "PASS" : "FAIL",
            present_supported ? "PASS" : "FAIL");
    if (surface_created && present_supported && surface_capabilities_ok
        && surface_formats_ok && surface_present_modes_ok
        && has_swapchain_ext && swapchain_entrypoints) {
        reportf("R8 WSI CAPABILITY AUDIT RESULT: PASS (Surface, present support and swapchain entrypoints are available; actual swapchain creation/presentation remains a separate gate).\n");
        result_code = 1;
    } else {
        reportf("R8 WSI CAPABILITY AUDIT RESULT: BLOCKED (direct-ICD WSI prerequisites are incomplete; see exact missing extension/entrypoint above).\n");
    }

    if (device_extensions != NULL) free(device_extensions);
    if (instance_extensions != NULL) free(instance_extensions);

r8_wsi_cleanup:
    if (device != VK_NULL_HANDLE && destroy_device != NULL)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface != NULL)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance != NULL)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    if (result_code == 0)
        reportf("R8 classification: BLOCKED is not a test failure; it means the direct ICD does not expose the requested WSI path.\n");
    return (*env)->NewStringUTF(env, report_buffer);
}


/* R10: create a real Android VkSwapchainKHR, acquire images, submit GPU
 * transfer clears, and present them through the experimental AHB WSI path.
 * This is a correctness probe, not a performance/zero-copy implementation.
 */
static double mate9_wsi_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunAndroidWsiPresent(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface,
        jint requested_frames)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R10 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Mode: direct PanVK ICD; real VkSurfaceKHR/VkSwapchainKHR; GPU clear + present.\n");
    reportf("Backend note: experimental AHardwareBuffer -> CPU copy -> ANativeWindow.\n");
    reportf("This is not a zero-copy or FPS benchmark.\n");

    if (driver_path == NULL || java_surface == NULL) {
        reportf("BLOCKED: driver path or Android Surface is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (requested_frames < 1 || requested_frames > 500) {
        reportf("FAIL: requested frame count must be between 1 and 500.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    void *library = NULL;
    ANativeWindow *window = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence submit_fence = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroySwapchainKHR destroy_swapchain = NULL;
    PFN_vkDestroyCommandPool destroy_command_pool = NULL;
    PFN_vkDestroyFence destroy_fence = NULL;
    PFN_vkDeviceWaitIdle device_wait_idle = NULL;
    VkImage images[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkImageLayout image_layouts[4] = {
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED
    };
    uint32_t image_count = 0;
    uint32_t acquired_count = 0;
    uint32_t submitted_count = 0;
    uint32_t present_calls = 0;
    uint32_t present_success = 0;
    uint32_t present_suboptimal = 0;
    uint32_t present_failures = 0;
    uint32_t completed_frames = 0;
    int result_ok = 0;

    reportf("Driver path: %s\n", path);
    window = ANativeWindow_fromSurface(env, java_surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        goto r10_cleanup;
    }
    reportf("PASS: Android native window acquired: %dx%d format=%d.\n",
            ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
            ANativeWindow_getFormat(window));

    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r10_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr missing.\n");
        goto r10_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: instance extension enumeration/create entrypoint missing.\n");
        goto r10_cleanup;
    }

    uint32_t instance_ext_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_ext_count, NULL);
    if (vr != VK_SUCCESS || instance_ext_count > 256) {
        reportf("FAIL: instance extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_ext_count);
        goto r10_cleanup;
    }
    VkExtensionProperties *instance_exts = (VkExtensionProperties *)
        calloc(instance_ext_count ? instance_ext_count : 1, sizeof(VkExtensionProperties));
    if (instance_exts == NULL) {
        reportf("FAIL: instance extension allocation failed.\n");
        goto r10_cleanup;
    }
    vr = enumerate_instance_extensions(NULL, &instance_ext_count, instance_exts);
    int has_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    free(instance_exts);
    if (vr != VK_SUCCESS || !has_surface || !has_android_surface) {
        reportf("BLOCKED: required instance extensions unavailable (surface=%d android_surface=%d, %s).\n",
                has_surface, has_android_surface, vk_result_name(vr));
        goto r10_cleanup;
    }

    const char *instance_ext_names[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R10",
        .applicationVersion = 10,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 10,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = instance_ext_names
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    reportf("PASS: VkInstance created with Android WSI extensions.\n");

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)gipa(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");

    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions ||
        !create_device || !create_android_surface || !get_surface_support ||
        !get_surface_capabilities || !get_surface_formats || !get_present_modes ||
        !destroy_instance || !destroy_surface) {
        reportf("FAIL: one or more required instance-level WSI entrypoints are missing.\n");
        goto r10_cleanup;
    }

    vr = create_android_surface(instance,
        &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = window
        }, NULL, &surface);
    if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateAndroidSurfaceKHR: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    reportf("PASS: VkSurfaceKHR created for R10.\n");

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        goto r10_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: queue-family count invalid: %u.\n", family_count);
        goto r10_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t present_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount == 0 ||
            !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supported = VK_FALSE;
        vr = get_surface_support(physical, i, surface, &supported);
        reportf("Queue family %u: flags=0x%x count=%u present=%u (%s).\n",
                i, families[i].queueFlags, families[i].queueCount, supported, vk_result_name(vr));
        if (vr == VK_SUCCESS && supported) {
            present_family = i;
            break;
        }
    }
    if (present_family == UINT32_MAX) {
        reportf("BLOCKED: no graphics queue family supports presentation to this Surface.\n");
        goto r10_cleanup;
    }
    reportf("PASS: graphics/present queue family=%u.\n", present_family);

    uint32_t device_ext_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, NULL);
    if (vr != VK_SUCCESS || device_ext_count > 512) {
        reportf("FAIL: device extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_ext_count);
        goto r10_cleanup;
    }
    VkExtensionProperties *device_exts = (VkExtensionProperties *)
        calloc(device_ext_count ? device_ext_count : 1, sizeof(VkExtensionProperties));
    if (device_exts == NULL) {
        reportf("FAIL: device extension allocation failed.\n");
        goto r10_cleanup;
    }
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, device_exts);
    int has_swapchain = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(device_exts, device_ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(device_exts);
    if (vr != VK_SUCCESS || !has_swapchain) {
        reportf("BLOCKED: VK_KHR_swapchain unavailable (%s).\n", vk_result_name(vr));
        goto r10_cleanup;
    }

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    vr = get_surface_capabilities(physical, surface, &caps);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    reportf("PASS: surface caps minImages=%u maxImages=%u current=%ux%u usage=0x%x transforms=0x%x alpha=0x%x.\n",
            caps.minImageCount, caps.maxImageCount, caps.currentExtent.width,
            caps.currentExtent.height, caps.supportedUsageFlags,
            caps.supportedTransforms, caps.supportedCompositeAlpha);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        reportf("BLOCKED: surface does not support VK_IMAGE_USAGE_TRANSFER_DST_BIT required by R10 clear test.\n");
        goto r10_cleanup;
    }

    uint32_t format_count = 0;
    vr = get_surface_formats(physical, surface, &format_count, NULL);
    if (vr != VK_SUCCESS || format_count == 0 || format_count > 128) {
        reportf("FAIL: surface format count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, format_count);
        goto r10_cleanup;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)
        calloc(format_count, sizeof(VkSurfaceFormatKHR));
    if (formats == NULL) {
        reportf("FAIL: surface format allocation failed.\n");
        goto r10_cleanup;
    }
    vr = get_surface_formats(physical, surface, &format_count, formats);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: surface format query: %s (%d).\n", vk_result_name(vr), vr);
        free(formats);
        goto r10_cleanup;
    }
    VkSurfaceFormatKHR selected_format = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected_format = formats[i];
            break;
        }
        if (selected_format.format == VK_FORMAT_UNDEFINED &&
            formats[i].format == VK_FORMAT_UNDEFINED)
            selected_format = (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, formats[i].colorSpace };
    }
    free(formats);
    if (selected_format.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: R10 backend requires VK_FORMAT_R8G8B8A8_UNORM, not advertised.\n");
        goto r10_cleanup;
    }

    uint32_t mode_count = 0;
    vr = get_present_modes(physical, surface, &mode_count, NULL);
    if (vr != VK_SUCCESS || mode_count == 0 || mode_count > 128) {
        reportf("FAIL: present-mode count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, mode_count);
        goto r10_cleanup;
    }
    VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(mode_count, sizeof(VkPresentModeKHR));
    if (modes == NULL) {
        reportf("FAIL: present-mode allocation failed.\n");
        goto r10_cleanup;
    }
    vr = get_present_modes(physical, surface, &mode_count, modes);
    int fifo_supported = 0;
    if (vr == VK_SUCCESS) {
        for (uint32_t i = 0; i < mode_count; i++)
            if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) fifo_supported = 1;
    }
    free(modes);
    if (vr != VK_SUCCESS || !fifo_supported) {
        reportf("BLOCKED: FIFO present mode not supported (%s).\n", vk_result_name(vr));
        goto r10_cleanup;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        uint32_t width = (uint32_t)ANativeWindow_getWidth(window);
        uint32_t height = (uint32_t)ANativeWindow_getHeight(window);
        if (width < caps.minImageExtent.width) width = caps.minImageExtent.width;
        if (height < caps.minImageExtent.height) height = caps.minImageExtent.height;
        if (width > caps.maxImageExtent.width) width = caps.maxImageExtent.width;
        if (height > caps.maxImageExtent.height) height = caps.maxImageExtent.height;
        extent.width = width;
        extent.height = height;
    }
    if (extent.width == 0 || extent.height == 0) {
        reportf("BLOCKED: selected surface extent is zero.\n");
        goto r10_cleanup;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    int alpha_found = 0;
    for (uint32_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); i++) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            alpha_found = 1;
            break;
        }
    }
    if (!alpha_found) {
        reportf("FAIL: no supported composite alpha mode.\n");
        goto r10_cleanup;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (!(caps.supportedTransforms & transform)) {
        reportf("FAIL: current surface transform is not in supportedTransforms.\n");
        goto r10_cleanup;
    }

    uint32_t requested_image_count = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && requested_image_count > caps.maxImageCount)
        requested_image_count = caps.maxImageCount;
    if (requested_image_count < caps.minImageCount || requested_image_count > 4) {
        reportf("BLOCKED: supported swapchain image count is outside backend range (min=%u max=%u).\n",
                caps.minImageCount, caps.maxImageCount);
        goto r10_cleanup;
    }
    reportf("Selected swapchain: format=%d colorSpace=%d extent=%ux%u images=%u usage=TRANSFER_DST mode=FIFO transform=0x%x alpha=0x%x.\n",
            selected_format.format, selected_format.colorSpace, extent.width, extent.height,
            requested_image_count, transform, composite_alpha);

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = present_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority
    };
    const char *device_ext_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext_names
    };
    vr = create_device(physical, &device_info, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateDevice with VK_KHR_swapchain: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    reportf("PASS: VkDevice created with VK_KHR_swapchain.\n");

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    if (gdpa == NULL) {
        reportf("FAIL: vkGetDeviceProcAddr missing.\n");
        goto r10_cleanup;
    }
    destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_device_queue = (PFN_vkGetDeviceQueue)gdpa(device, "vkGetDeviceQueue");
    PFN_vkCreateSwapchainKHR create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(device, "vkCreateSwapchainKHR");
    destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)gdpa(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image = (PFN_vkAcquireNextImageKHR)gdpa(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present = (PFN_vkQueuePresentKHR)gdpa(device, "vkQueuePresentKHR");
    PFN_vkCreateCommandPool create_command_pool = (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    destroy_command_pool = (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_command_buffers = (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_command_buffer = (PFN_vkResetCommandBuffer)gdpa(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_command_buffer = (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_command_buffer = (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = (PFN_vkCmdPipelineBarrier)gdpa(device, "vkCmdPipelineBarrier");
    PFN_vkCmdClearColorImage cmd_clear_color_image = (PFN_vkCmdClearColorImage)gdpa(device, "vkCmdClearColorImage");
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkWaitForFences wait_for_fences = (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    PFN_vkQueueWaitIdle queue_wait_idle = (PFN_vkQueueWaitIdle)gdpa(device, "vkQueueWaitIdle");
    device_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    PFN_vkCreateFence create_fence = (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    destroy_fence = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");

    if (!destroy_device || !get_device_queue || !create_swapchain || !destroy_swapchain ||
        !get_swapchain_images || !acquire_next_image || !queue_present ||
        !create_command_pool || !destroy_command_pool || !allocate_command_buffers ||
        !reset_command_buffer || !begin_command_buffer || !end_command_buffer ||
        !cmd_pipeline_barrier || !cmd_clear_color_image || !queue_submit ||
        !wait_for_fences || !reset_fences || !queue_wait_idle || !device_wait_idle ||
        !create_fence || !destroy_fence) {
        reportf("FAIL: one or more required R10 device entrypoints are missing.\n");
        goto r10_cleanup;
    }
    get_device_queue(device, present_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto r10_cleanup;
    }

    VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = selected_format.format,
        .imageColorSpace = selected_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE
    };
    vr = create_swapchain(device, &swapchain_info, NULL, &swapchain);
    reportf("%s: vkCreateSwapchainKHR returned %s (%d).\n",
            vr == VK_SUCCESS && swapchain != VK_NULL_HANDLE ? "PASS" : "FAIL",
            vk_result_name(vr), vr);
    if (vr != VK_SUCCESS || swapchain == VK_NULL_HANDLE)
        goto r10_cleanup;

    vr = get_swapchain_images(device, swapchain, &image_count, NULL);
    if (vr != VK_SUCCESS || image_count < caps.minImageCount || image_count > 4) {
        reportf("FAIL: swapchain image count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r10_cleanup;
    }
    vr = get_swapchain_images(device, swapchain, &image_count, images);
    if (vr != VK_SUCCESS || image_count == 0 || image_count > 4) {
        reportf("FAIL: vkGetSwapchainImagesKHR returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r10_cleanup;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (images[i] == VK_NULL_HANDLE) {
            reportf("FAIL: swapchain image[%u] is VK_NULL_HANDLE.\n", i);
            goto r10_cleanup;
        }
    }
    reportf("PASS: swapchain created and %u non-null images enumerated.\n", image_count);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = present_family
    };
    vr = create_command_pool(device, &pool_info, NULL, &command_pool);
    if (vr != VK_SUCCESS || command_pool == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateCommandPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    VkCommandBufferAllocateInfo command_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_command_buffers(device, &command_alloc, &command_buffer);
    if (vr != VK_SUCCESS || command_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: vkAllocateCommandBuffers: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    vr = create_fence(device, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    }, NULL, &submit_fence);
    if (vr != VK_SUCCESS || submit_fence == VK_NULL_HANDLE) {
        reportf("FAIL: create submit fence: %s (%d).\n", vk_result_name(vr), vr);
        goto r10_cleanup;
    }
    reportf("PASS: command buffer and fence created; serialized backend uses explicit fence waits without acquire/present semaphores.\n");

    const uint32_t stages[] = { 1, 10, 100, 500 };
    uint32_t previous_target = 0;
    double total_start_ms = mate9_wsi_now_ms();
    int stage_failed = 0;
    for (uint32_t stage_i = 0; stage_i < 4; stage_i++) {
        uint32_t target = stages[stage_i];
        if (target > (uint32_t)requested_frames) break;
        double stage_start_ms = mate9_wsi_now_ms();
        while (completed_frames < target) {
            uint32_t image_index = UINT32_MAX;
            vr = acquire_next_image(device, swapchain, 2000000000ULL,
                                    VK_NULL_HANDLE, VK_NULL_HANDLE, &image_index);
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                reportf("FAIL: vkAcquireNextImageKHR frame=%u returned %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (image_index >= image_count) {
                reportf("FAIL: acquire returned out-of-range image index %u (imageCount=%u).\n",
                        image_index, image_count);
                stage_failed = 1;
                break;
            }
            acquired_count++;
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkResetCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkCommandBufferBeginInfo begin_info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            };
            vr = begin_command_buffer(command_buffer, &begin_info);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkBeginCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkImageMemoryBarrier to_transfer = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = image_layouts[image_index],
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = images[image_index],
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1
                }
            };
            VkPipelineStageFlags source_stage =
                image_layouts[image_index] == VK_IMAGE_LAYOUT_UNDEFINED
                    ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                    : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            cmd_pipeline_barrier(command_buffer, source_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_transfer);
            const float colors[5][4] = {
                { 1.0f, 0.0f, 0.0f, 1.0f },
                { 0.0f, 1.0f, 0.0f, 1.0f },
                { 0.0f, 0.0f, 1.0f, 1.0f },
                { 1.0f, 1.0f, 1.0f, 1.0f },
                { 0.0f, 0.0f, 0.0f, 1.0f }
            };
            VkClearColorValue clear_color;
            memcpy(clear_color.float32, colors[completed_frames % 5], sizeof(clear_color.float32));
            VkImageSubresourceRange range = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            };
            cmd_clear_color_image(command_buffer, images[image_index],
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_color, 1, &range);
            VkImageMemoryBarrier to_present = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = 0,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = images[image_index],
                .subresourceRange = range
            };
            cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &to_present);
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkEndCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (submitted_count > 0) {
                vr = reset_fences(device, 1, &submit_fence);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: vkResetFences frame=%u: %s (%d).\n",
                            completed_frames + 1, vk_result_name(vr), vr);
                    stage_failed = 1;
                    break;
                }
            }
            VkSubmitInfo submit_info = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .pWaitDstStageMask = NULL,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = NULL
            };
            vr = queue_submit(queue, 1, &submit_info, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueSubmit frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            submitted_count++;
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkWaitForFences frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }

            VkPresentInfoKHR present_info = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &image_index
            };
            present_calls++;
            vr = queue_present(queue, &present_info);
            if (vr == VK_SUCCESS) {
                present_success++;
            } else if (vr == VK_SUBOPTIMAL_KHR) {
                present_suboptimal++;
            } else {
                present_failures++;
                reportf("FAIL: vkQueuePresentKHR frame=%u image=%u returned %s (%d).\n",
                        completed_frames + 1, image_index, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueWaitIdle after present frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            image_layouts[image_index] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            completed_frames++;
        }
        double stage_elapsed = mate9_wsi_now_ms() - stage_start_ms;
        reportf("%s: R10 frame tier %u/%u completed in %.2f ms (acquired=%u submitted=%u presentCalls=%u success=%u suboptimal=%u failures=%u).\n",
                !stage_failed && completed_frames >= target ? "PASS" : "FAIL",
                target, (uint32_t)requested_frames, stage_elapsed,
                acquired_count, submitted_count, present_calls,
                present_success, present_suboptimal, present_failures);
        if (stage_failed) break;
        previous_target = target;
    }

    reportf("\nR10 COUNTERS: swapchainImages=%u acquired=%u submitted=%u presentCalls=%u presentSuccess=%u presentSuboptimal=%u presentFailures=%u completedFrames=%u.\n",
            image_count, acquired_count, submitted_count, present_calls,
            present_success, present_suboptimal, present_failures, completed_frames);
    reportf("R10 TOTAL FRAME TIME: %.2f ms; completed=%u requested=%u.\n",
            mate9_wsi_now_ms() - total_start_ms, completed_frames, (uint32_t)requested_frames);
    if (!stage_failed && completed_frames == (uint32_t)requested_frames &&
        acquired_count == submitted_count && submitted_count == present_calls &&
        present_failures == 0 && present_success + present_suboptimal == present_calls) {
        reportf("PASS: R10 Vulkan swapchain acquire -> GPU clear submit -> queue present completed %u/%u frames.\n",
                completed_frames, (uint32_t)requested_frames);
        reportf("VISUAL CONFIRMATION: inspect the SurfaceView for red/green/blue/white/black full-screen frames; API success alone does not prove panel scanout.\n");
        result_ok = 1;
    } else {
        reportf("FAIL: R10 Vulkan presentation sequence incomplete; see per-frame VkResult and counters above.\n");
    }
    (void)previous_target;

r10_cleanup:
    if (device != VK_NULL_HANDLE && device_wait_idle != NULL) {
        VkResult idle_result = device_wait_idle(device);
        if (idle_result != VK_SUCCESS)
            reportf("WARN: vkDeviceWaitIdle during cleanup returned %s (%d).\n",
                    vk_result_name(idle_result), idle_result);
    }
    if (submit_fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, submit_fence, NULL);
    if (command_pool != VK_NULL_HANDLE && destroy_command_pool)
        destroy_command_pool(device, command_pool, NULL);
    if (swapchain != VK_NULL_HANDLE && destroy_swapchain)
        destroy_swapchain(device, swapchain, NULL);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    reportf("R10 result classification: %s.\n", result_ok ? "PASS" : "INCOMPLETE");
    return (*env)->NewStringUTF(env, report_buffer);
}


/* R11 graphics pipeline rendering directly to swapchain images. */
JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunAndroidWsiGraphics(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface,
        jint requested_frames)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R11 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Mode: direct PanVK ICD; real VkSurfaceKHR/VkSwapchainKHR; graphics render pass + vkCmdDraw + present.\n");
    reportf("Backend note: swapchain AHardwareBuffer -> CPU copy -> ANativeWindow; GPU rendering is direct into swapchain images.\n");
    reportf("This is a graphics correctness test, not an FPS benchmark.\n");

    if (driver_path == NULL || java_surface == NULL) {
        reportf("BLOCKED: driver path or Android Surface is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (requested_frames < 1 || requested_frames > 500) {
        reportf("FAIL: requested frame count must be between 1 and 500.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    void *library = NULL;
    ANativeWindow *window = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence submit_fence = VK_NULL_HANDLE;
    VkRenderPass graphics_render_pass = VK_NULL_HANDLE;
    VkPipelineLayout graphics_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkShaderModule vertex_shader = VK_NULL_HANDLE;
    VkShaderModule fragment_shader = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroySwapchainKHR destroy_swapchain = NULL;
    PFN_vkDestroyCommandPool destroy_command_pool = NULL;
    PFN_vkDestroyFence destroy_fence = NULL;
    PFN_vkDestroyRenderPass destroy_render_pass = NULL;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = NULL;
    PFN_vkDestroyPipeline destroy_pipeline = NULL;
    PFN_vkDestroyShaderModule destroy_shader_module = NULL;
    PFN_vkDestroyImageView destroy_image_view = NULL;
    PFN_vkDestroyFramebuffer destroy_framebuffer = NULL;
    PFN_vkDeviceWaitIdle device_wait_idle = NULL;
    VkImage images[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkImageView image_views[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkFramebuffer framebuffers[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t image_count = 0;
    uint32_t acquired_count = 0;
    uint32_t submitted_count = 0;
    uint32_t present_calls = 0;
    uint32_t present_success = 0;
    uint32_t present_suboptimal = 0;
    uint32_t present_failures = 0;
    uint32_t completed_frames = 0;
    uint32_t draw_calls = 0;
    int result_ok = 0;

    reportf("Driver path: %s\n", path);
    window = ANativeWindow_fromSurface(env, java_surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        goto r11_cleanup;
    }
    reportf("PASS: Android native window acquired: %dx%d format=%d.\n",
            ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
            ANativeWindow_getFormat(window));

    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r11_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr missing.\n");
        goto r11_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: instance extension enumeration/create entrypoint missing.\n");
        goto r11_cleanup;
    }

    uint32_t instance_ext_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_ext_count, NULL);
    if (vr != VK_SUCCESS || instance_ext_count > 256) {
        reportf("FAIL: instance extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_ext_count);
        goto r11_cleanup;
    }
    VkExtensionProperties *instance_exts = (VkExtensionProperties *)
        calloc(instance_ext_count ? instance_ext_count : 1, sizeof(VkExtensionProperties));
    if (instance_exts == NULL) {
        reportf("FAIL: instance extension allocation failed.\n");
        goto r11_cleanup;
    }
    vr = enumerate_instance_extensions(NULL, &instance_ext_count, instance_exts);
    int has_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    free(instance_exts);
    if (vr != VK_SUCCESS || !has_surface || !has_android_surface) {
        reportf("BLOCKED: required instance extensions unavailable (surface=%d android_surface=%d, %s).\n",
                has_surface, has_android_surface, vk_result_name(vr));
        goto r11_cleanup;
    }

    const char *instance_ext_names[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R11",
        .applicationVersion = 10,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 10,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = instance_ext_names
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: VkInstance created with Android WSI extensions.\n");

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)gipa(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");

    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions ||
        !create_device || !create_android_surface || !get_surface_support ||
        !get_surface_capabilities || !get_surface_formats || !get_present_modes ||
        !destroy_instance || !destroy_surface) {
        reportf("FAIL: one or more required instance-level WSI entrypoints are missing.\n");
        goto r11_cleanup;
    }

    vr = create_android_surface(instance,
        &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = window
        }, NULL, &surface);
    if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateAndroidSurfaceKHR: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: VkSurfaceKHR created for R11.\n");

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        goto r11_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: queue-family count invalid: %u.\n", family_count);
        goto r11_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t present_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount == 0 ||
            !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supported = VK_FALSE;
        vr = get_surface_support(physical, i, surface, &supported);
        reportf("Queue family %u: flags=0x%x count=%u present=%u (%s).\n",
                i, families[i].queueFlags, families[i].queueCount, supported, vk_result_name(vr));
        if (vr == VK_SUCCESS && supported) {
            present_family = i;
            break;
        }
    }
    if (present_family == UINT32_MAX) {
        reportf("BLOCKED: no graphics queue family supports presentation to this Surface.\n");
        goto r11_cleanup;
    }
    reportf("PASS: graphics/present queue family=%u.\n", present_family);

    uint32_t device_ext_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, NULL);
    if (vr != VK_SUCCESS || device_ext_count > 512) {
        reportf("FAIL: device extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_ext_count);
        goto r11_cleanup;
    }
    VkExtensionProperties *device_exts = (VkExtensionProperties *)
        calloc(device_ext_count ? device_ext_count : 1, sizeof(VkExtensionProperties));
    if (device_exts == NULL) {
        reportf("FAIL: device extension allocation failed.\n");
        goto r11_cleanup;
    }
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, device_exts);
    int has_swapchain = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(device_exts, device_ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(device_exts);
    if (vr != VK_SUCCESS || !has_swapchain) {
        reportf("BLOCKED: VK_KHR_swapchain unavailable (%s).\n", vk_result_name(vr));
        goto r11_cleanup;
    }

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    vr = get_surface_capabilities(physical, surface, &caps);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: surface caps minImages=%u maxImages=%u current=%ux%u usage=0x%x transforms=0x%x alpha=0x%x.\n",
            caps.minImageCount, caps.maxImageCount, caps.currentExtent.width,
            caps.currentExtent.height, caps.supportedUsageFlags,
            caps.supportedTransforms, caps.supportedCompositeAlpha);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        reportf("BLOCKED: surface does not support VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT required by R11 graphics rendering.\n");
        goto r11_cleanup;
    }

    uint32_t format_count = 0;
    vr = get_surface_formats(physical, surface, &format_count, NULL);
    if (vr != VK_SUCCESS || format_count == 0 || format_count > 128) {
        reportf("FAIL: surface format count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, format_count);
        goto r11_cleanup;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)
        calloc(format_count, sizeof(VkSurfaceFormatKHR));
    if (formats == NULL) {
        reportf("FAIL: surface format allocation failed.\n");
        goto r11_cleanup;
    }
    vr = get_surface_formats(physical, surface, &format_count, formats);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: surface format query: %s (%d).\n", vk_result_name(vr), vr);
        free(formats);
        goto r11_cleanup;
    }
    VkSurfaceFormatKHR selected_format = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected_format = formats[i];
            break;
        }
        if (selected_format.format == VK_FORMAT_UNDEFINED &&
            formats[i].format == VK_FORMAT_UNDEFINED)
            selected_format = (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, formats[i].colorSpace };
    }
    free(formats);
    if (selected_format.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: R11 backend requires VK_FORMAT_R8G8B8A8_UNORM, not advertised.\n");
        goto r11_cleanup;
    }

    uint32_t mode_count = 0;
    vr = get_present_modes(physical, surface, &mode_count, NULL);
    if (vr != VK_SUCCESS || mode_count == 0 || mode_count > 128) {
        reportf("FAIL: present-mode count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, mode_count);
        goto r11_cleanup;
    }
    VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(mode_count, sizeof(VkPresentModeKHR));
    if (modes == NULL) {
        reportf("FAIL: present-mode allocation failed.\n");
        goto r11_cleanup;
    }
    vr = get_present_modes(physical, surface, &mode_count, modes);
    int fifo_supported = 0;
    if (vr == VK_SUCCESS) {
        for (uint32_t i = 0; i < mode_count; i++)
            if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) fifo_supported = 1;
    }
    free(modes);
    if (vr != VK_SUCCESS || !fifo_supported) {
        reportf("BLOCKED: FIFO present mode not supported (%s).\n", vk_result_name(vr));
        goto r11_cleanup;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        uint32_t width = (uint32_t)ANativeWindow_getWidth(window);
        uint32_t height = (uint32_t)ANativeWindow_getHeight(window);
        if (width < caps.minImageExtent.width) width = caps.minImageExtent.width;
        if (height < caps.minImageExtent.height) height = caps.minImageExtent.height;
        if (width > caps.maxImageExtent.width) width = caps.maxImageExtent.width;
        if (height > caps.maxImageExtent.height) height = caps.maxImageExtent.height;
        extent.width = width;
        extent.height = height;
    }
    if (extent.width == 0 || extent.height == 0) {
        reportf("BLOCKED: selected surface extent is zero.\n");
        goto r11_cleanup;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    int alpha_found = 0;
    for (uint32_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); i++) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            alpha_found = 1;
            break;
        }
    }
    if (!alpha_found) {
        reportf("FAIL: no supported composite alpha mode.\n");
        goto r11_cleanup;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (!(caps.supportedTransforms & transform)) {
        reportf("FAIL: current surface transform is not in supportedTransforms.\n");
        goto r11_cleanup;
    }

    uint32_t requested_image_count = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && requested_image_count > caps.maxImageCount)
        requested_image_count = caps.maxImageCount;
    if (requested_image_count < caps.minImageCount || requested_image_count > 4) {
        reportf("BLOCKED: supported swapchain image count is outside backend range (min=%u max=%u).\n",
                caps.minImageCount, caps.maxImageCount);
        goto r11_cleanup;
    }
    reportf("Selected swapchain: format=%d colorSpace=%d extent=%ux%u images=%u usage=COLOR_ATTACHMENT mode=FIFO transform=0x%x alpha=0x%x.\n",
            selected_format.format, selected_format.colorSpace, extent.width, extent.height,
            requested_image_count, transform, composite_alpha);

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = present_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority
    };
    const char *device_ext_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext_names
    };
    vr = create_device(physical, &device_info, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateDevice with VK_KHR_swapchain: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: VkDevice created with VK_KHR_swapchain.\n");

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    if (gdpa == NULL) {
        reportf("FAIL: vkGetDeviceProcAddr missing.\n");
        goto r11_cleanup;
    }
    destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_device_queue = (PFN_vkGetDeviceQueue)gdpa(device, "vkGetDeviceQueue");
    PFN_vkCreateSwapchainKHR create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(device, "vkCreateSwapchainKHR");
    destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)gdpa(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image = (PFN_vkAcquireNextImageKHR)gdpa(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present = (PFN_vkQueuePresentKHR)gdpa(device, "vkQueuePresentKHR");
    PFN_vkCreateCommandPool create_command_pool = (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    destroy_command_pool = (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_command_buffers = (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_command_buffer = (PFN_vkResetCommandBuffer)gdpa(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_command_buffer = (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_command_buffer = (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCreateImageView create_image_view = (PFN_vkCreateImageView)gdpa(device, "vkCreateImageView");
    destroy_image_view = (PFN_vkDestroyImageView)gdpa(device, "vkDestroyImageView");
    PFN_vkCreateRenderPass create_render_pass = (PFN_vkCreateRenderPass)gdpa(device, "vkCreateRenderPass");
    destroy_render_pass = (PFN_vkDestroyRenderPass)gdpa(device, "vkDestroyRenderPass");
    PFN_vkCreateFramebuffer create_framebuffer = (PFN_vkCreateFramebuffer)gdpa(device, "vkCreateFramebuffer");
    destroy_framebuffer = (PFN_vkDestroyFramebuffer)gdpa(device, "vkDestroyFramebuffer");
    PFN_vkCreateShaderModule create_shader_module = (PFN_vkCreateShaderModule)gdpa(device, "vkCreateShaderModule");
    destroy_shader_module = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
    PFN_vkCreatePipelineLayout create_pipeline_layout = (PFN_vkCreatePipelineLayout)gdpa(device, "vkCreatePipelineLayout");
    destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = (PFN_vkCreateGraphicsPipelines)gdpa(device, "vkCreateGraphicsPipelines");
    destroy_pipeline = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = (PFN_vkCmdBeginRenderPass)gdpa(device, "vkCmdBeginRenderPass");
    PFN_vkCmdEndRenderPass cmd_end_render_pass = (PFN_vkCmdEndRenderPass)gdpa(device, "vkCmdEndRenderPass");
    PFN_vkCmdBindPipeline cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gdpa(device, "vkCmdBindPipeline");
    PFN_vkCmdDraw cmd_draw = (PFN_vkCmdDraw)gdpa(device, "vkCmdDraw");
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkWaitForFences wait_for_fences = (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    PFN_vkQueueWaitIdle queue_wait_idle = (PFN_vkQueueWaitIdle)gdpa(device, "vkQueueWaitIdle");
    device_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    PFN_vkCreateFence create_fence = (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    destroy_fence = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");

    if (!destroy_device || !get_device_queue || !create_swapchain || !destroy_swapchain ||
        !get_swapchain_images || !acquire_next_image || !queue_present ||
        !create_command_pool || !destroy_command_pool || !allocate_command_buffers ||
        !reset_command_buffer || !begin_command_buffer || !end_command_buffer ||
        !create_image_view || !destroy_image_view || !create_render_pass || !destroy_render_pass ||
        !create_framebuffer || !destroy_framebuffer || !create_shader_module || !destroy_shader_module ||
        !create_pipeline_layout || !destroy_pipeline_layout || !create_graphics_pipelines ||
        !destroy_pipeline || !cmd_begin_render_pass || !cmd_end_render_pass ||
        !cmd_bind_pipeline || !cmd_draw || !queue_submit ||
        !wait_for_fences || !reset_fences || !queue_wait_idle || !device_wait_idle ||
        !create_fence || !destroy_fence) {
        reportf("FAIL: one or more required R11 graphics entrypoints are missing.\n");
        goto r11_cleanup;
    }
    get_device_queue(device, present_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto r11_cleanup;
    }

    VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = selected_format.format,
        .imageColorSpace = selected_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE
    };
    vr = create_swapchain(device, &swapchain_info, NULL, &swapchain);
    reportf("%s: vkCreateSwapchainKHR returned %s (%d).\n",
            vr == VK_SUCCESS && swapchain != VK_NULL_HANDLE ? "PASS" : "FAIL",
            vk_result_name(vr), vr);
    if (vr != VK_SUCCESS || swapchain == VK_NULL_HANDLE)
        goto r11_cleanup;

    vr = get_swapchain_images(device, swapchain, &image_count, NULL);
    if (vr != VK_SUCCESS || image_count < caps.minImageCount || image_count > 4) {
        reportf("FAIL: swapchain image count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r11_cleanup;
    }
    vr = get_swapchain_images(device, swapchain, &image_count, images);
    if (vr != VK_SUCCESS || image_count == 0 || image_count > 4) {
        reportf("FAIL: vkGetSwapchainImagesKHR returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r11_cleanup;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (images[i] == VK_NULL_HANDLE) {
            reportf("FAIL: swapchain image[%u] is VK_NULL_HANDLE.\n", i);
            goto r11_cleanup;
        }
    }
    reportf("PASS: swapchain created and %u non-null images enumerated.\n", image_count);

    /* Swapchain images are color attachments. Render-pass initialLayout=UNDEFINED
     * deliberately discards the previous frame on reacquisition; finalLayout
     * transitions each image to PRESENT_SRC_KHR before the backend copies it. */
    VkAttachmentDescription color_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
    };
    VkAttachmentReference color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription graphics_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_reference
    };
    VkSubpassDependency render_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = 0,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        }
    };
    VkRenderPassCreateInfo render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_attachment,
        .subpassCount = 1,
        .pSubpasses = &graphics_subpass,
        .dependencyCount = 2,
        .pDependencies = render_dependencies
    };
    vr = create_render_pass(device, &render_pass_info, NULL, &graphics_render_pass);
    if (vr != VK_SUCCESS || graphics_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R11 vkCreateRenderPass: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: R11 VkRenderPass created for swapchain format=%d; finalLayout=PRESENT_SRC_KHR.\n",
            selected_format.format);

    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = selected_format.format,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        vr = create_image_view(device, &view_info, NULL, &image_views[i]);
        if (vr != VK_SUCCESS || image_views[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R11 vkCreateImageView[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r11_cleanup;
        }
    }
    reportf("PASS: R11 created %u VkImageView objects for swapchain images.\n", image_count);

    VkShaderModuleCreateInfo vertex_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_offscreen_vert_spv),
        .pCode = mate9_offscreen_vert_spv
    };
    vr = create_shader_module(device, &vertex_shader_info, NULL, &vertex_shader);
    if (vr != VK_SUCCESS || vertex_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R11 vertex shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    VkShaderModuleCreateInfo fragment_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_offscreen_frag_spv),
        .pCode = mate9_offscreen_frag_spv
    };
    vr = create_shader_module(device, &fragment_shader_info, NULL, &fragment_shader);
    if (vr != VK_SUCCESS || fragment_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R11 fragment shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: R11 vertex and fragment SPIR-V shader modules created.\n");

    VkPipelineShaderStageCreateInfo shader_stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_shader,
            .pName = "main"
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment_shader,
            .pName = "main"
        }
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE
    };
    VkViewport viewport = {
        .x = 0.0f, .y = 0.0f,
        .width = (float)extent.width,
        .height = (float)extent.height,
        .minDepth = 0.0f, .maxDepth = 1.0f
    };
    VkRect2D scissor = {
        .offset = { 0, 0 },
        .extent = extent
    };
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor
    };
    VkPipelineRasterizationStateCreateInfo rasterization = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    VkPipelineColorBlendAttachmentState blend_attachment = {
        .blendEnable = VK_FALSE,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend_attachment
    };
    VkPipelineLayoutCreateInfo pipeline_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
    };
    vr = create_pipeline_layout(device, &pipeline_layout_info, NULL, &graphics_pipeline_layout);
    if (vr != VK_SUCCESS || graphics_pipeline_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R11 vkCreatePipelineLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = shader_stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pColorBlendState = &color_blend,
        .layout = graphics_pipeline_layout,
        .renderPass = graphics_render_pass,
        .subpass = 0,
        .basePipelineIndex = -1
    };
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &graphics_pipeline);
    if (vr != VK_SUCCESS || graphics_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R11 vkCreateGraphicsPipelines: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: R11 graphics pipeline created (triangle-list, no vertex buffers, gl_VertexIndex).\n");

    for (uint32_t i = 0; i < image_count; i++) {
        VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = graphics_render_pass,
            .attachmentCount = 1,
            .pAttachments = &image_views[i],
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        vr = create_framebuffer(device, &framebuffer_info, NULL, &framebuffers[i]);
        if (vr != VK_SUCCESS || framebuffers[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R11 vkCreateFramebuffer[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r11_cleanup;
        }
    }
    reportf("PASS: R11 created %u VkFramebuffer objects; each targets one swapchain image.\n",
            image_count);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = present_family
    };
    vr = create_command_pool(device, &pool_info, NULL, &command_pool);
    if (vr != VK_SUCCESS || command_pool == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateCommandPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    VkCommandBufferAllocateInfo command_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_command_buffers(device, &command_alloc, &command_buffer);
    if (vr != VK_SUCCESS || command_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: vkAllocateCommandBuffers: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    vr = create_fence(device, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    }, NULL, &submit_fence);
    if (vr != VK_SUCCESS || submit_fence == VK_NULL_HANDLE) {
        reportf("FAIL: create submit fence: %s (%d).\n", vk_result_name(vr), vr);
        goto r11_cleanup;
    }
    reportf("PASS: command buffer and fence created; serialized backend uses explicit fence waits without acquire/present semaphores.\n");

    const uint32_t stages[] = { 1, 10, 100, 500 };
    uint32_t previous_target = 0;
    double total_start_ms = mate9_wsi_now_ms();
    int stage_failed = 0;
    for (uint32_t stage_i = 0; stage_i < 4; stage_i++) {
        uint32_t target = stages[stage_i];
        if (target > (uint32_t)requested_frames) break;
        double stage_start_ms = mate9_wsi_now_ms();
        while (completed_frames < target) {
            uint32_t image_index = UINT32_MAX;
            vr = acquire_next_image(device, swapchain, 2000000000ULL,
                                    VK_NULL_HANDLE, VK_NULL_HANDLE, &image_index);
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                reportf("FAIL: vkAcquireNextImageKHR frame=%u returned %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (image_index >= image_count) {
                reportf("FAIL: acquire returned out-of-range image index %u (imageCount=%u).\n",
                        image_index, image_count);
                stage_failed = 1;
                break;
            }
            acquired_count++;
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkResetCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkCommandBufferBeginInfo begin_info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            };
            vr = begin_command_buffer(command_buffer, &begin_info);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkBeginCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkClearValue clear_value;
            memset(&clear_value, 0, sizeof(clear_value));
            clear_value.color.float32[0] = 0.015f;
            clear_value.color.float32[1] = 0.025f;
            clear_value.color.float32[2] = 0.075f;
            clear_value.color.float32[3] = 1.0f;
            VkRenderPassBeginInfo render_begin = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = graphics_render_pass,
                .framebuffer = framebuffers[image_index],
                .renderArea = { .offset = { 0, 0 }, .extent = extent },
                .clearValueCount = 1,
                .pClearValues = &clear_value
            };
            cmd_begin_render_pass(command_buffer, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
            cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
            cmd_draw(command_buffer, 3, 1, 0, 0);
            cmd_end_render_pass(command_buffer);
            draw_calls++;
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkEndCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (submitted_count > 0) {
                vr = reset_fences(device, 1, &submit_fence);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: vkResetFences frame=%u: %s (%d).\n",
                            completed_frames + 1, vk_result_name(vr), vr);
                    stage_failed = 1;
                    break;
                }
            }
            VkSubmitInfo submit_info = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .pWaitDstStageMask = NULL,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = NULL
            };
            vr = queue_submit(queue, 1, &submit_info, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueSubmit frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            submitted_count++;
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkWaitForFences frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }

            VkPresentInfoKHR present_info = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &image_index
            };
            present_calls++;
            vr = queue_present(queue, &present_info);
            if (vr == VK_SUCCESS) {
                present_success++;
            } else if (vr == VK_SUBOPTIMAL_KHR) {
                present_suboptimal++;
            } else {
                present_failures++;
                reportf("FAIL: vkQueuePresentKHR frame=%u image=%u returned %s (%d).\n",
                        completed_frames + 1, image_index, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueWaitIdle after present frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            completed_frames++;
        }
        double stage_elapsed = mate9_wsi_now_ms() - stage_start_ms;
        reportf("%s: R11 graphics frame tier %u/%u completed in %.2f ms (acquired=%u submitted=%u presentCalls=%u success=%u suboptimal=%u failures=%u).\n",
                !stage_failed && completed_frames >= target ? "PASS" : "FAIL",
                target, (uint32_t)requested_frames, stage_elapsed,
                acquired_count, submitted_count, present_calls,
                present_success, present_suboptimal, present_failures);
        if (stage_failed) break;
        previous_target = target;
    }

    reportf("\nR11 GRAPHICS COUNTERS: swapchainImages=%u imageViews=%u framebuffers=%u acquired=%u drawCalls=%u submitted=%u presentCalls=%u presentSuccess=%u presentSuboptimal=%u presentFailures=%u completedFrames=%u.\n",
            image_count, image_count, image_count, acquired_count, draw_calls,
            submitted_count, present_calls, present_success, present_suboptimal,
            present_failures, completed_frames);
    reportf("R11 TOTAL FRAME TIME: %.2f ms; completed=%u requested=%u.\n",
            mate9_wsi_now_ms() - total_start_ms, completed_frames, (uint32_t)requested_frames);
    if (!stage_failed && completed_frames == (uint32_t)requested_frames &&
        acquired_count == draw_calls && draw_calls == submitted_count &&
        submitted_count == present_calls && present_failures == 0 &&
        present_success + present_suboptimal == present_calls) {
        reportf("PASS: R11 Vulkan swapchain acquire -> render pass + vkCmdDraw -> submit -> queue present completed %u/%u frames.\n",
                completed_frames, (uint32_t)requested_frames);
        reportf("VISUAL CONFIRMATION: inspect the SurfaceView for a bright green triangle on a dark navy background; the triangle is generated by the PanVK graphics pipeline.\n");
        result_ok = 1;
    } else {
        reportf("FAIL: R11 Vulkan presentation sequence incomplete; see per-frame VkResult and counters above.\n");
    }
    (void)previous_target;

r11_cleanup:
    if (device != VK_NULL_HANDLE && device_wait_idle != NULL) {
        VkResult idle_result = device_wait_idle(device);
        if (idle_result != VK_SUCCESS)
            reportf("WARN: vkDeviceWaitIdle during cleanup returned %s (%d).\n",
                    vk_result_name(idle_result), idle_result);
    }
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (framebuffers[i] != VK_NULL_HANDLE && destroy_framebuffer)
            destroy_framebuffer(device, framebuffers[i], NULL);
    }
    if (graphics_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, graphics_pipeline, NULL);
    if (graphics_pipeline_layout != VK_NULL_HANDLE && destroy_pipeline_layout)
        destroy_pipeline_layout(device, graphics_pipeline_layout, NULL);
    if (vertex_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, vertex_shader, NULL);
    if (fragment_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, fragment_shader, NULL);
    if (graphics_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, graphics_render_pass, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (image_views[i] != VK_NULL_HANDLE && destroy_image_view)
            destroy_image_view(device, image_views[i], NULL);
    }
    if (submit_fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, submit_fence, NULL);
    if (command_pool != VK_NULL_HANDLE && destroy_command_pool)
        destroy_command_pool(device, command_pool, NULL);
    if (swapchain != VK_NULL_HANDLE && destroy_swapchain)
        destroy_swapchain(device, swapchain, NULL);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    reportf("R11 result classification: %s.\n", result_ok ? "PASS" : "INCOMPLETE");
    return (*env)->NewStringUTF(env, report_buffer);
}


/* R12 sampled texture rendered through a descriptor-backed graphics pipeline. */
JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunAndroidWsiTexture(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface,
        jint requested_frames)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R12 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Mode: direct PanVK ICD; real VkSurfaceKHR/VkSwapchainKHR; graphics render pass + vkCmdDraw + present.\n");
    reportf("Backend note: swapchain AHardwareBuffer -> CPU copy -> ANativeWindow; GPU rendering is direct into swapchain images.\n");
    reportf("This is a graphics correctness test, not an FPS benchmark.\n");

    if (driver_path == NULL || java_surface == NULL) {
        reportf("BLOCKED: driver path or Android Surface is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (requested_frames < 1 || requested_frames > 500) {
        reportf("FAIL: requested frame count must be between 1 and 500.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    void *library = NULL;
    ANativeWindow *window = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence submit_fence = VK_NULL_HANDLE;
    VkRenderPass graphics_render_pass = VK_NULL_HANDLE;
    VkPipelineLayout graphics_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkShaderModule vertex_shader = VK_NULL_HANDLE;
    VkShaderModule fragment_shader = VK_NULL_HANDLE;
    VkImage texture_image = VK_NULL_HANDLE;
    VkDeviceMemory texture_memory = VK_NULL_HANDLE;
    VkImageView texture_view = VK_NULL_HANDLE;
    VkSampler texture_sampler = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroySwapchainKHR destroy_swapchain = NULL;
    PFN_vkDestroyCommandPool destroy_command_pool = NULL;
    PFN_vkDestroyFence destroy_fence = NULL;
    PFN_vkDestroyRenderPass destroy_render_pass = NULL;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = NULL;
    PFN_vkDestroyPipeline destroy_pipeline = NULL;
    PFN_vkDestroyShaderModule destroy_shader_module = NULL;
    PFN_vkDestroyImageView destroy_image_view = NULL;
    PFN_vkDestroyImage destroy_image = NULL;
    PFN_vkDestroyBuffer destroy_buffer = NULL;
    PFN_vkFreeMemory free_memory = NULL;
    PFN_vkDestroySampler destroy_sampler = NULL;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout = NULL;
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool = NULL;
    PFN_vkDestroyFramebuffer destroy_framebuffer = NULL;
    PFN_vkDeviceWaitIdle device_wait_idle = NULL;
    VkPhysicalDeviceMemoryProperties memory_properties;
    memset(&memory_properties, 0, sizeof(memory_properties));
    VkImage images[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkImageView image_views[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkFramebuffer framebuffers[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t image_count = 0;
    uint32_t acquired_count = 0;
    uint32_t submitted_count = 0;
    uint32_t present_calls = 0;
    uint32_t present_success = 0;
    uint32_t present_suboptimal = 0;
    uint32_t present_failures = 0;
    uint32_t completed_frames = 0;
    uint32_t draw_calls = 0;
    int result_ok = 0;

    reportf("Driver path: %s\n", path);
    window = ANativeWindow_fromSurface(env, java_surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        goto r12_cleanup;
    }
    reportf("PASS: Android native window acquired: %dx%d format=%d.\n",
            ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
            ANativeWindow_getFormat(window));

    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r12_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr missing.\n");
        goto r12_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: instance extension enumeration/create entrypoint missing.\n");
        goto r12_cleanup;
    }

    uint32_t instance_ext_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_ext_count, NULL);
    if (vr != VK_SUCCESS || instance_ext_count > 256) {
        reportf("FAIL: instance extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_ext_count);
        goto r12_cleanup;
    }
    VkExtensionProperties *instance_exts = (VkExtensionProperties *)
        calloc(instance_ext_count ? instance_ext_count : 1, sizeof(VkExtensionProperties));
    if (instance_exts == NULL) {
        reportf("FAIL: instance extension allocation failed.\n");
        goto r12_cleanup;
    }
    vr = enumerate_instance_extensions(NULL, &instance_ext_count, instance_exts);
    int has_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    free(instance_exts);
    if (vr != VK_SUCCESS || !has_surface || !has_android_surface) {
        reportf("BLOCKED: required instance extensions unavailable (surface=%d android_surface=%d, %s).\n",
                has_surface, has_android_surface, vk_result_name(vr));
        goto r12_cleanup;
    }

    const char *instance_ext_names[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R12",
        .applicationVersion = 10,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 10,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = instance_ext_names
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: VkInstance created with Android WSI extensions.\n");

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)gipa(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");

    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions ||
        !create_device || !create_android_surface || !get_surface_support ||
        !get_surface_capabilities || !get_surface_formats || !get_present_modes ||
        !destroy_instance || !destroy_surface) {
        reportf("FAIL: one or more required instance-level WSI entrypoints are missing.\n");
        goto r12_cleanup;
    }

    vr = create_android_surface(instance,
        &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = window
        }, NULL, &surface);
    if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateAndroidSurfaceKHR: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: VkSurfaceKHR created for R12.\n");

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        goto r12_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    if (get_memory_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceMemoryProperties entrypoint missing.\n");
        goto r12_cleanup;
    }
    get_memory_properties(physical, &memory_properties);
    reportf("PASS: queried %u Vulkan memory types for texture/staging allocation.\n", memory_properties.memoryTypeCount);

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: queue-family count invalid: %u.\n", family_count);
        goto r12_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t present_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount == 0 ||
            !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supported = VK_FALSE;
        vr = get_surface_support(physical, i, surface, &supported);
        reportf("Queue family %u: flags=0x%x count=%u present=%u (%s).\n",
                i, families[i].queueFlags, families[i].queueCount, supported, vk_result_name(vr));
        if (vr == VK_SUCCESS && supported) {
            present_family = i;
            break;
        }
    }
    if (present_family == UINT32_MAX) {
        reportf("BLOCKED: no graphics queue family supports presentation to this Surface.\n");
        goto r12_cleanup;
    }
    reportf("PASS: graphics/present queue family=%u.\n", present_family);

    uint32_t device_ext_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, NULL);
    if (vr != VK_SUCCESS || device_ext_count > 512) {
        reportf("FAIL: device extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_ext_count);
        goto r12_cleanup;
    }
    VkExtensionProperties *device_exts = (VkExtensionProperties *)
        calloc(device_ext_count ? device_ext_count : 1, sizeof(VkExtensionProperties));
    if (device_exts == NULL) {
        reportf("FAIL: device extension allocation failed.\n");
        goto r12_cleanup;
    }
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, device_exts);
    int has_swapchain = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(device_exts, device_ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(device_exts);
    if (vr != VK_SUCCESS || !has_swapchain) {
        reportf("BLOCKED: VK_KHR_swapchain unavailable (%s).\n", vk_result_name(vr));
        goto r12_cleanup;
    }

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    vr = get_surface_capabilities(physical, surface, &caps);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: surface caps minImages=%u maxImages=%u current=%ux%u usage=0x%x transforms=0x%x alpha=0x%x.\n",
            caps.minImageCount, caps.maxImageCount, caps.currentExtent.width,
            caps.currentExtent.height, caps.supportedUsageFlags,
            caps.supportedTransforms, caps.supportedCompositeAlpha);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        reportf("BLOCKED: surface does not support VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT required by R12 graphics rendering.\n");
        goto r12_cleanup;
    }

    uint32_t format_count = 0;
    vr = get_surface_formats(physical, surface, &format_count, NULL);
    if (vr != VK_SUCCESS || format_count == 0 || format_count > 128) {
        reportf("FAIL: surface format count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, format_count);
        goto r12_cleanup;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)
        calloc(format_count, sizeof(VkSurfaceFormatKHR));
    if (formats == NULL) {
        reportf("FAIL: surface format allocation failed.\n");
        goto r12_cleanup;
    }
    vr = get_surface_formats(physical, surface, &format_count, formats);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: surface format query: %s (%d).\n", vk_result_name(vr), vr);
        free(formats);
        goto r12_cleanup;
    }
    VkSurfaceFormatKHR selected_format = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected_format = formats[i];
            break;
        }
        if (selected_format.format == VK_FORMAT_UNDEFINED &&
            formats[i].format == VK_FORMAT_UNDEFINED)
            selected_format = (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, formats[i].colorSpace };
    }
    free(formats);
    if (selected_format.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: R12 backend requires VK_FORMAT_R8G8B8A8_UNORM, not advertised.\n");
        goto r12_cleanup;
    }

    uint32_t mode_count = 0;
    vr = get_present_modes(physical, surface, &mode_count, NULL);
    if (vr != VK_SUCCESS || mode_count == 0 || mode_count > 128) {
        reportf("FAIL: present-mode count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, mode_count);
        goto r12_cleanup;
    }
    VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(mode_count, sizeof(VkPresentModeKHR));
    if (modes == NULL) {
        reportf("FAIL: present-mode allocation failed.\n");
        goto r12_cleanup;
    }
    vr = get_present_modes(physical, surface, &mode_count, modes);
    int fifo_supported = 0;
    if (vr == VK_SUCCESS) {
        for (uint32_t i = 0; i < mode_count; i++)
            if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) fifo_supported = 1;
    }
    free(modes);
    if (vr != VK_SUCCESS || !fifo_supported) {
        reportf("BLOCKED: FIFO present mode not supported (%s).\n", vk_result_name(vr));
        goto r12_cleanup;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        uint32_t width = (uint32_t)ANativeWindow_getWidth(window);
        uint32_t height = (uint32_t)ANativeWindow_getHeight(window);
        if (width < caps.minImageExtent.width) width = caps.minImageExtent.width;
        if (height < caps.minImageExtent.height) height = caps.minImageExtent.height;
        if (width > caps.maxImageExtent.width) width = caps.maxImageExtent.width;
        if (height > caps.maxImageExtent.height) height = caps.maxImageExtent.height;
        extent.width = width;
        extent.height = height;
    }
    if (extent.width == 0 || extent.height == 0) {
        reportf("BLOCKED: selected surface extent is zero.\n");
        goto r12_cleanup;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    int alpha_found = 0;
    for (uint32_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); i++) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            alpha_found = 1;
            break;
        }
    }
    if (!alpha_found) {
        reportf("FAIL: no supported composite alpha mode.\n");
        goto r12_cleanup;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (!(caps.supportedTransforms & transform)) {
        reportf("FAIL: current surface transform is not in supportedTransforms.\n");
        goto r12_cleanup;
    }

    uint32_t requested_image_count = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && requested_image_count > caps.maxImageCount)
        requested_image_count = caps.maxImageCount;
    if (requested_image_count < caps.minImageCount || requested_image_count > 4) {
        reportf("BLOCKED: supported swapchain image count is outside backend range (min=%u max=%u).\n",
                caps.minImageCount, caps.maxImageCount);
        goto r12_cleanup;
    }
    reportf("Selected swapchain: format=%d colorSpace=%d extent=%ux%u images=%u usage=COLOR_ATTACHMENT mode=FIFO transform=0x%x alpha=0x%x.\n",
            selected_format.format, selected_format.colorSpace, extent.width, extent.height,
            requested_image_count, transform, composite_alpha);

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = present_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority
    };
    const char *device_ext_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext_names
    };
    vr = create_device(physical, &device_info, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateDevice with VK_KHR_swapchain: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: VkDevice created with VK_KHR_swapchain.\n");

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    if (gdpa == NULL) {
        reportf("FAIL: vkGetDeviceProcAddr missing.\n");
        goto r12_cleanup;
    }
    destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_device_queue = (PFN_vkGetDeviceQueue)gdpa(device, "vkGetDeviceQueue");
    PFN_vkCreateSwapchainKHR create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(device, "vkCreateSwapchainKHR");
    destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)gdpa(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image = (PFN_vkAcquireNextImageKHR)gdpa(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present = (PFN_vkQueuePresentKHR)gdpa(device, "vkQueuePresentKHR");
    PFN_vkCreateCommandPool create_command_pool = (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    destroy_command_pool = (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_command_buffers = (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_command_buffer = (PFN_vkResetCommandBuffer)gdpa(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_command_buffer = (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_command_buffer = (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCreateImageView create_image_view = (PFN_vkCreateImageView)gdpa(device, "vkCreateImageView");
    PFN_vkCreateImage create_image = (PFN_vkCreateImage)gdpa(device, "vkCreateImage");
    destroy_image = (PFN_vkDestroyImage)gdpa(device, "vkDestroyImage");
    PFN_vkGetImageMemoryRequirements get_image_memory_requirements = (PFN_vkGetImageMemoryRequirements)gdpa(device, "vkGetImageMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory = (PFN_vkAllocateMemory)gdpa(device, "vkAllocateMemory");
    free_memory = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
    PFN_vkBindImageMemory bind_image_memory = (PFN_vkBindImageMemory)gdpa(device, "vkBindImageMemory");
    PFN_vkCreateBuffer create_buffer = (PFN_vkCreateBuffer)gdpa(device, "vkCreateBuffer");
    destroy_buffer = (PFN_vkDestroyBuffer)gdpa(device, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = (PFN_vkGetBufferMemoryRequirements)gdpa(device, "vkGetBufferMemoryRequirements");
    PFN_vkBindBufferMemory bind_buffer_memory = (PFN_vkBindBufferMemory)gdpa(device, "vkBindBufferMemory");
    PFN_vkMapMemory map_memory = (PFN_vkMapMemory)gdpa(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap_memory = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_mapped_memory_ranges = (PFN_vkFlushMappedMemoryRanges)gdpa(device, "vkFlushMappedMemoryRanges");
    PFN_vkCreateSampler create_sampler = (PFN_vkCreateSampler)gdpa(device, "vkCreateSampler");
    destroy_sampler = (PFN_vkDestroySampler)gdpa(device, "vkDestroySampler");
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout = (PFN_vkCreateDescriptorSetLayout)gdpa(device, "vkCreateDescriptorSetLayout");
    destroy_descriptor_set_layout = (PFN_vkDestroyDescriptorSetLayout)gdpa(device, "vkDestroyDescriptorSetLayout");
    PFN_vkCreateDescriptorPool create_descriptor_pool = (PFN_vkCreateDescriptorPool)gdpa(device, "vkCreateDescriptorPool");
    destroy_descriptor_pool = (PFN_vkDestroyDescriptorPool)gdpa(device, "vkDestroyDescriptorPool");
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets = (PFN_vkAllocateDescriptorSets)gdpa(device, "vkAllocateDescriptorSets");
    PFN_vkUpdateDescriptorSets update_descriptor_sets = (PFN_vkUpdateDescriptorSets)gdpa(device, "vkUpdateDescriptorSets");
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = (PFN_vkCmdPipelineBarrier)gdpa(device, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyBufferToImage cmd_copy_buffer_to_image = (PFN_vkCmdCopyBufferToImage)gdpa(device, "vkCmdCopyBufferToImage");
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets = (PFN_vkCmdBindDescriptorSets)gdpa(device, "vkCmdBindDescriptorSets");
    destroy_image_view = (PFN_vkDestroyImageView)gdpa(device, "vkDestroyImageView");
    PFN_vkCreateRenderPass create_render_pass = (PFN_vkCreateRenderPass)gdpa(device, "vkCreateRenderPass");
    destroy_render_pass = (PFN_vkDestroyRenderPass)gdpa(device, "vkDestroyRenderPass");
    PFN_vkCreateFramebuffer create_framebuffer = (PFN_vkCreateFramebuffer)gdpa(device, "vkCreateFramebuffer");
    destroy_framebuffer = (PFN_vkDestroyFramebuffer)gdpa(device, "vkDestroyFramebuffer");
    PFN_vkCreateShaderModule create_shader_module = (PFN_vkCreateShaderModule)gdpa(device, "vkCreateShaderModule");
    destroy_shader_module = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
    PFN_vkCreatePipelineLayout create_pipeline_layout = (PFN_vkCreatePipelineLayout)gdpa(device, "vkCreatePipelineLayout");
    destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = (PFN_vkCreateGraphicsPipelines)gdpa(device, "vkCreateGraphicsPipelines");
    destroy_pipeline = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = (PFN_vkCmdBeginRenderPass)gdpa(device, "vkCmdBeginRenderPass");
    PFN_vkCmdEndRenderPass cmd_end_render_pass = (PFN_vkCmdEndRenderPass)gdpa(device, "vkCmdEndRenderPass");
    PFN_vkCmdBindPipeline cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gdpa(device, "vkCmdBindPipeline");
    PFN_vkCmdDraw cmd_draw = (PFN_vkCmdDraw)gdpa(device, "vkCmdDraw");
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkWaitForFences wait_for_fences = (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    PFN_vkQueueWaitIdle queue_wait_idle = (PFN_vkQueueWaitIdle)gdpa(device, "vkQueueWaitIdle");
    device_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    PFN_vkCreateFence create_fence = (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    destroy_fence = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");

    if (!destroy_device || !get_device_queue || !create_swapchain || !destroy_swapchain ||
        !get_swapchain_images || !acquire_next_image || !queue_present ||
        !create_command_pool || !destroy_command_pool || !allocate_command_buffers ||
        !reset_command_buffer || !begin_command_buffer || !end_command_buffer ||
        !create_image_view || !destroy_image_view || !create_image || !destroy_image ||
        !get_image_memory_requirements || !allocate_memory || !free_memory || !bind_image_memory ||
        !create_buffer || !destroy_buffer || !get_buffer_memory_requirements || !bind_buffer_memory ||
        !map_memory || !unmap_memory || !flush_mapped_memory_ranges ||
        !create_sampler || !destroy_sampler || !create_descriptor_set_layout ||
        !destroy_descriptor_set_layout || !create_descriptor_pool || !destroy_descriptor_pool ||
        !allocate_descriptor_sets || !update_descriptor_sets || !cmd_pipeline_barrier ||
        !cmd_copy_buffer_to_image || !cmd_bind_descriptor_sets ||
        !create_render_pass || !destroy_render_pass ||
        !create_framebuffer || !destroy_framebuffer || !create_shader_module || !destroy_shader_module ||
        !create_pipeline_layout || !destroy_pipeline_layout || !create_graphics_pipelines ||
        !destroy_pipeline || !cmd_begin_render_pass || !cmd_end_render_pass ||
        !cmd_bind_pipeline || !cmd_draw || !queue_submit ||
        !wait_for_fences || !reset_fences || !queue_wait_idle || !device_wait_idle ||
        !create_fence || !destroy_fence) {
        reportf("FAIL: one or more required R12 graphics entrypoints are missing.\n");
        goto r12_cleanup;
    }
    get_device_queue(device, present_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto r12_cleanup;
    }

    VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = selected_format.format,
        .imageColorSpace = selected_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE
    };
    vr = create_swapchain(device, &swapchain_info, NULL, &swapchain);
    reportf("%s: vkCreateSwapchainKHR returned %s (%d).\n",
            vr == VK_SUCCESS && swapchain != VK_NULL_HANDLE ? "PASS" : "FAIL",
            vk_result_name(vr), vr);
    if (vr != VK_SUCCESS || swapchain == VK_NULL_HANDLE)
        goto r12_cleanup;

    vr = get_swapchain_images(device, swapchain, &image_count, NULL);
    if (vr != VK_SUCCESS || image_count < caps.minImageCount || image_count > 4) {
        reportf("FAIL: swapchain image count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r12_cleanup;
    }
    vr = get_swapchain_images(device, swapchain, &image_count, images);
    if (vr != VK_SUCCESS || image_count == 0 || image_count > 4) {
        reportf("FAIL: vkGetSwapchainImagesKHR returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r12_cleanup;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (images[i] == VK_NULL_HANDLE) {
            reportf("FAIL: swapchain image[%u] is VK_NULL_HANDLE.\n", i);
            goto r12_cleanup;
        }
    }
    reportf("PASS: swapchain created and %u non-null images enumerated.\n", image_count);

    /* Swapchain images are color attachments. Render-pass initialLayout=UNDEFINED
     * deliberately discards the previous frame on reacquisition; finalLayout
     * transitions each image to PRESENT_SRC_KHR before the backend copies it. */
    VkAttachmentDescription color_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
    };
    VkAttachmentReference color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription graphics_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_reference
    };
    VkSubpassDependency render_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = 0,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        }
    };
    VkRenderPassCreateInfo render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_attachment,
        .subpassCount = 1,
        .pSubpasses = &graphics_subpass,
        .dependencyCount = 2,
        .pDependencies = render_dependencies
    };
    vr = create_render_pass(device, &render_pass_info, NULL, &graphics_render_pass);
    if (vr != VK_SUCCESS || graphics_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreateRenderPass: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: R12 VkRenderPass created for swapchain format=%d; finalLayout=PRESENT_SRC_KHR.\n",
            selected_format.format);

    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = selected_format.format,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        vr = create_image_view(device, &view_info, NULL, &image_views[i]);
        if (vr != VK_SUCCESS || image_views[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R12 vkCreateImageView[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r12_cleanup;
        }
    }
    reportf("PASS: R12 created %u VkImageView objects for swapchain images.\n", image_count);


    /* R12: deterministic 16x16 RGBA diagnostic texture. */
    const uint32_t texture_width = 16, texture_height = 16;
    const VkDeviceSize texture_bytes = (VkDeviceSize)texture_width * texture_height * 4;
    VkFormatProperties texture_format_properties;
    memset(&texture_format_properties, 0, sizeof(texture_format_properties));
    PFN_vkGetPhysicalDeviceFormatProperties get_format_properties =
        (PFN_vkGetPhysicalDeviceFormatProperties)gipa(instance, "vkGetPhysicalDeviceFormatProperties");
    if (get_format_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceFormatProperties missing for R12 texture.\n");
        goto r12_cleanup;
    }
    get_format_properties(physical, VK_FORMAT_R8G8B8A8_UNORM, &texture_format_properties);
    if (!(texture_format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        reportf("BLOCKED: R8G8B8A8_UNORM optimal tiling does not support sampled images (features=0x%x).\n",
                texture_format_properties.optimalTilingFeatures);
        goto r12_cleanup;
    }
    uint8_t texture_pixels[16 * 16 * 4];
    for (uint32_t y = 0; y < texture_height; y++) {
        for (uint32_t x = 0; x < texture_width; x++) {
            uint8_t *p = &texture_pixels[(y * texture_width + x) * 4];
            if (x < 8 && y < 8) { p[0]=255; p[1]=0; p[2]=0; }
            else if (x >= 8 && y < 8) { p[0]=0; p[1]=255; p[2]=0; }
            else if (x < 8 && y >= 8) { p[0]=0; p[1]=0; p[2]=255; }
            else { p[0]=255; p[1]=255; p[2]=0; }
            p[3]=255;
            if (x >= 6 && x <= 9 && y >= 6 && y <= 9) {
                uint8_t marker = ((x + y) & 1) ? 255 : 0;
                p[0]=marker; p[1]=marker; p[2]=marker;
            }
        }
    }

    VkImageCreateInfo texture_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { texture_width, texture_height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &texture_image_info, NULL, &texture_image);
    if (vr != VK_SUCCESS || texture_image == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkMemoryRequirements texture_requirements;
    get_image_memory_requirements(device, texture_image, &texture_requirements);
    uint32_t texture_memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        if ((texture_requirements.memoryTypeBits & (1u << i)) &&
            (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            texture_memory_type = i; break;
        }
    }
    if (texture_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if (texture_requirements.memoryTypeBits & (1u << i)) { texture_memory_type = i; break; }
    }
    if (texture_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no compatible memory type for R12 optimal texture image (bits=0x%x).\n",
                texture_requirements.memoryTypeBits);
        goto r12_cleanup;
    }
    VkMemoryAllocateInfo texture_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = texture_requirements.size,
        .memoryTypeIndex = texture_memory_type
    };
    vr = allocate_memory(device, &texture_alloc, NULL, &texture_memory);
    if (vr != VK_SUCCESS || texture_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R12 texture vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    vr = bind_image_memory(device, texture_image, texture_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: R12 16x16 RGBA8 optimal sampled image allocated and bound (memoryType=%u).\n",
            texture_memory_type);

    VkBufferCreateInfo staging_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = texture_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &staging_info, NULL, &staging_buffer);
    if (vr != VK_SUCCESS || staging_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R12 staging vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkMemoryRequirements staging_requirements;
    get_buffer_memory_requirements(device, staging_buffer, &staging_requirements);
    uint32_t staging_memory_type = UINT32_MAX;
    int staging_coherent = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((staging_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            staging_memory_type = i; staging_coherent = 1; break;
        }
    }
    if (staging_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if ((staging_requirements.memoryTypeBits & (1u << i)) &&
                (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                staging_memory_type = i; break;
            }
    }
    if (staging_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no HOST_VISIBLE memory type for R12 staging buffer (bits=0x%x).\n",
                staging_requirements.memoryTypeBits);
        goto r12_cleanup;
    }
    VkMemoryAllocateInfo staging_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = staging_requirements.size,
        .memoryTypeIndex = staging_memory_type
    };
    vr = allocate_memory(device, &staging_alloc, NULL, &staging_memory);
    if (vr != VK_SUCCESS || staging_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R12 staging vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    vr = bind_buffer_memory(device, staging_buffer, staging_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    void *staging_map = NULL;
    vr = map_memory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &staging_map);
    if (vr != VK_SUCCESS || staging_map == NULL) {
        reportf("FAIL: R12 vkMapMemory staging: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    memcpy(staging_map, texture_pixels, sizeof(texture_pixels));
    if (!staging_coherent) {
        VkMappedMemoryRange flush_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_mapped_memory_ranges(device, 1, &flush_range);
        if (vr != VK_SUCCESS) {
            unmap_memory(device, staging_memory);
            reportf("FAIL: R12 vkFlushMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r12_cleanup;
        }
    }
    unmap_memory(device, staging_memory);
    reportf("PASS: R12 staging buffer filled with four quadrants and central checker marker (coherent=%d).\n",
            staging_coherent);

    VkImageViewCreateInfo texture_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = texture_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0, .levelCount = 1,
            .baseArrayLayer = 0, .layerCount = 1
        }
    };
    vr = create_image_view(device, &texture_view_info, NULL, &texture_view);
    if (vr != VK_SUCCESS || texture_view == VK_NULL_HANDLE) {
        reportf("FAIL: R12 texture vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f, .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE
    };
    vr = create_sampler(device, &sampler_info, NULL, &texture_sampler);
    if (vr != VK_SUCCESS || texture_sampler == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreateSampler: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkDescriptorSetLayoutBinding texture_binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT
    };
    VkDescriptorSetLayoutCreateInfo descriptor_layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &texture_binding
    };
    vr = create_descriptor_set_layout(device, &descriptor_layout_info, NULL, &descriptor_set_layout);
    if (vr != VK_SUCCESS || descriptor_set_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreateDescriptorSetLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkDescriptorPoolSize descriptor_size = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1
    };
    VkDescriptorPoolCreateInfo descriptor_pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &descriptor_size
    };
    vr = create_descriptor_pool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    if (vr != VK_SUCCESS || descriptor_pool == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreateDescriptorPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkDescriptorSetAllocateInfo descriptor_alloc_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = allocate_descriptor_sets(device, &descriptor_alloc_info, &descriptor_set);
    if (vr != VK_SUCCESS || descriptor_set == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkAllocateDescriptorSets: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkDescriptorImageInfo descriptor_image_info = {
        .sampler = texture_sampler,
        .imageView = texture_view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    };
    VkWriteDescriptorSet descriptor_write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = descriptor_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &descriptor_image_info
    };
    update_descriptor_sets(device, 1, &descriptor_write, 0, NULL);
    reportf("PASS: R12 image view, nearest sampler and combined-image-sampler descriptor set created/updated.\n");

    VkShaderModuleCreateInfo vertex_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r12_texture_vert_spv),
        .pCode = mate9_r12_texture_vert_spv
    };
    vr = create_shader_module(device, &vertex_shader_info, NULL, &vertex_shader);
    if (vr != VK_SUCCESS || vertex_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vertex shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkShaderModuleCreateInfo fragment_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r12_texture_frag_spv),
        .pCode = mate9_r12_texture_frag_spv
    };
    vr = create_shader_module(device, &fragment_shader_info, NULL, &fragment_shader);
    if (vr != VK_SUCCESS || fragment_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R12 fragment shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: R12 vertex and fragment SPIR-V shader modules created.\n");

    VkPipelineShaderStageCreateInfo shader_stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_shader,
            .pName = "main"
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment_shader,
            .pName = "main"
        }
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE
    };
    VkViewport viewport = {
        .x = 0.0f, .y = 0.0f,
        .width = (float)extent.width,
        .height = (float)extent.height,
        .minDepth = 0.0f, .maxDepth = 1.0f
    };
    VkRect2D scissor = {
        .offset = { 0, 0 },
        .extent = extent
    };
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor
    };
    VkPipelineRasterizationStateCreateInfo rasterization = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    VkPipelineColorBlendAttachmentState blend_attachment = {
        .blendEnable = VK_FALSE,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend_attachment
    };
    VkPipelineLayoutCreateInfo pipeline_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = create_pipeline_layout(device, &pipeline_layout_info, NULL, &graphics_pipeline_layout);
    if (vr != VK_SUCCESS || graphics_pipeline_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreatePipelineLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = shader_stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pColorBlendState = &color_blend,
        .layout = graphics_pipeline_layout,
        .renderPass = graphics_render_pass,
        .subpass = 0,
        .basePipelineIndex = -1
    };
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &graphics_pipeline);
    if (vr != VK_SUCCESS || graphics_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R12 vkCreateGraphicsPipelines: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: R12 sampled-texture graphics pipeline created (triangle-list quad, descriptor set 0 binding 0).\n");

    for (uint32_t i = 0; i < image_count; i++) {
        VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = graphics_render_pass,
            .attachmentCount = 1,
            .pAttachments = &image_views[i],
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        vr = create_framebuffer(device, &framebuffer_info, NULL, &framebuffers[i]);
        if (vr != VK_SUCCESS || framebuffers[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R12 vkCreateFramebuffer[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r12_cleanup;
        }
    }
    reportf("PASS: R12 created %u VkFramebuffer objects; each targets one swapchain image.\n",
            image_count);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = present_family
    };
    vr = create_command_pool(device, &pool_info, NULL, &command_pool);
    if (vr != VK_SUCCESS || command_pool == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateCommandPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkCommandBufferAllocateInfo command_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_command_buffers(device, &command_alloc, &command_buffer);
    if (vr != VK_SUCCESS || command_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: vkAllocateCommandBuffers: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    vr = create_fence(device, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    }, NULL, &submit_fence);
    if (vr != VK_SUCCESS || submit_fence == VK_NULL_HANDLE) {
        reportf("FAIL: create submit fence: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: command buffer and fence created; serialized backend uses explicit fence waits without acquire/present semaphores.\n");


    /* One-time staging upload; wait before entering the serialized present loop. */
    VkCommandBufferBeginInfo upload_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &upload_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 begin staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkImageMemoryBarrier to_transfer = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_transfer);
    VkBufferImageCopy texture_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { texture_width, texture_height, 1 }
    };
    cmd_copy_buffer_to_image(command_buffer, staging_buffer, texture_image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &texture_copy);
    VkImageMemoryBarrier to_sample = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_sample);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 end staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    VkSubmitInfo upload_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &upload_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 staging upload vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 staging upload fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 queue idle after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R12 reset fence after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r12_cleanup;
    }
    reportf("PASS: R12 staging buffer copied into VkImage; layout transitioned UNDEFINED -> TRANSFER_DST -> SHADER_READ_ONLY; upload fence completed.\n");

    const uint32_t stages[] = { 1, 10, 100, 500 };
    uint32_t previous_target = 0;
    double total_start_ms = mate9_wsi_now_ms();
    int stage_failed = 0;
    for (uint32_t stage_i = 0; stage_i < 4; stage_i++) {
        uint32_t target = stages[stage_i];
        if (target > (uint32_t)requested_frames) break;
        double stage_start_ms = mate9_wsi_now_ms();
        while (completed_frames < target) {
            uint32_t image_index = UINT32_MAX;
            vr = acquire_next_image(device, swapchain, 2000000000ULL,
                                    VK_NULL_HANDLE, VK_NULL_HANDLE, &image_index);
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                reportf("FAIL: vkAcquireNextImageKHR frame=%u returned %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (image_index >= image_count) {
                reportf("FAIL: acquire returned out-of-range image index %u (imageCount=%u).\n",
                        image_index, image_count);
                stage_failed = 1;
                break;
            }
            acquired_count++;
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkResetCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkCommandBufferBeginInfo begin_info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            };
            vr = begin_command_buffer(command_buffer, &begin_info);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkBeginCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkClearValue clear_value;
            memset(&clear_value, 0, sizeof(clear_value));
            clear_value.color.float32[0] = 0.015f;
            clear_value.color.float32[1] = 0.025f;
            clear_value.color.float32[2] = 0.075f;
            clear_value.color.float32[3] = 1.0f;
            VkRenderPassBeginInfo render_begin = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = graphics_render_pass,
                .framebuffer = framebuffers[image_index],
                .renderArea = { .offset = { 0, 0 }, .extent = extent },
                .clearValueCount = 1,
                .pClearValues = &clear_value
            };
            cmd_begin_render_pass(command_buffer, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
            cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
            cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     graphics_pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
            cmd_draw(command_buffer, 6, 1, 0, 0);
            cmd_end_render_pass(command_buffer);
            draw_calls++;
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkEndCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (submitted_count > 0) {
                vr = reset_fences(device, 1, &submit_fence);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: vkResetFences frame=%u: %s (%d).\n",
                            completed_frames + 1, vk_result_name(vr), vr);
                    stage_failed = 1;
                    break;
                }
            }
            VkSubmitInfo submit_info = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .pWaitDstStageMask = NULL,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = NULL
            };
            vr = queue_submit(queue, 1, &submit_info, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueSubmit frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            submitted_count++;
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkWaitForFences frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }

            VkPresentInfoKHR present_info = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &image_index
            };
            present_calls++;
            vr = queue_present(queue, &present_info);
            if (vr == VK_SUCCESS) {
                present_success++;
            } else if (vr == VK_SUBOPTIMAL_KHR) {
                present_suboptimal++;
            } else {
                present_failures++;
                reportf("FAIL: vkQueuePresentKHR frame=%u image=%u returned %s (%d).\n",
                        completed_frames + 1, image_index, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueWaitIdle after present frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            completed_frames++;
        }
        double stage_elapsed = mate9_wsi_now_ms() - stage_start_ms;
        reportf("%s: R12 graphics frame tier %u/%u completed in %.2f ms (acquired=%u submitted=%u presentCalls=%u success=%u suboptimal=%u failures=%u).\n",
                !stage_failed && completed_frames >= target ? "PASS" : "FAIL",
                target, (uint32_t)requested_frames, stage_elapsed,
                acquired_count, submitted_count, present_calls,
                present_success, present_suboptimal, present_failures);
        if (stage_failed) break;
        previous_target = target;
    }

    reportf("\nR12 GRAPHICS COUNTERS: swapchainImages=%u imageViews=%u framebuffers=%u acquired=%u drawCalls=%u submitted=%u presentCalls=%u presentSuccess=%u presentSuboptimal=%u presentFailures=%u completedFrames=%u.\n",
            image_count, image_count, image_count, acquired_count, draw_calls,
            submitted_count, present_calls, present_success, present_suboptimal,
            present_failures, completed_frames);
    reportf("R12 TOTAL FRAME TIME: %.2f ms; completed=%u requested=%u.\n",
            mate9_wsi_now_ms() - total_start_ms, completed_frames, (uint32_t)requested_frames);
    if (!stage_failed && completed_frames == (uint32_t)requested_frames &&
        acquired_count == draw_calls && draw_calls == submitted_count &&
        submitted_count == present_calls && present_failures == 0 &&
        present_success + present_suboptimal == present_calls) {
        reportf("PASS: R12 Vulkan swapchain acquire -> render pass + vkCmdDraw -> submit -> queue present completed %u/%u frames.\n",
                completed_frames, (uint32_t)requested_frames);
        reportf("VISUAL CONFIRMATION: inspect the SurfaceView for red/green/blue/yellow quadrants and a central black/white checker marker; these pixels must come from texture() sampling in the R12 fragment shader.\n");
        result_ok = 1;
    } else {
        reportf("FAIL: R12 Vulkan presentation sequence incomplete; see per-frame VkResult and counters above.\n");
    }
    (void)previous_target;

r12_cleanup:
    if (device != VK_NULL_HANDLE && device_wait_idle != NULL) {
        VkResult idle_result = device_wait_idle(device);
        if (idle_result != VK_SUCCESS)
            reportf("WARN: vkDeviceWaitIdle during cleanup returned %s (%d).\n",
                    vk_result_name(idle_result), idle_result);
    }
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (framebuffers[i] != VK_NULL_HANDLE && destroy_framebuffer)
            destroy_framebuffer(device, framebuffers[i], NULL);
    }
    if (descriptor_pool != VK_NULL_HANDLE && destroy_descriptor_pool)
        destroy_descriptor_pool(device, descriptor_pool, NULL);
    if (texture_sampler != VK_NULL_HANDLE && destroy_sampler)
        destroy_sampler(device, texture_sampler, NULL);
    if (texture_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, texture_view, NULL);
    if (texture_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, texture_image, NULL);
    if (texture_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, texture_memory, NULL);
    if (staging_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, staging_buffer, NULL);
    if (staging_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, staging_memory, NULL);
    if (graphics_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, graphics_pipeline, NULL);
    if (graphics_pipeline_layout != VK_NULL_HANDLE && destroy_pipeline_layout)
        destroy_pipeline_layout(device, graphics_pipeline_layout, NULL);
    if (descriptor_set_layout != VK_NULL_HANDLE && destroy_descriptor_set_layout)
        destroy_descriptor_set_layout(device, descriptor_set_layout, NULL);
    if (vertex_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, vertex_shader, NULL);
    if (fragment_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, fragment_shader, NULL);
    if (graphics_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, graphics_render_pass, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (image_views[i] != VK_NULL_HANDLE && destroy_image_view)
            destroy_image_view(device, image_views[i], NULL);
    }
    if (submit_fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, submit_fence, NULL);
    if (command_pool != VK_NULL_HANDLE && destroy_command_pool)
        destroy_command_pool(device, command_pool, NULL);
    if (swapchain != VK_NULL_HANDLE && destroy_swapchain)
        destroy_swapchain(device, swapchain, NULL);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    reportf("R12 result classification: %s.\n", result_ok ? "PASS" : "INCOMPLETE");
    return (*env)->NewStringUTF(env, report_buffer);
}


JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunAndroidWsiTextureReadback(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface,
        jint requested_frames)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R13 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Mode: direct PanVK ICD; real VkSurfaceKHR/VkSwapchainKHR; graphics render pass + vkCmdDraw + present.\n");
    reportf("Backend note: swapchain AHardwareBuffer -> CPU copy -> ANativeWindow; GPU rendering is direct into swapchain images.\n");
    reportf("This is a graphics correctness test, not an FPS benchmark.\n");

    if (driver_path == NULL || java_surface == NULL) {
        reportf("BLOCKED: driver path or Android Surface is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (requested_frames < 1 || requested_frames > 500) {
        reportf("FAIL: requested frame count must be between 1 and 500.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    void *library = NULL;
    ANativeWindow *window = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence submit_fence = VK_NULL_HANDLE;
    VkRenderPass graphics_render_pass = VK_NULL_HANDLE;
    VkPipelineLayout graphics_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkShaderModule vertex_shader = VK_NULL_HANDLE;
    VkShaderModule fragment_shader = VK_NULL_HANDLE;
    VkImage texture_image = VK_NULL_HANDLE;
    VkDeviceMemory texture_memory = VK_NULL_HANDLE;
    VkImageView texture_view = VK_NULL_HANDLE;
    VkSampler texture_sampler = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkImage offscreen_image = VK_NULL_HANDLE;
    VkDeviceMemory offscreen_memory = VK_NULL_HANDLE;
    VkImageView offscreen_view = VK_NULL_HANDLE;
    VkRenderPass offscreen_render_pass = VK_NULL_HANDLE;
    VkFramebuffer offscreen_framebuffer = VK_NULL_HANDLE;
    VkBuffer readback_buffer = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    void *readback_mapped = NULL;
    VkDeviceSize readback_bytes = 0;
    int readback_coherent = 0;
    int readback_ok = 0;
    VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroySwapchainKHR destroy_swapchain = NULL;
    PFN_vkDestroyCommandPool destroy_command_pool = NULL;
    PFN_vkDestroyFence destroy_fence = NULL;
    PFN_vkDestroyRenderPass destroy_render_pass = NULL;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = NULL;
    PFN_vkDestroyPipeline destroy_pipeline = NULL;
    PFN_vkDestroyShaderModule destroy_shader_module = NULL;
    PFN_vkDestroyImageView destroy_image_view = NULL;
    PFN_vkDestroyImage destroy_image = NULL;
    PFN_vkDestroyBuffer destroy_buffer = NULL;
    PFN_vkFreeMemory free_memory = NULL;
    PFN_vkDestroySampler destroy_sampler = NULL;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout = NULL;
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool = NULL;
    PFN_vkDestroyFramebuffer destroy_framebuffer = NULL;
    PFN_vkDeviceWaitIdle device_wait_idle = NULL;
    VkPhysicalDeviceMemoryProperties memory_properties;
    memset(&memory_properties, 0, sizeof(memory_properties));
    VkImage images[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkImageView image_views[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkFramebuffer framebuffers[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t image_count = 0;
    uint32_t acquired_count = 0;
    uint32_t submitted_count = 0;
    uint32_t present_calls = 0;
    uint32_t present_success = 0;
    uint32_t present_suboptimal = 0;
    uint32_t present_failures = 0;
    uint32_t completed_frames = 0;
    uint32_t draw_calls = 0;
    int result_ok = 0;

    reportf("Driver path: %s\n", path);
    window = ANativeWindow_fromSurface(env, java_surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        goto r13_cleanup;
    }
    reportf("PASS: Android native window acquired: %dx%d format=%d.\n",
            ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
            ANativeWindow_getFormat(window));

    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r13_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr missing.\n");
        goto r13_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: instance extension enumeration/create entrypoint missing.\n");
        goto r13_cleanup;
    }

    uint32_t instance_ext_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_ext_count, NULL);
    if (vr != VK_SUCCESS || instance_ext_count > 256) {
        reportf("FAIL: instance extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_ext_count);
        goto r13_cleanup;
    }
    VkExtensionProperties *instance_exts = (VkExtensionProperties *)
        calloc(instance_ext_count ? instance_ext_count : 1, sizeof(VkExtensionProperties));
    if (instance_exts == NULL) {
        reportf("FAIL: instance extension allocation failed.\n");
        goto r13_cleanup;
    }
    vr = enumerate_instance_extensions(NULL, &instance_ext_count, instance_exts);
    int has_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    free(instance_exts);
    if (vr != VK_SUCCESS || !has_surface || !has_android_surface) {
        reportf("BLOCKED: required instance extensions unavailable (surface=%d android_surface=%d, %s).\n",
                has_surface, has_android_surface, vk_result_name(vr));
        goto r13_cleanup;
    }

    const char *instance_ext_names[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R13",
        .applicationVersion = 10,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 10,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = instance_ext_names
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: VkInstance created with Android WSI extensions.\n");

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)gipa(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");

    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions ||
        !create_device || !create_android_surface || !get_surface_support ||
        !get_surface_capabilities || !get_surface_formats || !get_present_modes ||
        !destroy_instance || !destroy_surface) {
        reportf("FAIL: one or more required instance-level WSI entrypoints are missing.\n");
        goto r13_cleanup;
    }

    vr = create_android_surface(instance,
        &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = window
        }, NULL, &surface);
    if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateAndroidSurfaceKHR: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: VkSurfaceKHR created for R13.\n");

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        goto r13_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    if (get_memory_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceMemoryProperties entrypoint missing.\n");
        goto r13_cleanup;
    }
    get_memory_properties(physical, &memory_properties);
    reportf("PASS: queried %u Vulkan memory types for texture/staging allocation.\n", memory_properties.memoryTypeCount);

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: queue-family count invalid: %u.\n", family_count);
        goto r13_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t present_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount == 0 ||
            !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supported = VK_FALSE;
        vr = get_surface_support(physical, i, surface, &supported);
        reportf("Queue family %u: flags=0x%x count=%u present=%u (%s).\n",
                i, families[i].queueFlags, families[i].queueCount, supported, vk_result_name(vr));
        if (vr == VK_SUCCESS && supported) {
            present_family = i;
            break;
        }
    }
    if (present_family == UINT32_MAX) {
        reportf("BLOCKED: no graphics queue family supports presentation to this Surface.\n");
        goto r13_cleanup;
    }
    reportf("PASS: graphics/present queue family=%u.\n", present_family);

    uint32_t device_ext_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, NULL);
    if (vr != VK_SUCCESS || device_ext_count > 512) {
        reportf("FAIL: device extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_ext_count);
        goto r13_cleanup;
    }
    VkExtensionProperties *device_exts = (VkExtensionProperties *)
        calloc(device_ext_count ? device_ext_count : 1, sizeof(VkExtensionProperties));
    if (device_exts == NULL) {
        reportf("FAIL: device extension allocation failed.\n");
        goto r13_cleanup;
    }
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, device_exts);
    int has_swapchain = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(device_exts, device_ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(device_exts);
    if (vr != VK_SUCCESS || !has_swapchain) {
        reportf("BLOCKED: VK_KHR_swapchain unavailable (%s).\n", vk_result_name(vr));
        goto r13_cleanup;
    }

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    vr = get_surface_capabilities(physical, surface, &caps);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: surface caps minImages=%u maxImages=%u current=%ux%u usage=0x%x transforms=0x%x alpha=0x%x.\n",
            caps.minImageCount, caps.maxImageCount, caps.currentExtent.width,
            caps.currentExtent.height, caps.supportedUsageFlags,
            caps.supportedTransforms, caps.supportedCompositeAlpha);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        reportf("BLOCKED: surface does not support VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT required by R13 graphics rendering.\n");
        goto r13_cleanup;
    }

    uint32_t format_count = 0;
    vr = get_surface_formats(physical, surface, &format_count, NULL);
    if (vr != VK_SUCCESS || format_count == 0 || format_count > 128) {
        reportf("FAIL: surface format count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, format_count);
        goto r13_cleanup;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)
        calloc(format_count, sizeof(VkSurfaceFormatKHR));
    if (formats == NULL) {
        reportf("FAIL: surface format allocation failed.\n");
        goto r13_cleanup;
    }
    vr = get_surface_formats(physical, surface, &format_count, formats);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: surface format query: %s (%d).\n", vk_result_name(vr), vr);
        free(formats);
        goto r13_cleanup;
    }
    VkSurfaceFormatKHR selected_format = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected_format = formats[i];
            break;
        }
        if (selected_format.format == VK_FORMAT_UNDEFINED &&
            formats[i].format == VK_FORMAT_UNDEFINED)
            selected_format = (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, formats[i].colorSpace };
    }
    free(formats);
    if (selected_format.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: R13 backend requires VK_FORMAT_R8G8B8A8_UNORM, not advertised.\n");
        goto r13_cleanup;
    }

    uint32_t mode_count = 0;
    vr = get_present_modes(physical, surface, &mode_count, NULL);
    if (vr != VK_SUCCESS || mode_count == 0 || mode_count > 128) {
        reportf("FAIL: present-mode count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, mode_count);
        goto r13_cleanup;
    }
    VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(mode_count, sizeof(VkPresentModeKHR));
    if (modes == NULL) {
        reportf("FAIL: present-mode allocation failed.\n");
        goto r13_cleanup;
    }
    vr = get_present_modes(physical, surface, &mode_count, modes);
    int fifo_supported = 0;
    if (vr == VK_SUCCESS) {
        for (uint32_t i = 0; i < mode_count; i++)
            if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) fifo_supported = 1;
    }
    free(modes);
    if (vr != VK_SUCCESS || !fifo_supported) {
        reportf("BLOCKED: FIFO present mode not supported (%s).\n", vk_result_name(vr));
        goto r13_cleanup;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        uint32_t width = (uint32_t)ANativeWindow_getWidth(window);
        uint32_t height = (uint32_t)ANativeWindow_getHeight(window);
        if (width < caps.minImageExtent.width) width = caps.minImageExtent.width;
        if (height < caps.minImageExtent.height) height = caps.minImageExtent.height;
        if (width > caps.maxImageExtent.width) width = caps.maxImageExtent.width;
        if (height > caps.maxImageExtent.height) height = caps.maxImageExtent.height;
        extent.width = width;
        extent.height = height;
    }
    if (extent.width == 0 || extent.height == 0) {
        reportf("BLOCKED: selected surface extent is zero.\n");
        goto r13_cleanup;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    int alpha_found = 0;
    for (uint32_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); i++) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            alpha_found = 1;
            break;
        }
    }
    if (!alpha_found) {
        reportf("FAIL: no supported composite alpha mode.\n");
        goto r13_cleanup;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (!(caps.supportedTransforms & transform)) {
        reportf("FAIL: current surface transform is not in supportedTransforms.\n");
        goto r13_cleanup;
    }

    uint32_t requested_image_count = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && requested_image_count > caps.maxImageCount)
        requested_image_count = caps.maxImageCount;
    if (requested_image_count < caps.minImageCount || requested_image_count > 4) {
        reportf("BLOCKED: supported swapchain image count is outside backend range (min=%u max=%u).\n",
                caps.minImageCount, caps.maxImageCount);
        goto r13_cleanup;
    }
    reportf("Selected swapchain: format=%d colorSpace=%d extent=%ux%u images=%u usage=COLOR_ATTACHMENT mode=FIFO transform=0x%x alpha=0x%x.\n",
            selected_format.format, selected_format.colorSpace, extent.width, extent.height,
            requested_image_count, transform, composite_alpha);

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = present_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority
    };
    const char *device_ext_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext_names
    };
    vr = create_device(physical, &device_info, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateDevice with VK_KHR_swapchain: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: VkDevice created with VK_KHR_swapchain.\n");

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    if (gdpa == NULL) {
        reportf("FAIL: vkGetDeviceProcAddr missing.\n");
        goto r13_cleanup;
    }
    destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_device_queue = (PFN_vkGetDeviceQueue)gdpa(device, "vkGetDeviceQueue");
    PFN_vkCreateSwapchainKHR create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(device, "vkCreateSwapchainKHR");
    destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)gdpa(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image = (PFN_vkAcquireNextImageKHR)gdpa(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present = (PFN_vkQueuePresentKHR)gdpa(device, "vkQueuePresentKHR");
    PFN_vkCreateCommandPool create_command_pool = (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    destroy_command_pool = (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_command_buffers = (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_command_buffer = (PFN_vkResetCommandBuffer)gdpa(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_command_buffer = (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_command_buffer = (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCreateImageView create_image_view = (PFN_vkCreateImageView)gdpa(device, "vkCreateImageView");
    PFN_vkCreateImage create_image = (PFN_vkCreateImage)gdpa(device, "vkCreateImage");
    destroy_image = (PFN_vkDestroyImage)gdpa(device, "vkDestroyImage");
    PFN_vkGetImageMemoryRequirements get_image_memory_requirements = (PFN_vkGetImageMemoryRequirements)gdpa(device, "vkGetImageMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory = (PFN_vkAllocateMemory)gdpa(device, "vkAllocateMemory");
    free_memory = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
    PFN_vkBindImageMemory bind_image_memory = (PFN_vkBindImageMemory)gdpa(device, "vkBindImageMemory");
    PFN_vkCreateBuffer create_buffer = (PFN_vkCreateBuffer)gdpa(device, "vkCreateBuffer");
    destroy_buffer = (PFN_vkDestroyBuffer)gdpa(device, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = (PFN_vkGetBufferMemoryRequirements)gdpa(device, "vkGetBufferMemoryRequirements");
    PFN_vkBindBufferMemory bind_buffer_memory = (PFN_vkBindBufferMemory)gdpa(device, "vkBindBufferMemory");
    PFN_vkMapMemory map_memory = (PFN_vkMapMemory)gdpa(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap_memory = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_mapped_memory_ranges = (PFN_vkFlushMappedMemoryRanges)gdpa(device, "vkFlushMappedMemoryRanges");
    PFN_vkCreateSampler create_sampler = (PFN_vkCreateSampler)gdpa(device, "vkCreateSampler");
    destroy_sampler = (PFN_vkDestroySampler)gdpa(device, "vkDestroySampler");
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout = (PFN_vkCreateDescriptorSetLayout)gdpa(device, "vkCreateDescriptorSetLayout");
    destroy_descriptor_set_layout = (PFN_vkDestroyDescriptorSetLayout)gdpa(device, "vkDestroyDescriptorSetLayout");
    PFN_vkCreateDescriptorPool create_descriptor_pool = (PFN_vkCreateDescriptorPool)gdpa(device, "vkCreateDescriptorPool");
    destroy_descriptor_pool = (PFN_vkDestroyDescriptorPool)gdpa(device, "vkDestroyDescriptorPool");
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets = (PFN_vkAllocateDescriptorSets)gdpa(device, "vkAllocateDescriptorSets");
    PFN_vkUpdateDescriptorSets update_descriptor_sets = (PFN_vkUpdateDescriptorSets)gdpa(device, "vkUpdateDescriptorSets");
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = (PFN_vkCmdPipelineBarrier)gdpa(device, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyBufferToImage cmd_copy_buffer_to_image = (PFN_vkCmdCopyBufferToImage)gdpa(device, "vkCmdCopyBufferToImage");
    PFN_vkCmdCopyImageToBuffer cmd_copy_image_to_buffer = (PFN_vkCmdCopyImageToBuffer)gdpa(device, "vkCmdCopyImageToBuffer");
    PFN_vkInvalidateMappedMemoryRanges invalidate_mapped_memory_ranges =
        (PFN_vkInvalidateMappedMemoryRanges)gdpa(device, "vkInvalidateMappedMemoryRanges");
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets = (PFN_vkCmdBindDescriptorSets)gdpa(device, "vkCmdBindDescriptorSets");
    destroy_image_view = (PFN_vkDestroyImageView)gdpa(device, "vkDestroyImageView");
    PFN_vkCreateRenderPass create_render_pass = (PFN_vkCreateRenderPass)gdpa(device, "vkCreateRenderPass");
    destroy_render_pass = (PFN_vkDestroyRenderPass)gdpa(device, "vkDestroyRenderPass");
    PFN_vkCreateFramebuffer create_framebuffer = (PFN_vkCreateFramebuffer)gdpa(device, "vkCreateFramebuffer");
    destroy_framebuffer = (PFN_vkDestroyFramebuffer)gdpa(device, "vkDestroyFramebuffer");
    PFN_vkCreateShaderModule create_shader_module = (PFN_vkCreateShaderModule)gdpa(device, "vkCreateShaderModule");
    destroy_shader_module = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
    PFN_vkCreatePipelineLayout create_pipeline_layout = (PFN_vkCreatePipelineLayout)gdpa(device, "vkCreatePipelineLayout");
    destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = (PFN_vkCreateGraphicsPipelines)gdpa(device, "vkCreateGraphicsPipelines");
    destroy_pipeline = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = (PFN_vkCmdBeginRenderPass)gdpa(device, "vkCmdBeginRenderPass");
    PFN_vkCmdEndRenderPass cmd_end_render_pass = (PFN_vkCmdEndRenderPass)gdpa(device, "vkCmdEndRenderPass");
    PFN_vkCmdBindPipeline cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gdpa(device, "vkCmdBindPipeline");
    PFN_vkCmdDraw cmd_draw = (PFN_vkCmdDraw)gdpa(device, "vkCmdDraw");
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkWaitForFences wait_for_fences = (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    PFN_vkQueueWaitIdle queue_wait_idle = (PFN_vkQueueWaitIdle)gdpa(device, "vkQueueWaitIdle");
    device_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    PFN_vkCreateFence create_fence = (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    destroy_fence = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");

    if (!destroy_device || !get_device_queue || !create_swapchain || !destroy_swapchain ||
        !get_swapchain_images || !acquire_next_image || !queue_present ||
        !create_command_pool || !destroy_command_pool || !allocate_command_buffers ||
        !reset_command_buffer || !begin_command_buffer || !end_command_buffer ||
        !create_image_view || !destroy_image_view || !create_image || !destroy_image ||
        !get_image_memory_requirements || !allocate_memory || !free_memory || !bind_image_memory ||
        !create_buffer || !destroy_buffer || !get_buffer_memory_requirements || !bind_buffer_memory ||
        !map_memory || !unmap_memory || !flush_mapped_memory_ranges ||
        !cmd_copy_image_to_buffer || !invalidate_mapped_memory_ranges ||
        !create_sampler || !destroy_sampler || !create_descriptor_set_layout ||
        !destroy_descriptor_set_layout || !create_descriptor_pool || !destroy_descriptor_pool ||
        !allocate_descriptor_sets || !update_descriptor_sets || !cmd_pipeline_barrier ||
        !cmd_copy_buffer_to_image || !cmd_bind_descriptor_sets ||
        !create_render_pass || !destroy_render_pass ||
        !create_framebuffer || !destroy_framebuffer || !create_shader_module || !destroy_shader_module ||
        !create_pipeline_layout || !destroy_pipeline_layout || !create_graphics_pipelines ||
        !destroy_pipeline || !cmd_begin_render_pass || !cmd_end_render_pass ||
        !cmd_bind_pipeline || !cmd_draw || !queue_submit ||
        !wait_for_fences || !reset_fences || !queue_wait_idle || !device_wait_idle ||
        !create_fence || !destroy_fence) {
        reportf("FAIL: one or more required R13 graphics entrypoints are missing.\n");
        goto r13_cleanup;
    }
    get_device_queue(device, present_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto r13_cleanup;
    }

    VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = selected_format.format,
        .imageColorSpace = selected_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE
    };
    vr = create_swapchain(device, &swapchain_info, NULL, &swapchain);
    reportf("%s: vkCreateSwapchainKHR returned %s (%d).\n",
            vr == VK_SUCCESS && swapchain != VK_NULL_HANDLE ? "PASS" : "FAIL",
            vk_result_name(vr), vr);
    if (vr != VK_SUCCESS || swapchain == VK_NULL_HANDLE)
        goto r13_cleanup;

    vr = get_swapchain_images(device, swapchain, &image_count, NULL);
    if (vr != VK_SUCCESS || image_count < caps.minImageCount || image_count > 4) {
        reportf("FAIL: swapchain image count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r13_cleanup;
    }
    vr = get_swapchain_images(device, swapchain, &image_count, images);
    if (vr != VK_SUCCESS || image_count == 0 || image_count > 4) {
        reportf("FAIL: vkGetSwapchainImagesKHR returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r13_cleanup;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (images[i] == VK_NULL_HANDLE) {
            reportf("FAIL: swapchain image[%u] is VK_NULL_HANDLE.\n", i);
            goto r13_cleanup;
        }
    }
    reportf("PASS: swapchain created and %u non-null images enumerated.\n", image_count);

    /* Swapchain images are color attachments. Render-pass initialLayout=UNDEFINED
     * deliberately discards the previous frame on reacquisition; finalLayout
     * transitions each image to PRESENT_SRC_KHR before the backend copies it. */
    VkAttachmentDescription color_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
    };
    VkAttachmentReference color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription graphics_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_reference
    };
    VkSubpassDependency render_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = 0,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        }
    };
    VkRenderPassCreateInfo render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_attachment,
        .subpassCount = 1,
        .pSubpasses = &graphics_subpass,
        .dependencyCount = 2,
        .pDependencies = render_dependencies
    };
    vr = create_render_pass(device, &render_pass_info, NULL, &graphics_render_pass);
    if (vr != VK_SUCCESS || graphics_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreateRenderPass: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 VkRenderPass created for swapchain format=%d; finalLayout=PRESENT_SRC_KHR.\n",
            selected_format.format);

    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = selected_format.format,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        vr = create_image_view(device, &view_info, NULL, &image_views[i]);
        if (vr != VK_SUCCESS || image_views[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R13 vkCreateImageView[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r13_cleanup;
        }
    }
    reportf("PASS: R13 created %u VkImageView objects for swapchain images.\n", image_count);


    /* R13: deterministic 16x16 RGBA diagnostic texture. */
    const uint32_t texture_width = 16, texture_height = 16;
    const VkDeviceSize texture_bytes = (VkDeviceSize)texture_width * texture_height * 4;
    VkFormatProperties texture_format_properties;
    memset(&texture_format_properties, 0, sizeof(texture_format_properties));
    PFN_vkGetPhysicalDeviceFormatProperties get_format_properties =
        (PFN_vkGetPhysicalDeviceFormatProperties)gipa(instance, "vkGetPhysicalDeviceFormatProperties");
    if (get_format_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceFormatProperties missing for R13 texture.\n");
        goto r13_cleanup;
    }
    get_format_properties(physical, VK_FORMAT_R8G8B8A8_UNORM, &texture_format_properties);
    VkFormatFeatureFlags r13_required_features =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((texture_format_properties.optimalTilingFeatures & r13_required_features) != r13_required_features) {
        reportf("BLOCKED: RGBA8 optimal tiling lacks R13 sampled/color-attachment/transfer support (features=0x%x required=0x%x).\n",
                texture_format_properties.optimalTilingFeatures, r13_required_features);
        goto r13_cleanup;
    }
    reportf("PASS: RGBA8 optimal format supports sampled image, color attachment, transfer source and destination (features=0x%x).\n",
            texture_format_properties.optimalTilingFeatures);
    uint8_t texture_pixels[16 * 16 * 4];
    for (uint32_t y = 0; y < texture_height; y++) {
        for (uint32_t x = 0; x < texture_width; x++) {
            uint8_t *p = &texture_pixels[(y * texture_width + x) * 4];
            if (x < 8 && y < 8) { p[0]=255; p[1]=0; p[2]=0; }
            else if (x >= 8 && y < 8) { p[0]=0; p[1]=255; p[2]=0; }
            else if (x < 8 && y >= 8) { p[0]=0; p[1]=0; p[2]=255; }
            else { p[0]=255; p[1]=255; p[2]=0; }
            p[3]=255;
            if (x >= 6 && x <= 9 && y >= 6 && y <= 9) {
                uint8_t marker = ((x + y) & 1) ? 255 : 0;
                p[0]=marker; p[1]=marker; p[2]=marker;
            }
        }
    }

    VkImageCreateInfo texture_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { texture_width, texture_height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &texture_image_info, NULL, &texture_image);
    if (vr != VK_SUCCESS || texture_image == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkMemoryRequirements texture_requirements;
    get_image_memory_requirements(device, texture_image, &texture_requirements);
    uint32_t texture_memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        if ((texture_requirements.memoryTypeBits & (1u << i)) &&
            (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            texture_memory_type = i; break;
        }
    }
    if (texture_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if (texture_requirements.memoryTypeBits & (1u << i)) { texture_memory_type = i; break; }
    }
    if (texture_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no compatible memory type for R13 optimal texture image (bits=0x%x).\n",
                texture_requirements.memoryTypeBits);
        goto r13_cleanup;
    }
    VkMemoryAllocateInfo texture_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = texture_requirements.size,
        .memoryTypeIndex = texture_memory_type
    };
    vr = allocate_memory(device, &texture_alloc, NULL, &texture_memory);
    if (vr != VK_SUCCESS || texture_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R13 texture vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = bind_image_memory(device, texture_image, texture_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 16x16 RGBA8 optimal sampled image allocated and bound (memoryType=%u).\n",
            texture_memory_type);

    VkBufferCreateInfo staging_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = texture_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &staging_info, NULL, &staging_buffer);
    if (vr != VK_SUCCESS || staging_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R13 staging vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkMemoryRequirements staging_requirements;
    get_buffer_memory_requirements(device, staging_buffer, &staging_requirements);
    uint32_t staging_memory_type = UINT32_MAX;
    int staging_coherent = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((staging_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            staging_memory_type = i; staging_coherent = 1; break;
        }
    }
    if (staging_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if ((staging_requirements.memoryTypeBits & (1u << i)) &&
                (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                staging_memory_type = i; break;
            }
    }
    if (staging_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no HOST_VISIBLE memory type for R13 staging buffer (bits=0x%x).\n",
                staging_requirements.memoryTypeBits);
        goto r13_cleanup;
    }
    VkMemoryAllocateInfo staging_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = staging_requirements.size,
        .memoryTypeIndex = staging_memory_type
    };
    vr = allocate_memory(device, &staging_alloc, NULL, &staging_memory);
    if (vr != VK_SUCCESS || staging_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R13 staging vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = bind_buffer_memory(device, staging_buffer, staging_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    void *staging_map = NULL;
    vr = map_memory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &staging_map);
    if (vr != VK_SUCCESS || staging_map == NULL) {
        reportf("FAIL: R13 vkMapMemory staging: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    memcpy(staging_map, texture_pixels, sizeof(texture_pixels));
    if (!staging_coherent) {
        VkMappedMemoryRange flush_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_mapped_memory_ranges(device, 1, &flush_range);
        if (vr != VK_SUCCESS) {
            unmap_memory(device, staging_memory);
            reportf("FAIL: R13 vkFlushMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r13_cleanup;
        }
    }
    unmap_memory(device, staging_memory);
    reportf("PASS: R13 staging buffer filled with four quadrants and central checker marker (coherent=%d).\n",
            staging_coherent);

    VkImageViewCreateInfo texture_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = texture_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0, .levelCount = 1,
            .baseArrayLayer = 0, .layerCount = 1
        }
    };
    vr = create_image_view(device, &texture_view_info, NULL, &texture_view);
    if (vr != VK_SUCCESS || texture_view == VK_NULL_HANDLE) {
        reportf("FAIL: R13 texture vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f, .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE
    };
    vr = create_sampler(device, &sampler_info, NULL, &texture_sampler);
    if (vr != VK_SUCCESS || texture_sampler == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreateSampler: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkDescriptorSetLayoutBinding texture_binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT
    };
    VkDescriptorSetLayoutCreateInfo descriptor_layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &texture_binding
    };
    vr = create_descriptor_set_layout(device, &descriptor_layout_info, NULL, &descriptor_set_layout);
    if (vr != VK_SUCCESS || descriptor_set_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreateDescriptorSetLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkDescriptorPoolSize descriptor_size = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1
    };
    VkDescriptorPoolCreateInfo descriptor_pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &descriptor_size
    };
    vr = create_descriptor_pool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    if (vr != VK_SUCCESS || descriptor_pool == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreateDescriptorPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkDescriptorSetAllocateInfo descriptor_alloc_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = allocate_descriptor_sets(device, &descriptor_alloc_info, &descriptor_set);
    if (vr != VK_SUCCESS || descriptor_set == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkAllocateDescriptorSets: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkDescriptorImageInfo descriptor_image_info = {
        .sampler = texture_sampler,
        .imageView = texture_view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    };
    VkWriteDescriptorSet descriptor_write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = descriptor_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &descriptor_image_info
    };
    update_descriptor_sets(device, 1, &descriptor_write, 0, NULL);
    reportf("PASS: R13 image view, nearest sampler and combined-image-sampler descriptor set created/updated.\n");

    VkShaderModuleCreateInfo vertex_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r12_texture_vert_spv),
        .pCode = mate9_r12_texture_vert_spv
    };
    vr = create_shader_module(device, &vertex_shader_info, NULL, &vertex_shader);
    if (vr != VK_SUCCESS || vertex_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vertex shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkShaderModuleCreateInfo fragment_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r12_texture_frag_spv),
        .pCode = mate9_r12_texture_frag_spv
    };
    vr = create_shader_module(device, &fragment_shader_info, NULL, &fragment_shader);
    if (vr != VK_SUCCESS || fragment_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R13 fragment shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 vertex and fragment SPIR-V shader modules created.\n");

    VkPipelineShaderStageCreateInfo shader_stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_shader,
            .pName = "main"
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment_shader,
            .pName = "main"
        }
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE
    };
    VkViewport viewport = {
        .x = 0.0f, .y = 0.0f,
        .width = (float)extent.width,
        .height = (float)extent.height,
        .minDepth = 0.0f, .maxDepth = 1.0f
    };
    VkRect2D scissor = {
        .offset = { 0, 0 },
        .extent = extent
    };
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor
    };
    VkPipelineRasterizationStateCreateInfo rasterization = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    VkPipelineColorBlendAttachmentState blend_attachment = {
        .blendEnable = VK_FALSE,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend_attachment
    };
    VkPipelineLayoutCreateInfo pipeline_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = create_pipeline_layout(device, &pipeline_layout_info, NULL, &graphics_pipeline_layout);
    if (vr != VK_SUCCESS || graphics_pipeline_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreatePipelineLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = shader_stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pColorBlendState = &color_blend,
        .layout = graphics_pipeline_layout,
        .renderPass = graphics_render_pass,
        .subpass = 0,
        .basePipelineIndex = -1
    };
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &graphics_pipeline);
    if (vr != VK_SUCCESS || graphics_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R13 vkCreateGraphicsPipelines: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 sampled-texture graphics pipeline created (triangle-list quad, descriptor set 0 binding 0).\n");

    for (uint32_t i = 0; i < image_count; i++) {
        VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = graphics_render_pass,
            .attachmentCount = 1,
            .pAttachments = &image_views[i],
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        vr = create_framebuffer(device, &framebuffer_info, NULL, &framebuffers[i]);
        if (vr != VK_SUCCESS || framebuffers[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R13 vkCreateFramebuffer[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r13_cleanup;
        }
    }
    reportf("PASS: R13 created %u VkFramebuffer objects; each targets one swapchain image.\n",
            image_count);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = present_family
    };
    vr = create_command_pool(device, &pool_info, NULL, &command_pool);
    if (vr != VK_SUCCESS || command_pool == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateCommandPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkCommandBufferAllocateInfo command_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_command_buffers(device, &command_alloc, &command_buffer);
    if (vr != VK_SUCCESS || command_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: vkAllocateCommandBuffers: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = create_fence(device, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    }, NULL, &submit_fence);
    if (vr != VK_SUCCESS || submit_fence == VK_NULL_HANDLE) {
        reportf("FAIL: create submit fence: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: command buffer and fence created; serialized backend uses explicit fence waits without acquire/present semaphores.\n");


    /* One-time staging upload; wait before entering the serialized present loop. */
    VkCommandBufferBeginInfo upload_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &upload_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 begin staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkImageMemoryBarrier to_transfer = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_transfer);
    VkBufferImageCopy texture_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { texture_width, texture_height, 1 }
    };
    cmd_copy_buffer_to_image(command_buffer, staging_buffer, texture_image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &texture_copy);
    VkImageMemoryBarrier to_sample = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_sample);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 end staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkSubmitInfo upload_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &upload_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 staging upload vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 staging upload fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 queue idle after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 reset fence after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 staging buffer copied into VkImage; layout transitioned UNDEFINED -> TRANSFER_DST -> SHADER_READ_ONLY; upload fence completed.\n");


    /*
     * R13 numerical validation: render the sampled texture into a dedicated
     * offscreen image, then copy it to host-visible memory. Do not depend on
     * TRANSFER_SRC support from Android swapchain images.
     */
    readback_bytes = (VkDeviceSize)extent.width * (VkDeviceSize)extent.height * 4u;
    if (extent.width == 0 || extent.height == 0 || readback_bytes == 0 ||
        readback_bytes > (VkDeviceSize)512 * 1024 * 1024) {
        reportf("FAIL: R13 invalid/oversized readback extent %ux%u.\n", extent.width, extent.height);
        goto r13_cleanup;
    }

    VkImageCreateInfo offscreen_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = selected_format.format,
        .extent = { extent.width, extent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &offscreen_image_info, NULL, &offscreen_image);
    if (vr != VK_SUCCESS || offscreen_image == VK_NULL_HANDLE) {
        reportf("FAIL: R13 offscreen vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkMemoryRequirements offscreen_requirements;
    get_image_memory_requirements(device, offscreen_image, &offscreen_requirements);
    uint32_t offscreen_memory_type = UINT32_MAX;
    VkMemoryPropertyFlags offscreen_memory_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((offscreen_requirements.memoryTypeBits & (1u << i)) &&
            (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            offscreen_memory_type = i;
            offscreen_memory_flags = flags;
            break;
        }
    }
    if (offscreen_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            if (offscreen_requirements.memoryTypeBits & (1u << i)) {
                offscreen_memory_type = i;
                offscreen_memory_flags = memory_properties.memoryTypes[i].propertyFlags;
                break;
            }
        }
    }
    if (offscreen_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R13 no compatible offscreen image memory type (bits=0x%x).\n",
                offscreen_requirements.memoryTypeBits);
        goto r13_cleanup;
    }
    VkMemoryAllocateInfo offscreen_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = offscreen_requirements.size,
        .memoryTypeIndex = offscreen_memory_type
    };
    vr = allocate_memory(device, &offscreen_alloc, NULL, &offscreen_memory);
    if (vr != VK_SUCCESS || offscreen_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R13 offscreen vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = bind_image_memory(device, offscreen_image, offscreen_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 offscreen vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 offscreen RGBA8 image %ux%u allocated/bound (memoryType=%u flags=0x%x).\n",
            extent.width, extent.height, offscreen_memory_type, offscreen_memory_flags);

    VkImageViewCreateInfo offscreen_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = offscreen_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = selected_format.format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    vr = create_image_view(device, &offscreen_view_info, NULL, &offscreen_view);
    if (vr != VK_SUCCESS || offscreen_view == VK_NULL_HANDLE) {
        reportf("FAIL: R13 offscreen vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }

    VkAttachmentDescription offscreen_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    };
    VkAttachmentReference offscreen_color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription offscreen_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &offscreen_color_reference
    };
    VkSubpassDependency offscreen_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = 0
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dependencyFlags = 0
        }
    };
    VkRenderPassCreateInfo offscreen_render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &offscreen_attachment,
        .subpassCount = 1,
        .pSubpasses = &offscreen_subpass,
        .dependencyCount = 2,
        .pDependencies = offscreen_dependencies
    };
    vr = create_render_pass(device, &offscreen_render_pass_info, NULL, &offscreen_render_pass);
    if (vr != VK_SUCCESS || offscreen_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R13 compatible offscreen vkCreateRenderPass: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkFramebufferCreateInfo offscreen_framebuffer_info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = offscreen_render_pass,
        .attachmentCount = 1,
        .pAttachments = &offscreen_view,
        .width = extent.width,
        .height = extent.height,
        .layers = 1
    };
    vr = create_framebuffer(device, &offscreen_framebuffer_info, NULL, &offscreen_framebuffer);
    if (vr != VK_SUCCESS || offscreen_framebuffer == VK_NULL_HANDLE) {
        reportf("FAIL: R13 offscreen vkCreateFramebuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 compatible offscreen render pass/framebuffer created.\n");

    VkBufferCreateInfo readback_buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = readback_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &readback_buffer_info, NULL, &readback_buffer);
    if (vr != VK_SUCCESS || readback_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R13 readback vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkMemoryRequirements readback_requirements;
    get_buffer_memory_requirements(device, readback_buffer, &readback_requirements);
    uint32_t readback_memory_type = UINT32_MAX;
    VkMemoryPropertyFlags readback_memory_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((readback_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            readback_memory_type = i;
            readback_memory_flags = flags;
            readback_coherent = 1;
            break;
        }
    }
    if (readback_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((readback_requirements.memoryTypeBits & (1u << i)) &&
                (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                readback_memory_type = i;
                readback_memory_flags = flags;
                break;
            }
        }
    }
    if (readback_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R13 no HOST_VISIBLE readback memory type (bits=0x%x).\n",
                readback_requirements.memoryTypeBits);
        goto r13_cleanup;
    }
    VkMemoryAllocateInfo readback_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = readback_requirements.size,
        .memoryTypeIndex = readback_memory_type
    };
    vr = allocate_memory(device, &readback_alloc, NULL, &readback_memory);
    if (vr != VK_SUCCESS || readback_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R13 readback vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = bind_buffer_memory(device, readback_buffer, readback_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 readback vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 host-visible readback buffer bound (memoryType=%u flags=0x%x coherent=%d bytes=%llu).\n",
            readback_memory_type, readback_memory_flags, readback_coherent,
            (unsigned long long)readback_bytes);

    vr = reset_command_buffer(command_buffer, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 reset command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkCommandBufferBeginInfo readback_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &readback_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 begin offscreen command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkClearValue offscreen_clear = { .color = { .float32 = {0.0f, 0.0f, 0.0f, 1.0f} } };
    VkRenderPassBeginInfo offscreen_render_begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = offscreen_render_pass,
        .framebuffer = offscreen_framebuffer,
        .renderArea = { .offset = {0, 0}, .extent = extent },
        .clearValueCount = 1,
        .pClearValues = &offscreen_clear
    };
    cmd_begin_render_pass(command_buffer, &offscreen_render_begin, VK_SUBPASS_CONTENTS_INLINE);
    cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
    cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             graphics_pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
    cmd_draw(command_buffer, 6, 1, 0, 0);
    cmd_end_render_pass(command_buffer);

    VkBufferImageCopy readback_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { extent.width, extent.height, 1 }
    };
    cmd_copy_image_to_buffer(command_buffer, offscreen_image,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             readback_buffer, 1, &readback_copy);
    VkBufferMemoryBarrier readback_host_barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = readback_buffer,
        .offset = 0,
        .size = readback_bytes
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, NULL, 1, &readback_host_barrier, 0, NULL);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 end offscreen command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    VkSubmitInfo readback_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &readback_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 offscreen vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 offscreen fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 queue idle after readback: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    reportf("PASS: R13 GPU rendered sampled texture offscreen and copied RGBA8 image to host buffer.\n");

    vr = map_memory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &readback_mapped);
    if (vr != VK_SUCCESS || readback_mapped == NULL) {
        reportf("FAIL: R13 vkMapMemory readback: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    if (!readback_coherent) {
        VkMappedMemoryRange invalidate_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = readback_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_mapped_memory_ranges(device, 1, &invalidate_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: R13 vkInvalidateMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r13_cleanup;
        }
        reportf("PASS: R13 non-coherent readback memory invalidated before CPU access.\n");
    } else {
        reportf("PASS: R13 coherent readback memory; invalidate not required.\n");
    }

    struct R13PixelCheck {
        const char *name;
        uint32_t texel_x;
        uint32_t texel_y;
        uint8_t expected[4];
    } pixel_checks[] = {
        {"quadrant-red", 2, 2, {255, 0, 0, 255}},
        {"quadrant-green", 13, 2, {0, 255, 0, 255}},
        {"quadrant-blue", 2, 13, {0, 0, 255, 255}},
        {"quadrant-yellow", 13, 13, {255, 255, 0, 255}},
        {"marker-black-a", 6, 6, {0, 0, 0, 255}},
        {"marker-white-a", 7, 6, {255, 255, 255, 255}},
        {"marker-white-b", 6, 7, {255, 255, 255, 255}},
        {"marker-black-b", 7, 7, {0, 0, 0, 255}}
    };
    uint32_t pixel_pass = 0, pixel_fail = 0;
    const uint8_t *readback_ptr = (const uint8_t *)readback_mapped;
    for (uint32_t i = 0; i < sizeof(pixel_checks) / sizeof(pixel_checks[0]); i++) {
        uint32_t px = (uint32_t)(((uint64_t)(2u * pixel_checks[i].texel_x + 1u) * extent.width) /
                                 (2u * texture_width));
        uint32_t py = (uint32_t)(((uint64_t)(2u * pixel_checks[i].texel_y + 1u) * extent.height) /
                                 (2u * texture_height));
        if (px >= extent.width) px = extent.width - 1;
        if (py >= extent.height) py = extent.height - 1;
        VkDeviceSize offset = ((VkDeviceSize)py * extent.width + px) * 4u;
        const uint8_t *actual = readback_ptr + offset;
        int sample_ok = 1;
        for (uint32_t c = 0; c < 4; c++) {
            int delta = (int)actual[c] - (int)pixel_checks[i].expected[c];
            if (delta < 0) delta = -delta;
            if (delta > 2) sample_ok = 0;
        }
        reportf("%s: R13 pixel %s at (%u,%u), sourceTexel=(%u,%u), expected=(%u,%u,%u,%u), actual=(%u,%u,%u,%u), tolerance=2.\n",
                sample_ok ? "PASS" : "FAIL", pixel_checks[i].name, px, py,
                pixel_checks[i].texel_x, pixel_checks[i].texel_y,
                pixel_checks[i].expected[0], pixel_checks[i].expected[1],
                pixel_checks[i].expected[2], pixel_checks[i].expected[3],
                actual[0], actual[1], actual[2], actual[3]);
        if (sample_ok) pixel_pass++; else pixel_fail++;
    }
    unmap_memory(device, readback_memory);
    readback_mapped = NULL;
    reportf("R13 PIXEL VALIDATION: pass=%u fail=%u total=%u tolerance=2/255.\n",
            pixel_pass, pixel_fail, pixel_pass + pixel_fail);
    if (pixel_fail != 0 || pixel_pass != 8) {
        reportf("FAIL: R13 GPU readback did not match all expected texture pixels.\n");
        goto r13_cleanup;
    }
    readback_ok = 1;
    reportf("PASS: R13 numerical GPU readback confirms four quadrants and four checker-marker samples.\n");

    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R13 reset fence before presentation tiers: %s (%d).\n", vk_result_name(vr), vr);
        goto r13_cleanup;
    }
    const uint32_t stages[] = { 1, 10, 100, 500 };
    uint32_t previous_target = 0;
    double total_start_ms = mate9_wsi_now_ms();
    int stage_failed = 0;
    for (uint32_t stage_i = 0; stage_i < 4; stage_i++) {
        uint32_t target = stages[stage_i];
        if (target > (uint32_t)requested_frames) break;
        double stage_start_ms = mate9_wsi_now_ms();
        while (completed_frames < target) {
            uint32_t image_index = UINT32_MAX;
            vr = acquire_next_image(device, swapchain, 2000000000ULL,
                                    VK_NULL_HANDLE, VK_NULL_HANDLE, &image_index);
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                reportf("FAIL: vkAcquireNextImageKHR frame=%u returned %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (image_index >= image_count) {
                reportf("FAIL: acquire returned out-of-range image index %u (imageCount=%u).\n",
                        image_index, image_count);
                stage_failed = 1;
                break;
            }
            acquired_count++;
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkResetCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkCommandBufferBeginInfo begin_info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            };
            vr = begin_command_buffer(command_buffer, &begin_info);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkBeginCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkClearValue clear_value;
            memset(&clear_value, 0, sizeof(clear_value));
            clear_value.color.float32[0] = 0.015f;
            clear_value.color.float32[1] = 0.025f;
            clear_value.color.float32[2] = 0.075f;
            clear_value.color.float32[3] = 1.0f;
            VkRenderPassBeginInfo render_begin = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = graphics_render_pass,
                .framebuffer = framebuffers[image_index],
                .renderArea = { .offset = { 0, 0 }, .extent = extent },
                .clearValueCount = 1,
                .pClearValues = &clear_value
            };
            cmd_begin_render_pass(command_buffer, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
            cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
            cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     graphics_pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
            cmd_draw(command_buffer, 6, 1, 0, 0);
            cmd_end_render_pass(command_buffer);
            draw_calls++;
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkEndCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (submitted_count > 0) {
                vr = reset_fences(device, 1, &submit_fence);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: vkResetFences frame=%u: %s (%d).\n",
                            completed_frames + 1, vk_result_name(vr), vr);
                    stage_failed = 1;
                    break;
                }
            }
            VkSubmitInfo submit_info = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .pWaitDstStageMask = NULL,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = NULL
            };
            vr = queue_submit(queue, 1, &submit_info, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueSubmit frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            submitted_count++;
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkWaitForFences frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }

            VkPresentInfoKHR present_info = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &image_index
            };
            present_calls++;
            vr = queue_present(queue, &present_info);
            if (vr == VK_SUCCESS) {
                present_success++;
            } else if (vr == VK_SUBOPTIMAL_KHR) {
                present_suboptimal++;
            } else {
                present_failures++;
                reportf("FAIL: vkQueuePresentKHR frame=%u image=%u returned %s (%d).\n",
                        completed_frames + 1, image_index, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueWaitIdle after present frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            completed_frames++;
        }
        double stage_elapsed = mate9_wsi_now_ms() - stage_start_ms;
        reportf("%s: R13 graphics frame tier %u/%u completed in %.2f ms (acquired=%u submitted=%u presentCalls=%u success=%u suboptimal=%u failures=%u).\n",
                !stage_failed && completed_frames >= target ? "PASS" : "FAIL",
                target, (uint32_t)requested_frames, stage_elapsed,
                acquired_count, submitted_count, present_calls,
                present_success, present_suboptimal, present_failures);
        if (stage_failed) break;
        previous_target = target;
    }

    reportf("\nR13 GRAPHICS COUNTERS: swapchainImages=%u imageViews=%u framebuffers=%u acquired=%u drawCalls=%u submitted=%u presentCalls=%u presentSuccess=%u presentSuboptimal=%u presentFailures=%u completedFrames=%u.\n",
            image_count, image_count, image_count, acquired_count, draw_calls,
            submitted_count, present_calls, present_success, present_suboptimal,
            present_failures, completed_frames);
    reportf("R13 TOTAL FRAME TIME: %.2f ms; completed=%u requested=%u.\n",
            mate9_wsi_now_ms() - total_start_ms, completed_frames, (uint32_t)requested_frames);
    if (readback_ok && !stage_failed && completed_frames == (uint32_t)requested_frames &&
        acquired_count == draw_calls && draw_calls == submitted_count &&
        submitted_count == present_calls && present_failures == 0 &&
        present_success + present_suboptimal == present_calls) {
        reportf("PASS: R13 numerical readback + swapchain acquire/draw/submit/present completed %u/%u frames.\n",
                completed_frames, (uint32_t)requested_frames);
        reportf("VISUAL CONFIRMATION: inspect the SurfaceView for red/green/blue/yellow quadrants and a central black/white checker marker; these pixels must come from texture() sampling in the R13 fragment shader.\n");
        result_ok = 1;
    } else {
        reportf("FAIL: R13 Vulkan presentation sequence incomplete; see per-frame VkResult and counters above.\n");
    }
    (void)previous_target;

r13_cleanup:
    if (device != VK_NULL_HANDLE && device_wait_idle != NULL) {
        VkResult idle_result = device_wait_idle(device);
        if (idle_result != VK_SUCCESS)
            reportf("WARN: vkDeviceWaitIdle during cleanup returned %s (%d).\n",
                    vk_result_name(idle_result), idle_result);
    }
    if (readback_mapped != NULL && readback_memory != VK_NULL_HANDLE && unmap_memory)
        unmap_memory(device, readback_memory);
    if (offscreen_framebuffer != VK_NULL_HANDLE && destroy_framebuffer)
        destroy_framebuffer(device, offscreen_framebuffer, NULL);
    if (offscreen_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, offscreen_render_pass, NULL);
    if (offscreen_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, offscreen_view, NULL);
    if (offscreen_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, offscreen_image, NULL);
    if (offscreen_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, offscreen_memory, NULL);
    if (readback_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, readback_buffer, NULL);
    if (readback_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, readback_memory, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (framebuffers[i] != VK_NULL_HANDLE && destroy_framebuffer)
            destroy_framebuffer(device, framebuffers[i], NULL);
    }
    if (descriptor_pool != VK_NULL_HANDLE && destroy_descriptor_pool)
        destroy_descriptor_pool(device, descriptor_pool, NULL);
    if (texture_sampler != VK_NULL_HANDLE && destroy_sampler)
        destroy_sampler(device, texture_sampler, NULL);
    if (texture_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, texture_view, NULL);
    if (texture_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, texture_image, NULL);
    if (texture_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, texture_memory, NULL);
    if (staging_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, staging_buffer, NULL);
    if (staging_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, staging_memory, NULL);
    if (graphics_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, graphics_pipeline, NULL);
    if (graphics_pipeline_layout != VK_NULL_HANDLE && destroy_pipeline_layout)
        destroy_pipeline_layout(device, graphics_pipeline_layout, NULL);
    if (descriptor_set_layout != VK_NULL_HANDLE && destroy_descriptor_set_layout)
        destroy_descriptor_set_layout(device, descriptor_set_layout, NULL);
    if (vertex_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, vertex_shader, NULL);
    if (fragment_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, fragment_shader, NULL);
    if (graphics_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, graphics_render_pass, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (image_views[i] != VK_NULL_HANDLE && destroy_image_view)
            destroy_image_view(device, image_views[i], NULL);
    }
    if (submit_fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, submit_fence, NULL);
    if (command_pool != VK_NULL_HANDLE && destroy_command_pool)
        destroy_command_pool(device, command_pool, NULL);
    if (swapchain != VK_NULL_HANDLE && destroy_swapchain)
        destroy_swapchain(device, swapchain, NULL);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    reportf("R13 result classification: %s.\n", result_ok ? "PASS" : "INCOMPLETE");
    return (*env)->NewStringUTF(env, report_buffer);
}


/* R14 is an isolated clone of R13 with deterministic alpha-blending validation. */
JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunAndroidWsiBlendReadback(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface,
        jint requested_frames)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R14 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Mode: direct PanVK ICD; real VkSurfaceKHR/VkSwapchainKHR; graphics render pass + vkCmdDraw + present.\n");
    reportf("Backend note: swapchain AHardwareBuffer -> CPU copy -> ANativeWindow; GPU rendering is direct into swapchain images.\n");
    reportf("This is a graphics correctness test, not an FPS benchmark.\n");

    if (driver_path == NULL || java_surface == NULL) {
        reportf("BLOCKED: driver path or Android Surface is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (requested_frames < 1 || requested_frames > 500) {
        reportf("FAIL: requested frame count must be between 1 and 500.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    void *library = NULL;
    ANativeWindow *window = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence submit_fence = VK_NULL_HANDLE;
    VkRenderPass graphics_render_pass = VK_NULL_HANDLE;
    VkPipelineLayout graphics_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkPipeline r18_constant_blend_pipeline = VK_NULL_HANDLE;
    VkPipeline r18_inverse_constant_blend_pipeline = VK_NULL_HANDLE;
    VkShaderModule vertex_shader = VK_NULL_HANDLE;
    VkShaderModule fragment_shader = VK_NULL_HANDLE;
    VkImage texture_image = VK_NULL_HANDLE;
    VkDeviceMemory texture_memory = VK_NULL_HANDLE;
    VkImageView texture_view = VK_NULL_HANDLE;
    VkSampler texture_sampler = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkImage offscreen_image = VK_NULL_HANDLE;
    VkDeviceMemory offscreen_memory = VK_NULL_HANDLE;
    VkImageView offscreen_view = VK_NULL_HANDLE;
    VkRenderPass offscreen_render_pass = VK_NULL_HANDLE;
    VkFramebuffer offscreen_framebuffer = VK_NULL_HANDLE;
    VkBuffer readback_buffer = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    void *readback_mapped = NULL;
    VkDeviceSize readback_bytes = 0;
    int readback_coherent = 0;
    int readback_ok = 0;
    VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroySwapchainKHR destroy_swapchain = NULL;
    PFN_vkDestroyCommandPool destroy_command_pool = NULL;
    PFN_vkDestroyFence destroy_fence = NULL;
    PFN_vkDestroyRenderPass destroy_render_pass = NULL;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = NULL;
    PFN_vkDestroyPipeline destroy_pipeline = NULL;
    PFN_vkDestroyShaderModule destroy_shader_module = NULL;
    PFN_vkDestroyImageView destroy_image_view = NULL;
    PFN_vkDestroyImage destroy_image = NULL;
    PFN_vkDestroyBuffer destroy_buffer = NULL;
    PFN_vkFreeMemory free_memory = NULL;
    PFN_vkDestroySampler destroy_sampler = NULL;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout = NULL;
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool = NULL;
    PFN_vkDestroyFramebuffer destroy_framebuffer = NULL;
    PFN_vkDeviceWaitIdle device_wait_idle = NULL;
    VkPhysicalDeviceMemoryProperties memory_properties;
    memset(&memory_properties, 0, sizeof(memory_properties));
    VkImage images[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkImageView image_views[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkFramebuffer framebuffers[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t image_count = 0;
    uint32_t acquired_count = 0;
    uint32_t submitted_count = 0;
    uint32_t present_calls = 0;
    uint32_t present_success = 0;
    uint32_t present_suboptimal = 0;
    uint32_t present_failures = 0;
    uint32_t completed_frames = 0;
    uint32_t draw_calls = 0;
    int result_ok = 0;

    reportf("Driver path: %s\n", path);
    window = ANativeWindow_fromSurface(env, java_surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        goto r14_cleanup;
    }
    reportf("PASS: Android native window acquired: %dx%d format=%d.\n",
            ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
            ANativeWindow_getFormat(window));

    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r14_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr missing.\n");
        goto r14_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: instance extension enumeration/create entrypoint missing.\n");
        goto r14_cleanup;
    }

    uint32_t instance_ext_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_ext_count, NULL);
    if (vr != VK_SUCCESS || instance_ext_count > 256) {
        reportf("FAIL: instance extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_ext_count);
        goto r14_cleanup;
    }
    VkExtensionProperties *instance_exts = (VkExtensionProperties *)
        calloc(instance_ext_count ? instance_ext_count : 1, sizeof(VkExtensionProperties));
    if (instance_exts == NULL) {
        reportf("FAIL: instance extension allocation failed.\n");
        goto r14_cleanup;
    }
    vr = enumerate_instance_extensions(NULL, &instance_ext_count, instance_exts);
    int has_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    free(instance_exts);
    if (vr != VK_SUCCESS || !has_surface || !has_android_surface) {
        reportf("BLOCKED: required instance extensions unavailable (surface=%d android_surface=%d, %s).\n",
                has_surface, has_android_surface, vk_result_name(vr));
        goto r14_cleanup;
    }

    const char *instance_ext_names[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R14",
        .applicationVersion = 10,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 10,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = instance_ext_names
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: VkInstance created with Android WSI extensions.\n");

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)gipa(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");

    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions ||
        !create_device || !create_android_surface || !get_surface_support ||
        !get_surface_capabilities || !get_surface_formats || !get_present_modes ||
        !destroy_instance || !destroy_surface) {
        reportf("FAIL: one or more required instance-level WSI entrypoints are missing.\n");
        goto r14_cleanup;
    }

    vr = create_android_surface(instance,
        &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = window
        }, NULL, &surface);
    if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateAndroidSurfaceKHR: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: VkSurfaceKHR created for R14.\n");

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        goto r14_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    if (get_memory_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceMemoryProperties entrypoint missing.\n");
        goto r14_cleanup;
    }
    get_memory_properties(physical, &memory_properties);
    reportf("PASS: queried %u Vulkan memory types for texture/staging allocation.\n", memory_properties.memoryTypeCount);

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: queue-family count invalid: %u.\n", family_count);
        goto r14_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t present_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount == 0 ||
            !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supported = VK_FALSE;
        vr = get_surface_support(physical, i, surface, &supported);
        reportf("Queue family %u: flags=0x%x count=%u present=%u (%s).\n",
                i, families[i].queueFlags, families[i].queueCount, supported, vk_result_name(vr));
        if (vr == VK_SUCCESS && supported) {
            present_family = i;
            break;
        }
    }
    if (present_family == UINT32_MAX) {
        reportf("BLOCKED: no graphics queue family supports presentation to this Surface.\n");
        goto r14_cleanup;
    }
    reportf("PASS: graphics/present queue family=%u.\n", present_family);

    uint32_t device_ext_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, NULL);
    if (vr != VK_SUCCESS || device_ext_count > 512) {
        reportf("FAIL: device extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_ext_count);
        goto r14_cleanup;
    }
    VkExtensionProperties *device_exts = (VkExtensionProperties *)
        calloc(device_ext_count ? device_ext_count : 1, sizeof(VkExtensionProperties));
    if (device_exts == NULL) {
        reportf("FAIL: device extension allocation failed.\n");
        goto r14_cleanup;
    }
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, device_exts);
    int has_swapchain = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(device_exts, device_ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(device_exts);
    if (vr != VK_SUCCESS || !has_swapchain) {
        reportf("BLOCKED: VK_KHR_swapchain unavailable (%s).\n", vk_result_name(vr));
        goto r14_cleanup;
    }

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    vr = get_surface_capabilities(physical, surface, &caps);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: surface caps minImages=%u maxImages=%u current=%ux%u usage=0x%x transforms=0x%x alpha=0x%x.\n",
            caps.minImageCount, caps.maxImageCount, caps.currentExtent.width,
            caps.currentExtent.height, caps.supportedUsageFlags,
            caps.supportedTransforms, caps.supportedCompositeAlpha);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        reportf("BLOCKED: surface does not support VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT required by R14 graphics rendering.\n");
        goto r14_cleanup;
    }

    uint32_t format_count = 0;
    vr = get_surface_formats(physical, surface, &format_count, NULL);
    if (vr != VK_SUCCESS || format_count == 0 || format_count > 128) {
        reportf("FAIL: surface format count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, format_count);
        goto r14_cleanup;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)
        calloc(format_count, sizeof(VkSurfaceFormatKHR));
    if (formats == NULL) {
        reportf("FAIL: surface format allocation failed.\n");
        goto r14_cleanup;
    }
    vr = get_surface_formats(physical, surface, &format_count, formats);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: surface format query: %s (%d).\n", vk_result_name(vr), vr);
        free(formats);
        goto r14_cleanup;
    }
    VkSurfaceFormatKHR selected_format = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected_format = formats[i];
            break;
        }
        if (selected_format.format == VK_FORMAT_UNDEFINED &&
            formats[i].format == VK_FORMAT_UNDEFINED)
            selected_format = (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, formats[i].colorSpace };
    }
    free(formats);
    if (selected_format.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: R14 backend requires VK_FORMAT_R8G8B8A8_UNORM, not advertised.\n");
        goto r14_cleanup;
    }

    uint32_t mode_count = 0;
    vr = get_present_modes(physical, surface, &mode_count, NULL);
    if (vr != VK_SUCCESS || mode_count == 0 || mode_count > 128) {
        reportf("FAIL: present-mode count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, mode_count);
        goto r14_cleanup;
    }
    VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(mode_count, sizeof(VkPresentModeKHR));
    if (modes == NULL) {
        reportf("FAIL: present-mode allocation failed.\n");
        goto r14_cleanup;
    }
    vr = get_present_modes(physical, surface, &mode_count, modes);
    int fifo_supported = 0;
    if (vr == VK_SUCCESS) {
        for (uint32_t i = 0; i < mode_count; i++)
            if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) fifo_supported = 1;
    }
    free(modes);
    if (vr != VK_SUCCESS || !fifo_supported) {
        reportf("BLOCKED: FIFO present mode not supported (%s).\n", vk_result_name(vr));
        goto r14_cleanup;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        uint32_t width = (uint32_t)ANativeWindow_getWidth(window);
        uint32_t height = (uint32_t)ANativeWindow_getHeight(window);
        if (width < caps.minImageExtent.width) width = caps.minImageExtent.width;
        if (height < caps.minImageExtent.height) height = caps.minImageExtent.height;
        if (width > caps.maxImageExtent.width) width = caps.maxImageExtent.width;
        if (height > caps.maxImageExtent.height) height = caps.maxImageExtent.height;
        extent.width = width;
        extent.height = height;
    }
    if (extent.width == 0 || extent.height == 0) {
        reportf("BLOCKED: selected surface extent is zero.\n");
        goto r14_cleanup;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    int alpha_found = 0;
    for (uint32_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); i++) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            alpha_found = 1;
            break;
        }
    }
    if (!alpha_found) {
        reportf("FAIL: no supported composite alpha mode.\n");
        goto r14_cleanup;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (!(caps.supportedTransforms & transform)) {
        reportf("FAIL: current surface transform is not in supportedTransforms.\n");
        goto r14_cleanup;
    }

    uint32_t requested_image_count = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && requested_image_count > caps.maxImageCount)
        requested_image_count = caps.maxImageCount;
    if (requested_image_count < caps.minImageCount || requested_image_count > 4) {
        reportf("BLOCKED: supported swapchain image count is outside backend range (min=%u max=%u).\n",
                caps.minImageCount, caps.maxImageCount);
        goto r14_cleanup;
    }
    reportf("Selected swapchain: format=%d colorSpace=%d extent=%ux%u images=%u usage=COLOR_ATTACHMENT mode=FIFO transform=0x%x alpha=0x%x.\n",
            selected_format.format, selected_format.colorSpace, extent.width, extent.height,
            requested_image_count, transform, composite_alpha);

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = present_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority
    };
    const char *device_ext_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext_names
    };
    vr = create_device(physical, &device_info, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateDevice with VK_KHR_swapchain: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: VkDevice created with VK_KHR_swapchain.\n");

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    if (gdpa == NULL) {
        reportf("FAIL: vkGetDeviceProcAddr missing.\n");
        goto r14_cleanup;
    }
    destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_device_queue = (PFN_vkGetDeviceQueue)gdpa(device, "vkGetDeviceQueue");
    PFN_vkCreateSwapchainKHR create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(device, "vkCreateSwapchainKHR");
    destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)gdpa(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image = (PFN_vkAcquireNextImageKHR)gdpa(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present = (PFN_vkQueuePresentKHR)gdpa(device, "vkQueuePresentKHR");
    PFN_vkCreateCommandPool create_command_pool = (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    destroy_command_pool = (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_command_buffers = (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_command_buffer = (PFN_vkResetCommandBuffer)gdpa(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_command_buffer = (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_command_buffer = (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCreateImageView create_image_view = (PFN_vkCreateImageView)gdpa(device, "vkCreateImageView");
    PFN_vkCreateImage create_image = (PFN_vkCreateImage)gdpa(device, "vkCreateImage");
    destroy_image = (PFN_vkDestroyImage)gdpa(device, "vkDestroyImage");
    PFN_vkGetImageMemoryRequirements get_image_memory_requirements = (PFN_vkGetImageMemoryRequirements)gdpa(device, "vkGetImageMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory = (PFN_vkAllocateMemory)gdpa(device, "vkAllocateMemory");
    free_memory = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
    PFN_vkBindImageMemory bind_image_memory = (PFN_vkBindImageMemory)gdpa(device, "vkBindImageMemory");
    PFN_vkCreateBuffer create_buffer = (PFN_vkCreateBuffer)gdpa(device, "vkCreateBuffer");
    destroy_buffer = (PFN_vkDestroyBuffer)gdpa(device, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = (PFN_vkGetBufferMemoryRequirements)gdpa(device, "vkGetBufferMemoryRequirements");
    PFN_vkBindBufferMemory bind_buffer_memory = (PFN_vkBindBufferMemory)gdpa(device, "vkBindBufferMemory");
    PFN_vkMapMemory map_memory = (PFN_vkMapMemory)gdpa(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap_memory = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_mapped_memory_ranges = (PFN_vkFlushMappedMemoryRanges)gdpa(device, "vkFlushMappedMemoryRanges");
    PFN_vkCreateSampler create_sampler = (PFN_vkCreateSampler)gdpa(device, "vkCreateSampler");
    destroy_sampler = (PFN_vkDestroySampler)gdpa(device, "vkDestroySampler");
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout = (PFN_vkCreateDescriptorSetLayout)gdpa(device, "vkCreateDescriptorSetLayout");
    destroy_descriptor_set_layout = (PFN_vkDestroyDescriptorSetLayout)gdpa(device, "vkDestroyDescriptorSetLayout");
    PFN_vkCreateDescriptorPool create_descriptor_pool = (PFN_vkCreateDescriptorPool)gdpa(device, "vkCreateDescriptorPool");
    destroy_descriptor_pool = (PFN_vkDestroyDescriptorPool)gdpa(device, "vkDestroyDescriptorPool");
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets = (PFN_vkAllocateDescriptorSets)gdpa(device, "vkAllocateDescriptorSets");
    PFN_vkUpdateDescriptorSets update_descriptor_sets = (PFN_vkUpdateDescriptorSets)gdpa(device, "vkUpdateDescriptorSets");
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = (PFN_vkCmdPipelineBarrier)gdpa(device, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyBufferToImage cmd_copy_buffer_to_image = (PFN_vkCmdCopyBufferToImage)gdpa(device, "vkCmdCopyBufferToImage");
    PFN_vkCmdCopyImageToBuffer cmd_copy_image_to_buffer = (PFN_vkCmdCopyImageToBuffer)gdpa(device, "vkCmdCopyImageToBuffer");
    PFN_vkInvalidateMappedMemoryRanges invalidate_mapped_memory_ranges =
        (PFN_vkInvalidateMappedMemoryRanges)gdpa(device, "vkInvalidateMappedMemoryRanges");
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets = (PFN_vkCmdBindDescriptorSets)gdpa(device, "vkCmdBindDescriptorSets");
    destroy_image_view = (PFN_vkDestroyImageView)gdpa(device, "vkDestroyImageView");
    PFN_vkCreateRenderPass create_render_pass = (PFN_vkCreateRenderPass)gdpa(device, "vkCreateRenderPass");
    destroy_render_pass = (PFN_vkDestroyRenderPass)gdpa(device, "vkDestroyRenderPass");
    PFN_vkCreateFramebuffer create_framebuffer = (PFN_vkCreateFramebuffer)gdpa(device, "vkCreateFramebuffer");
    destroy_framebuffer = (PFN_vkDestroyFramebuffer)gdpa(device, "vkDestroyFramebuffer");
    PFN_vkCreateShaderModule create_shader_module = (PFN_vkCreateShaderModule)gdpa(device, "vkCreateShaderModule");
    destroy_shader_module = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
    PFN_vkCreatePipelineLayout create_pipeline_layout = (PFN_vkCreatePipelineLayout)gdpa(device, "vkCreatePipelineLayout");
    destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = (PFN_vkCreateGraphicsPipelines)gdpa(device, "vkCreateGraphicsPipelines");
    destroy_pipeline = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = (PFN_vkCmdBeginRenderPass)gdpa(device, "vkCmdBeginRenderPass");
    PFN_vkCmdEndRenderPass cmd_end_render_pass = (PFN_vkCmdEndRenderPass)gdpa(device, "vkCmdEndRenderPass");
    PFN_vkCmdBindPipeline cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gdpa(device, "vkCmdBindPipeline");
    PFN_vkCmdDraw cmd_draw = (PFN_vkCmdDraw)gdpa(device, "vkCmdDraw");
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkWaitForFences wait_for_fences = (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    PFN_vkQueueWaitIdle queue_wait_idle = (PFN_vkQueueWaitIdle)gdpa(device, "vkQueueWaitIdle");
    device_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    PFN_vkCreateFence create_fence = (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    destroy_fence = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");

    if (!destroy_device || !get_device_queue || !create_swapchain || !destroy_swapchain ||
        !get_swapchain_images || !acquire_next_image || !queue_present ||
        !create_command_pool || !destroy_command_pool || !allocate_command_buffers ||
        !reset_command_buffer || !begin_command_buffer || !end_command_buffer ||
        !create_image_view || !destroy_image_view || !create_image || !destroy_image ||
        !get_image_memory_requirements || !allocate_memory || !free_memory || !bind_image_memory ||
        !create_buffer || !destroy_buffer || !get_buffer_memory_requirements || !bind_buffer_memory ||
        !map_memory || !unmap_memory || !flush_mapped_memory_ranges ||
        !cmd_copy_image_to_buffer || !invalidate_mapped_memory_ranges ||
        !create_sampler || !destroy_sampler || !create_descriptor_set_layout ||
        !destroy_descriptor_set_layout || !create_descriptor_pool || !destroy_descriptor_pool ||
        !allocate_descriptor_sets || !update_descriptor_sets || !cmd_pipeline_barrier ||
        !cmd_copy_buffer_to_image || !cmd_bind_descriptor_sets ||
        !create_render_pass || !destroy_render_pass ||
        !create_framebuffer || !destroy_framebuffer || !create_shader_module || !destroy_shader_module ||
        !create_pipeline_layout || !destroy_pipeline_layout || !create_graphics_pipelines ||
        !destroy_pipeline || !cmd_begin_render_pass || !cmd_end_render_pass ||
        !cmd_bind_pipeline || !cmd_draw || !queue_submit ||
        !wait_for_fences || !reset_fences || !queue_wait_idle || !device_wait_idle ||
        !create_fence || !destroy_fence) {
        reportf("FAIL: one or more required R14 graphics entrypoints are missing.\n");
        goto r14_cleanup;
    }
    get_device_queue(device, present_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto r14_cleanup;
    }

    VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = selected_format.format,
        .imageColorSpace = selected_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE
    };
    vr = create_swapchain(device, &swapchain_info, NULL, &swapchain);
    reportf("%s: vkCreateSwapchainKHR returned %s (%d).\n",
            vr == VK_SUCCESS && swapchain != VK_NULL_HANDLE ? "PASS" : "FAIL",
            vk_result_name(vr), vr);
    if (vr != VK_SUCCESS || swapchain == VK_NULL_HANDLE)
        goto r14_cleanup;

    vr = get_swapchain_images(device, swapchain, &image_count, NULL);
    if (vr != VK_SUCCESS || image_count < caps.minImageCount || image_count > 4) {
        reportf("FAIL: swapchain image count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r14_cleanup;
    }
    vr = get_swapchain_images(device, swapchain, &image_count, images);
    if (vr != VK_SUCCESS || image_count == 0 || image_count > 4) {
        reportf("FAIL: vkGetSwapchainImagesKHR returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r14_cleanup;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (images[i] == VK_NULL_HANDLE) {
            reportf("FAIL: swapchain image[%u] is VK_NULL_HANDLE.\n", i);
            goto r14_cleanup;
        }
    }
    reportf("PASS: swapchain created and %u non-null images enumerated.\n", image_count);

    /* Swapchain images are color attachments. Render-pass initialLayout=UNDEFINED
     * deliberately discards the previous frame on reacquisition; finalLayout
     * transitions each image to PRESENT_SRC_KHR before the backend copies it. */
    VkAttachmentDescription color_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
    };
    VkAttachmentReference color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription graphics_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_reference
    };
    VkSubpassDependency render_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = 0,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        }
    };
    VkRenderPassCreateInfo render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_attachment,
        .subpassCount = 1,
        .pSubpasses = &graphics_subpass,
        .dependencyCount = 2,
        .pDependencies = render_dependencies
    };
    vr = create_render_pass(device, &render_pass_info, NULL, &graphics_render_pass);
    if (vr != VK_SUCCESS || graphics_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreateRenderPass: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 VkRenderPass created for swapchain format=%d; finalLayout=PRESENT_SRC_KHR.\n",
            selected_format.format);

    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = selected_format.format,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        vr = create_image_view(device, &view_info, NULL, &image_views[i]);
        if (vr != VK_SUCCESS || image_views[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R14 vkCreateImageView[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r14_cleanup;
        }
    }
    reportf("PASS: R14 created %u VkImageView objects for swapchain images.\n", image_count);


    /* R14: deterministic 16x16 RGBA diagnostic texture. */
    const uint32_t texture_width = 16, texture_height = 16;
    const VkDeviceSize texture_bytes = (VkDeviceSize)texture_width * texture_height * 4;
    VkFormatProperties texture_format_properties;
    memset(&texture_format_properties, 0, sizeof(texture_format_properties));
    PFN_vkGetPhysicalDeviceFormatProperties get_format_properties =
        (PFN_vkGetPhysicalDeviceFormatProperties)gipa(instance, "vkGetPhysicalDeviceFormatProperties");
    if (get_format_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceFormatProperties missing for R14 texture.\n");
        goto r14_cleanup;
    }
    get_format_properties(physical, VK_FORMAT_R8G8B8A8_UNORM, &texture_format_properties);
    VkFormatFeatureFlags r14_required_features =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((texture_format_properties.optimalTilingFeatures & r14_required_features) != r14_required_features) {
        reportf("BLOCKED: RGBA8 optimal tiling lacks R14 sampled/color-attachment/transfer support (features=0x%x required=0x%x).\n",
                texture_format_properties.optimalTilingFeatures, r14_required_features);
        goto r14_cleanup;
    }
    reportf("PASS: RGBA8 optimal format supports sampled image, color attachment, transfer source and destination (features=0x%x).\n",
            texture_format_properties.optimalTilingFeatures);
    uint8_t texture_pixels[16 * 16 * 4];
    for (uint32_t y = 0; y < texture_height; y++) {
        for (uint32_t x = 0; x < texture_width; x++) {
            uint8_t *p = &texture_pixels[(y * texture_width + x) * 4];
            if (x < 8 && y < 8) { p[0]=255; p[1]=0; p[2]=0; }
            else if (x >= 8 && y < 8) { p[0]=0; p[1]=255; p[2]=0; }
            else if (x < 8 && y >= 8) { p[0]=0; p[1]=0; p[2]=255; }
            else { p[0]=255; p[1]=255; p[2]=0; }
            p[3]=255;
            if (x >= 6 && x <= 9 && y >= 6 && y <= 9) {
                uint8_t marker = ((x + y) & 1) ? 255 : 0;
                p[0]=marker; p[1]=marker; p[2]=marker;
            }
        }
    }

    VkImageCreateInfo texture_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { texture_width, texture_height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &texture_image_info, NULL, &texture_image);
    if (vr != VK_SUCCESS || texture_image == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkMemoryRequirements texture_requirements;
    get_image_memory_requirements(device, texture_image, &texture_requirements);
    uint32_t texture_memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        if ((texture_requirements.memoryTypeBits & (1u << i)) &&
            (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            texture_memory_type = i; break;
        }
    }
    if (texture_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if (texture_requirements.memoryTypeBits & (1u << i)) { texture_memory_type = i; break; }
    }
    if (texture_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no compatible memory type for R14 optimal texture image (bits=0x%x).\n",
                texture_requirements.memoryTypeBits);
        goto r14_cleanup;
    }
    VkMemoryAllocateInfo texture_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = texture_requirements.size,
        .memoryTypeIndex = texture_memory_type
    };
    vr = allocate_memory(device, &texture_alloc, NULL, &texture_memory);
    if (vr != VK_SUCCESS || texture_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R14 texture vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = bind_image_memory(device, texture_image, texture_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 16x16 RGBA8 optimal sampled image allocated and bound (memoryType=%u).\n",
            texture_memory_type);

    VkBufferCreateInfo staging_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = texture_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &staging_info, NULL, &staging_buffer);
    if (vr != VK_SUCCESS || staging_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R14 staging vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkMemoryRequirements staging_requirements;
    get_buffer_memory_requirements(device, staging_buffer, &staging_requirements);
    uint32_t staging_memory_type = UINT32_MAX;
    int staging_coherent = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((staging_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            staging_memory_type = i; staging_coherent = 1; break;
        }
    }
    if (staging_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if ((staging_requirements.memoryTypeBits & (1u << i)) &&
                (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                staging_memory_type = i; break;
            }
    }
    if (staging_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no HOST_VISIBLE memory type for R14 staging buffer (bits=0x%x).\n",
                staging_requirements.memoryTypeBits);
        goto r14_cleanup;
    }
    VkMemoryAllocateInfo staging_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = staging_requirements.size,
        .memoryTypeIndex = staging_memory_type
    };
    vr = allocate_memory(device, &staging_alloc, NULL, &staging_memory);
    if (vr != VK_SUCCESS || staging_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R14 staging vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = bind_buffer_memory(device, staging_buffer, staging_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    void *staging_map = NULL;
    vr = map_memory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &staging_map);
    if (vr != VK_SUCCESS || staging_map == NULL) {
        reportf("FAIL: R14 vkMapMemory staging: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    memcpy(staging_map, texture_pixels, sizeof(texture_pixels));
    if (!staging_coherent) {
        VkMappedMemoryRange flush_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_mapped_memory_ranges(device, 1, &flush_range);
        if (vr != VK_SUCCESS) {
            unmap_memory(device, staging_memory);
            reportf("FAIL: R14 vkFlushMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r14_cleanup;
        }
    }
    unmap_memory(device, staging_memory);
    reportf("PASS: R14 staging buffer filled with four quadrants and central checker marker (coherent=%d).\n",
            staging_coherent);

    VkImageViewCreateInfo texture_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = texture_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0, .levelCount = 1,
            .baseArrayLayer = 0, .layerCount = 1
        }
    };
    vr = create_image_view(device, &texture_view_info, NULL, &texture_view);
    if (vr != VK_SUCCESS || texture_view == VK_NULL_HANDLE) {
        reportf("FAIL: R14 texture vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f, .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE
    };
    vr = create_sampler(device, &sampler_info, NULL, &texture_sampler);
    if (vr != VK_SUCCESS || texture_sampler == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreateSampler: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkDescriptorSetLayoutBinding texture_binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT
    };
    VkDescriptorSetLayoutCreateInfo descriptor_layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &texture_binding
    };
    vr = create_descriptor_set_layout(device, &descriptor_layout_info, NULL, &descriptor_set_layout);
    if (vr != VK_SUCCESS || descriptor_set_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreateDescriptorSetLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkDescriptorPoolSize descriptor_size = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1
    };
    VkDescriptorPoolCreateInfo descriptor_pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &descriptor_size
    };
    vr = create_descriptor_pool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    if (vr != VK_SUCCESS || descriptor_pool == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreateDescriptorPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkDescriptorSetAllocateInfo descriptor_alloc_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = allocate_descriptor_sets(device, &descriptor_alloc_info, &descriptor_set);
    if (vr != VK_SUCCESS || descriptor_set == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkAllocateDescriptorSets: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkDescriptorImageInfo descriptor_image_info = {
        .sampler = texture_sampler,
        .imageView = texture_view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    };
    VkWriteDescriptorSet descriptor_write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = descriptor_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &descriptor_image_info
    };
    update_descriptor_sets(device, 1, &descriptor_write, 0, NULL);
    reportf("PASS: R14 image view, nearest sampler and combined-image-sampler descriptor set created/updated.\n");

    VkShaderModuleCreateInfo vertex_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r12_texture_vert_spv),
        .pCode = mate9_r12_texture_vert_spv
    };
    vr = create_shader_module(device, &vertex_shader_info, NULL, &vertex_shader);
    if (vr != VK_SUCCESS || vertex_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vertex shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkShaderModuleCreateInfo fragment_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r14_blend_frag_spv),
        .pCode = mate9_r14_blend_frag_spv
    };
    vr = create_shader_module(device, &fragment_shader_info, NULL, &fragment_shader);
    if (vr != VK_SUCCESS || fragment_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R14 fragment shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 vertex and fragment SPIR-V shader modules created.\n");

    VkPipelineShaderStageCreateInfo shader_stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_shader,
            .pName = "main"
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment_shader,
            .pName = "main"
        }
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE
    };
    VkViewport viewport = {
        .x = 0.0f, .y = 0.0f,
        .width = (float)extent.width,
        .height = (float)extent.height,
        .minDepth = 0.0f, .maxDepth = 1.0f
    };
    VkRect2D scissor = {
        .offset = { 0, 0 },
        .extent = extent
    };
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor
    };
    VkPipelineRasterizationStateCreateInfo rasterization = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    VkPipelineColorBlendAttachmentState blend_attachment = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend_attachment
    };
    VkPipelineLayoutCreateInfo pipeline_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = create_pipeline_layout(device, &pipeline_layout_info, NULL, &graphics_pipeline_layout);
    if (vr != VK_SUCCESS || graphics_pipeline_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreatePipelineLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = shader_stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pColorBlendState = &color_blend,
        .layout = graphics_pipeline_layout,
        .renderPass = graphics_render_pass,
        .subpass = 0,
        .basePipelineIndex = -1
    };
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &graphics_pipeline);
    if (vr != VK_SUCCESS || graphics_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R14 vkCreateGraphicsPipelines: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 alpha-blended sampled-texture pipeline created (SRC_ALPHA / ONE_MINUS_SRC_ALPHA; alpha output preserved).\n");

    for (uint32_t i = 0; i < image_count; i++) {
        VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = graphics_render_pass,
            .attachmentCount = 1,
            .pAttachments = &image_views[i],
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        vr = create_framebuffer(device, &framebuffer_info, NULL, &framebuffers[i]);
        if (vr != VK_SUCCESS || framebuffers[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R14 vkCreateFramebuffer[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r14_cleanup;
        }
    }
    reportf("PASS: R14 created %u VkFramebuffer objects; each targets one swapchain image.\n",
            image_count);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = present_family
    };
    vr = create_command_pool(device, &pool_info, NULL, &command_pool);
    if (vr != VK_SUCCESS || command_pool == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateCommandPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkCommandBufferAllocateInfo command_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_command_buffers(device, &command_alloc, &command_buffer);
    if (vr != VK_SUCCESS || command_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: vkAllocateCommandBuffers: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = create_fence(device, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    }, NULL, &submit_fence);
    if (vr != VK_SUCCESS || submit_fence == VK_NULL_HANDLE) {
        reportf("FAIL: create submit fence: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: command buffer and fence created; serialized backend uses explicit fence waits without acquire/present semaphores.\n");


    /* One-time staging upload; wait before entering the serialized present loop. */
    VkCommandBufferBeginInfo upload_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &upload_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 begin staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkImageMemoryBarrier to_transfer = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_transfer);
    VkBufferImageCopy texture_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { texture_width, texture_height, 1 }
    };
    cmd_copy_buffer_to_image(command_buffer, staging_buffer, texture_image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &texture_copy);
    VkImageMemoryBarrier to_sample = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_sample);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 end staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkSubmitInfo upload_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &upload_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 staging upload vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 staging upload fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 queue idle after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 reset fence after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 staging buffer copied into VkImage; layout transitioned UNDEFINED -> TRANSFER_DST -> SHADER_READ_ONLY; upload fence completed.\n");


    /*
     * R14 numerical validation: render the sampled texture into a dedicated
     * offscreen image, then copy it to host-visible memory. Do not depend on
     * TRANSFER_SRC support from Android swapchain images.
     */
    readback_bytes = (VkDeviceSize)extent.width * (VkDeviceSize)extent.height * 4u;
    if (extent.width == 0 || extent.height == 0 || readback_bytes == 0 ||
        readback_bytes > (VkDeviceSize)512 * 1024 * 1024) {
        reportf("FAIL: R14 invalid/oversized readback extent %ux%u.\n", extent.width, extent.height);
        goto r14_cleanup;
    }

    VkImageCreateInfo offscreen_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = selected_format.format,
        .extent = { extent.width, extent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &offscreen_image_info, NULL, &offscreen_image);
    if (vr != VK_SUCCESS || offscreen_image == VK_NULL_HANDLE) {
        reportf("FAIL: R14 offscreen vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkMemoryRequirements offscreen_requirements;
    get_image_memory_requirements(device, offscreen_image, &offscreen_requirements);
    uint32_t offscreen_memory_type = UINT32_MAX;
    VkMemoryPropertyFlags offscreen_memory_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((offscreen_requirements.memoryTypeBits & (1u << i)) &&
            (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            offscreen_memory_type = i;
            offscreen_memory_flags = flags;
            break;
        }
    }
    if (offscreen_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            if (offscreen_requirements.memoryTypeBits & (1u << i)) {
                offscreen_memory_type = i;
                offscreen_memory_flags = memory_properties.memoryTypes[i].propertyFlags;
                break;
            }
        }
    }
    if (offscreen_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R14 no compatible offscreen image memory type (bits=0x%x).\n",
                offscreen_requirements.memoryTypeBits);
        goto r14_cleanup;
    }
    VkMemoryAllocateInfo offscreen_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = offscreen_requirements.size,
        .memoryTypeIndex = offscreen_memory_type
    };
    vr = allocate_memory(device, &offscreen_alloc, NULL, &offscreen_memory);
    if (vr != VK_SUCCESS || offscreen_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R14 offscreen vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = bind_image_memory(device, offscreen_image, offscreen_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 offscreen vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 offscreen RGBA8 image %ux%u allocated/bound (memoryType=%u flags=0x%x).\n",
            extent.width, extent.height, offscreen_memory_type, offscreen_memory_flags);

    VkImageViewCreateInfo offscreen_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = offscreen_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = selected_format.format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    vr = create_image_view(device, &offscreen_view_info, NULL, &offscreen_view);
    if (vr != VK_SUCCESS || offscreen_view == VK_NULL_HANDLE) {
        reportf("FAIL: R14 offscreen vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }

    VkAttachmentDescription offscreen_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    };
    VkAttachmentReference offscreen_color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription offscreen_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &offscreen_color_reference
    };
    VkSubpassDependency offscreen_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = 0
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dependencyFlags = 0
        }
    };
    VkRenderPassCreateInfo offscreen_render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &offscreen_attachment,
        .subpassCount = 1,
        .pSubpasses = &offscreen_subpass,
        .dependencyCount = 2,
        .pDependencies = offscreen_dependencies
    };
    vr = create_render_pass(device, &offscreen_render_pass_info, NULL, &offscreen_render_pass);
    if (vr != VK_SUCCESS || offscreen_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R14 compatible offscreen vkCreateRenderPass: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkFramebufferCreateInfo offscreen_framebuffer_info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = offscreen_render_pass,
        .attachmentCount = 1,
        .pAttachments = &offscreen_view,
        .width = extent.width,
        .height = extent.height,
        .layers = 1
    };
    vr = create_framebuffer(device, &offscreen_framebuffer_info, NULL, &offscreen_framebuffer);
    if (vr != VK_SUCCESS || offscreen_framebuffer == VK_NULL_HANDLE) {
        reportf("FAIL: R14 offscreen vkCreateFramebuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 compatible offscreen render pass/framebuffer created.\n");

    /*
     * R18 constant-color blend coverage. Keep the R14 SRC_ALPHA pipeline intact;
     * these two additional immutable pipelines exercise both constant-factor
     * directions with a non-zero destination clear color.
     */
    VkPipelineColorBlendAttachmentState r18_constant_attachment = blend_attachment;
    r18_constant_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
    r18_constant_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    r18_constant_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
    r18_constant_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    VkPipelineColorBlendStateCreateInfo r18_constant_blend_state = color_blend;
    r18_constant_blend_state.pAttachments = &r18_constant_attachment;
    r18_constant_blend_state.blendConstants[0] = 0.25f;
    r18_constant_blend_state.blendConstants[1] = 0.50f;
    r18_constant_blend_state.blendConstants[2] = 0.75f;
    r18_constant_blend_state.blendConstants[3] = 0.25f;
    VkGraphicsPipelineCreateInfo r18_constant_pipeline_info = pipeline_info;
    r18_constant_pipeline_info.pColorBlendState = &r18_constant_blend_state;
    r18_constant_pipeline_info.renderPass = offscreen_render_pass;
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1,
                                   &r18_constant_pipeline_info, NULL,
                                   &r18_constant_blend_pipeline);
    if (vr != VK_SUCCESS || r18_constant_blend_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R18 CONSTANT_COLOR pipeline creation: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r14_cleanup;
    }

    VkPipelineColorBlendAttachmentState r18_inverse_attachment = blend_attachment;
    r18_inverse_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    r18_inverse_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
    r18_inverse_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    r18_inverse_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
    VkPipelineColorBlendStateCreateInfo r18_inverse_blend_state = color_blend;
    r18_inverse_blend_state.pAttachments = &r18_inverse_attachment;
    r18_inverse_blend_state.blendConstants[0] = 0.25f;
    r18_inverse_blend_state.blendConstants[1] = 0.50f;
    r18_inverse_blend_state.blendConstants[2] = 0.75f;
    r18_inverse_blend_state.blendConstants[3] = 0.25f;
    VkGraphicsPipelineCreateInfo r18_inverse_pipeline_info = pipeline_info;
    r18_inverse_pipeline_info.pColorBlendState = &r18_inverse_blend_state;
    r18_inverse_pipeline_info.renderPass = offscreen_render_pass;
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1,
                                   &r18_inverse_pipeline_info, NULL,
                                   &r18_inverse_constant_blend_pipeline);
    if (vr != VK_SUCCESS || r18_inverse_constant_blend_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R18 ONE_MINUS_CONSTANT_COLOR pipeline creation: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R18 constant-color and inverse-constant blend pipelines created with RGBA blendConstants=(0.25,0.50,0.75,0.25).\n");

    VkBufferCreateInfo readback_buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = readback_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &readback_buffer_info, NULL, &readback_buffer);
    if (vr != VK_SUCCESS || readback_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R14 readback vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkMemoryRequirements readback_requirements;
    get_buffer_memory_requirements(device, readback_buffer, &readback_requirements);
    uint32_t readback_memory_type = UINT32_MAX;
    VkMemoryPropertyFlags readback_memory_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((readback_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            readback_memory_type = i;
            readback_memory_flags = flags;
            readback_coherent = 1;
            break;
        }
    }
    if (readback_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((readback_requirements.memoryTypeBits & (1u << i)) &&
                (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                readback_memory_type = i;
                readback_memory_flags = flags;
                break;
            }
        }
    }
    if (readback_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R14 no HOST_VISIBLE readback memory type (bits=0x%x).\n",
                readback_requirements.memoryTypeBits);
        goto r14_cleanup;
    }
    VkMemoryAllocateInfo readback_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = readback_requirements.size,
        .memoryTypeIndex = readback_memory_type
    };
    vr = allocate_memory(device, &readback_alloc, NULL, &readback_memory);
    if (vr != VK_SUCCESS || readback_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R14 readback vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = bind_buffer_memory(device, readback_buffer, readback_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 readback vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 host-visible readback buffer bound (memoryType=%u flags=0x%x coherent=%d bytes=%llu).\n",
            readback_memory_type, readback_memory_flags, readback_coherent,
            (unsigned long long)readback_bytes);

    vr = reset_command_buffer(command_buffer, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 reset command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkCommandBufferBeginInfo readback_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &readback_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 begin offscreen command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkClearValue offscreen_clear = { .color = { .float32 = {0.0f, 0.0f, 0.0f, 1.0f} } };
    VkRenderPassBeginInfo offscreen_render_begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = offscreen_render_pass,
        .framebuffer = offscreen_framebuffer,
        .renderArea = { .offset = {0, 0}, .extent = extent },
        .clearValueCount = 1,
        .pClearValues = &offscreen_clear
    };
    cmd_begin_render_pass(command_buffer, &offscreen_render_begin, VK_SUBPASS_CONTENTS_INLINE);
    cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
    cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             graphics_pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
    cmd_draw(command_buffer, 6, 1, 0, 0);
    cmd_end_render_pass(command_buffer);

    VkBufferImageCopy readback_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { extent.width, extent.height, 1 }
    };
    cmd_copy_image_to_buffer(command_buffer, offscreen_image,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             readback_buffer, 1, &readback_copy);
    VkBufferMemoryBarrier readback_host_barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = readback_buffer,
        .offset = 0,
        .size = readback_bytes
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, NULL, 1, &readback_host_barrier, 0, NULL);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 end offscreen command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    VkSubmitInfo readback_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &readback_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 offscreen vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 offscreen fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 queue idle after readback: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    reportf("PASS: R14 GPU rendered sampled texture offscreen and copied RGBA8 image to host buffer.\n");

    vr = map_memory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &readback_mapped);
    if (vr != VK_SUCCESS || readback_mapped == NULL) {
        reportf("FAIL: R14 vkMapMemory readback: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    if (!readback_coherent) {
        VkMappedMemoryRange invalidate_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = readback_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_mapped_memory_ranges(device, 1, &invalidate_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: R14 vkInvalidateMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r14_cleanup;
        }
        reportf("PASS: R14 non-coherent readback memory invalidated before CPU access.\n");
    } else {
        reportf("PASS: R14 coherent readback memory; invalidate not required.\n");
    }

    struct R14PixelCheck {
        const char *name;
        uint32_t texel_x;
        uint32_t texel_y;
        uint8_t expected[4];
    } pixel_checks[] = {
        {"quadrant-red", 2, 2, {128, 0, 0, 128}},
        {"quadrant-green", 13, 2, {0, 128, 0, 128}},
        {"quadrant-blue", 2, 13, {0, 0, 128, 128}},
        {"quadrant-yellow", 13, 13, {128, 128, 0, 128}},
        {"marker-black-a", 6, 6, {0, 0, 0, 128}},
        {"marker-white-a", 7, 6, {128, 128, 128, 128}},
        {"marker-white-b", 6, 7, {128, 128, 128, 128}},
        {"marker-black-b", 7, 7, {0, 0, 0, 128}}
    };
    uint32_t pixel_pass = 0, pixel_fail = 0;
    const uint8_t *readback_ptr = (const uint8_t *)readback_mapped;
    for (uint32_t i = 0; i < sizeof(pixel_checks) / sizeof(pixel_checks[0]); i++) {
        uint32_t px = (uint32_t)(((uint64_t)(2u * pixel_checks[i].texel_x + 1u) * extent.width) /
                                 (2u * texture_width));
        uint32_t py = (uint32_t)(((uint64_t)(2u * pixel_checks[i].texel_y + 1u) * extent.height) /
                                 (2u * texture_height));
        if (px >= extent.width) px = extent.width - 1;
        if (py >= extent.height) py = extent.height - 1;
        VkDeviceSize offset = ((VkDeviceSize)py * extent.width + px) * 4u;
        const uint8_t *actual = readback_ptr + offset;
        int sample_ok = 1;
        for (uint32_t c = 0; c < 4; c++) {
            int delta = (int)actual[c] - (int)pixel_checks[i].expected[c];
            if (delta < 0) delta = -delta;
            if (delta > 2) sample_ok = 0;
        }
        reportf("%s: R14 pixel %s at (%u,%u), sourceTexel=(%u,%u), expected=(%u,%u,%u,%u), actual=(%u,%u,%u,%u), tolerance=2.\n",
                sample_ok ? "PASS" : "FAIL", pixel_checks[i].name, px, py,
                pixel_checks[i].texel_x, pixel_checks[i].texel_y,
                pixel_checks[i].expected[0], pixel_checks[i].expected[1],
                pixel_checks[i].expected[2], pixel_checks[i].expected[3],
                actual[0], actual[1], actual[2], actual[3]);
        if (sample_ok) pixel_pass++; else pixel_fail++;
    }
    unmap_memory(device, readback_memory);
    readback_mapped = NULL;
    reportf("R14 PIXEL VALIDATION: pass=%u fail=%u total=%u tolerance=2/255.\n",
            pixel_pass, pixel_fail, pixel_pass + pixel_fail);
    if (pixel_fail != 0 || pixel_pass != 8) {
        reportf("FAIL: R14 GPU readback did not match all expected texture pixels.\n");
        goto r14_cleanup;
    }
    readback_ok = 1;
    reportf("PASS: R14 numerical GPU readback confirms four quadrants and four checker-marker samples.\n");

    /*
     * R18: render twice into the same offscreen attachment. The non-zero clear
     * makes both source and destination blend factors observable. Every sampled
     * pixel is compared against a CPU reference calculation using the Vulkan
     * blend equation, source texel values and configured blendConstants.
     */
    {
        const uint8_t r18_source_rgb[8][3] = {
            {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0},
            {0, 0, 0}, {255, 255, 255}, {255, 255, 255}, {0, 0, 0}
        };
        const uint8_t r18_destination_rgba[4] = {64, 96, 128, 192};
        const float r18_constants[4] = {0.25f, 0.50f, 0.75f, 0.25f};
        const VkPipeline r18_pipelines[2] = {
            r18_constant_blend_pipeline, r18_inverse_constant_blend_pipeline
        };
        const char *r18_case_names[2] = {
            "CONSTANT_COLOR / ONE_MINUS_CONSTANT_COLOR",
            "ONE_MINUS_CONSTANT_COLOR / CONSTANT_COLOR"
        };
        uint32_t r18_case_pass[2] = {0, 0};
        uint32_t r18_case_fail[2] = {0, 0};

        for (uint32_t case_index = 0; case_index < 2; case_index++) {
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u reset command buffer: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }
            vr = begin_command_buffer(command_buffer, &readback_begin);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u begin command buffer: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }

            VkClearValue r18_clear = {
                .color = { .float32 = {
                    64.0f / 255.0f, 96.0f / 255.0f,
                    128.0f / 255.0f, 192.0f / 255.0f
                } }
            };
            VkRenderPassBeginInfo r18_render_begin = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = offscreen_render_pass,
                .framebuffer = offscreen_framebuffer,
                .renderArea = { .offset = {0, 0}, .extent = extent },
                .clearValueCount = 1,
                .pClearValues = &r18_clear
            };
            cmd_begin_render_pass(command_buffer, &r18_render_begin,
                                  VK_SUBPASS_CONTENTS_INLINE);
            cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              r18_pipelines[case_index]);
            cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     graphics_pipeline_layout, 0, 1,
                                     &descriptor_set, 0, NULL);
            cmd_draw(command_buffer, 6, 1, 0, 0);
            cmd_end_render_pass(command_buffer);
            cmd_copy_image_to_buffer(command_buffer, offscreen_image,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     readback_buffer, 1, &readback_copy);
            cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_HOST_BIT, 0,
                                 0, NULL, 1, &readback_host_barrier, 0, NULL);
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u end command buffer: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }

            vr = reset_fences(device, 1, &submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u reset fence: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }
            VkSubmitInfo r18_submit = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer
            };
            vr = queue_submit(queue, 1, &r18_submit, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u vkQueueSubmit: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u fence wait: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: R18 blend case %u queue idle: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }
            vr = map_memory(device, readback_memory, 0, VK_WHOLE_SIZE, 0,
                            &readback_mapped);
            if (vr != VK_SUCCESS || readback_mapped == NULL) {
                reportf("FAIL: R18 blend case %u readback map: %s (%d).\n",
                        case_index + 1, vk_result_name(vr), vr);
                goto r14_cleanup;
            }
            if (!readback_coherent) {
                VkMappedMemoryRange r18_invalidate = {
                    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                    .memory = readback_memory,
                    .offset = 0,
                    .size = VK_WHOLE_SIZE
                };
                vr = invalidate_mapped_memory_ranges(device, 1, &r18_invalidate);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: R18 blend case %u invalidate readback: %s (%d).\n",
                            case_index + 1, vk_result_name(vr), vr);
                    goto r14_cleanup;
                }
            }

            const uint8_t *r18_pixels = (const uint8_t *)readback_mapped;
            for (uint32_t sample = 0; sample < 8; sample++) {
                uint32_t px = (uint32_t)(((uint64_t)(2u * pixel_checks[sample].texel_x + 1u) *
                                          extent.width) / (2u * texture_width));
                uint32_t py = (uint32_t)(((uint64_t)(2u * pixel_checks[sample].texel_y + 1u) *
                                          extent.height) / (2u * texture_height));
                if (px >= extent.width) px = extent.width - 1;
                if (py >= extent.height) py = extent.height - 1;
                const uint8_t *actual = r18_pixels +
                    (((VkDeviceSize)py * extent.width + px) * 4u);
                uint8_t expected[4];
                for (uint32_t channel = 0; channel < 3; channel++) {
                    float src = (float)r18_source_rgb[sample][channel] / 255.0f;
                    float dst = (float)r18_destination_rgba[channel] / 255.0f;
                    float src_factor = case_index == 0
                        ? r18_constants[channel] : 1.0f - r18_constants[channel];
                    float dst_factor = case_index == 0
                        ? 1.0f - r18_constants[channel] : r18_constants[channel];
                    float value = src * src_factor + dst * dst_factor;
                    expected[channel] = (uint8_t)(value * 255.0f + 0.5f);
                }
                {
                    float src_alpha = 0.5f;
                    float dst_alpha = (float)r18_destination_rgba[3] / 255.0f;
                    float src_alpha_factor = case_index == 0
                        ? r18_constants[3] : 1.0f - r18_constants[3];
                    float dst_alpha_factor = case_index == 0
                        ? 1.0f - r18_constants[3] : r18_constants[3];
                    float alpha = src_alpha * src_alpha_factor +
                                  dst_alpha * dst_alpha_factor;
                    expected[3] = (uint8_t)(alpha * 255.0f + 0.5f);
                }

                int sample_ok = 1;
                for (uint32_t channel = 0; channel < 4; channel++) {
                    int delta = (int)actual[channel] - (int)expected[channel];
                    if (delta < 0) delta = -delta;
                    if (delta > 2) sample_ok = 0;
                }
                reportf("%s: R18 blend case %u (%s) sample=%s at (%u,%u) "
                        "expected=(%u,%u,%u,%u) actual=(%u,%u,%u,%u) tolerance=2.\n",
                        sample_ok ? "PASS" : "FAIL", case_index + 1,
                        r18_case_names[case_index], pixel_checks[sample].name, px, py,
                        expected[0], expected[1], expected[2], expected[3],
                        actual[0], actual[1], actual[2], actual[3]);
                if (sample_ok) r18_case_pass[case_index]++;
                else r18_case_fail[case_index]++;
            }
            unmap_memory(device, readback_memory);
            readback_mapped = NULL;
            reportf("R18 CONSTANT BLEND CASE %u: pass=%u fail=%u total=%u.\n",
                    case_index + 1, r18_case_pass[case_index],
                    r18_case_fail[case_index],
                    r18_case_pass[case_index] + r18_case_fail[case_index]);
            if (r18_case_pass[case_index] != 8 || r18_case_fail[case_index] != 0) {
                reportf("FAIL: R18 constant blend case %u numerical readback mismatch.\n",
                        case_index + 1);
                goto r14_cleanup;
            }
        }

        reportf("R18 CONSTANT BLEND ACCEPTANCE: PASS (both factor directions, 16/16 numerical pixel checks).\n");
    }

    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R14 reset fence before presentation tiers: %s (%d).\n", vk_result_name(vr), vr);
        goto r14_cleanup;
    }
    const uint32_t stages[] = { 1, 10, 100, 500 };
    uint32_t previous_target = 0;
    double total_start_ms = mate9_wsi_now_ms();
    int stage_failed = 0;
    for (uint32_t stage_i = 0; stage_i < 4; stage_i++) {
        uint32_t target = stages[stage_i];
        if (target > (uint32_t)requested_frames) break;
        double stage_start_ms = mate9_wsi_now_ms();
        while (completed_frames < target) {
            uint32_t image_index = UINT32_MAX;
            vr = acquire_next_image(device, swapchain, 2000000000ULL,
                                    VK_NULL_HANDLE, VK_NULL_HANDLE, &image_index);
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                reportf("FAIL: vkAcquireNextImageKHR frame=%u returned %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (image_index >= image_count) {
                reportf("FAIL: acquire returned out-of-range image index %u (imageCount=%u).\n",
                        image_index, image_count);
                stage_failed = 1;
                break;
            }
            acquired_count++;
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkResetCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkCommandBufferBeginInfo begin_info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            };
            vr = begin_command_buffer(command_buffer, &begin_info);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkBeginCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkClearValue clear_value;
            memset(&clear_value, 0, sizeof(clear_value));
            clear_value.color.float32[0] = 0.015f;
            clear_value.color.float32[1] = 0.025f;
            clear_value.color.float32[2] = 0.075f;
            clear_value.color.float32[3] = 1.0f;
            VkRenderPassBeginInfo render_begin = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = graphics_render_pass,
                .framebuffer = framebuffers[image_index],
                .renderArea = { .offset = { 0, 0 }, .extent = extent },
                .clearValueCount = 1,
                .pClearValues = &clear_value
            };
            cmd_begin_render_pass(command_buffer, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
            cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
            cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     graphics_pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
            cmd_draw(command_buffer, 6, 1, 0, 0);
            cmd_end_render_pass(command_buffer);
            draw_calls++;
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkEndCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (submitted_count > 0) {
                vr = reset_fences(device, 1, &submit_fence);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: vkResetFences frame=%u: %s (%d).\n",
                            completed_frames + 1, vk_result_name(vr), vr);
                    stage_failed = 1;
                    break;
                }
            }
            VkSubmitInfo submit_info = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .pWaitDstStageMask = NULL,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = NULL
            };
            vr = queue_submit(queue, 1, &submit_info, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueSubmit frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            submitted_count++;
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkWaitForFences frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }

            VkPresentInfoKHR present_info = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &image_index
            };
            present_calls++;
            vr = queue_present(queue, &present_info);
            if (vr == VK_SUCCESS) {
                present_success++;
            } else if (vr == VK_SUBOPTIMAL_KHR) {
                present_suboptimal++;
            } else {
                present_failures++;
                reportf("FAIL: vkQueuePresentKHR frame=%u image=%u returned %s (%d).\n",
                        completed_frames + 1, image_index, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueWaitIdle after present frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            completed_frames++;
        }
        double stage_elapsed = mate9_wsi_now_ms() - stage_start_ms;
        reportf("%s: R14 graphics frame tier %u/%u completed in %.2f ms (acquired=%u submitted=%u presentCalls=%u success=%u suboptimal=%u failures=%u).\n",
                !stage_failed && completed_frames >= target ? "PASS" : "FAIL",
                target, (uint32_t)requested_frames, stage_elapsed,
                acquired_count, submitted_count, present_calls,
                present_success, present_suboptimal, present_failures);
        if (stage_failed) break;
        previous_target = target;
    }

    reportf("\nR14 GRAPHICS COUNTERS: swapchainImages=%u imageViews=%u framebuffers=%u acquired=%u drawCalls=%u submitted=%u presentCalls=%u presentSuccess=%u presentSuboptimal=%u presentFailures=%u completedFrames=%u.\n",
            image_count, image_count, image_count, acquired_count, draw_calls,
            submitted_count, present_calls, present_success, present_suboptimal,
            present_failures, completed_frames);
    reportf("R14 TOTAL FRAME TIME: %.2f ms; completed=%u requested=%u.\n",
            mate9_wsi_now_ms() - total_start_ms, completed_frames, (uint32_t)requested_frames);
    if (readback_ok && !stage_failed && completed_frames == (uint32_t)requested_frames &&
        acquired_count == draw_calls && draw_calls == submitted_count &&
        submitted_count == present_calls && present_failures == 0 &&
        present_success + present_suboptimal == present_calls) {
        reportf("PASS: R14 numerical readback + swapchain acquire/draw/submit/present completed %u/%u frames.\n",
                completed_frames, (uint32_t)requested_frames);
        reportf("VISUAL CONFIRMATION: inspect the SurfaceView for red/green/blue/yellow quadrants and a central black/white checker marker; these pixels must come from texture() sampling in the R14 fragment shader.\n");
        result_ok = 1;
    } else {
        reportf("FAIL: R14 Vulkan presentation sequence incomplete; see per-frame VkResult and counters above.\n");
    }
    (void)previous_target;

r14_cleanup:
    if (device != VK_NULL_HANDLE && device_wait_idle != NULL) {
        VkResult idle_result = device_wait_idle(device);
        if (idle_result != VK_SUCCESS)
            reportf("WARN: vkDeviceWaitIdle during cleanup returned %s (%d).\n",
                    vk_result_name(idle_result), idle_result);
    }
    if (readback_mapped != NULL && readback_memory != VK_NULL_HANDLE && unmap_memory)
        unmap_memory(device, readback_memory);
    if (offscreen_framebuffer != VK_NULL_HANDLE && destroy_framebuffer)
        destroy_framebuffer(device, offscreen_framebuffer, NULL);
    if (offscreen_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, offscreen_render_pass, NULL);
    if (offscreen_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, offscreen_view, NULL);
    if (offscreen_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, offscreen_image, NULL);
    if (offscreen_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, offscreen_memory, NULL);
    if (readback_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, readback_buffer, NULL);
    if (readback_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, readback_memory, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (framebuffers[i] != VK_NULL_HANDLE && destroy_framebuffer)
            destroy_framebuffer(device, framebuffers[i], NULL);
    }
    if (descriptor_pool != VK_NULL_HANDLE && destroy_descriptor_pool)
        destroy_descriptor_pool(device, descriptor_pool, NULL);
    if (texture_sampler != VK_NULL_HANDLE && destroy_sampler)
        destroy_sampler(device, texture_sampler, NULL);
    if (texture_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, texture_view, NULL);
    if (texture_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, texture_image, NULL);
    if (texture_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, texture_memory, NULL);
    if (staging_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, staging_buffer, NULL);
    if (staging_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, staging_memory, NULL);
    if (r18_constant_blend_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, r18_constant_blend_pipeline, NULL);
    if (r18_inverse_constant_blend_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, r18_inverse_constant_blend_pipeline, NULL);
    if (graphics_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, graphics_pipeline, NULL);
    if (graphics_pipeline_layout != VK_NULL_HANDLE && destroy_pipeline_layout)
        destroy_pipeline_layout(device, graphics_pipeline_layout, NULL);
    if (descriptor_set_layout != VK_NULL_HANDLE && destroy_descriptor_set_layout)
        destroy_descriptor_set_layout(device, descriptor_set_layout, NULL);
    if (vertex_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, vertex_shader, NULL);
    if (fragment_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, fragment_shader, NULL);
    if (graphics_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, graphics_render_pass, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (image_views[i] != VK_NULL_HANDLE && destroy_image_view)
            destroy_image_view(device, image_views[i], NULL);
    }
    if (submit_fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, submit_fence, NULL);
    if (command_pool != VK_NULL_HANDLE && destroy_command_pool)
        destroy_command_pool(device, command_pool, NULL);
    if (swapchain != VK_NULL_HANDLE && destroy_swapchain)
        destroy_swapchain(device, swapchain, NULL);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    reportf("R14 result classification: %s.\n", result_ok ? "PASS" : "INCOMPLETE");
    return (*env)->NewStringUTF(env, report_buffer);
}


/* R15 is an isolated R15-derived WSI test with independent depth-buffer geometry/readback. */
JNIEXPORT jstring JNICALL
Java_com_ddfilho2_mate9vulkan_MainActivity_nativeRunAndroidWsiDepthReadback(
        JNIEnv *env, jclass clazz, jstring driver_path, jobject java_surface,
        jint requested_frames)
{
    (void)clazz;
    report_length = 0;
    report_buffer[0] = '\0';
    reportf("\n============================================================\n");
    reportf("R15 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
    reportf("============================================================\n");
    reportf("Process UID: %u\n", (unsigned)getuid());
    reportf("Mode: direct PanVK ICD; real VkSurfaceKHR/VkSwapchainKHR; graphics render pass + vkCmdDraw + present.\n");
    reportf("Backend note: swapchain AHardwareBuffer -> CPU copy -> ANativeWindow; GPU rendering is direct into swapchain images.\n");
    reportf("This is a graphics correctness test, not an FPS benchmark.\n");

    if (driver_path == NULL || java_surface == NULL) {
        reportf("BLOCKED: driver path or Android Surface is null.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }
    if (requested_frames < 1 || requested_frames > 500) {
        reportf("FAIL: requested frame count must be between 1 and 500.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    const char *path = (*env)->GetStringUTFChars(env, driver_path, NULL);
    if (path == NULL) {
        reportf("FAIL: could not read PanVK driver path.\n");
        return (*env)->NewStringUTF(env, report_buffer);
    }

    void *library = NULL;
    ANativeWindow *window = NULL;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence submit_fence = VK_NULL_HANDLE;
    VkRenderPass graphics_render_pass = VK_NULL_HANDLE;
    VkPipelineLayout graphics_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkPipeline depth_pipeline = VK_NULL_HANDLE;
    VkPipelineLayout depth_pipeline_layout = VK_NULL_HANDLE;
    VkShaderModule depth_vertex_shader = VK_NULL_HANDLE;
    VkShaderModule depth_fragment_shader = VK_NULL_HANDLE;
    VkImage depth_image = VK_NULL_HANDLE;
    VkDeviceMemory depth_memory = VK_NULL_HANDLE;
    VkImageView depth_view = VK_NULL_HANDLE;
    VkShaderModule vertex_shader = VK_NULL_HANDLE;
    VkShaderModule fragment_shader = VK_NULL_HANDLE;
    VkImage texture_image = VK_NULL_HANDLE;
    VkDeviceMemory texture_memory = VK_NULL_HANDLE;
    VkImageView texture_view = VK_NULL_HANDLE;
    VkSampler texture_sampler = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkImage offscreen_image = VK_NULL_HANDLE;
    VkDeviceMemory offscreen_memory = VK_NULL_HANDLE;
    VkImageView offscreen_view = VK_NULL_HANDLE;
    VkRenderPass offscreen_render_pass = VK_NULL_HANDLE;
    VkFramebuffer offscreen_framebuffer = VK_NULL_HANDLE;
    VkBuffer readback_buffer = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    void *readback_mapped = NULL;
    VkDeviceSize readback_bytes = 0;
    int readback_coherent = 0;
    int readback_ok = 0;
    VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroySurfaceKHR destroy_surface = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;
    PFN_vkDestroySwapchainKHR destroy_swapchain = NULL;
    PFN_vkDestroyCommandPool destroy_command_pool = NULL;
    PFN_vkDestroyFence destroy_fence = NULL;
    PFN_vkDestroyRenderPass destroy_render_pass = NULL;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = NULL;
    PFN_vkDestroyPipeline destroy_pipeline = NULL;
    PFN_vkDestroyPipelineLayout destroy_depth_pipeline_layout = NULL;
    PFN_vkDestroyShaderModule destroy_shader_module = NULL;
    PFN_vkDestroyImageView destroy_image_view = NULL;
    PFN_vkDestroyImage destroy_image = NULL;
    PFN_vkDestroyBuffer destroy_buffer = NULL;
    PFN_vkFreeMemory free_memory = NULL;
    PFN_vkDestroySampler destroy_sampler = NULL;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout = NULL;
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool = NULL;
    PFN_vkDestroyFramebuffer destroy_framebuffer = NULL;
    PFN_vkDeviceWaitIdle device_wait_idle = NULL;
    VkPhysicalDeviceMemoryProperties memory_properties;
    memset(&memory_properties, 0, sizeof(memory_properties));
    VkImage images[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkImageView image_views[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkFramebuffer framebuffers[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t image_count = 0;
    uint32_t acquired_count = 0;
    uint32_t submitted_count = 0;
    uint32_t present_calls = 0;
    uint32_t present_success = 0;
    uint32_t present_suboptimal = 0;
    uint32_t present_failures = 0;
    uint32_t completed_frames = 0;
    uint32_t draw_calls = 0;
    int result_ok = 0;

    reportf("Driver path: %s\n", path);
    window = ANativeWindow_fromSurface(env, java_surface);
    if (window == NULL) {
        reportf("FAIL: ANativeWindow_fromSurface returned NULL.\n");
        goto r15_cleanup;
    }
    reportf("PASS: Android native window acquired: %dx%d format=%d.\n",
            ANativeWindow_getWidth(window), ANativeWindow_getHeight(window),
            ANativeWindow_getFormat(window));

    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        const char *error = dlerror();
        reportf("FAIL: PanVK dlopen: %s\n", error ? error : "unknown error");
        goto r15_cleanup;
    }
    reportf("PASS: imported PanVK ICD loaded.\n");

    PFN_vkIcdGetInstanceProcAddr icd_gipa =
        (PFN_vkIcdGetInstanceProcAddr)load_symbol(library, "vk_icdGetInstanceProcAddr");
    if (icd_gipa == NULL) {
        reportf("FAIL: vk_icdGetInstanceProcAddr missing.\n");
        goto r15_cleanup;
    }

    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)
        icd_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)icd_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (enumerate_instance_extensions == NULL || create_instance == NULL) {
        reportf("FAIL: instance extension enumeration/create entrypoint missing.\n");
        goto r15_cleanup;
    }

    uint32_t instance_ext_count = 0;
    VkResult vr = enumerate_instance_extensions(NULL, &instance_ext_count, NULL);
    if (vr != VK_SUCCESS || instance_ext_count > 256) {
        reportf("FAIL: instance extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, instance_ext_count);
        goto r15_cleanup;
    }
    VkExtensionProperties *instance_exts = (VkExtensionProperties *)
        calloc(instance_ext_count ? instance_ext_count : 1, sizeof(VkExtensionProperties));
    if (instance_exts == NULL) {
        reportf("FAIL: instance extension allocation failed.\n");
        goto r15_cleanup;
    }
    vr = enumerate_instance_extensions(NULL, &instance_ext_count, instance_exts);
    int has_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    int has_android_surface = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(instance_exts, instance_ext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    free(instance_exts);
    if (vr != VK_SUCCESS || !has_surface || !has_android_surface) {
        reportf("BLOCKED: required instance extensions unavailable (surface=%d android_surface=%d, %s).\n",
                has_surface, has_android_surface, vk_result_name(vr));
        goto r15_cleanup;
    }

    const char *instance_ext_names[] = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Mate9 Vulkan Engine R15",
        .applicationVersion = 10,
        .pEngineName = "Mate9 Vulkan Engine",
        .engineVersion = 10,
        .apiVersion = VK_API_VERSION_1_0
    };
    VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = instance_ext_names
    };
    vr = create_instance(&instance_info, NULL, &instance);
    if (vr != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateInstance: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: VkInstance created with Android WSI extensions.\n");

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)icd_gipa;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices =
        (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice create_device =
        (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkCreateAndroidSurfaceKHR create_android_surface =
        (PFN_vkCreateAndroidSurfaceKHR)gipa(instance, "vkCreateAndroidSurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    destroy_surface = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");

    if (!enumerate_physical_devices || !get_queue_families || !enumerate_device_extensions ||
        !create_device || !create_android_surface || !get_surface_support ||
        !get_surface_capabilities || !get_surface_formats || !get_present_modes ||
        !destroy_instance || !destroy_surface) {
        reportf("FAIL: one or more required instance-level WSI entrypoints are missing.\n");
        goto r15_cleanup;
    }

    vr = create_android_surface(instance,
        &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = window
        }, NULL, &surface);
    if (vr != VK_SUCCESS || surface == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateAndroidSurfaceKHR: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: VkSurfaceKHR created for R15.\n");

    uint32_t physical_count = 0;
    vr = enumerate_physical_devices(instance, &physical_count, NULL);
    if (vr != VK_SUCCESS || physical_count == 0 || physical_count > 16) {
        reportf("FAIL: physical-device count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, physical_count);
        goto r15_cleanup;
    }
    VkPhysicalDevice physical_devices[16];
    vr = enumerate_physical_devices(instance, &physical_count, physical_devices);
    if (vr != VK_SUCCESS || physical_count == 0) {
        reportf("FAIL: physical-device enumeration: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkPhysicalDevice physical = physical_devices[0];
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    if (get_memory_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceMemoryProperties entrypoint missing.\n");
        goto r15_cleanup;
    }
    get_memory_properties(physical, &memory_properties);
    reportf("PASS: queried %u Vulkan memory types for texture/staging allocation.\n", memory_properties.memoryTypeCount);

    uint32_t family_count = 0;
    get_queue_families(physical, &family_count, NULL);
    if (family_count == 0 || family_count > 64) {
        reportf("FAIL: queue-family count invalid: %u.\n", family_count);
        goto r15_cleanup;
    }
    VkQueueFamilyProperties families[64];
    memset(families, 0, sizeof(families));
    get_queue_families(physical, &family_count, families);
    uint32_t present_family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; i++) {
        if (families[i].queueCount == 0 ||
            !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supported = VK_FALSE;
        vr = get_surface_support(physical, i, surface, &supported);
        reportf("Queue family %u: flags=0x%x count=%u present=%u (%s).\n",
                i, families[i].queueFlags, families[i].queueCount, supported, vk_result_name(vr));
        if (vr == VK_SUCCESS && supported) {
            present_family = i;
            break;
        }
    }
    if (present_family == UINT32_MAX) {
        reportf("BLOCKED: no graphics queue family supports presentation to this Surface.\n");
        goto r15_cleanup;
    }
    reportf("PASS: graphics/present queue family=%u.\n", present_family);

    uint32_t device_ext_count = 0;
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, NULL);
    if (vr != VK_SUCCESS || device_ext_count > 512) {
        reportf("FAIL: device extension count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, device_ext_count);
        goto r15_cleanup;
    }
    VkExtensionProperties *device_exts = (VkExtensionProperties *)
        calloc(device_ext_count ? device_ext_count : 1, sizeof(VkExtensionProperties));
    if (device_exts == NULL) {
        reportf("FAIL: device extension allocation failed.\n");
        goto r15_cleanup;
    }
    vr = enumerate_device_extensions(physical, NULL, &device_ext_count, device_exts);
    int has_swapchain = vr == VK_SUCCESS &&
        mate9_wsi_has_extension(device_exts, device_ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(device_exts);
    if (vr != VK_SUCCESS || !has_swapchain) {
        reportf("BLOCKED: VK_KHR_swapchain unavailable (%s).\n", vk_result_name(vr));
        goto r15_cleanup;
    }

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    vr = get_surface_capabilities(physical, surface, &caps);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: surface caps minImages=%u maxImages=%u current=%ux%u usage=0x%x transforms=0x%x alpha=0x%x.\n",
            caps.minImageCount, caps.maxImageCount, caps.currentExtent.width,
            caps.currentExtent.height, caps.supportedUsageFlags,
            caps.supportedTransforms, caps.supportedCompositeAlpha);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        reportf("BLOCKED: surface does not support VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT required by R15 graphics rendering.\n");
        goto r15_cleanup;
    }

    uint32_t format_count = 0;
    vr = get_surface_formats(physical, surface, &format_count, NULL);
    if (vr != VK_SUCCESS || format_count == 0 || format_count > 128) {
        reportf("FAIL: surface format count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, format_count);
        goto r15_cleanup;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)
        calloc(format_count, sizeof(VkSurfaceFormatKHR));
    if (formats == NULL) {
        reportf("FAIL: surface format allocation failed.\n");
        goto r15_cleanup;
    }
    vr = get_surface_formats(physical, surface, &format_count, formats);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: surface format query: %s (%d).\n", vk_result_name(vr), vr);
        free(formats);
        goto r15_cleanup;
    }
    VkSurfaceFormatKHR selected_format = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected_format = formats[i];
            break;
        }
        if (selected_format.format == VK_FORMAT_UNDEFINED &&
            formats[i].format == VK_FORMAT_UNDEFINED)
            selected_format = (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, formats[i].colorSpace };
    }
    free(formats);
    if (selected_format.format != VK_FORMAT_R8G8B8A8_UNORM) {
        reportf("BLOCKED: R15 backend requires VK_FORMAT_R8G8B8A8_UNORM, not advertised.\n");
        goto r15_cleanup;
    }

    uint32_t mode_count = 0;
    vr = get_present_modes(physical, surface, &mode_count, NULL);
    if (vr != VK_SUCCESS || mode_count == 0 || mode_count > 128) {
        reportf("FAIL: present-mode count query: %s (%d), count=%u.\n",
                vk_result_name(vr), vr, mode_count);
        goto r15_cleanup;
    }
    VkPresentModeKHR *modes = (VkPresentModeKHR *)calloc(mode_count, sizeof(VkPresentModeKHR));
    if (modes == NULL) {
        reportf("FAIL: present-mode allocation failed.\n");
        goto r15_cleanup;
    }
    vr = get_present_modes(physical, surface, &mode_count, modes);
    int fifo_supported = 0;
    if (vr == VK_SUCCESS) {
        for (uint32_t i = 0; i < mode_count; i++)
            if (modes[i] == VK_PRESENT_MODE_FIFO_KHR) fifo_supported = 1;
    }
    free(modes);
    if (vr != VK_SUCCESS || !fifo_supported) {
        reportf("BLOCKED: FIFO present mode not supported (%s).\n", vk_result_name(vr));
        goto r15_cleanup;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
        uint32_t width = (uint32_t)ANativeWindow_getWidth(window);
        uint32_t height = (uint32_t)ANativeWindow_getHeight(window);
        if (width < caps.minImageExtent.width) width = caps.minImageExtent.width;
        if (height < caps.minImageExtent.height) height = caps.minImageExtent.height;
        if (width > caps.maxImageExtent.width) width = caps.maxImageExtent.width;
        if (height > caps.maxImageExtent.height) height = caps.maxImageExtent.height;
        extent.width = width;
        extent.height = height;
    }
    if (extent.width == 0 || extent.height == 0) {
        reportf("BLOCKED: selected surface extent is zero.\n");
        goto r15_cleanup;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_candidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    int alpha_found = 0;
    for (uint32_t i = 0; i < sizeof(alpha_candidates) / sizeof(alpha_candidates[0]); i++) {
        if (caps.supportedCompositeAlpha & alpha_candidates[i]) {
            composite_alpha = alpha_candidates[i];
            alpha_found = 1;
            break;
        }
    }
    if (!alpha_found) {
        reportf("FAIL: no supported composite alpha mode.\n");
        goto r15_cleanup;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (!(caps.supportedTransforms & transform)) {
        reportf("FAIL: current surface transform is not in supportedTransforms.\n");
        goto r15_cleanup;
    }

    uint32_t requested_image_count = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && requested_image_count > caps.maxImageCount)
        requested_image_count = caps.maxImageCount;
    if (requested_image_count < caps.minImageCount || requested_image_count > 4) {
        reportf("BLOCKED: supported swapchain image count is outside backend range (min=%u max=%u).\n",
                caps.minImageCount, caps.maxImageCount);
        goto r15_cleanup;
    }
    reportf("Selected swapchain: format=%d colorSpace=%d extent=%ux%u images=%u usage=COLOR_ATTACHMENT mode=FIFO transform=0x%x alpha=0x%x.\n",
            selected_format.format, selected_format.colorSpace, extent.width, extent.height,
            requested_image_count, transform, composite_alpha);

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = present_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_priority
    };
    const char *device_ext_names[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext_names
    };
    vr = create_device(physical, &device_info, NULL, &device);
    if (vr != VK_SUCCESS || device == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateDevice with VK_KHR_swapchain: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: VkDevice created with VK_KHR_swapchain.\n");

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    if (gdpa == NULL) {
        reportf("FAIL: vkGetDeviceProcAddr missing.\n");
        goto r15_cleanup;
    }
    destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_device_queue = (PFN_vkGetDeviceQueue)gdpa(device, "vkGetDeviceQueue");
    PFN_vkCreateSwapchainKHR create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(device, "vkCreateSwapchainKHR");
    destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(device, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)gdpa(device, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquire_next_image = (PFN_vkAcquireNextImageKHR)gdpa(device, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queue_present = (PFN_vkQueuePresentKHR)gdpa(device, "vkQueuePresentKHR");
    PFN_vkCreateCommandPool create_command_pool = (PFN_vkCreateCommandPool)gdpa(device, "vkCreateCommandPool");
    destroy_command_pool = (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocate_command_buffers = (PFN_vkAllocateCommandBuffers)gdpa(device, "vkAllocateCommandBuffers");
    PFN_vkResetCommandBuffer reset_command_buffer = (PFN_vkResetCommandBuffer)gdpa(device, "vkResetCommandBuffer");
    PFN_vkBeginCommandBuffer begin_command_buffer = (PFN_vkBeginCommandBuffer)gdpa(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_command_buffer = (PFN_vkEndCommandBuffer)gdpa(device, "vkEndCommandBuffer");
    PFN_vkCreateImageView create_image_view = (PFN_vkCreateImageView)gdpa(device, "vkCreateImageView");
    PFN_vkCreateImage create_image = (PFN_vkCreateImage)gdpa(device, "vkCreateImage");
    destroy_image = (PFN_vkDestroyImage)gdpa(device, "vkDestroyImage");
    PFN_vkGetImageMemoryRequirements get_image_memory_requirements = (PFN_vkGetImageMemoryRequirements)gdpa(device, "vkGetImageMemoryRequirements");
    PFN_vkAllocateMemory allocate_memory = (PFN_vkAllocateMemory)gdpa(device, "vkAllocateMemory");
    free_memory = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
    PFN_vkBindImageMemory bind_image_memory = (PFN_vkBindImageMemory)gdpa(device, "vkBindImageMemory");
    PFN_vkCreateBuffer create_buffer = (PFN_vkCreateBuffer)gdpa(device, "vkCreateBuffer");
    destroy_buffer = (PFN_vkDestroyBuffer)gdpa(device, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = (PFN_vkGetBufferMemoryRequirements)gdpa(device, "vkGetBufferMemoryRequirements");
    PFN_vkBindBufferMemory bind_buffer_memory = (PFN_vkBindBufferMemory)gdpa(device, "vkBindBufferMemory");
    PFN_vkMapMemory map_memory = (PFN_vkMapMemory)gdpa(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap_memory = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
    PFN_vkFlushMappedMemoryRanges flush_mapped_memory_ranges = (PFN_vkFlushMappedMemoryRanges)gdpa(device, "vkFlushMappedMemoryRanges");
    PFN_vkCreateSampler create_sampler = (PFN_vkCreateSampler)gdpa(device, "vkCreateSampler");
    destroy_sampler = (PFN_vkDestroySampler)gdpa(device, "vkDestroySampler");
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout = (PFN_vkCreateDescriptorSetLayout)gdpa(device, "vkCreateDescriptorSetLayout");
    destroy_descriptor_set_layout = (PFN_vkDestroyDescriptorSetLayout)gdpa(device, "vkDestroyDescriptorSetLayout");
    PFN_vkCreateDescriptorPool create_descriptor_pool = (PFN_vkCreateDescriptorPool)gdpa(device, "vkCreateDescriptorPool");
    destroy_descriptor_pool = (PFN_vkDestroyDescriptorPool)gdpa(device, "vkDestroyDescriptorPool");
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets = (PFN_vkAllocateDescriptorSets)gdpa(device, "vkAllocateDescriptorSets");
    PFN_vkUpdateDescriptorSets update_descriptor_sets = (PFN_vkUpdateDescriptorSets)gdpa(device, "vkUpdateDescriptorSets");
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = (PFN_vkCmdPipelineBarrier)gdpa(device, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyBufferToImage cmd_copy_buffer_to_image = (PFN_vkCmdCopyBufferToImage)gdpa(device, "vkCmdCopyBufferToImage");
    PFN_vkCmdCopyImageToBuffer cmd_copy_image_to_buffer = (PFN_vkCmdCopyImageToBuffer)gdpa(device, "vkCmdCopyImageToBuffer");
    PFN_vkInvalidateMappedMemoryRanges invalidate_mapped_memory_ranges =
        (PFN_vkInvalidateMappedMemoryRanges)gdpa(device, "vkInvalidateMappedMemoryRanges");
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets = (PFN_vkCmdBindDescriptorSets)gdpa(device, "vkCmdBindDescriptorSets");
    destroy_image_view = (PFN_vkDestroyImageView)gdpa(device, "vkDestroyImageView");
    PFN_vkCreateRenderPass create_render_pass = (PFN_vkCreateRenderPass)gdpa(device, "vkCreateRenderPass");
    destroy_render_pass = (PFN_vkDestroyRenderPass)gdpa(device, "vkDestroyRenderPass");
    PFN_vkCreateFramebuffer create_framebuffer = (PFN_vkCreateFramebuffer)gdpa(device, "vkCreateFramebuffer");
    destroy_framebuffer = (PFN_vkDestroyFramebuffer)gdpa(device, "vkDestroyFramebuffer");
    PFN_vkCreateShaderModule create_shader_module = (PFN_vkCreateShaderModule)gdpa(device, "vkCreateShaderModule");
    destroy_shader_module = (PFN_vkDestroyShaderModule)gdpa(device, "vkDestroyShaderModule");
    PFN_vkCreatePipelineLayout create_pipeline_layout = (PFN_vkCreatePipelineLayout)gdpa(device, "vkCreatePipelineLayout");
    destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = (PFN_vkCreateGraphicsPipelines)gdpa(device, "vkCreateGraphicsPipelines");
    destroy_pipeline = (PFN_vkDestroyPipeline)gdpa(device, "vkDestroyPipeline");
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = (PFN_vkCmdBeginRenderPass)gdpa(device, "vkCmdBeginRenderPass");
    PFN_vkCmdEndRenderPass cmd_end_render_pass = (PFN_vkCmdEndRenderPass)gdpa(device, "vkCmdEndRenderPass");
    PFN_vkCmdBindPipeline cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gdpa(device, "vkCmdBindPipeline");
    PFN_vkCmdDraw cmd_draw = (PFN_vkCmdDraw)gdpa(device, "vkCmdDraw");
    PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
    PFN_vkWaitForFences wait_for_fences = (PFN_vkWaitForFences)gdpa(device, "vkWaitForFences");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    PFN_vkQueueWaitIdle queue_wait_idle = (PFN_vkQueueWaitIdle)gdpa(device, "vkQueueWaitIdle");
    device_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(device, "vkDeviceWaitIdle");
    PFN_vkCreateFence create_fence = (PFN_vkCreateFence)gdpa(device, "vkCreateFence");
    destroy_fence = (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence");

    destroy_depth_pipeline_layout = (PFN_vkDestroyPipelineLayout)gdpa(device, "vkDestroyPipelineLayout");
    if (!destroy_device || !get_device_queue || !create_swapchain || !destroy_swapchain ||
        !get_swapchain_images || !acquire_next_image || !queue_present ||
        !create_command_pool || !destroy_command_pool || !allocate_command_buffers ||
        !reset_command_buffer || !begin_command_buffer || !end_command_buffer ||
        !create_image_view || !destroy_image_view || !create_image || !destroy_image ||
        !get_image_memory_requirements || !allocate_memory || !free_memory || !bind_image_memory ||
        !create_buffer || !destroy_buffer || !get_buffer_memory_requirements || !bind_buffer_memory ||
        !map_memory || !unmap_memory || !flush_mapped_memory_ranges ||
        !cmd_copy_image_to_buffer || !invalidate_mapped_memory_ranges ||
        !create_sampler || !destroy_sampler || !create_descriptor_set_layout ||
        !destroy_descriptor_set_layout || !create_descriptor_pool || !destroy_descriptor_pool ||
        !allocate_descriptor_sets || !update_descriptor_sets || !cmd_pipeline_barrier ||
        !cmd_copy_buffer_to_image || !cmd_bind_descriptor_sets ||
        !create_render_pass || !destroy_render_pass ||
        !create_framebuffer || !destroy_framebuffer || !create_shader_module || !destroy_shader_module ||
        !create_pipeline_layout || !destroy_pipeline_layout || !create_graphics_pipelines ||
        !destroy_pipeline || !cmd_begin_render_pass || !cmd_end_render_pass ||
        !cmd_bind_pipeline || !cmd_draw || !queue_submit ||
        !wait_for_fences || !reset_fences || !queue_wait_idle || !device_wait_idle ||
        !create_fence || !destroy_fence || !destroy_depth_pipeline_layout) {
        reportf("FAIL: one or more required R15 graphics entrypoints are missing.\n");
        goto r15_cleanup;
    }
    get_device_queue(device, present_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        reportf("FAIL: vkGetDeviceQueue returned a null queue.\n");
        goto r15_cleanup;
    }

    VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = selected_format.format,
        .imageColorSpace = selected_format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE
    };
    vr = create_swapchain(device, &swapchain_info, NULL, &swapchain);
    reportf("%s: vkCreateSwapchainKHR returned %s (%d).\n",
            vr == VK_SUCCESS && swapchain != VK_NULL_HANDLE ? "PASS" : "FAIL",
            vk_result_name(vr), vr);
    if (vr != VK_SUCCESS || swapchain == VK_NULL_HANDLE)
        goto r15_cleanup;

    /*
     * R18 validates replacement/retirement ordering with oldSwapchain on the
     * same live Surface and current extent. Real Surface resize/pause/resume
     * recreation remains a separate lifecycle test.
     */
    uint32_t r18_swapchain_recreate_passes = 0;
    for (uint32_t recreate_index = 0; recreate_index < 2; recreate_index++) {
        VkSwapchainKHR replacement_swapchain = VK_NULL_HANDLE;
        VkSwapchainCreateInfoKHR replacement_info = swapchain_info;
        replacement_info.oldSwapchain = swapchain;
        vr = create_swapchain(device, &replacement_info, NULL, &replacement_swapchain);
        if (vr != VK_SUCCESS || replacement_swapchain == VK_NULL_HANDLE) {
            reportf("FAIL: R18 oldSwapchain replacement %u: %s (%d).\n",
                    recreate_index + 1, vk_result_name(vr), vr);
            if (replacement_swapchain != VK_NULL_HANDLE)
                destroy_swapchain(device, replacement_swapchain, NULL);
            goto r15_cleanup;
        }
        VkSwapchainKHR retired_swapchain = swapchain;
        swapchain = replacement_swapchain;
        destroy_swapchain(device, retired_swapchain, NULL);
        r18_swapchain_recreate_passes++;
        reportf("PASS: R18 oldSwapchain replacement %u/2 created; retired chain destroyed before image acquisition.\n",
                recreate_index + 1);
    }
    reportf("R18 SWAPCHAIN RECREATE: PASS (2 oldSwapchain replacements; Surface and extent unchanged).\n");

    vr = get_swapchain_images(device, swapchain, &image_count, NULL);
    if (vr != VK_SUCCESS || image_count < caps.minImageCount || image_count > 4) {
        reportf("FAIL: swapchain image count query returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r15_cleanup;
    }
    vr = get_swapchain_images(device, swapchain, &image_count, images);
    if (vr != VK_SUCCESS || image_count == 0 || image_count > 4) {
        reportf("FAIL: vkGetSwapchainImagesKHR returned %s (%d), count=%u.\n",
                vk_result_name(vr), vr, image_count);
        goto r15_cleanup;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (images[i] == VK_NULL_HANDLE) {
            reportf("FAIL: swapchain image[%u] is VK_NULL_HANDLE.\n", i);
            goto r15_cleanup;
        }
    }
    reportf("PASS: swapchain created and %u non-null images enumerated.\n", image_count);

    /* Swapchain images are color attachments. Render-pass initialLayout=UNDEFINED
     * deliberately discards the previous frame on reacquisition; finalLayout
     * transitions each image to PRESENT_SRC_KHR before the backend copies it. */
    VkAttachmentDescription color_attachment = {
        .format = selected_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
    };
    VkAttachmentReference color_reference = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription graphics_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_reference
    };
    VkSubpassDependency render_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = 0,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        }
    };
    VkRenderPassCreateInfo render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_attachment,
        .subpassCount = 1,
        .pSubpasses = &graphics_subpass,
        .dependencyCount = 2,
        .pDependencies = render_dependencies
    };
    vr = create_render_pass(device, &render_pass_info, NULL, &graphics_render_pass);
    if (vr != VK_SUCCESS || graphics_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreateRenderPass: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 VkRenderPass created for swapchain format=%d; finalLayout=PRESENT_SRC_KHR.\n",
            selected_format.format);

    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = selected_format.format,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        vr = create_image_view(device, &view_info, NULL, &image_views[i]);
        if (vr != VK_SUCCESS || image_views[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R15 vkCreateImageView[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r15_cleanup;
        }
    }
    reportf("PASS: R15 created %u VkImageView objects for swapchain images.\n", image_count);


    /* R15: deterministic 16x16 RGBA diagnostic texture. */
    const uint32_t texture_width = 16, texture_height = 16;
    const VkDeviceSize texture_bytes = (VkDeviceSize)texture_width * texture_height * 4;
    VkFormatProperties texture_format_properties;
    memset(&texture_format_properties, 0, sizeof(texture_format_properties));
    PFN_vkGetPhysicalDeviceFormatProperties get_format_properties =
        (PFN_vkGetPhysicalDeviceFormatProperties)gipa(instance, "vkGetPhysicalDeviceFormatProperties");
    if (get_format_properties == NULL) {
        reportf("FAIL: vkGetPhysicalDeviceFormatProperties missing for R15 texture.\n");
        goto r15_cleanup;
    }
    get_format_properties(physical, VK_FORMAT_R8G8B8A8_UNORM, &texture_format_properties);
    VkFormatFeatureFlags r14_required_features =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((texture_format_properties.optimalTilingFeatures & r14_required_features) != r14_required_features) {
        reportf("BLOCKED: RGBA8 optimal tiling lacks R15 sampled/color-attachment/transfer support (features=0x%x required=0x%x).\n",
                texture_format_properties.optimalTilingFeatures, r14_required_features);
        goto r15_cleanup;
    }
    reportf("PASS: RGBA8 optimal format supports sampled image, color attachment, transfer source and destination (features=0x%x).\n",
            texture_format_properties.optimalTilingFeatures);
    uint8_t texture_pixels[16 * 16 * 4];
    for (uint32_t y = 0; y < texture_height; y++) {
        for (uint32_t x = 0; x < texture_width; x++) {
            uint8_t *p = &texture_pixels[(y * texture_width + x) * 4];
            if (x < 8 && y < 8) { p[0]=255; p[1]=0; p[2]=0; }
            else if (x >= 8 && y < 8) { p[0]=0; p[1]=255; p[2]=0; }
            else if (x < 8 && y >= 8) { p[0]=0; p[1]=0; p[2]=255; }
            else { p[0]=255; p[1]=255; p[2]=0; }
            p[3]=255;
            if (x >= 6 && x <= 9 && y >= 6 && y <= 9) {
                uint8_t marker = ((x + y) & 1) ? 255 : 0;
                p[0]=marker; p[1]=marker; p[2]=marker;
            }
        }
    }

    VkImageCreateInfo texture_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { texture_width, texture_height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &texture_image_info, NULL, &texture_image);
    if (vr != VK_SUCCESS || texture_image == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkMemoryRequirements texture_requirements;
    get_image_memory_requirements(device, texture_image, &texture_requirements);
    uint32_t texture_memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        if ((texture_requirements.memoryTypeBits & (1u << i)) &&
            (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            texture_memory_type = i; break;
        }
    }
    if (texture_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if (texture_requirements.memoryTypeBits & (1u << i)) { texture_memory_type = i; break; }
    }
    if (texture_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no compatible memory type for R15 optimal texture image (bits=0x%x).\n",
                texture_requirements.memoryTypeBits);
        goto r15_cleanup;
    }
    VkMemoryAllocateInfo texture_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = texture_requirements.size,
        .memoryTypeIndex = texture_memory_type
    };
    vr = allocate_memory(device, &texture_alloc, NULL, &texture_memory);
    if (vr != VK_SUCCESS || texture_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R15 texture vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = bind_image_memory(device, texture_image, texture_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 16x16 RGBA8 optimal sampled image allocated and bound (memoryType=%u).\n",
            texture_memory_type);

    VkBufferCreateInfo staging_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = texture_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &staging_info, NULL, &staging_buffer);
    if (vr != VK_SUCCESS || staging_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R15 staging vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkMemoryRequirements staging_requirements;
    get_buffer_memory_requirements(device, staging_buffer, &staging_requirements);
    uint32_t staging_memory_type = UINT32_MAX;
    int staging_coherent = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((staging_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            staging_memory_type = i; staging_coherent = 1; break;
        }
    }
    if (staging_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if ((staging_requirements.memoryTypeBits & (1u << i)) &&
                (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                staging_memory_type = i; break;
            }
    }
    if (staging_memory_type == UINT32_MAX) {
        reportf("BLOCKED: no HOST_VISIBLE memory type for R15 staging buffer (bits=0x%x).\n",
                staging_requirements.memoryTypeBits);
        goto r15_cleanup;
    }
    VkMemoryAllocateInfo staging_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = staging_requirements.size,
        .memoryTypeIndex = staging_memory_type
    };
    vr = allocate_memory(device, &staging_alloc, NULL, &staging_memory);
    if (vr != VK_SUCCESS || staging_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R15 staging vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = bind_buffer_memory(device, staging_buffer, staging_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    void *staging_map = NULL;
    vr = map_memory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &staging_map);
    if (vr != VK_SUCCESS || staging_map == NULL) {
        reportf("FAIL: R15 vkMapMemory staging: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    memcpy(staging_map, texture_pixels, sizeof(texture_pixels));
    if (!staging_coherent) {
        VkMappedMemoryRange flush_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = staging_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = flush_mapped_memory_ranges(device, 1, &flush_range);
        if (vr != VK_SUCCESS) {
            unmap_memory(device, staging_memory);
            reportf("FAIL: R15 vkFlushMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r15_cleanup;
        }
    }
    unmap_memory(device, staging_memory);
    reportf("PASS: R15 staging buffer filled with four quadrants and central checker marker (coherent=%d).\n",
            staging_coherent);

    VkImageViewCreateInfo texture_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = texture_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0, .levelCount = 1,
            .baseArrayLayer = 0, .layerCount = 1
        }
    };
    vr = create_image_view(device, &texture_view_info, NULL, &texture_view);
    if (vr != VK_SUCCESS || texture_view == VK_NULL_HANDLE) {
        reportf("FAIL: R15 texture vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f, .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE
    };
    vr = create_sampler(device, &sampler_info, NULL, &texture_sampler);
    if (vr != VK_SUCCESS || texture_sampler == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreateSampler: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkDescriptorSetLayoutBinding texture_binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT
    };
    VkDescriptorSetLayoutCreateInfo descriptor_layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &texture_binding
    };
    vr = create_descriptor_set_layout(device, &descriptor_layout_info, NULL, &descriptor_set_layout);
    if (vr != VK_SUCCESS || descriptor_set_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreateDescriptorSetLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkDescriptorPoolSize descriptor_size = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1
    };
    VkDescriptorPoolCreateInfo descriptor_pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &descriptor_size
    };
    vr = create_descriptor_pool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    if (vr != VK_SUCCESS || descriptor_pool == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreateDescriptorPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkDescriptorSetAllocateInfo descriptor_alloc_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = allocate_descriptor_sets(device, &descriptor_alloc_info, &descriptor_set);
    if (vr != VK_SUCCESS || descriptor_set == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkAllocateDescriptorSets: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkDescriptorImageInfo descriptor_image_info = {
        .sampler = texture_sampler,
        .imageView = texture_view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    };
    VkWriteDescriptorSet descriptor_write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = descriptor_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &descriptor_image_info
    };
    update_descriptor_sets(device, 1, &descriptor_write, 0, NULL);
    reportf("PASS: R15 image view, nearest sampler and combined-image-sampler descriptor set created/updated.\n");

    VkShaderModuleCreateInfo vertex_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r12_texture_vert_spv),
        .pCode = mate9_r12_texture_vert_spv
    };
    vr = create_shader_module(device, &vertex_shader_info, NULL, &vertex_shader);
    if (vr != VK_SUCCESS || vertex_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vertex shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkShaderModuleCreateInfo fragment_shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r14_blend_frag_spv),
        .pCode = mate9_r14_blend_frag_spv
    };
    vr = create_shader_module(device, &fragment_shader_info, NULL, &fragment_shader);
    if (vr != VK_SUCCESS || fragment_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R15 fragment shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 vertex and fragment SPIR-V shader modules created.\n");

    VkPipelineShaderStageCreateInfo shader_stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_shader,
            .pName = "main"
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment_shader,
            .pName = "main"
        }
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE
    };
    VkViewport viewport = {
        .x = 0.0f, .y = 0.0f,
        .width = (float)extent.width,
        .height = (float)extent.height,
        .minDepth = 0.0f, .maxDepth = 1.0f
    };
    VkRect2D scissor = {
        .offset = { 0, 0 },
        .extent = extent
    };
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor
    };
    VkPipelineRasterizationStateCreateInfo rasterization = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    VkPipelineColorBlendAttachmentState blend_attachment = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend_attachment
    };
    VkPipelineLayoutCreateInfo pipeline_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_set_layout
    };
    vr = create_pipeline_layout(device, &pipeline_layout_info, NULL, &graphics_pipeline_layout);
    if (vr != VK_SUCCESS || graphics_pipeline_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreatePipelineLayout: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = shader_stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pColorBlendState = &color_blend,
        .layout = graphics_pipeline_layout,
        .renderPass = graphics_render_pass,
        .subpass = 0,
        .basePipelineIndex = -1
    };
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &graphics_pipeline);
    if (vr != VK_SUCCESS || graphics_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R15 vkCreateGraphicsPipelines: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 WSI sampled-texture pipeline created (SRC_ALPHA / ONE_MINUS_SRC_ALPHA; alpha output preserved).\n");

    for (uint32_t i = 0; i < image_count; i++) {
        VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = graphics_render_pass,
            .attachmentCount = 1,
            .pAttachments = &image_views[i],
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        vr = create_framebuffer(device, &framebuffer_info, NULL, &framebuffers[i]);
        if (vr != VK_SUCCESS || framebuffers[i] == VK_NULL_HANDLE) {
            reportf("FAIL: R15 vkCreateFramebuffer[%u]: %s (%d).\n", i, vk_result_name(vr), vr);
            goto r15_cleanup;
        }
    }
    reportf("PASS: R15 created %u VkFramebuffer objects; each targets one swapchain image.\n",
            image_count);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = present_family
    };
    vr = create_command_pool(device, &pool_info, NULL, &command_pool);
    if (vr != VK_SUCCESS || command_pool == VK_NULL_HANDLE) {
        reportf("FAIL: vkCreateCommandPool: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkCommandBufferAllocateInfo command_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    vr = allocate_command_buffers(device, &command_alloc, &command_buffer);
    if (vr != VK_SUCCESS || command_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: vkAllocateCommandBuffers: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = create_fence(device, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    }, NULL, &submit_fence);
    if (vr != VK_SUCCESS || submit_fence == VK_NULL_HANDLE) {
        reportf("FAIL: create submit fence: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: command buffer and fence created; serialized backend uses explicit fence waits without acquire/present semaphores.\n");


    /* One-time staging upload; wait before entering the serialized present loop. */
    VkCommandBufferBeginInfo upload_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &upload_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 begin staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkImageMemoryBarrier to_transfer = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_transfer);
    VkBufferImageCopy texture_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { texture_width, texture_height, 1 }
    };
    cmd_copy_buffer_to_image(command_buffer, staging_buffer, texture_image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &texture_copy);
    VkImageMemoryBarrier to_sample = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture_image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_sample);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 end staging upload command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkSubmitInfo upload_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &upload_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 staging upload vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 staging upload fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 queue idle after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 reset fence after texture upload: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 staging buffer copied into VkImage; layout transitioned UNDEFINED -> TRANSFER_DST -> SHADER_READ_ONLY; upload fence completed.\n");


    /*
     * R15 numerical validation: render the sampled texture into a dedicated
     * offscreen image, then copy it to host-visible memory. Do not depend on
     * TRANSFER_SRC support from Android swapchain images.
     */
    readback_bytes = (VkDeviceSize)extent.width * (VkDeviceSize)extent.height * 4u;
    if (extent.width == 0 || extent.height == 0 || readback_bytes == 0 ||
        readback_bytes > (VkDeviceSize)512 * 1024 * 1024) {
        reportf("FAIL: R15 invalid/oversized readback extent %ux%u.\n", extent.width, extent.height);
        goto r15_cleanup;
    }

    VkImageCreateInfo offscreen_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = selected_format.format,
        .extent = { extent.width, extent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &offscreen_image_info, NULL, &offscreen_image);
    if (vr != VK_SUCCESS || offscreen_image == VK_NULL_HANDLE) {
        reportf("FAIL: R15 offscreen vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkMemoryRequirements offscreen_requirements;
    get_image_memory_requirements(device, offscreen_image, &offscreen_requirements);
    uint32_t offscreen_memory_type = UINT32_MAX;
    VkMemoryPropertyFlags offscreen_memory_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((offscreen_requirements.memoryTypeBits & (1u << i)) &&
            (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            offscreen_memory_type = i;
            offscreen_memory_flags = flags;
            break;
        }
    }
    if (offscreen_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            if (offscreen_requirements.memoryTypeBits & (1u << i)) {
                offscreen_memory_type = i;
                offscreen_memory_flags = memory_properties.memoryTypes[i].propertyFlags;
                break;
            }
        }
    }
    if (offscreen_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R15 no compatible offscreen image memory type (bits=0x%x).\n",
                offscreen_requirements.memoryTypeBits);
        goto r15_cleanup;
    }
    VkMemoryAllocateInfo offscreen_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = offscreen_requirements.size,
        .memoryTypeIndex = offscreen_memory_type
    };
    vr = allocate_memory(device, &offscreen_alloc, NULL, &offscreen_memory);
    if (vr != VK_SUCCESS || offscreen_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R15 offscreen vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = bind_image_memory(device, offscreen_image, offscreen_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 offscreen vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 offscreen RGBA8 image %ux%u allocated/bound (memoryType=%u flags=0x%x).\n",
            extent.width, extent.height, offscreen_memory_type, offscreen_memory_flags);

    VkImageViewCreateInfo offscreen_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = offscreen_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = selected_format.format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    vr = create_image_view(device, &offscreen_view_info, NULL, &offscreen_view);
    if (vr != VK_SUCCESS || offscreen_view == VK_NULL_HANDLE) {
        reportf("FAIL: R15 offscreen vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }

    /* R15 depth attachment: prefer D16_UNORM, validated against optimal-tiling support. */
    VkFormat depth_format = VK_FORMAT_D16_UNORM;
    VkFormatProperties depth_format_properties;
    memset(&depth_format_properties, 0, sizeof(depth_format_properties));
    get_format_properties(physical, depth_format, &depth_format_properties);
    if (!(depth_format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
        get_format_properties(physical, depth_format, &depth_format_properties);
    }
    if (!(depth_format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        depth_format = VK_FORMAT_D32_SFLOAT;
        get_format_properties(physical, depth_format, &depth_format_properties);
    }
    if (!(depth_format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        reportf("BLOCKED: R15 no supported depth attachment format among D16/D24S8/D32F.\n");
        goto r15_cleanup;
    }
    reportf("PASS: R15 depth format=%d supports DEPTH_STENCIL_ATTACHMENT (features=0x%x).\n",
            depth_format, depth_format_properties.optimalTilingFeatures);
    VkImageCreateInfo depth_image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = depth_format,
        .extent = { extent.width, extent.height, 1 },
        .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    vr = create_image(device, &depth_image_info, NULL, &depth_image);
    if (vr != VK_SUCCESS || depth_image == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth vkCreateImage: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkMemoryRequirements depth_requirements;
    get_image_memory_requirements(device, depth_image, &depth_requirements);
    uint32_t depth_memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((depth_requirements.memoryTypeBits & (1u << i)) &&
            (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { depth_memory_type = i; break; }
    }
    if (depth_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
            if (depth_requirements.memoryTypeBits & (1u << i)) { depth_memory_type = i; break; }
    }
    if (depth_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R15 no compatible depth-image memory type (bits=0x%x).\n",
                depth_requirements.memoryTypeBits);
        goto r15_cleanup;
    }
    VkMemoryAllocateInfo depth_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = depth_requirements.size,
        .memoryTypeIndex = depth_memory_type
    };
    vr = allocate_memory(device, &depth_alloc, NULL, &depth_memory);
    if (vr != VK_SUCCESS || depth_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = bind_image_memory(device, depth_image, depth_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 depth vkBindImageMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkImageViewCreateInfo depth_view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = depth_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = depth_format,
        .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 }
    };
    vr = create_image_view(device, &depth_view_info, NULL, &depth_view);
    if (vr != VK_SUCCESS || depth_view == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth vkCreateImageView: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }

    VkAttachmentDescription offscreen_attachments[2] = {
        {
            .format = selected_format.format, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
        },
        {
            .format = depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
        }
    };
    VkAttachmentReference offscreen_color_reference = {
        .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkAttachmentReference offscreen_depth_reference = {
        .attachment = 1, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
    };
    VkSubpassDescription offscreen_subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &offscreen_color_reference,
        .pDepthStencilAttachment = &offscreen_depth_reference
    };
    VkSubpassDependency offscreen_dependencies[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = 0
        },
        {
            .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dependencyFlags = 0
        }
    };
    VkRenderPassCreateInfo offscreen_render_pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 2,
        .pAttachments = offscreen_attachments,
        .subpassCount = 1,
        .pSubpasses = &offscreen_subpass,
        .dependencyCount = 2,
        .pDependencies = offscreen_dependencies
    };
    vr = create_render_pass(device, &offscreen_render_pass_info, NULL, &offscreen_render_pass);
    if (vr != VK_SUCCESS || offscreen_render_pass == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth-compatible offscreen vkCreateRenderPass: %s (%d).\n",
                vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkImageView offscreen_attachments_views[2] = { offscreen_view, depth_view };
    VkFramebufferCreateInfo offscreen_framebuffer_info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = offscreen_render_pass,
        .attachmentCount = 2,
        .pAttachments = offscreen_attachments_views,
        .width = extent.width, .height = extent.height, .layers = 1
    };
    vr = create_framebuffer(device, &offscreen_framebuffer_info, NULL, &offscreen_framebuffer);
    if (vr != VK_SUCCESS || offscreen_framebuffer == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth framebuffer creation: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 offscreen color+depth render pass/framebuffer created; depth image bound and attached.\n");

    VkShaderModuleCreateInfo depth_vertex_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r15_depth_vert_spv),
        .pCode = mate9_r15_depth_vert_spv
    };
    vr = create_shader_module(device, &depth_vertex_info, NULL, &depth_vertex_shader);
    if (vr != VK_SUCCESS || depth_vertex_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth vertex shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkShaderModuleCreateInfo depth_fragment_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mate9_r15_depth_frag_spv),
        .pCode = mate9_r15_depth_frag_spv
    };
    vr = create_shader_module(device, &depth_fragment_info, NULL, &depth_fragment_shader);
    if (vr != VK_SUCCESS || depth_fragment_shader == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth fragment shader module: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkPipelineShaderStageCreateInfo depth_stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = depth_vertex_shader, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = depth_fragment_shader, .pName = "main" }
    };
    VkPipelineLayoutCreateInfo depth_layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
    };
    vr = create_pipeline_layout(device, &depth_layout_info, NULL, &depth_pipeline_layout);
    if (vr != VK_SUCCESS || depth_pipeline_layout == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth pipeline layout: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkPipelineDepthStencilStateCreateInfo depth_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = VK_COMPARE_OP_LESS,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f
    };
    VkPipelineColorBlendAttachmentState depth_blend_attachment = {
        .blendEnable = VK_FALSE,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo depth_color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &depth_blend_attachment
    };
    VkGraphicsPipelineCreateInfo depth_pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = depth_stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &depth_state,
        .pColorBlendState = &depth_color_blend,
        .layout = depth_pipeline_layout,
        .renderPass = offscreen_render_pass,
        .subpass = 0,
        .basePipelineIndex = -1
    };
    vr = create_graphics_pipelines(device, VK_NULL_HANDLE, 1, &depth_pipeline_info, NULL, &depth_pipeline);
    if (vr != VK_SUCCESS || depth_pipeline == VK_NULL_HANDLE) {
        reportf("FAIL: R15 depth-test graphics pipeline creation: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 graphics pipeline created with depthTest=TRUE, depthWrite=TRUE, compare=LESS.\n");

    VkBufferCreateInfo readback_buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = readback_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    vr = create_buffer(device, &readback_buffer_info, NULL, &readback_buffer);
    if (vr != VK_SUCCESS || readback_buffer == VK_NULL_HANDLE) {
        reportf("FAIL: R15 readback vkCreateBuffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkMemoryRequirements readback_requirements;
    get_buffer_memory_requirements(device, readback_buffer, &readback_requirements);
    uint32_t readback_memory_type = UINT32_MAX;
    VkMemoryPropertyFlags readback_memory_flags = 0;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((readback_requirements.memoryTypeBits & (1u << i)) &&
            (flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            readback_memory_type = i;
            readback_memory_flags = flags;
            readback_coherent = 1;
            break;
        }
    }
    if (readback_memory_type == UINT32_MAX) {
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((readback_requirements.memoryTypeBits & (1u << i)) &&
                (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                readback_memory_type = i;
                readback_memory_flags = flags;
                break;
            }
        }
    }
    if (readback_memory_type == UINT32_MAX) {
        reportf("BLOCKED: R15 no HOST_VISIBLE readback memory type (bits=0x%x).\n",
                readback_requirements.memoryTypeBits);
        goto r15_cleanup;
    }
    VkMemoryAllocateInfo readback_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = readback_requirements.size,
        .memoryTypeIndex = readback_memory_type
    };
    vr = allocate_memory(device, &readback_alloc, NULL, &readback_memory);
    if (vr != VK_SUCCESS || readback_memory == VK_NULL_HANDLE) {
        reportf("FAIL: R15 readback vkAllocateMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = bind_buffer_memory(device, readback_buffer, readback_memory, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 readback vkBindBufferMemory: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 host-visible readback buffer bound (memoryType=%u flags=0x%x coherent=%d bytes=%llu).\n",
            readback_memory_type, readback_memory_flags, readback_coherent,
            (unsigned long long)readback_bytes);

    vr = reset_command_buffer(command_buffer, 0);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 reset command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkCommandBufferBeginInfo readback_begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vr = begin_command_buffer(command_buffer, &readback_begin);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 begin offscreen command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkClearValue offscreen_clears[2];
    memset(offscreen_clears, 0, sizeof(offscreen_clears));
    offscreen_clears[0].color.float32[0] = 0.0f;
    offscreen_clears[0].color.float32[1] = 0.0f;
    offscreen_clears[0].color.float32[2] = 0.0f;
    offscreen_clears[0].color.float32[3] = 1.0f;
    offscreen_clears[1].depthStencil.depth = 1.0f;
    offscreen_clears[1].depthStencil.stencil = 0;
    VkRenderPassBeginInfo offscreen_render_begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = offscreen_render_pass,
        .framebuffer = offscreen_framebuffer,
        .renderArea = { .offset = {0, 0}, .extent = extent },
        .clearValueCount = 2,
        .pClearValues = offscreen_clears
    };
    cmd_begin_render_pass(command_buffer, &offscreen_render_begin, VK_SUBPASS_CONTENTS_INLINE);
    cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, depth_pipeline);
    /* Draw near green triangle first, then larger far red triangle. LESS must reject
       the farther fragments in the overlap while allowing red in the outer region. */
    cmd_draw(command_buffer, 3, 1, 0, 0);
    cmd_draw(command_buffer, 3, 1, 0, 1);
    cmd_end_render_pass(command_buffer);

    VkBufferImageCopy readback_copy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { extent.width, extent.height, 1 }
    };
    cmd_copy_image_to_buffer(command_buffer, offscreen_image,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             readback_buffer, 1, &readback_copy);
    VkBufferMemoryBarrier readback_host_barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = readback_buffer,
        .offset = 0,
        .size = readback_bytes
    };
    cmd_pipeline_barrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, NULL, 1, &readback_host_barrier, 0, NULL);
    vr = end_command_buffer(command_buffer);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 end offscreen command buffer: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    VkSubmitInfo readback_submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command_buffer
    };
    vr = queue_submit(queue, 1, &readback_submit, submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 offscreen vkQueueSubmit: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 offscreen fence wait: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    vr = queue_wait_idle(queue);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 queue idle after readback: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    reportf("PASS: R15 GPU rendered overlapping near/far geometry with depth attachment and copied RGBA8 output to host buffer.\n");

    vr = map_memory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &readback_mapped);
    if (vr != VK_SUCCESS || readback_mapped == NULL) {
        reportf("FAIL: R15 vkMapMemory readback: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    if (!readback_coherent) {
        VkMappedMemoryRange invalidate_range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = readback_memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE
        };
        vr = invalidate_mapped_memory_ranges(device, 1, &invalidate_range);
        if (vr != VK_SUCCESS) {
            reportf("FAIL: R15 vkInvalidateMappedMemoryRanges: %s (%d).\n", vk_result_name(vr), vr);
            goto r15_cleanup;
        }
        reportf("PASS: R15 non-coherent readback memory invalidated before CPU access.\n");
    } else {
        reportf("PASS: R15 coherent readback memory; invalidate not required.\n");
    }

    struct R15DepthPixelCheck {
        const char *name;
        uint32_t x;
        uint32_t y;
        uint8_t expected[4];
    } depth_checks[] = {
        {"overlap-must-remain-near-green", extent.width / 2u, extent.height / 2u, {0,255,0,255}},
        {"far-only-region-must-be-red", extent.width / 2u, (extent.height * 9u) / 10u, {255,0,0,255}},
        {"outside-geometry-must-remain-clear", extent.width / 20u, extent.height / 20u, {0,0,0,255}}
    };
    uint32_t pixel_pass = 0, pixel_fail = 0;
    const uint8_t *readback_ptr = (const uint8_t *)readback_mapped;
    for (uint32_t i = 0; i < sizeof(depth_checks) / sizeof(depth_checks[0]); i++) {
        uint32_t px = depth_checks[i].x < extent.width ? depth_checks[i].x : extent.width - 1u;
        uint32_t py = depth_checks[i].y < extent.height ? depth_checks[i].y : extent.height - 1u;
        VkDeviceSize offset = ((VkDeviceSize)py * extent.width + px) * 4u;
        const uint8_t *actual = readback_ptr + offset;
        int sample_ok = 1;
        for (uint32_t c = 0; c < 4; c++) {
            int delta = (int)actual[c] - (int)depth_checks[i].expected[c];
            if (delta < 0) delta = -delta;
            if (delta > 2) sample_ok = 0;
        }
        reportf("%s: R15 depth pixel %s at (%u,%u), expected=(%u,%u,%u,%u), actual=(%u,%u,%u,%u), tolerance=2.\n",
                sample_ok ? "PASS" : "FAIL", depth_checks[i].name, px, py,
                depth_checks[i].expected[0], depth_checks[i].expected[1],
                depth_checks[i].expected[2], depth_checks[i].expected[3],
                actual[0], actual[1], actual[2], actual[3]);
        if (sample_ok) pixel_pass++; else pixel_fail++;
    }
    unmap_memory(device, readback_memory);
    readback_mapped = NULL;
    reportf("R15 DEPTH PIXEL VALIDATION: pass=%u fail=%u total=%u tolerance=2/255.\n",
            pixel_pass, pixel_fail, pixel_pass + pixel_fail);
    if (pixel_fail != 0 || pixel_pass != 3) {
        reportf("FAIL: R15 depth ordering/readback did not match all three expected regions.\n");
        goto r15_cleanup;
    }
    readback_ok = 1;
    reportf("PASS: R15 numerical GPU readback proves near-over-far occlusion, far-only visibility and clear background.\n");

    vr = reset_fences(device, 1, &submit_fence);
    if (vr != VK_SUCCESS) {
        reportf("FAIL: R15 reset fence before presentation tiers: %s (%d).\n", vk_result_name(vr), vr);
        goto r15_cleanup;
    }
    const uint32_t stages[] = { 1, 10, 100, 500 };
    uint32_t previous_target = 0;
    double total_start_ms = mate9_wsi_now_ms();
    int stage_failed = 0;
    for (uint32_t stage_i = 0; stage_i < 4; stage_i++) {
        uint32_t target = stages[stage_i];
        if (target > (uint32_t)requested_frames) break;
        double stage_start_ms = mate9_wsi_now_ms();
        while (completed_frames < target) {
            uint32_t image_index = UINT32_MAX;
            vr = acquire_next_image(device, swapchain, 2000000000ULL,
                                    VK_NULL_HANDLE, VK_NULL_HANDLE, &image_index);
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                reportf("FAIL: vkAcquireNextImageKHR frame=%u returned %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (image_index >= image_count) {
                reportf("FAIL: acquire returned out-of-range image index %u (imageCount=%u).\n",
                        image_index, image_count);
                stage_failed = 1;
                break;
            }
            acquired_count++;
            vr = reset_command_buffer(command_buffer, 0);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkResetCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkCommandBufferBeginInfo begin_info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
            };
            vr = begin_command_buffer(command_buffer, &begin_info);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkBeginCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            VkClearValue clear_value;
            memset(&clear_value, 0, sizeof(clear_value));
            clear_value.color.float32[0] = 0.015f;
            clear_value.color.float32[1] = 0.025f;
            clear_value.color.float32[2] = 0.075f;
            clear_value.color.float32[3] = 1.0f;
            VkRenderPassBeginInfo render_begin = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = graphics_render_pass,
                .framebuffer = framebuffers[image_index],
                .renderArea = { .offset = { 0, 0 }, .extent = extent },
                .clearValueCount = 1,
                .pClearValues = &clear_value
            };
            cmd_begin_render_pass(command_buffer, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
            cmd_bind_pipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
            cmd_bind_descriptor_sets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     graphics_pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
            cmd_draw(command_buffer, 6, 1, 0, 0);
            cmd_end_render_pass(command_buffer);
            draw_calls++;
            vr = end_command_buffer(command_buffer);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkEndCommandBuffer frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            if (submitted_count > 0) {
                vr = reset_fences(device, 1, &submit_fence);
                if (vr != VK_SUCCESS) {
                    reportf("FAIL: vkResetFences frame=%u: %s (%d).\n",
                            completed_frames + 1, vk_result_name(vr), vr);
                    stage_failed = 1;
                    break;
                }
            }
            VkSubmitInfo submit_info = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .pWaitDstStageMask = NULL,
                .commandBufferCount = 1,
                .pCommandBuffers = &command_buffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = NULL
            };
            vr = queue_submit(queue, 1, &submit_info, submit_fence);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueSubmit frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            submitted_count++;
            vr = wait_for_fences(device, 1, &submit_fence, VK_TRUE, 10000000000ULL);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkWaitForFences frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }

            VkPresentInfoKHR present_info = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = NULL,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &image_index
            };
            present_calls++;
            vr = queue_present(queue, &present_info);
            if (vr == VK_SUCCESS) {
                present_success++;
            } else if (vr == VK_SUBOPTIMAL_KHR) {
                present_suboptimal++;
            } else {
                present_failures++;
                reportf("FAIL: vkQueuePresentKHR frame=%u image=%u returned %s (%d).\n",
                        completed_frames + 1, image_index, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            vr = queue_wait_idle(queue);
            if (vr != VK_SUCCESS) {
                reportf("FAIL: vkQueueWaitIdle after present frame=%u: %s (%d).\n",
                        completed_frames + 1, vk_result_name(vr), vr);
                stage_failed = 1;
                break;
            }
            completed_frames++;
        }
        double stage_elapsed = mate9_wsi_now_ms() - stage_start_ms;
        reportf("%s: R15 graphics frame tier %u/%u completed in %.2f ms (acquired=%u submitted=%u presentCalls=%u success=%u suboptimal=%u failures=%u).\n",
                !stage_failed && completed_frames >= target ? "PASS" : "FAIL",
                target, (uint32_t)requested_frames, stage_elapsed,
                acquired_count, submitted_count, present_calls,
                present_success, present_suboptimal, present_failures);
        if (stage_failed) break;
        previous_target = target;
    }

    reportf("\nR15 GRAPHICS COUNTERS: swapchainImages=%u imageViews=%u framebuffers=%u acquired=%u drawCalls=%u submitted=%u presentCalls=%u presentSuccess=%u presentSuboptimal=%u presentFailures=%u completedFrames=%u.\n",
            image_count, image_count, image_count, acquired_count, draw_calls,
            submitted_count, present_calls, present_success, present_suboptimal,
            present_failures, completed_frames);
    reportf("R15 TOTAL FRAME TIME: %.2f ms; completed=%u requested=%u.\n",
            mate9_wsi_now_ms() - total_start_ms, completed_frames, (uint32_t)requested_frames);
    if (readback_ok && !stage_failed && completed_frames == (uint32_t)requested_frames &&
        acquired_count == draw_calls && draw_calls == submitted_count &&
        submitted_count == present_calls && present_failures == 0 &&
        present_success + present_suboptimal == present_calls) {
        reportf("PASS: R15 depth readback + swapchain acquire/draw/submit/present completed %u/%u frames.\n",
                completed_frames, (uint32_t)requested_frames);
        reportf("VISUAL CONFIRMATION: inspect the SurfaceView for R15 SurfaceView presentation retains the R14 texture pattern; depth correctness is numerically checked offscreen; these pixels must come from texture() sampling in the R15 fragment shader.\n");
        result_ok = 1;
    } else {
        reportf("FAIL: R15 Vulkan presentation sequence incomplete; see per-frame VkResult and counters above.\n");
    }
    (void)previous_target;

r15_cleanup:
    if (device != VK_NULL_HANDLE && device_wait_idle != NULL) {
        VkResult idle_result = device_wait_idle(device);
        if (idle_result != VK_SUCCESS)
            reportf("WARN: vkDeviceWaitIdle during cleanup returned %s (%d).\n",
                    vk_result_name(idle_result), idle_result);
    }
    if (readback_mapped != NULL && readback_memory != VK_NULL_HANDLE && unmap_memory)
        unmap_memory(device, readback_memory);
    if (offscreen_framebuffer != VK_NULL_HANDLE && destroy_framebuffer)
        destroy_framebuffer(device, offscreen_framebuffer, NULL);
    if (depth_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, depth_pipeline, NULL);
    if (depth_pipeline_layout != VK_NULL_HANDLE && destroy_depth_pipeline_layout)
        destroy_depth_pipeline_layout(device, depth_pipeline_layout, NULL);
    if (depth_vertex_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, depth_vertex_shader, NULL);
    if (depth_fragment_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, depth_fragment_shader, NULL);
    if (depth_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, depth_view, NULL);
    if (depth_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, depth_image, NULL);
    if (depth_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, depth_memory, NULL);
    if (offscreen_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, offscreen_render_pass, NULL);
    if (offscreen_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, offscreen_view, NULL);
    if (offscreen_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, offscreen_image, NULL);
    if (offscreen_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, offscreen_memory, NULL);
    if (readback_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, readback_buffer, NULL);
    if (readback_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, readback_memory, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (framebuffers[i] != VK_NULL_HANDLE && destroy_framebuffer)
            destroy_framebuffer(device, framebuffers[i], NULL);
    }
    if (descriptor_pool != VK_NULL_HANDLE && destroy_descriptor_pool)
        destroy_descriptor_pool(device, descriptor_pool, NULL);
    if (texture_sampler != VK_NULL_HANDLE && destroy_sampler)
        destroy_sampler(device, texture_sampler, NULL);
    if (texture_view != VK_NULL_HANDLE && destroy_image_view)
        destroy_image_view(device, texture_view, NULL);
    if (texture_image != VK_NULL_HANDLE && destroy_image)
        destroy_image(device, texture_image, NULL);
    if (texture_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, texture_memory, NULL);
    if (staging_buffer != VK_NULL_HANDLE && destroy_buffer)
        destroy_buffer(device, staging_buffer, NULL);
    if (staging_memory != VK_NULL_HANDLE && free_memory)
        free_memory(device, staging_memory, NULL);
    if (graphics_pipeline != VK_NULL_HANDLE && destroy_pipeline)
        destroy_pipeline(device, graphics_pipeline, NULL);
    if (graphics_pipeline_layout != VK_NULL_HANDLE && destroy_pipeline_layout)
        destroy_pipeline_layout(device, graphics_pipeline_layout, NULL);
    if (descriptor_set_layout != VK_NULL_HANDLE && destroy_descriptor_set_layout)
        destroy_descriptor_set_layout(device, descriptor_set_layout, NULL);
    if (vertex_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, vertex_shader, NULL);
    if (fragment_shader != VK_NULL_HANDLE && destroy_shader_module)
        destroy_shader_module(device, fragment_shader, NULL);
    if (graphics_render_pass != VK_NULL_HANDLE && destroy_render_pass)
        destroy_render_pass(device, graphics_render_pass, NULL);
    for (uint32_t i = 0; i < image_count && i < 4; i++) {
        if (image_views[i] != VK_NULL_HANDLE && destroy_image_view)
            destroy_image_view(device, image_views[i], NULL);
    }
    if (submit_fence != VK_NULL_HANDLE && destroy_fence)
        destroy_fence(device, submit_fence, NULL);
    if (command_pool != VK_NULL_HANDLE && destroy_command_pool)
        destroy_command_pool(device, command_pool, NULL);
    if (swapchain != VK_NULL_HANDLE && destroy_swapchain)
        destroy_swapchain(device, swapchain, NULL);
    if (device != VK_NULL_HANDLE && destroy_device)
        destroy_device(device, NULL);
    if (surface != VK_NULL_HANDLE && destroy_surface)
        destroy_surface(instance, surface, NULL);
    if (instance != VK_NULL_HANDLE && destroy_instance)
        destroy_instance(instance, NULL);
    if (window != NULL)
        ANativeWindow_release(window);
    if (library != NULL)
        dlclose(library);
    (*env)->ReleaseStringUTFChars(env, driver_path, path);
    reportf("R15 result classification: %s.\n", result_ok ? "PASS" : "INCOMPLETE");
    return (*env)->NewStringUTF(env, report_buffer);
}
