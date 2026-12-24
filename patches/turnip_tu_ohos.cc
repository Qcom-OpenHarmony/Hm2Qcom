/*
 * OpenHarmony 7.0 VK_OHOS_native_buffer + VK_OHOS_external_memory
 * implementation for Mesa Turnip (Adreno 840 KGSL).
 */

#ifdef VK_USE_PLATFORM_OHOS

#include <dlfcn.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>

#include "tu_device.h"
#include "tu_image.h"
#include "tu_ohos.h"
#include "vk_log.h"
#include "vk_queue.h"
#include "vk_util.h"
#include "util/u_math.h"

typedef const OhosBufferHandle *(*PFN_OH_NativeBuffer_GetBufferHandle)(const struct OH_NativeBuffer *);
typedef int32_t (*PFN_OH_NativeBuffer_Reference)(struct OH_NativeBuffer *);
typedef int32_t (*PFN_OH_NativeBuffer_Unreference)(struct OH_NativeBuffer *);

static struct {
   bool initialized;
   PFN_OH_NativeBuffer_GetBufferHandle get_handle;
   PFN_OH_NativeBuffer_Reference ref;
   PFN_OH_NativeBuffer_Unreference unref;
} g_ohos_nb_syms;

static void
tu_ohos_init_nb_syms(void)
{
   if (g_ohos_nb_syms.initialized)
      return;
   g_ohos_nb_syms.initialized = true;

   void *lib = dlopen("libnative_buffer.so", RTLD_LAZY | RTLD_LOCAL);
   if (!lib)
      lib = dlopen("/system/lib64/chipset-sdk-sp/libnative_buffer.so", RTLD_LAZY | RTLD_LOCAL);
   if (!lib)
      lib = dlopen("/system/lib64/platformsdk/libnative_buffer.so", RTLD_LAZY | RTLD_LOCAL);

   void *scope = lib ? lib : RTLD_DEFAULT;
   g_ohos_nb_syms.get_handle = (PFN_OH_NativeBuffer_GetBufferHandle)dlsym(scope, "OH_NativeBuffer_GetBufferHandle");
   g_ohos_nb_syms.ref = (PFN_OH_NativeBuffer_Reference)dlsym(scope, "OH_NativeBuffer_Reference");
   g_ohos_nb_syms.unref = (PFN_OH_NativeBuffer_Unreference)dlsym(scope, "OH_NativeBuffer_Unreference");
}

const OhosBufferHandle *
tu_ohos_get_buffer_handle(const struct OH_NativeBuffer *buffer)
{
   if (!buffer)
      return NULL;
   tu_ohos_init_nb_syms();
   if (g_ohos_nb_syms.get_handle)
      return g_ohos_nb_syms.get_handle(buffer);
   return NULL;
}

void
tu_ohos_ref_buffer(struct OH_NativeBuffer *buffer)
{
   if (!buffer)
      return;
   tu_ohos_init_nb_syms();
   if (g_ohos_nb_syms.ref)
      g_ohos_nb_syms.ref(buffer);
}

void
tu_ohos_unref_buffer(struct OH_NativeBuffer *buffer)
{
   if (!buffer)
      return;
   tu_ohos_init_nb_syms();
   if (g_ohos_nb_syms.unref)
      g_ohos_nb_syms.unref(buffer);
}

bool
tu_ohos_is_external_handle_type(VkExternalMemoryHandleTypeFlags handle_types)
{
   return (handle_types & (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS |
                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_OHOS_NATIVE_BUFFER_BIT_OHOS)) != 0;
}

VkFormat
tu_ohos_format_to_vk(int32_t ohos_fmt)
{
   /* OHOS DisplayComposerType PixelFormat enum */
   switch (ohos_fmt) {
   case 3:  /* PIXEL_FMT_RGB_565 */
      return VK_FORMAT_R5G6B5_UNORM_PACK16;
   case 5:  /* PIXEL_FMT_RGBX_4444 */
   case 6:  /* PIXEL_FMT_RGBA_4444 */
      return VK_FORMAT_R4G4B4A4_UNORM_PACK16;
   case 8:  /* PIXEL_FMT_RGBX_5551 */
   case 9:  /* PIXEL_FMT_RGBA_5551 */
      return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
   case 11: /* PIXEL_FMT_RGBX_8888 */
   case 12: /* PIXEL_FMT_RGBA_8888 */
      return VK_FORMAT_R8G8B8A8_UNORM;
   case 13: /* PIXEL_FMT_RGB_888 */
      return VK_FORMAT_R8G8B8_UNORM;
   case 14: /* PIXEL_FMT_BGR_565 */
      return VK_FORMAT_B5G6R5_UNORM_PACK16;
   case 19: /* PIXEL_FMT_BGRX_8888 */
   case 20: /* PIXEL_FMT_BGRA_8888 */
      return VK_FORMAT_B8G8R8A8_UNORM;
   case 24: /* PIXEL_FMT_YCBCR_420_SP (NV12) */
   case 25: /* PIXEL_FMT_YCRCB_420_SP (NV21) */
      return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
   case 28: /* PIXEL_FMT_YCBCR_420_P */
   case 29: /* PIXEL_FMT_YCRCB_420_P */
      return VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM;
   case 34: /* PIXEL_FMT_RGBA_1010102 */
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   case 35: /* PIXEL_FMT_YCBCR_P010 */
   case 36: /* PIXEL_FMT_YCRCB_P010 */
      return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
   default:
      return VK_FORMAT_R8G8B8A8_UNORM;
   }
}

static bool
tu_ohos_format_is_yuv(int32_t ohos_fmt)
{
   switch (ohos_fmt) {
   case 24: /* PIXEL_FMT_YCBCR_420_SP (NV12) */
   case 25: /* PIXEL_FMT_YCRCB_420_SP (NV21) */
   case 28: /* PIXEL_FMT_YCBCR_420_P (I420) */
   case 29: /* PIXEL_FMT_YCRCB_420_P (YV12) */
   case 35: /* PIXEL_FMT_YCBCR_P010 */
   case 36: /* PIXEL_FMT_YCRCB_P010 */
      return true;
   default:
      return false;
   }
}

VkResult
tu_ohos_import_anb_memory(struct tu_device *device,
                          struct tu_image *image,
                          const OhosBufferHandle *bh,
                          const VkAllocationCallbacks *alloc)
{
   if (!bh || bh->fd < 0)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   int dup_fd = dup(bh->fd);
   if (dup_fd < 0)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   off_t fd_size = lseek(dup_fd, 0, SEEK_END);
   VkDeviceSize alloc_size = (fd_size > 0) ? (VkDeviceSize)fd_size : (VkDeviceSize)bh->size;
   if (alloc_size < image->total_size)
      alloc_size = image->total_size;

   VkImportMemoryFdInfoKHR import_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = NULL,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      .fd = dup_fd,
   };
   VkMemoryDedicatedAllocateInfo dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .pNext = &import_info,
      .image = tu_image_to_handle(image),
      .buffer = VK_NULL_HANDLE,
   };
   VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &dedicated_info,
      .allocationSize = alloc_size,
      .memoryTypeIndex = 0,
   };

   VkDeviceMemory mem_handle = VK_NULL_HANDLE;
   VkResult result = tu_AllocateMemory(tu_device_to_handle(device),
                                       &alloc_info, alloc, &mem_handle);
   if (result != VK_SUCCESS) {
      close(dup_fd);
      return result;
   }

   VkBindImageMemoryInfo bind_info = {
      .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
      .pNext = NULL,
      .image = tu_image_to_handle(image),
      .memory = mem_handle,
      .memoryOffset = 0,
   };
   result = tu_BindImageMemory2(tu_device_to_handle(device), 1, &bind_info);
   if (result != VK_SUCCESS) {
      tu_FreeMemory(tu_device_to_handle(device), mem_handle, alloc);
      return result;
   }

   image->ohos_anb_memory = mem_handle;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetSwapchainGrallocUsageOHOS(VkDevice _device,
                                VkFormat format,
                                VkImageUsageFlags imageUsage,
                                uint64_t *grallocUsage)
{
   (void)_device;
   (void)format;
   (void)imageUsage;
   if (!grallocUsage)
      return VK_ERROR_INITIALIZATION_FAILED;

   /* HBM_USE_MEM_DMA | HBM_USE_HW_RENDER | HBM_USE_HW_TEXTURE | HBM_USE_HW_COMPOSER */
   *grallocUsage |= (1ULL << 3) | (1ULL << 8) | (1ULL << 9) | (1ULL << 10);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_AcquireImageOHOS(VkDevice _device,
                    VkImage image,
                    int32_t nativeFenceFd,
                    VkSemaphore semaphore,
                    VkFence fence)
{
   VK_FROM_HANDLE(tu_device, device, _device);
   (void)image;
   VkResult result = VK_SUCCESS;

   int semaphore_fd = -1, fence_fd = -1;
   if (nativeFenceFd >= 0) {
      if (semaphore != VK_NULL_HANDLE && fence != VK_NULL_HANDLE) {
         semaphore_fd = nativeFenceFd;
         fence_fd = dup(nativeFenceFd);
         if (fence_fd < 0) {
            close(nativeFenceFd);
            return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
         }
      } else if (semaphore != VK_NULL_HANDLE) {
         semaphore_fd = nativeFenceFd;
      } else if (fence != VK_NULL_HANDLE) {
         fence_fd = nativeFenceFd;
      } else {
         close(nativeFenceFd);
      }
   }

   if (semaphore != VK_NULL_HANDLE) {
      const VkImportSemaphoreFdInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
         .pNext = NULL,
         .semaphore = semaphore,
         .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
         .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
         .fd = semaphore_fd,
      };
      result = device->vk.dispatch_table.ImportSemaphoreFdKHR(_device, &info);
      if (result == VK_SUCCESS)
         semaphore_fd = -1;
   }

   if (result == VK_SUCCESS && fence != VK_NULL_HANDLE) {
      const VkImportFenceFdInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR,
         .pNext = NULL,
         .fence = fence,
         .flags = VK_FENCE_IMPORT_TEMPORARY_BIT,
         .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
         .fd = fence_fd,
      };
      result = device->vk.dispatch_table.ImportFenceFdKHR(_device, &info);
      if (result == VK_SUCCESS)
         fence_fd = -1;
   }

   if (semaphore_fd >= 0)
      close(semaphore_fd);
   if (fence_fd >= 0)
      close(fence_fd);

   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_QueueSignalReleaseImageOHOS(VkQueue _queue,
                               uint32_t waitSemaphoreCount,
                               const VkSemaphore *pWaitSemaphores,
                               VkImage image,
                               int32_t *pNativeFenceFd)
{
   VK_FROM_HANDLE(vk_queue, queue, _queue);
   struct vk_device *device = queue->base.device;
   (void)image;
   VkResult result;

   if (waitSemaphoreCount == 0) {
      *pNativeFenceFd = -1;
      return VK_SUCCESS;
   }

   if (queue->anb_semaphore == VK_NULL_HANDLE) {
      const VkExportSemaphoreCreateInfo export_info = {
         .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
         .pNext = NULL,
         .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
      };
      const VkSemaphoreCreateInfo create_info = {
         .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
         .pNext = &export_info,
         .flags = 0,
      };
      result = device->dispatch_table.CreateSemaphore(
         vk_device_to_handle(device), &create_info, NULL, &queue->anb_semaphore);
      if (result != VK_SUCCESS)
         return result;
   }

   VkSemaphoreSubmitInfo *wait_infos =
      (VkSemaphoreSubmitInfo *)calloc(waitSemaphoreCount, sizeof(VkSemaphoreSubmitInfo));
   if (!wait_infos)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
      wait_infos[i].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
      wait_infos[i].semaphore = pWaitSemaphores[i];
      wait_infos[i].stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
   }

   const VkSemaphoreSubmitInfo signal_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
      .pNext = NULL,
      .semaphore = queue->anb_semaphore,
      .value = 0,
      .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      .deviceIndex = 0,
   };

   const VkSubmitInfo2 submit_info = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .pNext = NULL,
      .flags = 0,
      .waitSemaphoreInfoCount = waitSemaphoreCount,
      .pWaitSemaphoreInfos = wait_infos,
      .commandBufferInfoCount = 0,
      .pCommandBufferInfos = NULL,
      .signalSemaphoreInfoCount = 1,
      .pSignalSemaphoreInfos = &signal_info,
   };

   result = device->dispatch_table.QueueSubmit2(_queue, 1, &submit_info, VK_NULL_HANDLE);
   free(wait_infos);
   if (result != VK_SUCCESS)
      return result;

   const VkSemaphoreGetFdInfoKHR get_fd = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
      .pNext = NULL,
      .semaphore = queue->anb_semaphore,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
   };
   int fd = -1;
   result = device->dispatch_table.GetSemaphoreFdKHR(
      vk_device_to_handle(device), &get_fd, &fd);
   if (result != VK_SUCCESS)
      return result;

   *pNativeFenceFd = fd;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetNativeBufferPropertiesOHOS(VkDevice _device,
                                 const struct OH_NativeBuffer *buffer,
                                 VkNativeBufferPropertiesOHOS *pProperties)
{
   VK_FROM_HANDLE(tu_device, device, _device);
   if (!buffer || !pProperties)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   const OhosBufferHandle *bh = tu_ohos_get_buffer_handle(buffer);
   if (!bh)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   VkDeviceSize size = (VkDeviceSize)bh->size;
   if (bh->fd >= 0) {
      off_t fd_size = lseek(bh->fd, 0, SEEK_END);
      if (fd_size > 0)
         size = (VkDeviceSize)fd_size;
   }
   pProperties->allocationSize = size;
   pProperties->memoryTypeBits =
      (1u << device->physical_device->memory.type_count) - 1u;

   VkNativeBufferFormatPropertiesOHOS *fmt_props =
      vk_find_struct(pProperties->pNext, NATIVE_BUFFER_FORMAT_PROPERTIES_OHOS);
   if (fmt_props) {
      if (tu_ohos_format_is_yuv(bh->format)) {
         /* Report YUV buffers via externalFormat (VK_FORMAT_UNDEFINED) so Skia
          * accepts RGBA_8888 colorType with an external VkSamplerYcbcrConversion.
          */
         fmt_props->format = VK_FORMAT_UNDEFINED;
         fmt_props->externalFormat = (uint64_t)(uint32_t)bh->format;
         fmt_props->formatFeatures =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT |
            VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT |
            VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT |
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
         if (bh->format == 25 || bh->format == 29 || bh->format == 36) {
            fmt_props->samplerYcbcrConversionComponents = {
               VK_COMPONENT_SWIZZLE_B,
               VK_COMPONENT_SWIZZLE_G,
               VK_COMPONENT_SWIZZLE_R,
               VK_COMPONENT_SWIZZLE_A,
            };
         } else {
            fmt_props->samplerYcbcrConversionComponents = {
               VK_COMPONENT_SWIZZLE_IDENTITY,
               VK_COMPONENT_SWIZZLE_IDENTITY,
               VK_COMPONENT_SWIZZLE_IDENTITY,
               VK_COMPONENT_SWIZZLE_IDENTITY,
            };
         }
         fmt_props->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
         fmt_props->suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
         fmt_props->suggestedXChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
         fmt_props->suggestedYChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
      } else {
         VkFormat vk_fmt = tu_ohos_format_to_vk(bh->format);
         fmt_props->format = vk_fmt;
         fmt_props->externalFormat =
            (vk_fmt == VK_FORMAT_UNDEFINED) ? (uint64_t)(uint32_t)bh->format : 0;
         fmt_props->formatFeatures =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
            VK_FORMAT_FEATURE_BLIT_SRC_BIT |
            VK_FORMAT_FEATURE_BLIT_DST_BIT |
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
         fmt_props->samplerYcbcrConversionComponents = {
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
         };
         fmt_props->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
         fmt_props->suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
         fmt_props->suggestedXChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
         fmt_props->suggestedYChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
      }
   }

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetMemoryNativeBufferOHOS(VkDevice _device,
                             const VkMemoryGetNativeBufferInfoOHOS *pInfo,
                             struct OH_NativeBuffer **pBuffer)
{
   VK_FROM_HANDLE(tu_device, device, _device);
   if (!pInfo || !pBuffer)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   VK_FROM_HANDLE(tu_device_memory, mem, pInfo->memory);
   if (!mem || !mem->ohos_buffer)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   tu_ohos_ref_buffer(mem->ohos_buffer);
   *pBuffer = mem->ohos_buffer;
   return VK_SUCCESS;
}

#endif /* VK_USE_PLATFORM_OHOS */
