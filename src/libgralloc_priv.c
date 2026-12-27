#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int version;
    int numFds;
    int numInts;
    int data[];
} native_handle_t;

typedef struct {
    int32_t fd;
    int32_t width;
    int32_t stride;
    int32_t height;
    int32_t size;
    int32_t format;
    uint64_t usage;
    void *virAddr;
    uint64_t phyAddr;
    uint32_t reserveFds;
    uint32_t reserveInts;
    int32_t reserve[];
} BufferHandle;

static int32_t map_android_format_to_ohos(int32_t fmt) {
    switch (fmt) {
        case 1:          return 12; /* HAL_PIXEL_FORMAT_RGBA_8888 -> PIXEL_FMT_RGBA_8888 */
        case 2:          return 11; /* HAL_PIXEL_FORMAT_RGBX_8888 -> PIXEL_FMT_RGBX_8888 */
        case 3:          return 10; /* HAL_PIXEL_FORMAT_RGB_888   -> PIXEL_FMT_RGB_888 */
        case 4:          return 3;  /* HAL_PIXEL_FORMAT_RGB_565   -> PIXEL_FMT_RGB_565 */
        case 5:          return 20; /* HAL_PIXEL_FORMAT_BGRA_8888 -> PIXEL_FMT_BGRA_8888 */
        case 0x16:       return 37; /* HAL_PIXEL_FORMAT_RGBA_FP16 -> PIXEL_FMT_RGBA16_FLOAT */
        case 0x2B:       return 34; /* HAL_PIXEL_FORMAT_RGBA_1010102 -> PIXEL_FMT_RGBA_1010102 */
        case 0x11:       return 25; /* HAL_PIXEL_FORMAT_YCrCb_420_SP -> PIXEL_FMT_YCRCB_420_SP */
        case 0x23:       return 24; /* HAL_PIXEL_FORMAT_YCbCr_420_888 -> PIXEL_FMT_YCBCR_420_SP */
        case 0x32315659: return 23; /* HAL_PIXEL_FORMAT_YV12 -> PIXEL_FMT_YCRCB_420_P */
        case 0x7FA30C04:
        case 0x7FA30C06:
        case 0x7FA30C09: return 24; /* QTI NV12 -> PIXEL_FMT_YCBCR_420_SP */
        default:         return 12; /* fallback RGBA_8888 */
    }
}

static int32_t bpp_for_android_format(int32_t fmt) {
    switch (fmt) {
        case 4:    return 2;
        case 3:    return 3;
        case 0x16: return 8;
        default:   return 4;
    }
}

int convert_buffer_handle(const native_handle_t *src, BufferHandle **dst) {
    if (!src || !dst) {
        return -1;
    }
    if (src->version != 12 || src->numFds < 1 || src->numInts < 16) {
        return -1;
    }

    const uint8_t *h = (const uint8_t *)src;
    int32_t src_fd = *(const int32_t *)(h + 12);
    if (src_fd < 0) {
        return -1;
    }

    /* QTI SnapAlloc SnapHandleInternal layout (verified from snapalloc-impl.so) */
    size_t prop_base = ((src->numFds >> 1) == 2) ? 32 : 24;
    int32_t aligned_w_px = *(const int32_t *)(h + prop_base + 4);
    int32_t aligned_h    = *(const int32_t *)(h + prop_base + 8);
    int32_t unaligned_w  = *(const int32_t *)(h + prop_base + 12);
    int32_t unaligned_h  = *(const int32_t *)(h + prop_base + 16);
    int32_t fmt          = *(const int32_t *)(h + prop_base + 20);
    uint32_t size        = *(const uint32_t *)(h + prop_base + 48);
    int32_t stride_bytes = *(const int32_t *)(h + prop_base + 92);

    int32_t width  = (unaligned_w > 0) ? unaligned_w : aligned_w_px;
    int32_t height = (unaligned_h > 0) ? unaligned_h : aligned_h;
    if (stride_bytes <= 0 && aligned_w_px > 0) {
        stride_bytes = aligned_w_px * bpp_for_android_format(fmt);
    }
    if (size == 0 && stride_bytes > 0 && height > 0) {
        size = (uint32_t)stride_bytes * (uint32_t)height;
    }

    int dup_fd = dup(src_fd);
    if (dup_fd < 0) {
        return -1;
    }

    BufferHandle *bh = (BufferHandle *)calloc(1, sizeof(BufferHandle));
    if (!bh) {
        close(dup_fd);
        return -1;
    }

    bh->fd          = dup_fd;
    bh->width       = width;
    bh->stride      = stride_bytes;
    bh->height      = height;
    bh->size        = (int32_t)size;
    bh->format      = map_android_format_to_ohos(fmt);
    bh->usage       = (1ULL << 0) | (1ULL << 1) | (1ULL << 3) | (1ULL << 8) | (1ULL << 9) | (1ULL << 10);
    bh->virAddr     = NULL;
    bh->phyAddr     = 0;
    bh->reserveFds  = 0;
    bh->reserveInts = 0;

    *dst = bh;
    return 0;
}
