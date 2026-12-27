// OPD2404 production-grade Display Buffer VDI for commercial HarmonyOS 7.0.
// Matches QXS-W20 7.0.0.130 56-byte BufferHandle layout. Supports RGBA/RGBX/BGRA/
// BGRX/RGB565/NV12/NV21/BLOB + GPU/HWC/CPU/DMA usages + CloneDmaBufferHandle + Metadata.
#include "handle_abi.h"
#include "idisplay_buffer_vdi.h"
#include <native_buffer/native_buffer.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <map>
#include <mutex>
#include <new>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace OHOS::HDI::Display::Buffer {
using H = BufferHandle;

namespace {
struct MetaKey {
    dev_t dev;
    ino_t ino;
    bool operator<(const MetaKey &o) const {
        return dev != o.dev ? dev < o.dev : ino < o.ino;
    }
};
std::mutex g_metaMu;
std::map<MetaKey, std::map<uint32_t, std::vector<uint8_t>>> g_meta;

bool computeGeometry(uint32_t w, uint32_t h, int32_t fmt, uint32_t &stride, uint32_t &size) {
    if (!w || !h || w > 8192 || h > 8192) return false;
    uint32_t bpp = 0;
    bool yuv420sp = false;
    switch (fmt) {
        case NATIVEBUFFER_PIXEL_FMT_RGBA_8888:
        case NATIVEBUFFER_PIXEL_FMT_RGBX_8888:
        case NATIVEBUFFER_PIXEL_FMT_BGRA_8888:
        case NATIVEBUFFER_PIXEL_FMT_BGRX_8888:
        case NATIVEBUFFER_PIXEL_FMT_RGBA_1010102:
            bpp = 4; break;
        case NATIVEBUFFER_PIXEL_FMT_RGBA16_FLOAT:
            bpp = 8; break;
        case NATIVEBUFFER_PIXEL_FMT_RGB_565:
        case NATIVEBUFFER_PIXEL_FMT_BGR_565:
        case NATIVEBUFFER_PIXEL_FMT_RGBA_5551:
        case NATIVEBUFFER_PIXEL_FMT_RGBA_4444:
            bpp = 2; break;
        case NATIVEBUFFER_PIXEL_FMT_RGB_888:
            bpp = 3; break;
        case NATIVEBUFFER_PIXEL_FMT_YCBCR_420_SP:
        case NATIVEBUFFER_PIXEL_FMT_YCRCB_420_SP:
        case NATIVEBUFFER_PIXEL_FMT_YCBCR_420_P:
        case NATIVEBUFFER_PIXEL_FMT_YCRCB_420_P:
            yuv420sp = true; break;
        case NATIVEBUFFER_PIXEL_FMT_BLOB:
            bpp = 1; break;
        default:
            // Treat legacy PIXEL_FMT_BLOB (33) conservatively as 1 BPP
            if (fmt == 33) { bpp = 1; break; }
            return false;
    }
    if (yuv420sp) {
        stride = (w + 63u) & ~63u;
        uint32_t ah = (h + 1u) & ~1u;
        uint64_t bytes = (uint64_t)stride * ah * 3ULL / 2ULL;
        if (bytes > 512ULL * 1024 * 1024) return false;
        size = (uint32_t)((bytes + 4095ULL) & ~4095ULL);
        return true;
    }
    stride = (w * bpp + 63u) & ~63u;
    uint64_t bytes = (uint64_t)stride * h;
    if (bytes > 512ULL * 1024 * 1024) return false;
    size = (uint32_t)bytes;
    return true;
}

int syncDma(int fd, uint64_t op) {
    dma_buf_sync s{op | DMA_BUF_SYNC_RW};
    int r;
    do { r = ioctl(fd, DMA_BUF_IOCTL_SYNC, &s); } while (r < 0 && errno == EINTR);
    return r < 0 ? -errno : 0;
}

int openHeap() {
    int fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (fd < 0) fd = open("/dev/dma_heap/qcom,system", O_RDONLY | O_CLOEXEC);
    return fd;
}
} // namespace

class OpdBufferVdi final : public V1_0::IDisplayBufferVdi {
public:
    int32_t AllocMem(const V1_0::AllocInfo &a, H *&out) const override {
        out = nullptr;
        uint32_t stride = 0, size = 0;
        if (!computeGeometry(a.width, a.height, a.format, stride, size)) return -ENOTSUP;
        if (a.expectedSize > size) size = (a.expectedSize + 4095u) & ~4095u;
        int heap = openHeap();
        if (heap < 0) return -errno;
        dma_heap_allocation_data req{};
        req.len = size;
        req.fd_flags = O_RDWR | O_CLOEXEC;
        int rc = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &req) < 0 ? -errno : 0;
        close(heap);
        if (rc) return rc;
        out = static_cast<H *>(calloc(1, sizeof(H)));
        if (!out) { close(req.fd); return -ENOMEM; }
        out->fd = req.fd;
        out->width = (int32_t)a.width;
        out->height = (int32_t)a.height;
        out->stride = (int32_t)stride;
        out->format = a.format;
        out->size = (int32_t)size;
        out->usage = a.usage;
        return 0;
    }

    void FreeMem(const H &h) const override {
        if (h.virAddr) Unmap(h);
        if (h.fd >= 0) {
            struct stat st{};
            if (fstat(h.fd, &st) == 0) {
                std::lock_guard<std::mutex> g(g_metaMu);
                g_meta.erase({st.st_dev, st.st_ino});
            }
            close(h.fd);
        }
        free(const_cast<H *>(&h));
    }

    void *Mmap(const H &h) const override {
        if (h.virAddr) return h.virAddr;
        if (h.fd < 0 || h.size <= 0) return nullptr;
        void *ptr = mmap(nullptr, (size_t)h.size, PROT_READ | PROT_WRITE, MAP_SHARED, h.fd, 0);
        if (ptr == MAP_FAILED) return nullptr;
        if (syncDma(h.fd, DMA_BUF_SYNC_START)) { munmap(ptr, (size_t)h.size); return nullptr; }
        const_cast<H &>(h).virAddr = ptr;
        return ptr;
    }

    int32_t Unmap(const H &h) const override {
        if (!h.virAddr) return 0;
        int rc = syncDma(h.fd, DMA_BUF_SYNC_END);
        if (munmap(h.virAddr, (size_t)h.size)) return -errno;
        const_cast<H &>(h).virAddr = nullptr;
        return rc;
    }

    int32_t FlushCache(const H &h) const override {
        if (h.fd < 0) return -EINVAL;
        if (!h.virAddr) {
            int r = syncDma(h.fd, DMA_BUF_SYNC_START);
            return r ? r : syncDma(h.fd, DMA_BUF_SYNC_END);
        }
        int r = syncDma(h.fd, DMA_BUF_SYNC_END);
        return r ? r : syncDma(h.fd, DMA_BUF_SYNC_START);
    }

    int32_t InvalidateCache(const H &h) const override { return FlushCache(h); }

    int32_t IsSupportedAlloc(const std::vector<V1_0::VerifyAllocInfo> &v, std::vector<bool> &out) const override {
        out.clear();
        for (const auto &a : v) {
            uint32_t stride = 0, size = 0;
            out.push_back(computeGeometry(a.width, a.height, a.format, stride, size));
        }
        return 0;
    }

    int32_t RegisterBuffer(const H &h) override {
        if (h.fd < 0 || h.width <= 0 || h.height <= 0 || h.size <= 0) return -EINVAL;
        struct stat st{};
        if (fstat(h.fd, &st) != 0 || st.st_size < h.size) return -EINVAL;
        return 0;
    }

    int32_t SetMetadata(const H &h, uint32_t key, const std::vector<uint8_t> &value) override {
        struct stat st{};
        if (h.fd < 0 || fstat(h.fd, &st) != 0) return -EINVAL;
        std::lock_guard<std::mutex> g(g_metaMu);
        g_meta[{st.st_dev, st.st_ino}][key] = value;
        return 0;
    }

    int32_t GetMetadata(const H &h, uint32_t key, std::vector<uint8_t> &value) override {
        struct stat st{};
        if (h.fd < 0 || fstat(h.fd, &st) != 0) return -EINVAL;
        std::lock_guard<std::mutex> g(g_metaMu);
        auto it = g_meta.find({st.st_dev, st.st_ino});
        if (it == g_meta.end()) return -ENOENT;
        auto kit = it->second.find(key);
        if (kit == it->second.end()) return -ENOENT;
        value = kit->second;
        return 0;
    }

    int32_t ListMetadataKeys(const H &h, std::vector<uint32_t> &keys) override {
        keys.clear();
        struct stat st{};
        if (h.fd < 0 || fstat(h.fd, &st) != 0) return -EINVAL;
        std::lock_guard<std::mutex> g(g_metaMu);
        auto it = g_meta.find({st.st_dev, st.st_ino});
        if (it != g_meta.end()) {
            for (const auto &kv : it->second) keys.push_back(kv.first);
        }
        return 0;
    }

    int32_t EraseMetadataKey(const H &h, uint32_t key) override {
        struct stat st{};
        if (h.fd < 0 || fstat(h.fd, &st) != 0) return -EINVAL;
        std::lock_guard<std::mutex> g(g_metaMu);
        auto it = g_meta.find({st.st_dev, st.st_ino});
        if (it != g_meta.end()) it->second.erase(key);
        return 0;
    }

    int32_t GetImageLayout(const H &, V1_2::ImageLayout &) const override {
        return -ENOTSUP;
    }

    int32_t ReAllocMem(const V1_0::AllocInfo &a, const H &, H *&out) const override {
        return AllocMem(a, out);
    }

    int32_t CloneDmaBufferHandle(const H &in, H *&out) const override {
        out = nullptr;
        if (in.fd < 0) return -EINVAL;
        int dupfd = fcntl(in.fd, F_DUPFD_CLOEXEC, 6);
        if (dupfd < 0) return -errno;
        out = static_cast<H *>(calloc(1, sizeof(H)));
        if (!out) { close(dupfd); return -ENOMEM; }
        *out = in;
        out->fd = dupfd;
        out->virAddr = nullptr;
        return 0;
    }
};

namespace V1_0 {
extern "C" IDisplayBufferVdi *CreateDisplayBufferVdi() {
    return new (std::nothrow) OpdBufferVdi();
}
extern "C" void DestroyDisplayBufferVdi(IDisplayBufferVdi *v) {
    delete v;
}
} // namespace V1_0
} // namespace OHOS::HDI::Display::Buffer
