// Minimal Android Bionic liblog.so shim for OPD2404 Bionic runtime (/vendor/bionic).
// Exports LIBLOG / LIBLOG_M / LIBLOG_R versioned symbols used by sscrpcd,
// libadsprpc, libbase, libcutils, libutils, libar-pal, and libagm.
//
// Default behavior: logs only ERROR/FATAL (prio >= 6) to /dev/kmsg with
// "[OPD_BIONIC]" prefix to avoid dmesg noise. Set OPD_BIONIC_LOG_FILE=<path>
// to capture full priority >= 3 logs during bring-up/debugging.
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct __android_log_message {
    size_t struct_size;
    int32_t buffer_id;
    int32_t priority;
    const char *tag;
    const char *file;
    uint32_t line;
    const char *message;
};

typedef void (*__android_logger_function)(const struct __android_log_message *);
typedef void (*__android_aborter_function)(const char *);

static int g_min_prio = 6; // ANDROID_LOG_ERROR
static int g_kmsg_fd = -2;
static int g_file_fd = -2;
static __android_logger_function g_logger = NULL;
static __android_aborter_function g_aborter = NULL;

static int get_log_fd(int prio) {
    if (g_file_fd == -2) {
        const char *p = getenv("OPD_BIONIC_LOG_FILE");
        if (p && *p) {
            g_file_fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        } else {
            g_file_fd = -1;
        }
    }
    if (g_file_fd >= 0) return g_file_fd;
    if (prio < g_min_prio) return -1;
    if (g_kmsg_fd == -2) {
        g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    return g_kmsg_fd;
}

static void emit_line(int prio, const char *tag, const char *msg) {
    int fd = get_log_fd(prio);
    if (fd < 0) return;
    char out[512];
    int n = snprintf(out, sizeof(out), "[OPD_BIONIC][P%d][%s] %s\n",
                     prio, tag ? tag : "-", msg ? msg : "");
    if (n <= 0) return;
    if ((size_t)n >= sizeof(out)) {
        n = (int)sizeof(out) - 1;
        out[n - 1] = '\n';
    }
    (void)write(fd, out, (size_t)n);
}

int __android_log_write(int prio, const char *tag, const char *text) {
    emit_line(prio, tag, text);
    return 0;
}

int __android_log_buf_write(int bufID, int prio, const char *tag, const char *text) {
    (void)bufID;
    emit_line(prio, tag, text);
    return 0;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    if (get_log_fd(prio) < 0) return 0;
    char buf[448];
    vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    emit_line(prio, tag, buf);
    return 0;
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    if (get_log_fd(prio) < 0) return 0;
    va_list ap;
    va_start(ap, fmt);
    int r = __android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

int __android_log_buf_print(int bufID, int prio, const char *tag, const char *fmt, ...) {
    (void)bufID;
    if (get_log_fd(prio) < 0) return 0;
    va_list ap;
    va_start(ap, fmt);
    int r = __android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

void __android_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
    char buf[448] = {0};
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
    }
    emit_line(7, tag ? tag : "ASSERT", buf[0] ? buf : (cond ? cond : "assert"));
    if (g_aborter) g_aborter(buf);
    abort();
}

int __android_log_is_loggable(int prio, const char *tag, int default_prio) {
    (void)tag;
    (void)default_prio;
    return (g_file_fd >= 0) ? (prio >= 3) : (prio >= g_min_prio);
}

int __android_log_is_loggable_len(int prio, const char *tag, size_t len, int default_prio) {
    (void)len;
    return __android_log_is_loggable(prio, tag, default_prio);
}

int __android_log_error_write(int tag, const char *subTag, int32_t uid, const char *data, uint32_t dataLen) {
    (void)tag; (void)subTag; (void)uid; (void)data; (void)dataLen;
    return 0;
}

void __android_log_logd_logger(const struct __android_log_message *m) {
    if (!m) return;
    emit_line(m->priority, m->tag, m->message);
}

void __android_log_stderr_logger(const struct __android_log_message *m) {
    if (!m) return;
    emit_line(m->priority, m->tag, m->message);
}

void __android_log_write_log_message(struct __android_log_message *m) {
    if (!m) return;
    if (g_logger) g_logger(m);
    else emit_line(m->priority, m->tag, m->message);
}

void __android_log_set_logger(__android_logger_function logger) { g_logger = logger; }
void __android_log_set_default_tag(const char *tag) { (void)tag; }
int32_t __android_log_set_minimum_priority(int32_t prio) {
    int32_t prev = g_min_prio;
    g_min_prio = prio;
    return prev;
}
int32_t __android_log_get_minimum_priority(void) { return g_min_prio; }
void __android_log_set_aborter(__android_aborter_function aborter) { g_aborter = aborter; }
void __android_log_call_aborter(const char *msg) {
    emit_line(7, "ABORT", msg ? msg : "");
    if (g_aborter) g_aborter(msg);
    abort();
}
