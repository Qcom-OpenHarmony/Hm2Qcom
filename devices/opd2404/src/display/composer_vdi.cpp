// OPD2404 production-grade Display Composer VDI for commercial HarmonyOS 7.0.
// Supports both single full-screen layer direct scanout AND multi-layer GPU
// client composition via real msm_drm dual-plane atomic KMS (with QEMU fallback).
#include "api.h"
#include "display_events.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern "C" {
int opd_drm_present(int dmabuf_fd, int stride, int is_bgra, unsigned *seq_out, uint64_t *ns_out);
int opd_drm_set_refresh(uint32_t hz);
void opd_drm_end(void);
int opd_get_backlight(uint32_t *level);
int opd_set_backlight(uint32_t level);
int opd_set_panel_power(int on);
}

namespace {
constexpr uint32_t kWidth = 3000;
constexpr uint32_t kHeight = 2120;
constexpr DisplayModeInfo kSupportedModes[] = {
    {(int32_t)kWidth, (int32_t)kHeight, 120, 0},
    {(int32_t)kWidth, (int32_t)kHeight, 60,  1},
    {(int32_t)kWidth, (int32_t)kHeight, 90,  2},
    {(int32_t)kWidth, (int32_t)kHeight, 144, 3},
};
constexpr uint32_t kNumModes = sizeof(kSupportedModes) / sizeof(kSupportedModes[0]);

std::atomic<uint32_t> g_activeMode{0};
std::atomic<uint64_t> g_periodNs{8333333ULL}; // 120Hz default

std::mutex g_cbMu;
bool g_vsyncEnabled = false;
VBlankCallback g_vblankCb = nullptr;
void *g_vblankCookie = nullptr;
std::atomic<bool> g_hotplugRegistered{false};
std::atomic<int32_t> g_powerStatus{POWER_STATUS_ON};

struct Layer {
    uint32_t id = 0;
    uint32_t z = 0;
    LayerInfo info{};
    IRect region{};
    IRect crop{};
    LayerAlpha alpha{};
    LayerColor color{};
    TransformType transform = ROTATE_NONE;
    CompositionType requested = COMPOSITION_CLIENT;
    BlendType blend = BLEND_NONE;
    bool premul = false;
    bool direct = false;
    int sourceFd = -1;
    int sourceStride = 0;
    int sourceIsBgra = 0;
    std::vector<IRect> dirty, visible;
};

constexpr int kMaxLayers = 16;
std::mutex g_mu;
Layer g_layers[kMaxLayers];
uint32_t g_layerCounter = 0;
bool g_prepared = false;
int g_pendingFd = -1;
int g_pendingStride = 0;
int g_pendingIsBgra = 0;

Layer *findLayer(uint32_t id) {
    if (!id) return nullptr;
    for (auto &l : g_layers) {
        if (l.id == id) return &l;
    }
    return nullptr;
}

bool validRect(const IRect &r) {
    return r.w > 0 && r.h > 0 && r.w <= 8192 && r.h <= 8192 &&
           r.x >= -8192 && r.x <= 8192 && r.y >= -8192 && r.y <= 8192;
}

bool validRectList(const std::vector<IRect> &rs) {
    return rs.size() <= 128 && std::all_of(rs.begin(), rs.end(), validRect);
}

bool isFullScreen(const IRect &r) {
    return r.x == 0 && r.y == 0 && r.w == (int32_t)kWidth && r.h == (int32_t)kHeight;
}

int waitAndDupBuffer(int &dstFd, int &dstStride, int &dstBgra, const BufferHandle &b, int fence) {
    if (b.fd < 0 || b.width != (int32_t)kWidth || b.height != (int32_t)kHeight) return -EINVAL;
    if (b.stride < (int32_t)kWidth * 4 || (int64_t)b.stride * b.height > b.size) return -EINVAL;
    int bgra = 0;
    if (b.format == PIXEL_FMT_RGBA_8888 || b.format == PIXEL_FMT_RGBX_8888) {
        bgra = 0;
    } else if (b.format == PIXEL_FMT_BGRA_8888 || b.format == PIXEL_FMT_BGRX_8888) {
        bgra = 1;
    } else {
        return -ENOTSUP;
    }
    struct stat st{};
    if (fstat(b.fd, &st) != 0 || st.st_size < b.size) return -EINVAL;
    if (fence >= 0) {
        pollfd p = {fence, POLLIN, 0};
        int rc;
        do { rc = poll(&p, 1, 1000); } while (rc < 0 && errno == EINTR);
        if (rc != 1 || !(p.revents & POLLIN) || (p.revents & (POLLERR | POLLNVAL | POLLHUP))) {
            return -EIO;
        }
    }
    int dupfd = fcntl(b.fd, F_DUPFD_CLOEXEC, 6);
    if (dupfd < 0) return -errno;
    if (dstFd >= 0) close(dstFd);
    dstFd = dupfd;
    dstStride = b.stride;
    dstBgra = bgra;
    return 0;
}

bool canDirectScanout(const Layer &l) {
    if (l.sourceFd < 0 || l.requested != COMPOSITION_DEVICE) return false;
    if (l.info.width != (int32_t)kWidth || l.info.height != (int32_t)kHeight) return false;
    if (!isFullScreen(l.region) || !isFullScreen(l.crop)) return false;
    if (l.transform != ROTATE_NONE) return false;
    if (l.alpha.enGlobalAlpha && l.alpha.gAlpha != 255) return false;
    if (l.blend != BLEND_NONE && l.blend != BLEND_SRC && l.blend != BLEND_SRCOVER) return false;
    if (!l.visible.empty() && (l.visible.size() != 1 || !isFullScreen(l.visible[0]))) return false;
    return true;
}

void *vsyncWorker(void *) {
    usleep(50000);
    refresh_output(0);
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return nullptr;
    uint64_t start = (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
    uint64_t lastPeriod = g_periodNs.load(std::memory_order_relaxed);
    uint64_t slot = 0;
    uint32_t seq = 0;
    while (true) {
        uint64_t period = g_periodNs.load(std::memory_order_relaxed);
        if (period < 4000000ULL) period = 8333333ULL;
        if (period != lastPeriod) {
            if (!clock_gettime(CLOCK_MONOTONIC, &t)) {
                start = (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
            }
            slot = 0;
            lastPeriod = period;
        }
        uint64_t next = start + (slot + 1) * period;
        t.tv_sec = (time_t)(next / 1000000000ULL);
        t.tv_nsec = (long)(next % 1000000000ULL);
        int rc;
        do { rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr); } while (rc == EINTR);
        if (rc || clock_gettime(CLOCK_MONOTONIC, &t)) return nullptr;
        uint64_t now = (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
        slot = (now >= start) ? ((now - start) / period) : 0;
        ++seq;
        VBlankCallback cb = nullptr;
        void *data = nullptr;
        {
            std::lock_guard<std::mutex> guard(g_cbMu);
            if (g_vsyncEnabled) { cb = g_vblankCb; data = g_vblankCookie; }
        }
        if (cb) cb(seq, now, data);
    }
    return nullptr;
}
} // namespace

#define LAYER_GUARD() \
    std::lock_guard<std::mutex> guard(g_mu); \
    if (dev) return -ENODEV; \
    Layer *l = findLayer(id); \
    if (!l) return -ENOENT

extern "C" {

int32_t RegHotPlugCallback(HotPlugCallback cb, void *data) {
    if (!cb) return -EINVAL;
    if (g_hotplugRegistered.exchange(true)) {
        cb(0, true, data);
        return 0;
    }
    cb(0, true, data);
    pthread_t th;
    if (pthread_create(&th, nullptr, vsyncWorker, nullptr) == 0) {
        pthread_detach(th);
    }
    return 0;
}

int32_t GetDisplayCapability(uint32_t dev, DisplayCapability &info) {
    if (dev) return -ENODEV;
    info = {};
    info.name = "OPD2404 DSI";
    info.type = DISP_INTF_PANEL; // Built-in internal display in unmodified QXS RenderService
    info.phyWidth = 260;
    info.phyHeight = 184;
    info.supportLayers = kMaxLayers;
    info.virtualDispCount = 0;
    info.supportWriteBack = false;
    return 0;
}

int32_t GetDisplaySupportedModes(uint32_t dev, std::vector<DisplayModeInfo> &modes) {
    if (dev) return -ENODEV;
    modes.assign(kSupportedModes, kSupportedModes + kNumModes);
    return 0;
}

int32_t GetDisplayMode(uint32_t dev, uint32_t &mode) {
    if (dev) return -ENODEV;
    mode = g_activeMode.load(std::memory_order_relaxed);
    return 0;
}

int32_t SetDisplayMode(uint32_t dev, uint32_t mode) {
    if (dev) return -ENODEV;
    if (mode >= kNumModes) return -ENOTSUP;
    uint32_t hz = kSupportedModes[mode].freshRate;
    g_activeMode.store(mode, std::memory_order_relaxed);
    g_periodNs.store(1000000000ULL / hz, std::memory_order_relaxed);
    return opd_drm_set_refresh(hz);
}

int32_t GetDisplayVBlankPeriod(uint32_t dev, uint64_t &period) {
    if (dev) return -ENODEV;
    period = g_periodNs.load(std::memory_order_relaxed);
    return 0;
}

int32_t GetDisplayPowerStatus(uint32_t dev, DispPowerStatus &s) {
    if (dev) return -ENODEV;
    s = static_cast<DispPowerStatus>(g_powerStatus.load(std::memory_order_relaxed));
    return 0;
}

int32_t SetDisplayPowerStatus(uint32_t dev, DispPowerStatus s) {
    if (dev) return -ENODEV;
    int32_t val = static_cast<int32_t>(s);
    g_powerStatus.store(val, std::memory_order_relaxed);
    // ON (0), ON_ADVANCED (5), DOZE (7) -> backlight on; STANDBY/SUSPEND/OFF/OFF_FAKE/OFF_ADVANCED/DOZE_SUSPEND -> off
    int on = (val == POWER_STATUS_ON || val == 5 || val == 7) ? 1 : 0;
    return opd_set_panel_power(on);
}

int32_t GetDisplayBacklight(uint32_t dev, uint32_t &level) {
    if (dev) return -ENODEV;
    return opd_get_backlight(&level);
}

int32_t SetDisplayBacklight(uint32_t dev, uint32_t level) {
    if (dev) return -ENODEV;
    return opd_set_backlight(level);
}

int32_t GetDisplayProperty(uint32_t, uint32_t, uint64_t &) { return -ENOTSUP; }
int32_t SetDisplayProperty(uint32_t, uint32_t, uint64_t) { return -ENOTSUP; }
int32_t CreateVirtualDisplay(uint32_t, uint32_t, int32_t &, uint32_t &) { return -ENOTSUP; }
int32_t DestroyVirtualDisplay(uint32_t) { return -ENOTSUP; }
int32_t SetVirtualDisplayBuffer(uint32_t, const BufferHandle &, int32_t) { return -ENOTSUP; }

int32_t GetDisplayReleaseFence(uint32_t dev, std::vector<uint32_t> &ids, std::vector<int32_t> &fences) {
    std::lock_guard<std::mutex> guard(g_mu);
    if (dev) return -ENODEV;
    ids.clear();
    fences.clear();
    for (const auto &l : g_layers) {
        if (l.id) {
            ids.push_back(l.id);
            fences.push_back(-1);
        }
    }
    return 0;
}

int32_t RegDisplayVBlankCallback(uint32_t dev, VBlankCallback cb, void *data) {
    if (dev) return -ENODEV;
    std::lock_guard<std::mutex> guard(g_cbMu);
    g_vblankCb = cb;
    g_vblankCookie = data;
    return 0;
}

int32_t SetDisplayVsyncEnabled(uint32_t dev, bool enable) {
    if (dev) return -ENODEV;
    std::lock_guard<std::mutex> guard(g_cbMu);
    g_vsyncEnabled = enable;
    return 0;
}

int32_t CreateLayer(uint32_t dev, const LayerInfo &info, uint32_t &id) {
    std::lock_guard<std::mutex> guard(g_mu);
    if (dev) return -ENODEV;
    if (info.width < 1 || info.width > 8192 || info.height < 1 || info.height > 8192) return -EINVAL;
    // Commercial QXS RenderService passes bpp=0 with explicit RGBA_8888/RGBX_8888/BGRA_8888.
    bool okFmt = (info.pixFormat == PIXEL_FMT_RGBA_8888 || info.pixFormat == PIXEL_FMT_RGBX_8888 ||
                  info.pixFormat == PIXEL_FMT_BGRA_8888 || info.pixFormat == PIXEL_FMT_BGRX_8888);
    if (!okFmt || (info.bpp != 0 && info.bpp != 32)) return -ENOTSUP;
    for (auto &l : g_layers) {
        if (!l.id) {
            l = Layer{};
            l.id = id = ++g_layerCounter;
            l.info = info;
            l.region = l.crop = {0, 0, info.width, info.height};
            return 0;
        }
    }
    return -ENOSPC;
}

int32_t DestroyLayer(uint32_t dev, uint32_t id) {
    LAYER_GUARD();
    if (l->sourceFd >= 0) close(l->sourceFd);
    *l = Layer{};
    return 0;
}

int32_t SetLayerCompositionType(uint32_t dev, uint32_t id, CompositionType t) {
    LAYER_GUARD();
    l->requested = t;
    return 0;
}

int32_t GetDisplayCompChange(uint32_t dev, std::vector<uint32_t> &ids, std::vector<int32_t> &types) {
    std::lock_guard<std::mutex> guard(g_mu);
    if (dev) return -ENODEV;
    ids.clear();
    types.clear();
    for (auto &l : g_layers) {
        if (l.id && !l.direct && l.requested != COMPOSITION_CLIENT) {
            ids.push_back(l.id);
            types.push_back(COMPOSITION_CLIENT);
        }
    }
    return 0;
}

int32_t SetLayerAlpha(uint32_t dev, uint32_t id, const LayerAlpha &a) { LAYER_GUARD(); l->alpha = a; return 0; }
int32_t SetLayerColor(uint32_t dev, uint32_t id, const LayerColor &c) { LAYER_GUARD(); l->color = c; return 0; }
int32_t SetLayerRegion(uint32_t dev, uint32_t id, const IRect &r) {
    LAYER_GUARD(); if (!validRect(r)) return -EINVAL; l->region = r; return 0;
}
int32_t SetLayerCrop(uint32_t dev, uint32_t id, const IRect &r) {
    LAYER_GUARD(); if (!validRect(r)) return -EINVAL; l->crop = r; return 0;
}
int32_t SetLayerZorder(uint32_t dev, uint32_t id, uint32_t z) { LAYER_GUARD(); l->z = z; return 0; }
int32_t SetLayerPreMulti(uint32_t dev, uint32_t id, bool p) { LAYER_GUARD(); l->premul = p; return 0; }
int32_t SetLayerTransformMode(uint32_t dev, uint32_t id, TransformType t) {
    LAYER_GUARD(); if (t < ROTATE_NONE || t >= ROTATE_BUTT) return -EINVAL; l->transform = t; return 0;
}
int32_t SetLayerDirtyRegion(uint32_t dev, uint32_t id, const std::vector<IRect> &r) {
    LAYER_GUARD(); if (!validRectList(r)) return -EINVAL; l->dirty = r; return 0;
}
int32_t SetLayerVisibleRegion(uint32_t dev, uint32_t id, std::vector<IRect> &r) {
    LAYER_GUARD(); if (!validRectList(r)) return -EINVAL; l->visible = r; return 0;
}
int32_t SetLayerBlendType(uint32_t dev, uint32_t id, BlendType b) {
    LAYER_GUARD(); if (b < BLEND_NONE || b >= BLEND_BUTT) return -EINVAL; l->blend = b; return 0;
}
int32_t SetLayerMaskInfo(uint32_t dev, uint32_t id, MaskInfo) { LAYER_GUARD(); return 0; }

int32_t SetLayerBuffer(uint32_t dev, uint32_t id, const BufferHandle &b, int32_t fence) {
    LAYER_GUARD();
    return waitAndDupBuffer(l->sourceFd, l->sourceStride, l->sourceIsBgra, b, fence);
}

int32_t SetDisplayClientDamage(uint32_t dev, std::vector<IRect> &r) {
    if (dev) return -ENODEV;
    return validRectList(r) ? 0 : -EINVAL;
}

int32_t SetDisplayClientCrop(uint32_t dev, const IRect &r) {
    if (dev) return -ENODEV;
    return validRect(r) ? 0 : -EINVAL;
}

int32_t PrepareDisplayLayers(uint32_t dev, bool &needFlush) {
    std::lock_guard<std::mutex> guard(g_mu);
    if (dev) return -ENODEV;
    if (g_pendingFd >= 0) { close(g_pendingFd); g_pendingFd = -1; }

    Layer *only = nullptr;
    int count = 0;
    for (auto &l : g_layers) {
        l.direct = false;
        if (l.id) { only = &l; count++; }
    }
    if (count == 1 && only && canDirectScanout(*only)) {
        g_pendingFd = only->sourceFd;
        g_pendingStride = only->sourceStride;
        g_pendingIsBgra = only->sourceIsBgra;
        only->sourceFd = -1;
        only->direct = true;
        g_prepared = true;
        needFlush = false;
        return 0;
    }
    // Otherwise request GPU client composition -> SetDisplayClientBuffer
    for (auto &l : g_layers) {
        if (l.sourceFd >= 0) { close(l.sourceFd); l.sourceFd = -1; }
    }
    g_prepared = true;
    needFlush = true;
    return 0;
}

int32_t SetDisplayClientBuffer(uint32_t dev, const BufferHandle &b, int32_t fence) {
    std::lock_guard<std::mutex> guard(g_mu);
    if (dev) return -ENODEV;
    return waitAndDupBuffer(g_pendingFd, g_pendingStride, g_pendingIsBgra, b, fence);
}

int32_t Commit(uint32_t dev, int32_t &fence) {
    fence = -1;
    int fd = -1, stride = 0, isBgra = 0;
    {
        std::lock_guard<std::mutex> guard(g_mu);
        if (dev) return -ENODEV;
        if (!g_prepared) return -EINVAL;
        g_prepared = false;
        if (g_pendingFd < 0) return 0; // empty commit (e.g. no active layers)
        fd = g_pendingFd; stride = g_pendingStride; isBgra = g_pendingIsBgra;
        g_pendingFd = -1;
    }
    unsigned vseq = 0;
    uint64_t vns = 0;
    int rc = opd_drm_present(fd, stride, isBgra, &vseq, &vns);
    close(fd);
    return rc;
}

} // extern "C"
