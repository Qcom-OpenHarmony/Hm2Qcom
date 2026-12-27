/*
 * opd2404_pald.c — Self-contained Bionic SM8650 AudioReach PAL daemon for OPD2404
 *
 * Runs under /vendor/bionic/linker64 (with libagmclient.so -> libagm.so so AGM +
 * GSL + GPR + ACDB + PAL run 100% in-process without Android Binder/HIDL).
 *
 * Listens on Unix domain socket /dev/opd_pal.sock (0666) for connections from
 * HarmonyOS audio_host's musl audio.primary.opd2404.so HAL.
 *
 * Supports:
 *   - Multi-client concurrent playback via SM8650 6-speaker calibrated aw882xx TDM
 *     (PAL_DEVICE_OUT_SPEAKER = 3, PAL_STREAM_LOW_LATENCY = 1 / DEEP_BUFFER = 2)
 *   - Builtin stereo microphone capture (PAL_DEVICE_IN_SPEAKER_MIC = 28)
 *   - Lazy stream open & idle auto-standby (powers down aw882xx amps when silent)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
/* Bionic libc exports __errno() instead of musl's __errno_location() */
extern int *__errno(void);
#undef errno
#define errno (*__errno())
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ---- Minimal Bionic CRT entry (no external crtbegin_dynamic.o needed) ---- */
struct bionic_structors {
    void (**preinit_array)(void);
    void (**init_array)(void);
    void (**fini_array)(void);
};
static void (*const s_empty_arr[2])(void) = { (void (*)(void))(uintptr_t)-1, NULL };
static const struct bionic_structors s_structors = {
    (void (**)(void))s_empty_arr,
    (void (**)(void))s_empty_arr,
    (void (**)(void))s_empty_arr,
};
extern void __libc_init(void *raw_args, void (*onexit)(void),
                        int (*slingshot)(int, char **, char **),
                        const struct bionic_structors *structors) __attribute__((noreturn));
int main(int argc, char **argv, char **envp);
__attribute__((used, noinline)) void _start_main(void *raw_args) {
    __libc_init(raw_args, NULL, main, &s_structors);
}
__attribute__((naked)) void _start(void) {
    __asm__(
        "mov x29, #0\n"
        "mov x30, #0\n"
        "mov x0, sp\n"
        "b _start_main\n"
    );
}

/* ---- Verified OPD2404 SM8650 PAL ABI (from vendor.qti.hardware.pal@1.0-impl.so & libar-pal.so) ---- */
#define PAL_MAX_CHANNELS_SUPPORTED 64
#define PAL_STREAM_LOW_LATENCY     1
#define PAL_STREAM_DEEP_BUFFER     2
#define PAL_AUDIO_OUTPUT           1
#define PAL_AUDIO_INPUT            2
#define PAL_AUDIO_FMT_PCM_S16_LE   1
#define PAL_AUDIO_FMT_PCM_S32_LE   0x17
#define PAL_DEVICE_OUT_SPEAKER     3
#define PAL_DEVICE_IN_SPEAKER_MIC  28
#define PAL_CHMAP_CHANNEL_FL       1
#define PAL_CHMAP_CHANNEL_FR       2

struct pal_channel_info {
    uint16_t channels;
    uint8_t ch_map[PAL_MAX_CHANNELS_SUPPORTED];
};

struct pal_media_config {
    uint32_t sample_rate;
    uint32_t bit_width;
    uint32_t aud_fmt_id;
    struct pal_channel_info ch_info;
}; /* 80 bytes */

struct pal_stream_attributes {
    uint32_t type;
    uint32_t pad0;
    uint8_t info[48];
    uint32_t flags;
    uint32_t direction;
    struct pal_media_config in_media_config;
    struct pal_media_config out_media_config;
}; /* 224 bytes */

struct pal_device {
    uint32_t id;
    struct pal_media_config config;
    uint32_t card_id;
    uint32_t device_num;
    char sndDevName[128];
    char custom_key[128];
}; /* 348 bytes */

struct pal_buffer {
    uint8_t *buffer;
    size_t size;
    size_t offset;
    void *ts;
    uint32_t flags;
    uint32_t pad0;
    size_t metadata_size;
    uint8_t *metadata;
    uint32_t frame_index;
    uint32_t pad1;
    uint64_t alloc_info[2];
};

struct pal_channel_vol_kv {
    uint32_t channel_mask;
    float vol;
};

struct pal_volume_data {
    uint32_t no_of_volpair;
    struct pal_channel_vol_kv volume_pair[2];
};

_Static_assert(sizeof(struct pal_media_config) == 80, "pal_media_config != 80");
_Static_assert(sizeof(struct pal_stream_attributes) == 224, "pal_stream_attributes != 224");
_Static_assert(sizeof(struct pal_device) == 348, "pal_device != 348");

typedef int (*fn_init_t)(void);
typedef int32_t (*fn_pal_stream_open_t)(struct pal_stream_attributes *, uint32_t, struct pal_device *,
                                        uint32_t, void *, void *, uint64_t, uint64_t **);
typedef int32_t (*fn_pal_stream_ctrl_t)(uint64_t *);
typedef ssize_t (*fn_pal_stream_rw_t)(uint64_t *, struct pal_buffer *);
typedef int32_t (*fn_pal_stream_set_volume_t)(uint64_t *, struct pal_volume_data *);

static fn_pal_stream_open_t p_open;
static fn_pal_stream_ctrl_t p_start;
static fn_pal_stream_ctrl_t p_stop;
static fn_pal_stream_ctrl_t p_close;
static fn_pal_stream_rw_t p_write;
static fn_pal_stream_rw_t p_read;
static fn_pal_stream_set_volume_t p_set_vol;

/* ---- IPC protocol shared with audio.primary.opd2404.so ---- */
#define OPD_PAL_SOCK_PATH "/dev/opd_pal.sock"
#define OPD_PAL_MAGIC     0x4F504441U /* "OPDA" */

enum opd_pal_cmd {
    OPD_CMD_PING       = 1,
    OPD_CMD_OPEN_OUT   = 2,
    OPD_CMD_WRITE      = 3,
    OPD_CMD_SET_VOL    = 4,
    OPD_CMD_STANDBY    = 5,
    OPD_CMD_CLOSE      = 6,
    OPD_CMD_OPEN_IN    = 7,
    OPD_CMD_READ       = 8,
};

struct opd_pal_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t arg0; /* rate / bytes / float-bits-L */
    uint32_t arg1; /* ch / stream_type / float-bits-R */
};

struct opd_pal_rsp {
    uint32_t magic;
    int32_t status; /* >=0 success or byte count; <0 -errno */
    uint32_t data_len;
    uint32_t reserved;
};

static int s_kmsg_fd = -1;
static pthread_mutex_t s_pal_lifecycle_mtx = PTHREAD_MUTEX_INITIALIZER;

static void klog(const char *fmt, ...) {
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "[OPD_PAL] ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    buf[n] = '\0';
    if (s_kmsg_fd >= 0) {
        (void)write(s_kmsg_fd, buf, (size_t)n);
    }
    (void)write(2, buf, (size_t)n);
}

static int read_full(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, p + got, len - got);
        if (r == 0) return -EPIPE;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        got += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return (w < 0) ? -errno : -EPIPE;
        }
        sent += (size_t)w;
    }
    return 0;
}

static void on_sigterm(int sig) {
    (void)sig;
    unlink(OPD_PAL_SOCK_PATH);
    _exit(0);
}

struct client_ctx {
    int fd;
    uint32_t id;
};

static int pal_apply_vol(uint64_t *stream, float vl, float vr) {
    if (!stream || !p_set_vol) return 0;
    if (vl < 0.0f) vl = 0.0f;
    if (vl > 1.0f) vl = 1.0f;
    if (vr < 0.0f) vr = 0.0f;
    if (vr > 1.0f) vr = 1.0f;
    struct pal_volume_data vd;
    memset(&vd, 0, sizeof(vd));
    vd.no_of_volpair = 2;
    vd.volume_pair[0].channel_mask = 1;
    vd.volume_pair[0].vol = vl;
    vd.volume_pair[1].channel_mask = 2;
    vd.volume_pair[1].vol = vr;
    return p_set_vol(stream, &vd);
}

static int pal_open_speaker(uint32_t sample_rate, uint32_t stream_type,
                            float vl, float vr, uint64_t **out_stream) {
    struct pal_stream_attributes attr;
    memset(&attr, 0, sizeof(attr));
    attr.type = (stream_type == PAL_STREAM_DEEP_BUFFER) ? PAL_STREAM_DEEP_BUFFER : PAL_STREAM_LOW_LATENCY;
    attr.direction = PAL_AUDIO_OUTPUT;
    attr.out_media_config.sample_rate = sample_rate ? sample_rate : 48000;
    attr.out_media_config.bit_width = 16;
    attr.out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
    attr.out_media_config.ch_info.channels = 2;
    attr.out_media_config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    attr.out_media_config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;

    struct pal_device dev;
    memset(&dev, 0, sizeof(dev));
    dev.id = PAL_DEVICE_OUT_SPEAKER;
    dev.config.sample_rate = 48000;
    dev.config.bit_width = 32;
    dev.config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S32_LE;
    dev.config.ch_info.channels = 2;
    dev.config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    dev.config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;

    pthread_mutex_lock(&s_pal_lifecycle_mtx);
    uint64_t *st = NULL;
    int rc = p_open(&attr, 1, &dev, 0, NULL, NULL, 0, &st);
    if (rc == 0 && st) {
        (void)pal_apply_vol(st, vl, vr);
        rc = p_start(st);
        if (rc != 0) {
            p_close(st);
            st = NULL;
        }
    }
    pthread_mutex_unlock(&s_pal_lifecycle_mtx);
    *out_stream = st;
    return rc;
}

static int pal_open_mic(uint32_t sample_rate, uint64_t **out_stream) {
    struct pal_stream_attributes attr;
    memset(&attr, 0, sizeof(attr));
    attr.type = PAL_STREAM_LOW_LATENCY;
    attr.direction = PAL_AUDIO_INPUT;
    attr.in_media_config.sample_rate = sample_rate ? sample_rate : 48000;
    attr.in_media_config.bit_width = 16;
    attr.in_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
    attr.in_media_config.ch_info.channels = 2;
    attr.in_media_config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    attr.in_media_config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;

    struct pal_device dev;
    memset(&dev, 0, sizeof(dev));
    dev.id = PAL_DEVICE_IN_SPEAKER_MIC;
    dev.config.sample_rate = 48000;
    dev.config.bit_width = 16;
    dev.config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S16_LE;
    dev.config.ch_info.channels = 2;
    dev.config.ch_info.ch_map[0] = PAL_CHMAP_CHANNEL_FL;
    dev.config.ch_info.ch_map[1] = PAL_CHMAP_CHANNEL_FR;

    pthread_mutex_lock(&s_pal_lifecycle_mtx);
    uint64_t *st = NULL;
    int rc = p_open(&attr, 1, &dev, 0, NULL, NULL, 0, &st);
    if (rc == 0 && st) {
        rc = p_start(st);
        if (rc != 0) {
            p_close(st);
            st = NULL;
        }
    }
    pthread_mutex_unlock(&s_pal_lifecycle_mtx);
    *out_stream = st;
    return rc;
}

static void pal_close_stream(uint64_t **stream_ptr) {
    if (!stream_ptr || !*stream_ptr) return;
    pthread_mutex_lock(&s_pal_lifecycle_mtx);
    uint64_t *st = *stream_ptr;
    *stream_ptr = NULL;
    if (st) {
        (void)p_stop(st);
        (void)p_close(st);
    }
    pthread_mutex_unlock(&s_pal_lifecycle_mtx);
}

static void *client_thread(void *arg) {
    struct client_ctx *ctx = (struct client_ctx *)arg;
    int fd = ctx->fd;
    uint32_t cid = ctx->id;
    free(ctx);

    uint64_t *stream = NULL;
    bool is_input = false;
    uint32_t rate = 48000;
    uint32_t stype = PAL_STREAM_LOW_LATENCY;
    float vol_l = 1.0f, vol_r = 1.0f;
    uint8_t *io_buf = NULL;
    size_t io_cap = 0;

    for (;;) {
        struct opd_pal_req req;
        int rr = read_full(fd, &req, sizeof(req));
        if (rr != 0) break;
        if (req.magic != OPD_PAL_MAGIC) break;

        struct opd_pal_rsp rsp;
        memset(&rsp, 0, sizeof(rsp));
        rsp.magic = OPD_PAL_MAGIC;

        if (req.cmd == OPD_CMD_PING) {
            rsp.status = 0;
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
        } else if (req.cmd == OPD_CMD_OPEN_OUT) {
            pal_close_stream(&stream);
            is_input = false;
            rate = req.arg0 ? req.arg0 : 48000;
            stype = req.arg1 ? req.arg1 : PAL_STREAM_LOW_LATENCY;
            rsp.status = 0; /* Lazy open on first WRITE to keep amps asleep while idle */
            klog("c%u OPEN_OUT rate=%u type=%u (lazy)", cid, rate, stype);
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
        } else if (req.cmd == OPD_CMD_OPEN_IN) {
            pal_close_stream(&stream);
            is_input = true;
            rate = req.arg0 ? req.arg0 : 48000;
            rsp.status = 0; /* Lazy open on first READ */
            klog("c%u OPEN_IN rate=%u (lazy)", cid, rate);
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
        } else if (req.cmd == OPD_CMD_SET_VOL) {
            memcpy(&vol_l, &req.arg0, sizeof(float));
            memcpy(&vol_r, &req.arg1, sizeof(float));
            if (stream && !is_input) {
                (void)pal_apply_vol(stream, vol_l, vol_r);
            }
            rsp.status = 0;
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
        } else if (req.cmd == OPD_CMD_STANDBY || req.cmd == OPD_CMD_CLOSE) {
            if (stream) {
                klog("c%u %s closing active %s stream", cid,
                     req.cmd == OPD_CMD_STANDBY ? "STANDBY" : "CLOSE",
                     is_input ? "IN" : "OUT");
                pal_close_stream(&stream);
            }
            rsp.status = 0;
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
            if (req.cmd == OPD_CMD_CLOSE) break;
        } else if (req.cmd == OPD_CMD_WRITE) {
            uint32_t bytes = req.arg0;
            if (bytes == 0 || bytes > 262144) {
                rsp.status = -EINVAL;
                if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
                continue;
            }
            if (bytes > io_cap) {
                uint8_t *nb = (uint8_t *)realloc(io_buf, bytes);
                if (!nb) break;
                io_buf = nb;
                io_cap = bytes;
            }
            if (read_full(fd, io_buf, bytes) != 0) break;

            if (!stream) {
                int orc = pal_open_speaker(rate, stype, vol_l, vol_r, &stream);
                klog("c%u lazy open speaker(rate=%u,type=%u) -> rc=%d st=%p",
                     cid, rate, stype, orc, (void *)stream);
                if (orc != 0 || !stream) {
                    /* Fallback to LOW_LATENCY if DEEP_BUFFER conflicted */
                    if (stype != PAL_STREAM_LOW_LATENCY) {
                        stype = PAL_STREAM_LOW_LATENCY;
                        orc = pal_open_speaker(rate, stype, vol_l, vol_r, &stream);
                        klog("c%u fallback LOW_LATENCY -> rc=%d st=%p", cid, orc, (void *)stream);
                    }
                    if (orc != 0 || !stream) {
                        rsp.status = (orc < 0) ? orc : -EIO;
                        if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
                        continue;
                    }
                }
            }

            struct pal_buffer pbuf;
            memset(&pbuf, 0, sizeof(pbuf));
            pbuf.buffer = io_buf;
            pbuf.size = bytes;
            ssize_t w = p_write(stream, &pbuf);
            if (w < 0) {
                klog("c%u pal_stream_write(%u) failed=%zd -> resetting stream", cid, bytes, w);
                pal_close_stream(&stream);
                rsp.status = (int32_t)w;
            } else {
                rsp.status = (int32_t)w;
            }
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
        } else if (req.cmd == OPD_CMD_READ) {
            uint32_t bytes = req.arg0;
            if (bytes == 0 || bytes > 262144) {
                rsp.status = -EINVAL;
                if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
                continue;
            }
            if (bytes > io_cap) {
                uint8_t *nb = (uint8_t *)realloc(io_buf, bytes);
                if (!nb) break;
                io_buf = nb;
                io_cap = bytes;
            }
            if (!stream) {
                int orc = pal_open_mic(rate, &stream);
                klog("c%u lazy open mic(rate=%u) -> rc=%d st=%p", cid, rate, orc, (void *)stream);
                if (orc != 0 || !stream) {
                    rsp.status = (orc < 0) ? orc : -EIO;
                    if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
                    continue;
                }
            }
            struct pal_buffer pbuf;
            memset(&pbuf, 0, sizeof(pbuf));
            pbuf.buffer = io_buf;
            pbuf.size = bytes;
            ssize_t r = p_read(stream, &pbuf);
            if (r < 0) {
                klog("c%u pal_stream_read(%u) failed=%zd -> resetting stream", cid, bytes, r);
                pal_close_stream(&stream);
                rsp.status = (int32_t)r;
                rsp.data_len = 0;
                if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
            } else {
                rsp.status = (int32_t)r;
                rsp.data_len = (uint32_t)r;
                if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
                if (r > 0 && write_full(fd, io_buf, (size_t)r) != 0) break;
            }
        } else {
            rsp.status = -ENOSYS;
            if (write_full(fd, &rsp, sizeof(rsp)) != 0) break;
        }
    }

    if (stream) {
        klog("c%u disconnected -> closing active %s stream", cid, is_input ? "IN" : "OUT");
        pal_close_stream(&stream);
    }
    free(io_buf);
    close(fd);
    return NULL;
}

int main(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;
    (void)envp;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);

    s_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    klog("opd2404_pald starting (pid=%d)", (int)getpid());

    void *ha = dlopen("libagm.so", RTLD_NOW | RTLD_GLOBAL);
    if (!ha) {
        klog("dlopen(libagm.so) failed: %s", dlerror());
        _exit(1);
    }
    void *hp = dlopen("libar-pal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hp) {
        klog("dlopen(libar-pal.so) failed: %s", dlerror());
        _exit(2);
    }

    fn_init_t a_init = (fn_init_t)dlsym(ha, "agm_init");
    fn_init_t p_init = (fn_init_t)dlsym(hp, "pal_init");
    p_open = (fn_pal_stream_open_t)dlsym(hp, "pal_stream_open");
    p_start = (fn_pal_stream_ctrl_t)dlsym(hp, "pal_stream_start");
    p_stop = (fn_pal_stream_ctrl_t)dlsym(hp, "pal_stream_stop");
    p_close = (fn_pal_stream_ctrl_t)dlsym(hp, "pal_stream_close");
    p_write = (fn_pal_stream_rw_t)dlsym(hp, "pal_stream_write");
    p_read = (fn_pal_stream_rw_t)dlsym(hp, "pal_stream_read");
    p_set_vol = (fn_pal_stream_set_volume_t)dlsym(hp, "pal_stream_set_volume");

    if (!a_init || !p_init || !p_open || !p_start || !p_stop || !p_close || !p_write || !p_read) {
        klog("missing PAL/AGM symbols!");
        _exit(3);
    }

    int arc = a_init();
    klog("agm_init() -> %d", arc);
    if (arc != 0) _exit(4);

    int prc = p_init();
    klog("pal_init() -> %d", prc);
    if (prc != 0) _exit(5);

    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) {
        klog("socket() failed: %d", errno);
        _exit(6);
    }
    unlink(OPD_PAL_SOCK_PATH);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, OPD_PAL_SOCK_PATH, sizeof(sa.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        klog("bind(%s) failed: %d", OPD_PAL_SOCK_PATH, errno);
        _exit(7);
    }
    chmod(OPD_PAL_SOCK_PATH, 0666);
    if (listen(srv, 16) != 0) {
        klog("listen() failed: %d", errno);
        _exit(8);
    }
    klog("READY listening on %s (6x aw882xx speaker + stereo mic)", OPD_PAL_SOCK_PATH);

    uint32_t next_id = 1;
    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(50000);
            continue;
        }
        struct client_ctx *ctx = (struct client_ctx *)malloc(sizeof(*ctx));
        if (!ctx) {
            close(cfd);
            continue;
        }
        ctx->fd = cfd;
        ctx->id = next_id++;
        pthread_t th;
        pthread_attr_t pattr;
        pthread_attr_init(&pattr);
        pthread_attr_setdetachstate(&pattr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &pattr, client_thread, ctx) != 0) {
            free(ctx);
            close(cfd);
        }
        pthread_attr_destroy(&pattr);
    }
    _exit(0);
}
