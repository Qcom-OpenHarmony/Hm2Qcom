/*
 * opd2404_audio_hal.c — Commercial HarmonyOS 7.0 Primary Audio HAL for OPD2404
 *
 * Loaded by QXS libaudio_primary_impl.z.so inside audio_host via:
 *   hw_get_module_by_class("audio", "primary", &mod)
 *   -> /vendor/lib64/hw/audio.primary.{opd2404,default,hisi}.so
 *
 * Implements the exact QXS audio_hw_device / audio_stream_out / audio_stream_in
 * binary layout (including Huawei's set_buffer_size at stream+112,
 * set_volume_with_ramp at stream_out+136, and read_with_ec at stream_in+136).
 *
 * Bridges 6-speaker playback & stereo microphone capture over /dev/opd_pal.sock
 * to the Bionic SM8650 AudioReach daemon (opd2404_pald), leaving Bluetooth
 * A2DP/SCO (libaudio_bluetooth_hdi_adapter_server.z.so) completely untouched.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ---- Android / QXS Audio HAL constants ---- */
#define HARDWARE_MODULE_TAG        0x48574D54U /* "HWMT" */
#define HARDWARE_DEVICE_TAG        0x48574454U /* "HWDT" */
#define AUDIO_DEVICE_API_VER_3_0   0x00000300U

#define AUDIO_FORMAT_PCM_16_BIT        0x01U
#define AUDIO_FORMAT_PCM_8_BIT         0x02U
#define AUDIO_FORMAT_PCM_32_BIT        0x03U
#define AUDIO_FORMAT_PCM_8_24_BIT      0x04U
#define AUDIO_FORMAT_PCM_FLOAT         0x05U
#define AUDIO_FORMAT_PCM_24_BIT_PACKED 0x06U

#define AUDIO_CHANNEL_OUT_MONO     0x01U
#define AUDIO_CHANNEL_OUT_STEREO   0x03U
#define AUDIO_CHANNEL_IN_MONO      0x10U
#define AUDIO_CHANNEL_IN_STEREO    0x0CU

#define AUDIO_DEVICE_OUT_SPEAKER   0x00000002U
#define AUDIO_DEVICE_IN_BUILTIN_MIC 0x80000004U

#define AUDIO_OUTPUT_FLAG_FAST     0x00000004U

/* ---- IPC protocol shared with opd2404_pald ---- */
#define OPD_PAL_SOCK_PATH "/dev/opd_pal.sock"
#define OPD_PAL_MAGIC     0x4F504441U
#define PAL_STREAM_LOW_LATENCY 1U
#define PAL_STREAM_DEEP_BUFFER 2U

enum opd_pal_cmd {
    OPD_CMD_PING     = 1,
    OPD_CMD_OPEN_OUT = 2,
    OPD_CMD_WRITE    = 3,
    OPD_CMD_SET_VOL  = 4,
    OPD_CMD_STANDBY  = 5,
    OPD_CMD_CLOSE    = 6,
    OPD_CMD_OPEN_IN  = 7,
    OPD_CMD_READ     = 8,
};

struct opd_pal_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t arg0;
    uint32_t arg1;
};

struct opd_pal_rsp {
    uint32_t magic;
    int32_t status;
    uint32_t data_len;
    uint32_t reserved;
};

/* ---- Exact QXS libaudio_primary_impl.z.so ABI structures ---- */
struct hw_module_t;
struct hw_device_t;

struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id, struct hw_device_t **device);
};

struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[25];
}; /* 248 bytes */

struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
}; /* 120 bytes */

struct audio_config {
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
    uint8_t offload_info[64];
    uint32_t frame_count;
};

struct audio_stream {
    uint32_t (*get_sample_rate)(const struct audio_stream *stream);              /* +0   */
    int (*set_sample_rate)(struct audio_stream *stream, uint32_t rate);          /* +8   */
    size_t (*get_buffer_size)(const struct audio_stream *stream);                /* +16  */
    uint32_t (*get_channels)(const struct audio_stream *stream);                 /* +24  */
    uint32_t (*get_format)(const struct audio_stream *stream);                   /* +32  */
    int (*set_format)(struct audio_stream *stream, uint32_t format);             /* +40  */
    int (*standby)(struct audio_stream *stream);                                 /* +48  */
    int (*dump)(const struct audio_stream *stream, int fd);                      /* +56  */
    uint32_t (*get_device)(const struct audio_stream *stream);                   /* +64  */
    int (*set_device)(struct audio_stream *stream, uint32_t device);             /* +72  */
    int (*add_audio_effect)(const struct audio_stream *stream, void *effect);    /* +80  */
    int (*remove_audio_effect)(const struct audio_stream *stream, void *effect); /* +88  */
    int (*set_parameters)(struct audio_stream *stream, const char *kv_pairs);    /* +96  */
    char *(*get_parameters)(const struct audio_stream *stream, const char *keys);/* +104 */
    int (*set_buffer_size)(struct audio_stream *stream, size_t size);            /* +112 (QXS) */
}; /* 120 bytes */

struct audio_stream_out {
    struct audio_stream common;                                                  /* +0..119 */
    uint32_t (*get_latency)(const struct audio_stream_out *stream);              /* +120 */
    int (*set_volume)(struct audio_stream_out *stream, float left, float right); /* +128 */
    int (*set_volume_with_ramp)(struct audio_stream_out *stream, float left,
                                float right, uint32_t duration_ms);              /* +136 (QXS) */
    ssize_t (*write)(struct audio_stream_out *stream, const void *buffer,
                     size_t bytes);                                              /* +144 */
    int (*get_render_position)(const struct audio_stream_out *stream,
                               uint32_t *dsp_frames);                            /* +152 */
    int (*get_next_write_timestamp)(const struct audio_stream_out *stream,
                                    int64_t *timestamp);                         /* +160 */
    int (*set_callback)(struct audio_stream_out *stream, void *cb, void *cookie);/* +168 */
    int (*pause)(struct audio_stream_out *stream);                               /* +176 */
    int (*resume)(struct audio_stream_out *stream);                              /* +184 */
    int (*drain)(struct audio_stream_out *stream, int type);                     /* +192 */
    int (*flush)(struct audio_stream_out *stream);                               /* +200 */
    int (*get_presentation_position)(const struct audio_stream_out *stream,
                                     uint64_t *frames, struct timespec *ts);     /* +208 */
    int (*start)(struct audio_stream_out *stream);                               /* +216 */
    int (*stop)(struct audio_stream_out *stream);                                /* +224 */
    int (*create_mmap_buffer)(struct audio_stream_out *stream, int32_t min_fr,
                              void *info);                                       /* +232 */
    int (*get_mmap_position)(struct audio_stream_out *stream, void *pos);        /* +240 */
}; /* 248 bytes */

struct audio_stream_in {
    struct audio_stream common;                                                  /* +0..119 */
    int (*set_gain)(struct audio_stream_in *stream, float gain);                 /* +120 */
    ssize_t (*read)(struct audio_stream_in *stream, void *buffer, size_t bytes); /* +128 */
    ssize_t (*read_with_ec)(struct audio_stream_in *stream, void *buf, size_t b,
                            void *ec_buf, size_t ec_b);                          /* +136 (QXS) */
    uint32_t (*get_input_frames_lost)(struct audio_stream_in *stream);           /* +144 */
    int (*get_capture_position)(const struct audio_stream_in *stream,
                                int64_t *frames, int64_t *time);                 /* +152 */
    int (*start)(struct audio_stream_in *stream);                                /* +160 */
    int (*stop)(struct audio_stream_in *stream);                                 /* +168 */
    int (*create_mmap_buffer)(struct audio_stream_in *stream, int32_t min_fr,
                              void *info);                                       /* +176 */
    int (*get_mmap_position)(struct audio_stream_in *stream, void *pos);         /* +184 */
    void *reserved_192;                                                          /* +192 */
    int (*set_preferred_mic_dir)(struct audio_stream_in *stream, int dir);       /* +200 */
    int (*set_preferred_mic_field)(struct audio_stream_in *stream, float zoom);  /* +208 */
}; /* 216 bytes */

struct audio_hw_device {
    struct hw_device_t common;                                                   /* +0..119 */
    uint32_t (*get_supported_devices)(const struct audio_hw_device *dev);        /* +120 */
    int (*init_check)(const struct audio_hw_device *dev);                        /* +128 */
    int (*set_voice_volume)(struct audio_hw_device *dev, float volume);          /* +136 */
    int (*set_master_volume)(struct audio_hw_device *dev, float volume);         /* +144 */
    int (*get_master_volume)(struct audio_hw_device *dev, float *volume);        /* +152 */
    int (*set_mode)(struct audio_hw_device *dev, int mode);                      /* +160 */
    int (*set_mic_mute)(struct audio_hw_device *dev, bool state);                /* +168 */
    int (*get_mic_mute)(const struct audio_hw_device *dev, bool *state);         /* +176 */
    int (*set_parameters)(struct audio_hw_device *dev, const char *kv_pairs);    /* +184 */
    char *(*get_parameters)(const struct audio_hw_device *dev, const char *keys);/* +192 */
    size_t (*get_input_buffer_size)(const struct audio_hw_device *dev,
                                    const struct audio_config *config);          /* +200 */
    int (*open_output_stream)(struct audio_hw_device *dev, int handle,
                              uint32_t devices, uint32_t flags,
                              struct audio_config *config,
                              struct audio_stream_out **stream_out,
                              const char *address);                              /* +208 */
    void (*close_output_stream)(struct audio_hw_device *dev,
                                struct audio_stream_out *stream_out);            /* +216 */
    int (*open_input_stream_deprecated)(void);                                   /* +224 */
    int (*dump)(const struct audio_hw_device *dev, int fd);                      /* +232 */
    int (*open_input_stream)(struct audio_hw_device *dev, int handle,
                             uint32_t devices, struct audio_config *config,
                             struct audio_stream_in **stream_in,
                             uint32_t flags, const char *address,
                             uint32_t source);                                   /* +240 */
    void (*close_input_stream)(struct audio_hw_device *dev,
                               struct audio_stream_in *stream_in);               /* +248 */
    int (*set_master_mute)(struct audio_hw_device *dev, bool mute);              /* +256 */
    int (*get_master_mute)(struct audio_hw_device *dev, bool *mute);             /* +264 */
    int (*create_audio_patch)(struct audio_hw_device *dev, unsigned int nsrc,
                              const void *src, unsigned int nsink,
                              const void *sink, int *handle);                    /* +272 */
    int (*release_audio_patch)(struct audio_hw_device *dev, int handle);         /* +280 */
    int (*get_audio_port)(struct audio_hw_device *dev, void *port);              /* +288 */
    int (*set_audio_port_config)(struct audio_hw_device *dev, const void *cfg);  /* +296 */
    void *extra_slots[8];                                                        /* +304..367 */
}; /* 368 bytes */

_Static_assert(sizeof(struct hw_module_t) == 248, "hw_module_t != 248");
_Static_assert(sizeof(struct hw_device_t) == 120, "hw_device_t != 120");
_Static_assert(offsetof(struct audio_stream, set_buffer_size) == 112, "set_buffer_size != 112");
_Static_assert(offsetof(struct audio_stream_out, write) == 144, "stream_out.write != 144");
_Static_assert(offsetof(struct audio_stream_out, stop) == 224, "stream_out.stop != 224");
_Static_assert(offsetof(struct audio_stream_in, read) == 128, "stream_in.read != 128");
_Static_assert(offsetof(struct audio_stream_in, stop) == 168, "stream_in.stop != 168");
_Static_assert(offsetof(struct audio_hw_device, open_output_stream) == 208, "open_output_stream != 208");
_Static_assert(offsetof(struct audio_hw_device, open_input_stream) == 240, "open_input_stream != 240");
_Static_assert(offsetof(struct audio_hw_device, set_audio_port_config) == 296, "set_audio_port_config != 296");

/* ---- Logging & Socket Helpers ---- */
static int s_kmsg_fd = -1;

static void klog(const char *fmt, ...) {
    if (s_kmsg_fd < 0) {
        s_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "[OPD_AUD] ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    if (s_kmsg_fd >= 0) (void)write(s_kmsg_fd, buf, (size_t)n);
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

static int pald_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, OPD_PAL_SOCK_PATH, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int pald_rpc(int *fd_ptr, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                    const void *tx_data, size_t tx_len,
                    void *rx_data, size_t rx_cap, uint32_t *rx_len_out) {
    if (!fd_ptr || *fd_ptr < 0) return -ENOTCONN;
    struct opd_pal_req req = { OPD_PAL_MAGIC, cmd, arg0, arg1 };
    int rc = write_full(*fd_ptr, &req, sizeof(req));
    if (rc == 0 && tx_data && tx_len > 0) {
        rc = write_full(*fd_ptr, tx_data, tx_len);
    }
    if (rc != 0) {
        close(*fd_ptr);
        *fd_ptr = -1;
        return rc;
    }
    struct opd_pal_rsp rsp;
    rc = read_full(*fd_ptr, &rsp, sizeof(rsp));
    if (rc != 0 || rsp.magic != OPD_PAL_MAGIC) {
        close(*fd_ptr);
        *fd_ptr = -1;
        return rc ? rc : -EPROTO;
    }
    if (rsp.data_len > 0) {
        if (!rx_data || rsp.data_len > rx_cap) {
            close(*fd_ptr);
            *fd_ptr = -1;
            return -EMSGSIZE;
        }
        rc = read_full(*fd_ptr, rx_data, rsp.data_len);
        if (rc != 0) {
            close(*fd_ptr);
            *fd_ptr = -1;
            return rc;
        }
    }
    if (rx_len_out) *rx_len_out = rsp.data_len;
    return rsp.status;
}

static uint32_t bytes_per_sample(uint32_t fmt) {
    switch (fmt) {
    case AUDIO_FORMAT_PCM_8_BIT:         return 1;
    case AUDIO_FORMAT_PCM_16_BIT:        return 2;
    case AUDIO_FORMAT_PCM_24_BIT_PACKED: return 3;
    case AUDIO_FORMAT_PCM_32_BIT:
    case AUDIO_FORMAT_PCM_8_24_BIT:
    case AUDIO_FORMAT_PCM_FLOAT:         return 4;
    default:                             return 2;
    }
}

static uint32_t out_channels_from_mask(uint32_t mask) {
    uint32_t c = (uint32_t)__builtin_popcount(mask);
    return (c >= 1 && c <= 8) ? c : 2;
}

static uint32_t in_channels_from_mask(uint32_t mask) {
    if (mask == AUDIO_CHANNEL_IN_MONO) return 1;
    if (mask == AUDIO_CHANNEL_IN_STEREO) return 2;
    uint32_t c = (uint32_t)__builtin_popcount(mask & 0x3FFFFFFFU);
    return (c == 1) ? 1 : 2;
}

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static void sleep_frames(uint64_t frames, uint32_t rate) {
    if (!frames || !rate) return;
    uint64_t us = (frames * 1000000ULL) / rate;
    if (us > 200000ULL) us = 200000ULL;
    usleep((useconds_t)us);
}

/* ---- Device & Stream private structs ---- */
struct opd_audio_dev {
    struct audio_hw_device hw;
    pthread_mutex_t lock;
    float master_vol;
    bool master_mute;
    bool mic_mute;
    int mode;
    int next_patch_handle;
};

struct opd_stream_out {
    struct audio_stream_out stream;
    struct opd_audio_dev *dev;
    pthread_mutex_t lock;
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t channels;
    uint32_t format;
    uint32_t flags;
    uint32_t device;
    size_t buffer_size;
    float vol_l;
    float vol_r;
    uint64_t frames_written;
    struct timespec last_ts;
    int sock_fd;
    bool pal_active;
    uint32_t silent_frames;
    int16_t *conv_buf;
    size_t conv_cap_samples;
    uint64_t write_calls;
};

struct opd_stream_in {
    struct audio_stream_in stream;
    struct opd_audio_dev *dev;
    pthread_mutex_t lock;
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t channels;
    uint32_t format;
    uint32_t device;
    size_t buffer_size;
    int64_t frames_read;
    int sock_fd;
    bool pal_active;
    int16_t *raw_buf;
    size_t raw_cap_bytes;
};

/* ---- Output Stream Implementation ---- */
static uint32_t out_get_sample_rate(const struct audio_stream *s) {
    return ((const struct opd_stream_out *)s)->sample_rate;
}
static int out_set_sample_rate(struct audio_stream *s, uint32_t rate) {
    (void)s; (void)rate; return 0;
}
static size_t out_get_buffer_size(const struct audio_stream *s) {
    return ((const struct opd_stream_out *)s)->buffer_size;
}
static uint32_t out_get_channels(const struct audio_stream *s) {
    return ((const struct opd_stream_out *)s)->channel_mask;
}
static uint32_t out_get_format(const struct audio_stream *s) {
    return ((const struct opd_stream_out *)s)->format;
}
static int out_set_format(struct audio_stream *s, uint32_t format) {
    (void)s; (void)format; return 0;
}
static int out_set_buffer_size(struct audio_stream *s, size_t size) {
    struct opd_stream_out *out = (struct opd_stream_out *)s;
    if (size >= 256 && size <= 131072) out->buffer_size = size;
    return 0;
}
static int out_dump(const struct audio_stream *s, int fd) {
    (void)s; (void)fd; return 0;
}
static uint32_t out_get_device(const struct audio_stream *s) {
    return ((const struct opd_stream_out *)s)->device;
}
static int out_set_device(struct audio_stream *s, uint32_t device) {
    ((struct opd_stream_out *)s)->device = device;
    return 0;
}
static int out_effect_noop(const struct audio_stream *s, void *e) {
    (void)s; (void)e; return 0;
}
static int out_set_parameters(struct audio_stream *s, const char *kv) {
    (void)s; (void)kv; return 0;
}
static char *out_get_parameters(const struct audio_stream *s, const char *keys) {
    (void)s; (void)keys; return strdup("");
}

static void out_send_vol_locked(struct opd_stream_out *out) {
    if (out->sock_fd < 0) return;
    float mv = out->dev->master_mute ? 0.0f : out->dev->master_vol;
    float l = out->vol_l * mv;
    float r = out->vol_r * mv;
    uint32_t bl = 0, br = 0;
    memcpy(&bl, &l, sizeof(float));
    memcpy(&br, &r, sizeof(float));
    (void)pald_rpc(&out->sock_fd, OPD_CMD_SET_VOL, bl, br, NULL, 0, NULL, 0, NULL);
}

static int out_standby_locked(struct opd_stream_out *out) {
    if (out->sock_fd >= 0 && out->pal_active) {
        (void)pald_rpc(&out->sock_fd, OPD_CMD_STANDBY, 0, 0, NULL, 0, NULL, 0, NULL);
        out->pal_active = false;
    }
    out->silent_frames = 0;
    return 0;
}

static int out_standby(struct audio_stream *s) {
    struct opd_stream_out *out = (struct opd_stream_out *)s;
    pthread_mutex_lock(&out->lock);
    int rc = out_standby_locked(out);
    pthread_mutex_unlock(&out->lock);
    return rc;
}

static uint32_t out_get_latency(const struct audio_stream_out *s) {
    const struct opd_stream_out *out = (const struct opd_stream_out *)s;
    return (out->flags & AUDIO_OUTPUT_FLAG_FAST) ? 20U : 40U;
}

static int out_set_volume(struct audio_stream_out *s, float left, float right) {
    struct opd_stream_out *out = (struct opd_stream_out *)s;
    pthread_mutex_lock(&out->lock);
    out->vol_l = left;
    out->vol_r = right;
    out_send_vol_locked(out);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_set_volume_with_ramp(struct audio_stream_out *s, float left, float right, uint32_t dur_ms) {
    (void)dur_ms;
    return out_set_volume(s, left, right);
}

/* Convert input PCM (S16_LE / S32_LE / S24 / FLOAT, mono or stereo) to stereo S16_LE for PAL.
 * Returns true if the buffer contains any non-zero audio sample. */
static bool convert_to_stereo_s16(struct opd_stream_out *out, const void *src,
                                  size_t frames, int16_t **dst_out) {
    size_t need = frames * 2;
    if (need > out->conv_cap_samples) {
        int16_t *nb = (int16_t *)realloc(out->conv_buf, need * sizeof(int16_t));
        if (!nb) return false;
        out->conv_buf = nb;
        out->conv_cap_samples = need;
    }
    int16_t *dst = out->conv_buf;
    uint32_t ch = out->channels;
    bool nonzero = false;

    if (out->format == AUDIO_FORMAT_PCM_16_BIT) {
        const int16_t *in = (const int16_t *)src;
        if (ch == 2) {
            memcpy(dst, in, frames * 4);
            for (size_t i = 0; i < need; i++) {
                if (dst[i] != 0) { nonzero = true; break; }
            }
        } else {
            for (size_t i = 0; i < frames; i++) {
                int16_t v = in[i * ch];
                dst[2 * i] = v;
                dst[2 * i + 1] = v;
                if (v != 0) nonzero = true;
            }
        }
    } else if (out->format == AUDIO_FORMAT_PCM_32_BIT || out->format == AUDIO_FORMAT_PCM_8_24_BIT) {
        const int32_t *in = (const int32_t *)src;
        int shift = (out->format == AUDIO_FORMAT_PCM_32_BIT) ? 16 : 8;
        for (size_t i = 0; i < frames; i++) {
            int32_t l32 = in[i * ch] >> shift;
            int32_t r32 = (ch >= 2) ? (in[i * ch + 1] >> shift) : l32;
            if (l32 > 32767) l32 = 32767; else if (l32 < -32768) l32 = -32768;
            if (r32 > 32767) r32 = 32767; else if (r32 < -32768) r32 = -32768;
            dst[2 * i] = (int16_t)l32;
            dst[2 * i + 1] = (int16_t)r32;
            if ((l32 | r32) != 0) nonzero = true;
        }
    } else if (out->format == AUDIO_FORMAT_PCM_24_BIT_PACKED) {
        const uint8_t *in = (const uint8_t *)src;
        for (size_t i = 0; i < frames; i++) {
            const uint8_t *p = in + i * ch * 3;
            int16_t l = (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8));
            int16_t r = (ch >= 2) ? (int16_t)((uint16_t)p[4] | ((uint16_t)p[5] << 8)) : l;
            dst[2 * i] = l;
            dst[2 * i + 1] = r;
            if ((l | r) != 0) nonzero = true;
        }
    } else if (out->format == AUDIO_FORMAT_PCM_FLOAT) {
        const float *in = (const float *)src;
        for (size_t i = 0; i < frames; i++) {
            float fl = in[i * ch];
            float fr = (ch >= 2) ? in[i * ch + 1] : fl;
            if (fl > 1.0f) fl = 1.0f; else if (fl < -1.0f) fl = -1.0f;
            if (fr > 1.0f) fr = 1.0f; else if (fr < -1.0f) fr = -1.0f;
            int16_t l = (int16_t)(fl * 32767.0f);
            int16_t r = (int16_t)(fr * 32767.0f);
            dst[2 * i] = l;
            dst[2 * i + 1] = r;
            if ((l | r) != 0) nonzero = true;
        }
    } else {
        memset(dst, 0, need * sizeof(int16_t));
    }

    *dst_out = dst;
    return nonzero;
}

static bool out_ensure_connected_locked(struct opd_stream_out *out) {
    if (out->sock_fd >= 0) return true;
    int fd = pald_connect();
    if (fd < 0) return false;
    out->sock_fd = fd;
    uint32_t stype = (out->flags & AUDIO_OUTPUT_FLAG_FAST) ? PAL_STREAM_LOW_LATENCY : PAL_STREAM_LOW_LATENCY;
    int rc = pald_rpc(&out->sock_fd, OPD_CMD_OPEN_OUT, out->sample_rate, stype,
                      NULL, 0, NULL, 0, NULL);
    if (rc != 0) {
        if (out->sock_fd >= 0) { close(out->sock_fd); out->sock_fd = -1; }
        return false;
    }
    out_send_vol_locked(out);
    return true;
}

static ssize_t out_write(struct audio_stream_out *s, const void *buffer, size_t bytes) {
    struct opd_stream_out *out = (struct opd_stream_out *)s;
    if (!buffer || bytes == 0) return 0;

    uint32_t frame_bytes = bytes_per_sample(out->format) * out->channels;
    if (frame_bytes == 0) frame_bytes = 4;
    size_t frames = bytes / frame_bytes;
    if (frames == 0) return (ssize_t)bytes;

    pthread_mutex_lock(&out->lock);
    out->write_calls++;

    int16_t *pcm16 = NULL;
    bool nonzero = convert_to_stereo_s16(out, buffer, frames, &pcm16);

    /* Keep amps asleep during render_in_idle_state silence bursts; auto-standby after 3s silence */
    if (!nonzero) {
        if (!out->pal_active) {
            out->frames_written += frames;
            clock_gettime(CLOCK_MONOTONIC, &out->last_ts);
            pthread_mutex_unlock(&out->lock);
            sleep_frames(frames, out->sample_rate);
            return (ssize_t)bytes;
        }
        out->silent_frames += (uint32_t)frames;
        if (out->silent_frames >= out->sample_rate * 3U) {
            out_standby_locked(out);
            out->frames_written += frames;
            clock_gettime(CLOCK_MONOTONIC, &out->last_ts);
            pthread_mutex_unlock(&out->lock);
            sleep_frames(frames, out->sample_rate);
            return (ssize_t)bytes;
        }
    } else {
        out->silent_frames = 0;
    }

    bool sent = false;
    if (pcm16 && out_ensure_connected_locked(out)) {
        size_t pcm_bytes = frames * 4;
        int rc = pald_rpc(&out->sock_fd, OPD_CMD_WRITE, (uint32_t)pcm_bytes, 0,
                          pcm16, pcm_bytes, NULL, 0, NULL);
        if (rc >= 0) {
            out->pal_active = true;
            sent = true;
        } else {
            out->pal_active = false;
            klog("out_write pald_rpc err=%d (calls=%llu)", rc, (unsigned long long)out->write_calls);
        }
    }

    out->frames_written += frames;
    clock_gettime(CLOCK_MONOTONIC, &out->last_ts);
    pthread_mutex_unlock(&out->lock);

    if (!sent) {
        sleep_frames(frames, out->sample_rate);
    }
    return (ssize_t)bytes;
}

static int out_get_render_position(const struct audio_stream_out *s, uint32_t *dsp_frames) {
    const struct opd_stream_out *out = (const struct opd_stream_out *)s;
    if (dsp_frames) *dsp_frames = (uint32_t)(out->frames_written & 0xFFFFFFFFULL);
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *s, int64_t *timestamp) {
    (void)s;
    if (timestamp) *timestamp = mono_ns();
    return 0;
}

static int out_set_callback(struct audio_stream_out *s, void *cb, void *cookie) {
    (void)s; (void)cb; (void)cookie; return 0;
}
static int out_pause(struct audio_stream_out *s) {
    return out_standby((struct audio_stream *)s);
}
static int out_resume(struct audio_stream_out *s) {
    (void)s; return 0;
}
static int out_drain(struct audio_stream_out *s, int type) {
    (void)s; (void)type; return 0;
}
static int out_flush(struct audio_stream_out *s) {
    return out_standby((struct audio_stream *)s);
}
static int out_get_presentation_position(const struct audio_stream_out *s,
                                         uint64_t *frames, struct timespec *ts) {
    struct opd_stream_out *out = (struct opd_stream_out *)s;
    pthread_mutex_lock(&out->lock);
    if (frames) *frames = out->frames_written;
    if (ts) {
        if (out->last_ts.tv_sec == 0 && out->last_ts.tv_nsec == 0) {
            clock_gettime(CLOCK_MONOTONIC, ts);
        } else {
            *ts = out->last_ts;
        }
    }
    pthread_mutex_unlock(&out->lock);
    return 0;
}
static int out_start(struct audio_stream_out *s) {
    (void)s; return 0;
}
static int out_stop(struct audio_stream_out *s) {
    return out_standby((struct audio_stream *)s);
}

/* ---- Input Stream Implementation (Builtin Stereo Mic) ---- */
static uint32_t in_get_sample_rate(const struct audio_stream *s) {
    return ((const struct opd_stream_in *)s)->sample_rate;
}
static int in_set_sample_rate(struct audio_stream *s, uint32_t rate) {
    (void)s; (void)rate; return 0;
}
static size_t in_get_buffer_size(const struct audio_stream *s) {
    return ((const struct opd_stream_in *)s)->buffer_size;
}
static uint32_t in_get_channels(const struct audio_stream *s) {
    return ((const struct opd_stream_in *)s)->channel_mask;
}
static uint32_t in_get_format(const struct audio_stream *s) {
    return ((const struct opd_stream_in *)s)->format;
}
static int in_set_format(struct audio_stream *s, uint32_t fmt) {
    (void)s; (void)fmt; return 0;
}
static int in_set_buffer_size(struct audio_stream *s, size_t size) {
    struct opd_stream_in *in = (struct opd_stream_in *)s;
    if (size >= 160 && size <= 131072) in->buffer_size = size;
    return 0;
}
static int in_standby_locked(struct opd_stream_in *in) {
    if (in->sock_fd >= 0 && in->pal_active) {
        (void)pald_rpc(&in->sock_fd, OPD_CMD_STANDBY, 0, 0, NULL, 0, NULL, 0, NULL);
        in->pal_active = false;
    }
    return 0;
}
static int in_standby(struct audio_stream *s) {
    struct opd_stream_in *in = (struct opd_stream_in *)s;
    pthread_mutex_lock(&in->lock);
    int rc = in_standby_locked(in);
    pthread_mutex_unlock(&in->lock);
    return rc;
}
static uint32_t in_get_device(const struct audio_stream *s) {
    return ((const struct opd_stream_in *)s)->device;
}
static int in_set_device(struct audio_stream *s, uint32_t dev) {
    ((struct opd_stream_in *)s)->device = dev; return 0;
}
static int in_set_gain(struct audio_stream_in *s, float gain) {
    (void)s; (void)gain; return 0;
}
static uint32_t in_get_input_frames_lost(struct audio_stream_in *s) {
    (void)s; return 0;
}
static int in_get_capture_position(const struct audio_stream_in *s, int64_t *frames, int64_t *time) {
    const struct opd_stream_in *in = (const struct opd_stream_in *)s;
    if (frames) *frames = in->frames_read;
    if (time) *time = mono_ns();
    return 0;
}
static int in_start(struct audio_stream_in *s) { (void)s; return 0; }
static int in_stop(struct audio_stream_in *s) { return in_standby((struct audio_stream *)s); }

static bool in_ensure_connected_locked(struct opd_stream_in *in) {
    if (in->sock_fd >= 0) return true;
    int fd = pald_connect();
    if (fd < 0) return false;
    in->sock_fd = fd;
    /* Always capture at 48kHz stereo S16_LE from PAL and decimate/downmix if client wants 16kHz/mono */
    int rc = pald_rpc(&in->sock_fd, OPD_CMD_OPEN_IN, 48000, 0, NULL, 0, NULL, 0, NULL);
    if (rc != 0) {
        if (in->sock_fd >= 0) { close(in->sock_fd); in->sock_fd = -1; }
        return false;
    }
    return true;
}

static ssize_t in_read(struct audio_stream_in *s, void *buffer, size_t bytes) {
    struct opd_stream_in *in = (struct opd_stream_in *)s;
    if (!buffer || bytes == 0) return 0;
    uint32_t frame_bytes = bytes_per_sample(in->format) * in->channels;
    if (frame_bytes == 0) frame_bytes = 4;
    size_t out_frames = bytes / frame_bytes;
    if (out_frames == 0) { memset(buffer, 0, bytes); return (ssize_t)bytes; }

    /* Compute 48kHz stereo S16_LE bytes needed from PAL */
    uint32_t ratio = (in->sample_rate == 16000) ? 3U : 1U;
    size_t raw_frames = out_frames * ratio;
    size_t raw_bytes = raw_frames * 4U;

    pthread_mutex_lock(&in->lock);
    if (raw_bytes > in->raw_cap_bytes) {
        int16_t *nb = (int16_t *)realloc(in->raw_buf, raw_bytes);
        if (!nb) {
            pthread_mutex_unlock(&in->lock);
            memset(buffer, 0, bytes);
            sleep_frames(out_frames, in->sample_rate);
            return (ssize_t)bytes;
        }
        in->raw_buf = nb;
        in->raw_cap_bytes = raw_bytes;
    }

    bool ok = false;
    uint32_t got_len = 0;
    if (in_ensure_connected_locked(in)) {
        int rc = pald_rpc(&in->sock_fd, OPD_CMD_READ, (uint32_t)raw_bytes, 0,
                          NULL, 0, in->raw_buf, raw_bytes, &got_len);
        if (rc >= 0 && got_len == raw_bytes) {
            in->pal_active = true;
            ok = true;
        } else {
            in->pal_active = false;
        }
    }

    if (ok && !in->dev->mic_mute && in->format == AUDIO_FORMAT_PCM_16_BIT) {
        int16_t *dst = (int16_t *)buffer;
        const int16_t *src = in->raw_buf;
        if (ratio == 1 && in->channels == 2) {
            memcpy(dst, src, out_frames * 4);
        } else {
            for (size_t i = 0; i < out_frames; i++) {
                int32_t l = 0, r = 0;
                for (uint32_t k = 0; k < ratio; k++) {
                    l += src[(i * ratio + k) * 2];
                    r += src[(i * ratio + k) * 2 + 1];
                }
                l /= (int32_t)ratio;
                r /= (int32_t)ratio;
                if (in->channels == 1) {
                    dst[i] = (int16_t)((l + r) / 2);
                } else {
                    dst[2 * i] = (int16_t)l;
                    dst[2 * i + 1] = (int16_t)r;
                }
            }
        }
    } else {
        memset(buffer, 0, bytes);
    }

    in->frames_read += (int64_t)out_frames;
    pthread_mutex_unlock(&in->lock);

    if (!ok) {
        sleep_frames(out_frames, in->sample_rate);
    }
    return (ssize_t)bytes;
}

static ssize_t in_read_with_ec(struct audio_stream_in *s, void *buf, size_t b,
                               void *ec_buf, size_t ec_b) {
    if (ec_buf && ec_b > 0) memset(ec_buf, 0, ec_b);
    return in_read(s, buf, b);
}

/* ---- audio_hw_device Implementation ---- */
static uint32_t adev_get_supported_devices(const struct audio_hw_device *dev) {
    (void)dev;
    return AUDIO_DEVICE_OUT_SPEAKER | AUDIO_DEVICE_IN_BUILTIN_MIC;
}
static int adev_init_check(const struct audio_hw_device *dev) {
    (void)dev; return 0;
}
static int adev_set_voice_volume(struct audio_hw_device *dev, float v) {
    (void)dev; (void)v; return 0;
}
static int adev_set_master_volume(struct audio_hw_device *dev, float v) {
    struct opd_audio_dev *d = (struct opd_audio_dev *)dev;
    pthread_mutex_lock(&d->lock);
    d->master_vol = v;
    pthread_mutex_unlock(&d->lock);
    return 0;
}
static int adev_get_master_volume(struct audio_hw_device *dev, float *v) {
    struct opd_audio_dev *d = (struct opd_audio_dev *)dev;
    if (v) *v = d->master_vol;
    return 0;
}
static int adev_set_mode(struct audio_hw_device *dev, int mode) {
    ((struct opd_audio_dev *)dev)->mode = mode;
    return 0;
}
static int adev_set_mic_mute(struct audio_hw_device *dev, bool state) {
    ((struct opd_audio_dev *)dev)->mic_mute = state;
    return 0;
}
static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state) {
    if (state) *state = ((const struct opd_audio_dev *)dev)->mic_mute;
    return 0;
}
static int adev_set_master_mute(struct audio_hw_device *dev, bool mute) {
    ((struct opd_audio_dev *)dev)->master_mute = mute;
    return 0;
}
static int adev_get_master_mute(struct audio_hw_device *dev, bool *mute) {
    if (mute) *mute = ((const struct opd_audio_dev *)dev)->master_mute;
    return 0;
}
static int adev_set_parameters(struct audio_hw_device *dev, const char *kv) {
    (void)dev; (void)kv; return 0;
}
static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys) {
    (void)dev; (void)keys; return strdup("");
}
static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev,
                                         const struct audio_config *config) {
    (void)dev;
    uint32_t rate = (config && config->sample_rate) ? config->sample_rate : 48000;
    uint32_t ch = (config && config->channel_mask) ? in_channels_from_mask(config->channel_mask) : 2;
    uint32_t bps = (config && config->format) ? bytes_per_sample(config->format) : 2;
    return (size_t)((rate / 50U) * ch * bps); /* 20ms */
}
static int adev_dump(const struct audio_hw_device *dev, int fd) {
    (void)dev; (void)fd; return 0;
}
static int adev_create_audio_patch(struct audio_hw_device *dev, unsigned int nsrc,
                                   const void *src, unsigned int nsink,
                                   const void *sink, int *handle) {
    (void)nsrc; (void)src; (void)nsink; (void)sink;
    struct opd_audio_dev *d = (struct opd_audio_dev *)dev;
    pthread_mutex_lock(&d->lock);
    int h = ++d->next_patch_handle;
    pthread_mutex_unlock(&d->lock);
    if (handle) *handle = h;
    return 0;
}
static int adev_release_audio_patch(struct audio_hw_device *dev, int handle) {
    (void)dev; (void)handle; return 0;
}
static int adev_get_audio_port(struct audio_hw_device *dev, void *port) {
    (void)dev; (void)port; return 0;
}
static int adev_set_audio_port_config(struct audio_hw_device *dev, const void *cfg) {
    (void)dev; (void)cfg; return 0;
}

static int adev_open_output_stream(struct audio_hw_device *dev, int handle,
                                   uint32_t devices, uint32_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out,
                                   const char *address) {
    (void)handle; (void)address;
    if (!stream_out) return -EINVAL;
    struct opd_stream_out *out = (struct opd_stream_out *)calloc(1, sizeof(*out));
    if (!out) return -ENOMEM;

    pthread_mutex_init(&out->lock, NULL);
    out->dev = (struct opd_audio_dev *)dev;
    out->sample_rate = (config && config->sample_rate) ? config->sample_rate : 48000;
    out->channel_mask = (config && config->channel_mask) ? config->channel_mask : AUDIO_CHANNEL_OUT_STEREO;
    out->channels = out_channels_from_mask(out->channel_mask);
    out->format = (config && config->format) ? config->format : AUDIO_FORMAT_PCM_16_BIT;
    out->flags = flags;
    out->device = devices ? devices : AUDIO_DEVICE_OUT_SPEAKER;
    out->buffer_size = (size_t)((out->sample_rate / 50U) * out->channels * bytes_per_sample(out->format));
    out->vol_l = 1.0f;
    out->vol_r = 1.0f;
    out->sock_fd = -1;

    if (config) {
        config->sample_rate = out->sample_rate;
        config->channel_mask = out->channel_mask;
        config->format = out->format;
    }

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.get_device = out_get_device;
    out->stream.common.set_device = out_set_device;
    out->stream.common.add_audio_effect = out_effect_noop;
    out->stream.common.remove_audio_effect = out_effect_noop;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.set_buffer_size = out_set_buffer_size;

    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.set_volume_with_ramp = out_set_volume_with_ramp;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    out->stream.set_callback = out_set_callback;
    out->stream.pause = out_pause;
    out->stream.resume = out_resume;
    out->stream.drain = out_drain;
    out->stream.flush = out_flush;
    out->stream.get_presentation_position = out_get_presentation_position;
    out->stream.start = out_start;
    out->stream.stop = out_stop;

    *stream_out = &out->stream;
    klog("open_output_stream dev=0x%x flags=0x%x rate=%u ch=%u fmt=0x%x buf=%zu",
         out->device, out->flags, out->sample_rate, out->channels, out->format, out->buffer_size);
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev, struct audio_stream_out *stream_out) {
    (void)dev;
    if (!stream_out) return;
    struct opd_stream_out *out = (struct opd_stream_out *)stream_out;
    pthread_mutex_lock(&out->lock);
    if (out->sock_fd >= 0) {
        (void)pald_rpc(&out->sock_fd, OPD_CMD_CLOSE, 0, 0, NULL, 0, NULL, 0, NULL);
        if (out->sock_fd >= 0) { close(out->sock_fd); out->sock_fd = -1; }
    }
    free(out->conv_buf);
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_destroy(&out->lock);
    free(out);
}

static int adev_open_input_stream(struct audio_hw_device *dev, int handle,
                                  uint32_t devices, struct audio_config *config,
                                  struct audio_stream_in **stream_in,
                                  uint32_t flags, const char *address, uint32_t source) {
    (void)handle; (void)flags; (void)address; (void)source;
    if (!stream_in) return -EINVAL;
    struct opd_stream_in *in = (struct opd_stream_in *)calloc(1, sizeof(*in));
    if (!in) return -ENOMEM;

    pthread_mutex_init(&in->lock, NULL);
    in->dev = (struct opd_audio_dev *)dev;
    in->sample_rate = (config && config->sample_rate) ? config->sample_rate : 48000;
    in->channel_mask = (config && config->channel_mask) ? config->channel_mask : AUDIO_CHANNEL_IN_STEREO;
    in->channels = in_channels_from_mask(in->channel_mask);
    in->format = (config && config->format) ? config->format : AUDIO_FORMAT_PCM_16_BIT;
    in->device = devices ? devices : AUDIO_DEVICE_IN_BUILTIN_MIC;
    in->buffer_size = (size_t)((in->sample_rate / 50U) * in->channels * bytes_per_sample(in->format));
    in->sock_fd = -1;

    if (config) {
        config->sample_rate = in->sample_rate;
        config->channel_mask = in->channel_mask;
        config->format = in->format;
    }

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = out_dump;
    in->stream.common.get_device = in_get_device;
    in->stream.common.set_device = in_set_device;
    in->stream.common.add_audio_effect = out_effect_noop;
    in->stream.common.remove_audio_effect = out_effect_noop;
    in->stream.common.set_parameters = out_set_parameters;
    in->stream.common.get_parameters = out_get_parameters;
    in->stream.common.set_buffer_size = in_set_buffer_size;

    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.read_with_ec = in_read_with_ec;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;
    in->stream.get_capture_position = in_get_capture_position;
    in->stream.start = in_start;
    in->stream.stop = in_stop;

    *stream_in = &in->stream;
    klog("open_input_stream dev=0x%x rate=%u ch=%u fmt=0x%x buf=%zu",
         in->device, in->sample_rate, in->channels, in->format, in->buffer_size);
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev, struct audio_stream_in *stream_in) {
    (void)dev;
    if (!stream_in) return;
    struct opd_stream_in *in = (struct opd_stream_in *)stream_in;
    pthread_mutex_lock(&in->lock);
    if (in->sock_fd >= 0) {
        (void)pald_rpc(&in->sock_fd, OPD_CMD_CLOSE, 0, 0, NULL, 0, NULL, 0, NULL);
        if (in->sock_fd >= 0) { close(in->sock_fd); in->sock_fd = -1; }
    }
    free(in->raw_buf);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

static int adev_close(struct hw_device_t *device) {
    struct opd_audio_dev *d = (struct opd_audio_dev *)device;
    if (d) {
        pthread_mutex_destroy(&d->lock);
        free(d);
    }
    return 0;
}

static int adev_open(const struct hw_module_t *module, const char *name, struct hw_device_t **device) {
    if (!name || strcmp(name, "audio_hw_if") != 0 || !device) {
        return -EINVAL;
    }
    struct opd_audio_dev *d = (struct opd_audio_dev *)calloc(1, sizeof(*d));
    if (!d) return -ENOMEM;

    pthread_mutex_init(&d->lock, NULL);
    d->master_vol = 1.0f;
    d->next_patch_handle = 100;

    d->hw.common.tag = HARDWARE_DEVICE_TAG;
    d->hw.common.version = AUDIO_DEVICE_API_VER_3_0;
    d->hw.common.module = (struct hw_module_t *)module;
    d->hw.common.close = adev_close;

    d->hw.get_supported_devices = adev_get_supported_devices;
    d->hw.init_check = adev_init_check;
    d->hw.set_voice_volume = adev_set_voice_volume;
    d->hw.set_master_volume = adev_set_master_volume;
    d->hw.get_master_volume = adev_get_master_volume;
    d->hw.set_mode = adev_set_mode;
    d->hw.set_mic_mute = adev_set_mic_mute;
    d->hw.get_mic_mute = adev_get_mic_mute;
    d->hw.set_parameters = adev_set_parameters;
    d->hw.get_parameters = adev_get_parameters;
    d->hw.get_input_buffer_size = adev_get_input_buffer_size;
    d->hw.open_output_stream = adev_open_output_stream;
    d->hw.close_output_stream = adev_close_output_stream;
    d->hw.dump = adev_dump;
    d->hw.open_input_stream = adev_open_input_stream;
    d->hw.close_input_stream = adev_close_input_stream;
    d->hw.set_master_mute = adev_set_master_mute;
    d->hw.get_master_mute = adev_get_master_mute;
    d->hw.create_audio_patch = adev_create_audio_patch;
    d->hw.release_audio_patch = adev_release_audio_patch;
    d->hw.get_audio_port = adev_get_audio_port;
    d->hw.set_audio_port_config = adev_set_audio_port_config;

    *device = &d->hw.common;
    klog("adev_open(audio_hw_if) OK — OPD2404 SM8650 PAL bridge");
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = adev_open,
};

__attribute__((visibility("default")))
struct hw_module_t HMI = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = 0,
    .id = "audio",
    .name = "OPD2404 SM8650 AudioReach Primary HAL",
    .author = "OPD2404-OpenHarmony",
    .methods = &hal_module_methods,
};
