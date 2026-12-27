// Real OPD2404 msm_drm dual-plane atomic KMS backend (3000x2120 @ 120Hz).
// Supports zero-copy ABGR8888/XBGR8888 PRIME scanout with automatic XRGB8888
// NEON fallback and QEMU non-msm_drm RAM-sink fallback.
#define _GNU_SOURCE
#include <arm_neon.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PTR(x) ((uint64_t)(uintptr_t)(x))
#define MAX_PROPS 256
#define CACHE_SLOTS 16

static int g_kmsg = -1;
static void dlog(const char *fmt, ...) {
    if (g_kmsg < 0) g_kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    if (g_kmsg >= 0) (void)write(g_kmsg, buf, (size_t)n);
}

typedef struct {
    dev_t dev;
    ino_t ino;
    uint32_t fmt;
    uint32_t pitch;
    uint32_t gem;
    uint32_t fb;
    uint64_t last_use;
} PrimeSlot;

typedef struct {
    uint32_t fb;
    uint32_t gem;
    uint32_t pitch;
    uint64_t size;
    uint8_t *ptr;
    int dma;
} StageBuf;

static int g_drm = -1;
static int g_ready = 0;       // 0=uninit, 1=msm_drm active, 2=ram fallback
static int g_zero_copy = 0;   // 1=direct ABGR/XBGR PRIME, 0=staging XRGB8888
static uint32_t g_zero_fmt = 0;
static uint32_t g_conn_id = 0, g_crtc_id = 0, g_mode_blob = 0;
static struct drm_mode_modeinfo g_modes[16];
static uint32_t g_num_modes = 0;
static uint32_t g_cur_hz = 120;
static uint32_t g_requested_hz = 120;
static uint32_t g_planes[2] = {0, 0};
static uint32_t g_atomic_ids[4];
static uint32_t g_atomic_counts[4] = {1, 2, 11, 11};
static uint32_t g_atomic_keys[25];
static uint64_t g_atomic_vals[25];
static int g_modeset_done = 0;
static unsigned g_seq = 0;
static PrimeSlot g_cache[CACHE_SLOTS];
static StageBuf g_stage[2];
static uint64_t g_use_tick = 0;
static pthread_mutex_t g_drm_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_bl_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_panel_on = 1;
static uint32_t g_saved_hw_bl = 0;

static uint32_t find_prop(int fd, uint32_t obj_id, uint32_t obj_type, const char *name, uint64_t *val) {
    uint32_t keys[MAX_PROPS];
    uint64_t vals[MAX_PROPS];
    struct drm_mode_obj_get_properties o = {
        .props_ptr = PTR(keys), .prop_values_ptr = PTR(vals),
        .count_props = MAX_PROPS, .obj_id = obj_id, .obj_type = obj_type,
    };
    if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &o) || o.count_props > MAX_PROPS) return 0;
    for (uint32_t i = 0; i < o.count_props; i++) {
        struct drm_mode_get_property p = {.prop_id = keys[i]};
        if (!ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) && !strcmp(p.name, name)) {
            if (val) *val = vals[i];
            return keys[i];
        }
    }
    return 0;
}

static int plane_has_fmt(int fd, uint32_t plane_id, uint32_t fmt) {
    uint32_t fmts[256];
    struct drm_mode_get_plane q = {
        .plane_id = plane_id, .count_format_types = 256, .format_type_ptr = PTR(fmts),
    };
    if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &q) || q.count_format_types > 256) return 0;
    for (uint32_t i = 0; i < q.count_format_types; i++) {
        if (fmts[i] == fmt) return 1;
    }
    return 0;
}

static int alloc_stage(StageBuf *s) {
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap < 0) heap = open("/dev/dma_heap/qcom,system", O_RDONLY | O_CLOEXEC);
    if (heap < 0) return -errno;
    const uint32_t pitch = 12032;
    const uint64_t len = (uint64_t)pitch * 2120;
    struct dma_heap_allocation_data req = {.len = len, .fd_flags = O_RDWR | O_CLOEXEC};
    if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &req) < 0) {
        int e = errno; close(heap); return -e;
    }
    close(heap);
    struct drm_prime_handle prime = {.fd = req.fd};
    if (ioctl(g_drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
        int e = errno; close(req.fd); return -e;
    }
    struct drm_mode_fb_cmd2 fb = {
        .width = 3000, .height = 2120, .pixel_format = DRM_FORMAT_XRGB8888,
        .handles = {prime.handle}, .pitches = {pitch},
    };
    if (ioctl(g_drm, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
        int e = errno;
        struct drm_gem_close c = {.handle = prime.handle};
        ioctl(g_drm, DRM_IOCTL_GEM_CLOSE, &c);
        close(req.fd);
        return -e;
    }
    void *ptr = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, req.fd, 0);
    if (ptr == MAP_FAILED) {
        int e = errno;
        ioctl(g_drm, DRM_IOCTL_MODE_RMFB, &fb.fb_id);
        struct drm_gem_close c = {.handle = prime.handle};
        ioctl(g_drm, DRM_IOCTL_GEM_CLOSE, &c);
        close(req.fd);
        return -e;
    }
    s->fb = fb.fb_id; s->gem = prime.handle; s->pitch = pitch;
    s->size = len; s->ptr = (uint8_t *)ptr; s->dma = (int)req.fd;
    return 0;
}

static void free_stage(StageBuf *s) {
    if (!s->fb) return;
    munmap(s->ptr, s->size);
    ioctl(g_drm, DRM_IOCTL_MODE_RMFB, &s->fb);
    struct drm_gem_close c = {.handle = s->gem};
    ioctl(g_drm, DRM_IOCTL_GEM_CLOSE, &c);
    close(s->dma);
    memset(s, 0, sizeof(*s));
}

static void clear_prime_cache(void) {
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (g_cache[i].fb) {
            ioctl(g_drm, DRM_IOCTL_MODE_RMFB, &g_cache[i].fb);
            struct drm_gem_close c = {.handle = g_cache[i].gem};
            ioctl(g_drm, DRM_IOCTL_GEM_CLOSE, &c);
            memset(&g_cache[i], 0, sizeof(g_cache[i]));
        }
    }
}

static uint32_t import_prime_fb(int fd, uint32_t pitch, uint32_t drm_fmt) {
    struct stat st;
    if (fstat(fd, &st) != 0) return 0;
    g_use_tick++;
    int empty = -1, oldest = 0;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (g_cache[i].fb && g_cache[i].dev == st.st_dev && g_cache[i].ino == st.st_ino &&
            g_cache[i].fmt == drm_fmt && g_cache[i].pitch == pitch) {
            g_cache[i].last_use = g_use_tick;
            return g_cache[i].fb;
        }
        if (!g_cache[i].fb && empty < 0) empty = i;
        if (g_cache[i].last_use < g_cache[oldest].last_use) oldest = i;
    }
    int slot = empty >= 0 ? empty : oldest;
    if (g_cache[slot].fb) {
        ioctl(g_drm, DRM_IOCTL_MODE_RMFB, &g_cache[slot].fb);
        struct drm_gem_close c = {.handle = g_cache[slot].gem};
        ioctl(g_drm, DRM_IOCTL_GEM_CLOSE, &c);
        memset(&g_cache[slot], 0, sizeof(g_cache[slot]));
    }
    struct drm_prime_handle prime = {.fd = fd};
    if (ioctl(g_drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) return 0;
    struct drm_mode_fb_cmd2 fb = {
        .width = 3000, .height = 2120, .pixel_format = drm_fmt,
        .handles = {prime.handle}, .pitches = {pitch},
    };
    if (ioctl(g_drm, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
        struct drm_gem_close c = {.handle = prime.handle};
        ioctl(g_drm, DRM_IOCTL_GEM_CLOSE, &c);
        return 0;
    }
    g_cache[slot] = (PrimeSlot){
        .dev = st.st_dev, .ino = st.st_ino, .fmt = drm_fmt, .pitch = pitch,
        .gem = prime.handle, .fb = fb.fb_id, .last_use = g_use_tick,
    };
    return fb.fb_id;
}

static void rgba_to_xrgb(const uint8_t *src, uint32_t src_pitch, uint8_t *dst, uint32_t dst_pitch) {
    const uint8x16_t mask = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
    const uint8x16_t opaque = {0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff};
    for (unsigned y = 0; y < 2120; y++) {
        const uint8_t *s = src + (size_t)y * src_pitch;
        uint8_t *d = dst + (size_t)y * dst_pitch;
        for (unsigned x = 0; x < 3000; x += 4) {
            uint8x16_t v = vld1q_u8(s + x * 4);
            v = vorrq_u8(vqtbl1q_u8(v, mask), opaque);
            vst1q_u8(d + x * 4, v);
        }
    }
}

static int wait_flip_event(int fd, uint64_t tag, uint32_t crtc, unsigned *seq_out, uint64_t *ns_out) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, 600) != 1 || !(p.revents & POLLIN)) return -ETIMEDOUT;
    union { uint64_t align; unsigned char bytes[4096]; } buf;
    ssize_t n = read(fd, buf.bytes, sizeof(buf.bytes));
    for (ssize_t pos = 0; pos + (ssize_t)sizeof(struct drm_event) <= n;) {
        struct drm_event *e = (struct drm_event *)(buf.bytes + pos);
        if (e->length < sizeof(*e) || pos + (ssize_t)e->length > n) break;
        if (e->type == DRM_EVENT_FLIP_COMPLETE && e->length >= sizeof(struct drm_event_vblank)) {
            struct drm_event_vblank v;
            memcpy(&v, e, sizeof(v));
            if (v.user_data == tag && (!v.crtc_id || v.crtc_id == crtc)) {
                if (seq_out) *seq_out = v.sequence;
                if (ns_out) *ns_out = (uint64_t)v.tv_sec * 1000000000ULL + (uint64_t)v.tv_usec * 1000ULL;
                return 0;
            }
        }
        pos += e->length;
    }
    return -EIO;
}

static int init_msm_drm(void) {
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        dlog("[OPD_DRM] open /dev/dri/card0 failed errno=%d -> RAM fallback", errno);
        g_ready = 2;
        return 0;
    }
    char name[32] = {0};
    struct drm_version ver = {.name = name, .name_len = sizeof(name) - 1};
    if (ioctl(fd, DRM_IOCTL_VERSION, &ver) || strcmp(name, "msm_drm")) {
        dlog("[OPD_DRM] driver='%s' (not msm_drm) -> RAM fallback", name);
        close(fd);
        g_ready = 2;
        return 0;
    }
    struct drm_set_client_cap cap = {.capability = DRM_CLIENT_CAP_ATOMIC, .value = 1};
    if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap)) {
        dlog("[OPD_DRM] SET_CLIENT_CAP ATOMIC failed errno=%d", errno);
        close(fd);
        return -errno;
    }

    uint32_t crtcs[32] = {0}, conns[32] = {0}, encs[32] = {0}, planes[128] = {0};
    struct drm_mode_card_res res = {
        .crtc_id_ptr = PTR(crtcs), .connector_id_ptr = PTR(conns),
        .count_crtcs = 32, .count_connectors = 32,
    };
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || res.count_connectors > 32 || res.count_crtcs > 32) {
        dlog("[OPD_DRM] GETRESOURCES failed");
        close(fd);
        return -EIO;
    }

    struct drm_mode_modeinfo chosen = {0};
    int have_mode = 0;
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector q = {.connector_id = conns[i]};
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &q)) continue;
        if (q.connector_type != DRM_MODE_CONNECTOR_DSI || q.connector_type_id != 1 || q.connection != 1) continue;
        if (!q.count_modes || q.count_modes > 128 || q.count_encoders > 32) continue;
        struct drm_mode_modeinfo modes[128] = {0};
        struct drm_mode_get_connector c = {
            .connector_id = conns[i], .encoders_ptr = PTR(encs), .count_encoders = 32,
            .modes_ptr = PTR(modes), .count_modes = 128,
        };
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        g_conn_id = conns[i];
        g_num_modes = 0;
        for (uint32_t m = 0; m < c.count_modes; m++) {
            if (modes[m].hdisplay == 3000 && modes[m].vdisplay == 2120) {
                if (g_num_modes < 16) {
                    g_modes[g_num_modes++] = modes[m];
                }
                if (!have_mode || modes[m].vrefresh == g_requested_hz ||
                    (modes[m].vrefresh == 120 && chosen.vrefresh != g_requested_hz)) {
                    chosen = modes[m];
                    have_mode = 1;
                }
            }
        }
        uint32_t mask = 0;
        for (uint32_t e = 0; e < c.count_encoders; e++) {
            struct drm_mode_get_encoder enc = {.encoder_id = encs[e]};
            if (!ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc)) mask |= enc.possible_crtcs;
        }
        for (uint32_t ci = 0; ci < res.count_crtcs; ci++) {
            if (mask & (1u << ci)) { g_crtc_id = crtcs[ci]; break; }
        }
        break;
    }
    if (!g_conn_id || !g_crtc_id || !have_mode) {
        dlog("[OPD_DRM] DSI-1 3000x2120 not ready (conn=%u crtc=%u mode=%d)", g_conn_id, g_crtc_id, have_mode);
        close(fd);
        return -ENODEV;
    }
    uint32_t ci = 0;
    while (ci < res.count_crtcs && crtcs[ci] != g_crtc_id) ci++;

    struct drm_mode_get_plane_res plist = {.plane_id_ptr = PTR(planes), .count_planes = 128};
    if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &plist) || plist.count_planes > 128) {
        close(fd); return -EIO;
    }

    // Pick primary plane + second usable plane (same logic proven in board/ramcheck/split.h)
    uint32_t p0 = 0, p1 = 0;
    for (uint32_t i = 0; i < plist.count_planes && !p0; i++) {
        struct drm_mode_get_plane q = {.plane_id = planes[i]};
        uint64_t type = 0;
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &q) || !(q.possible_crtcs & (1u << ci))) continue;
        if (!find_prop(fd, planes[i], DRM_MODE_OBJECT_PLANE, "type", &type) || type != 1) continue;
        if (plane_has_fmt(fd, planes[i], DRM_FORMAT_XRGB8888)) p0 = planes[i];
    }
    for (uint32_t i = 0; i < plist.count_planes && !p1; i++) {
        if (planes[i] <= p0) continue;
        struct drm_mode_get_plane q = {.plane_id = planes[i]};
        uint64_t type = 0;
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &q) || !(q.possible_crtcs & (1u << ci)) || q.crtc_id) continue;
        if (!find_prop(fd, planes[i], DRM_MODE_OBJECT_PLANE, "type", &type) || type == 2) continue;
        if (plane_has_fmt(fd, planes[i], DRM_FORMAT_XRGB8888)) p1 = planes[i];
    }
    if (!p0 || !p1) {
        dlog("[OPD_DRM] failed finding dual planes p0=%u p1=%u", p0, p1);
        close(fd);
        return -ENODEV;
    }
    g_planes[0] = p0; g_planes[1] = p1;

    struct drm_mode_create_blob blob = {.data = PTR(&chosen), .length = sizeof(chosen)};
    if (ioctl(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob)) { close(fd); return -errno; }
    g_mode_blob = blob.blob_id;

    g_atomic_ids[0] = g_conn_id; g_atomic_ids[1] = g_crtc_id;
    g_atomic_ids[2] = p0;        g_atomic_ids[3] = p1;

    g_atomic_keys[0] = find_prop(fd, g_conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
    g_atomic_keys[1] = find_prop(fd, g_crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
    g_atomic_keys[2] = find_prop(fd, g_crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
    const char *pnames[11] = {
        "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
        "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "zpos",
    };
    for (int side = 0; side < 2; side++) {
        uint64_t x = 1500u * (uint64_t)side;
        uint64_t v[11] = {0, g_crtc_id, x << 16, 0, 1500u << 16, 2120u << 16, x, 0, 1500, 2120, 0};
        for (int j = 0; j < 11; j++) {
            g_atomic_keys[3 + 11 * side + j] = find_prop(fd, g_planes[side], DRM_MODE_OBJECT_PLANE, pnames[j], NULL);
            g_atomic_vals[3 + 11 * side + j] = v[j];
        }
    }
    g_atomic_vals[0] = g_crtc_id;
    g_atomic_vals[1] = g_mode_blob;
    g_atomic_vals[2] = 1;
    for (int i = 0; i < 25; i++) {
        if (!g_atomic_keys[i]) {
            dlog("[OPD_DRM] missing atomic prop idx=%d", i);
            close(fd);
            return -EINVAL;
        }
    }

    // Check if both planes support zero-copy XBGR8888 / ABGR8888 (OHOS RGBA8888 byte order)
    if (plane_has_fmt(fd, p0, DRM_FORMAT_XBGR8888) && plane_has_fmt(fd, p1, DRM_FORMAT_XBGR8888)) {
        g_zero_copy = 1; g_zero_fmt = DRM_FORMAT_XBGR8888;
    } else if (plane_has_fmt(fd, p0, DRM_FORMAT_ABGR8888) && plane_has_fmt(fd, p1, DRM_FORMAT_ABGR8888)) {
        g_zero_copy = 1; g_zero_fmt = DRM_FORMAT_ABGR8888;
    } else {
        g_zero_copy = 0; g_zero_fmt = 0;
    }

    g_drm = fd;
    g_ready = 1;
    g_cur_hz = chosen.vrefresh ? chosen.vrefresh : 120;
    dlog("[OPD_DRM] ready %ux%u@%u (modes=%u) conn=%u crtc=%u planes=%u,%u zero_copy=%d fmt=0x%x",
         chosen.hdisplay, chosen.vdisplay, g_cur_hz, g_num_modes, g_conn_id, g_crtc_id,
         p0, p1, g_zero_copy, g_zero_fmt);
    return 0;
}

int opd_drm_set_refresh(uint32_t hz) {
    pthread_mutex_lock(&g_drm_mu);
    g_requested_hz = hz;
    if (g_ready != 1 || g_drm < 0) {
        pthread_mutex_unlock(&g_drm_mu);
        return 0;
    }
    if (hz == g_cur_hz) {
        pthread_mutex_unlock(&g_drm_mu);
        return 0;
    }
    int found = -1;
    for (uint32_t i = 0; i < g_num_modes; i++) {
        if (g_modes[i].vrefresh == hz) {
            found = (int)i;
            break;
        }
    }
    if (found < 0) {
        dlog("[OPD_DRM] refresh %uHz not in DSI connector modes (keeping %uHz)", hz, g_cur_hz);
        pthread_mutex_unlock(&g_drm_mu);
        return 0;
    }
    struct drm_mode_create_blob blob = {.data = PTR(&g_modes[found]), .length = sizeof(g_modes[found])};
    if (ioctl(g_drm, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob) != 0) {
        dlog("[OPD_DRM] CREATEPROPBLOB %uHz failed errno=%d", hz, errno);
        pthread_mutex_unlock(&g_drm_mu);
        return 0;
    }
    uint32_t old_blob = g_mode_blob;
    g_atomic_vals[1] = blob.blob_id;
    if (g_atomic_vals[3] != 0) {
        struct drm_mode_atomic test = {
            .flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY,
            .count_objs = 4, .objs_ptr = PTR(g_atomic_ids),
            .count_props_ptr = PTR(g_atomic_counts),
            .props_ptr = PTR(g_atomic_keys), .prop_values_ptr = PTR(g_atomic_vals),
        };
        if (ioctl(g_drm, DRM_IOCTL_MODE_ATOMIC, &test) != 0) {
            int e = errno;
            g_atomic_vals[1] = old_blob;
            ioctl(g_drm, DRM_IOCTL_MODE_DESTROYPROPBLOB, &blob.blob_id);
            dlog("[OPD_DRM] mode %uHz TEST_ONLY failed errno=%d (keeping %uHz)", hz, e, g_cur_hz);
            pthread_mutex_unlock(&g_drm_mu);
            return 0;
        }
    }
    if (old_blob) ioctl(g_drm, DRM_IOCTL_MODE_DESTROYPROPBLOB, &old_blob);
    g_mode_blob = blob.blob_id;
    g_cur_hz = hz;
    g_modeset_done = 0;
    dlog("[OPD_DRM] switched hardware mode -> 3000x2120@%uHz (blob=%u)", hz, g_mode_blob);
    pthread_mutex_unlock(&g_drm_mu);
    return 0;
}

int opd_drm_present(int dmabuf_fd, int stride, int is_bgra, unsigned *seq_out, uint64_t *ns_out) {
    pthread_mutex_lock(&g_drm_mu);
    if (!g_ready) {
        int rc = init_msm_drm();
        if (rc) { pthread_mutex_unlock(&g_drm_mu); return rc; }
    }
    if (g_ready == 2) {
        struct timespec now = {0};
        clock_gettime(CLOCK_MONOTONIC, &now);
        ++g_seq;
        if (seq_out) *seq_out = g_seq;
        if (ns_out) *ns_out = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
        if (g_seq <= 8 || (g_seq % 60) == 0) {
            dlog("[OPD_DRM] RAM-sink frame seq=%u fd=%d stride=%d", g_seq, dmabuf_fd, stride);
        }
        pthread_mutex_unlock(&g_drm_mu);
        return 0;
    }

    uint32_t fb_id = 0;
    if (g_zero_copy) {
        uint32_t fmt = is_bgra ? DRM_FORMAT_XRGB8888 : g_zero_fmt;
        fb_id = import_prime_fb(dmabuf_fd, (uint32_t)stride, fmt);
        if (fb_id && !g_modeset_done) {
            g_atomic_vals[3] = g_atomic_vals[14] = fb_id;
            struct drm_mode_atomic test = {
                .flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY,
                .count_objs = 4, .objs_ptr = PTR(g_atomic_ids),
                .count_props_ptr = PTR(g_atomic_counts),
                .props_ptr = PTR(g_atomic_keys), .prop_values_ptr = PTR(g_atomic_vals),
            };
            if (ioctl(g_drm, DRM_IOCTL_MODE_ATOMIC, &test) != 0) {
                dlog("[OPD_DRM] zero-copy TEST_ONLY failed errno=%d -> falling back to staging XRGB8888", errno);
                g_zero_copy = 0;
                clear_prime_cache();
                fb_id = 0;
            }
        }
    }

    if (!fb_id) {
        StageBuf *s = &g_stage[g_seq & 1];
        if (!s->fb) {
            int rc = alloc_stage(s);
            if (rc) { dlog("[OPD_DRM] alloc_stage failed rc=%d", rc); pthread_mutex_unlock(&g_drm_mu); return rc; }
        }
        size_t bytes = (size_t)stride * 2120;
        const uint8_t *src = (const uint8_t *)mmap(NULL, bytes, PROT_READ, MAP_SHARED, dmabuf_fd, 0);
        if (src == MAP_FAILED) { int e = errno; pthread_mutex_unlock(&g_drm_mu); return -e; }
        struct dma_buf_sync s_in = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        struct dma_buf_sync s_out = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
        ioctl(dmabuf_fd, DMA_BUF_IOCTL_SYNC, &s_in);
        ioctl(s->dma, DMA_BUF_IOCTL_SYNC, &s_out);
        if (is_bgra && stride == (int)s->pitch) {
            memcpy(s->ptr, src, bytes);
        } else {
            rgba_to_xrgb(src, (uint32_t)stride, s->ptr, s->pitch);
        }
        s_in.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        s_out.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
        ioctl(dmabuf_fd, DMA_BUF_IOCTL_SYNC, &s_in);
        ioctl(s->dma, DMA_BUF_IOCTL_SYNC, &s_out);
        munmap((void *)src, bytes);
        fb_id = s->fb;
    }

    ++g_seq;
    g_atomic_vals[3] = g_atomic_vals[14] = fb_id;
    struct drm_mode_atomic req = {
        .flags = DRM_MODE_PAGE_FLIP_EVENT | (g_modeset_done ? 0 : DRM_MODE_ATOMIC_ALLOW_MODESET),
        .count_objs = 4, .objs_ptr = PTR(g_atomic_ids),
        .count_props_ptr = PTR(g_atomic_counts),
        .props_ptr = PTR(g_atomic_keys), .prop_values_ptr = PTR(g_atomic_vals),
        .user_data = g_seq,
    };
    if (!g_modeset_done) {
        struct drm_mode_atomic test = req;
        test.flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY;
        if (ioctl(g_drm, DRM_IOCTL_MODE_ATOMIC, &test) != 0) {
            int e = errno;
            dlog("[OPD_DRM] modeset TEST_ONLY failed errno=%d", e);
            pthread_mutex_unlock(&g_drm_mu);
            return -e;
        }
    }
    if (ioctl(g_drm, DRM_IOCTL_MODE_ATOMIC, &req) != 0) {
        int e = errno;
        dlog("[OPD_DRM] ATOMIC commit failed seq=%u errno=%d", g_seq, e);
        pthread_mutex_unlock(&g_drm_mu);
        return -e;
    }
    g_modeset_done = 1;
    unsigned vseq = g_seq;
    uint64_t vns = 0;
    int wrc = wait_flip_event(g_drm, g_seq, g_crtc_id, &vseq, &vns);
    if (wrc != 0) {
        struct timespec now = {0};
        clock_gettime(CLOCK_MONOTONIC, &now);
        vns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    }
    if (seq_out) *seq_out = vseq;
    if (ns_out) *ns_out = vns;
    if (g_seq <= 8 || (g_seq % 240) == 0) {
        dlog("[OPD_DRM] presented seq=%u fb=%u hz=%u zero_copy=%d flip_rc=%d",
             g_seq, fb_id, g_cur_hz, g_zero_copy, wrc);
    }
    pthread_mutex_unlock(&g_drm_mu);
    return 0;
}

void opd_drm_end(void) {
    pthread_mutex_lock(&g_drm_mu);
    if (g_ready == 1 && g_drm >= 0) {
        clear_prime_cache();
        free_stage(&g_stage[0]);
        free_stage(&g_stage[1]);
        if (g_mode_blob) ioctl(g_drm, DRM_IOCTL_MODE_DESTROYPROPBLOB, &g_mode_blob);
        close(g_drm);
        g_drm = -1;
    }
    g_ready = 0;
    g_modeset_done = 0;
    g_seq = 0;
    pthread_mutex_unlock(&g_drm_mu);
}

static int read_int_file(const char *path, uint32_t *out) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -errno;
    unsigned v = 0;
    int ok = fscanf(fp, "%u", &v) == 1;
    fclose(fp);
    if (!ok) return -EIO;
    *out = v;
    return 0;
}

static void write_hw_backlight(uint32_t target) {
    int fd = open("/sys/class/backlight/panel0-backlight/brightness", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%u\n", target);
    (void)write(fd, buf, (size_t)n);
    close(fd);
}

int opd_get_backlight(uint32_t *level) {
    pthread_mutex_lock(&g_bl_mu);
    uint32_t cur = 0, mx = 2047;
    if (read_int_file("/sys/class/backlight/panel0-backlight/brightness", &cur) != 0) {
        *level = 32768;
        pthread_mutex_unlock(&g_bl_mu);
        return 0;
    }
    (void)read_int_file("/sys/class/backlight/panel0-backlight/max_brightness", &mx);
    if (!mx) mx = 2047;
    *level = (uint32_t)(((uint64_t)cur * 65535ULL) / mx);
    pthread_mutex_unlock(&g_bl_mu);
    return 0;
}

int opd_set_backlight(uint32_t level) {
    pthread_mutex_lock(&g_bl_mu);
    uint32_t mx = 2047;
    (void)read_int_file("/sys/class/backlight/panel0-backlight/max_brightness", &mx);
    if (!mx) mx = 2047;
    // Commercial HMOS sends 0..65535 (or 0..255); scale >mx cleanly
    uint32_t target = (level > mx) ? (uint32_t)(((uint64_t)level * mx + 32767ULL) / 65535ULL) : level;
    if (target > mx) target = mx;
    if (target > 0) g_saved_hw_bl = target;
    if (g_panel_on || target == 0) {
        write_hw_backlight(target);
    }
    pthread_mutex_unlock(&g_bl_mu);
    return 0;
}

int opd_set_panel_power(int on) {
    pthread_mutex_lock(&g_bl_mu);
    uint32_t cur = 0, mx = 2047;
    int has_bl = (read_int_file("/sys/class/backlight/panel0-backlight/brightness", &cur) == 0);
    (void)read_int_file("/sys/class/backlight/panel0-backlight/max_brightness", &mx);
    if (!mx) mx = 2047;
    if (!on) {
        if (has_bl && cur > 0) g_saved_hw_bl = cur;
        g_panel_on = 0;
        if (has_bl) write_hw_backlight(0);
        dlog("[OPD_DRM] panel power OFF (saved_bl=%u)", g_saved_hw_bl);
    } else {
        g_panel_on = 1;
        if (has_bl && cur == 0) {
            uint32_t restore = g_saved_hw_bl ? g_saved_hw_bl : (mx / 2);
            if (restore > mx) restore = mx;
            write_hw_backlight(restore);
            dlog("[OPD_DRM] panel power ON (restored_bl=%u)", restore);
        } else {
            dlog("[OPD_DRM] panel power ON (bl=%u)", cur);
        }
    }
    pthread_mutex_unlock(&g_bl_mu);
    return 0;
}
