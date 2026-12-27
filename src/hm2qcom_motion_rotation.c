// Hm2Qcom Rotation Motion Agent (libopd_rot_ag.z.so) for Commercial HarmonyOS 7.0.
// Replaces Kirin MSDP libmotion_agent.z.so for libscreen_session_manager.z.so:
// subscribes to ADSP SENSOR_TYPE_GRAVITY (257) (fallback ACCELEROMETER 1) via
// libsensor_agent.z.so, computes 4-way orientation with hysteresis & flat-table
// deadzone, and delivers MotionSensorEvent (type=700/701, status=0/1/2/3 ->
// 0/270/180/90 deg) directly to MotionManager::RotationMotionEventCallback.
// Pure C so NEEDED is only [libc.so] (zero C++ runtime ABI coupling).

#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SENSOR_GRAVITY       257
#define SENSOR_ACCEL         1
#define MOTION_ROTATION      700  /* 0x2bc */
#define MOTION_SMART_ROT     701  /* 0x2bd */
#define MAX_CBS              16

typedef struct {
    int32_t sensorTypeId;
    int32_t version;
    int64_t timestamp;
    uint32_t option;
    int32_t mode;
    uint8_t *data;
    uint32_t dataLen;
} SensorEvent;

typedef struct {
    char name[128];
    void (*callback)(SensorEvent *event);
    void *userData;
} SensorUser;

typedef struct {
    int32_t type;
    int32_t status; /* 0->0deg, 1->270deg, 2->180deg, 3->90deg */
    int32_t dataLen;
    int32_t pad;
    void *data;
} MotionSensorEvent;

typedef void (*MotionCb)(const MotionSensorEvent *);
typedef int32_t (*FnSub)(int32_t, const SensorUser *);
typedef int32_t (*FnBatch)(int32_t, const SensorUser *, int64_t, int64_t);
typedef int32_t (*FnAct)(int32_t, const SensorUser *);

typedef struct {
    int32_t type;
    MotionCb cb;
} CbEntry;

static int g_kmsg = -1;
static void rlog(const char *fmt, ...) {
    if (g_kmsg < 0) {
        g_kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    if (g_kmsg >= 0) {
        ssize_t r = write(g_kmsg, buf, (size_t)n);
        (void)r;
    }
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static CbEntry g_cbs[MAX_CBS];
static size_t g_cbCount = 0;

static void *g_sensorLib = NULL;
static FnSub g_subscribe = NULL;
static FnSub g_unsubscribe = NULL;
static FnBatch g_setBatch = NULL;
static FnAct g_activate = NULL;
static FnAct g_deactivate = NULL;

static bool g_sensorActive = false;
static bool g_retryRunning = false;
static int32_t g_activeSensorId = SENSOR_GRAVITY;
static int32_t g_lastStatus = -1;
static int32_t g_pendingStatus = -1;
static int g_pendingCount = 0;
static SensorUser g_user;

static int readRotOffsetDeg(void) {
    int fd = open("/data/local/tmp/opd_rot_offset", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[32] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return (n > 0) ? atoi(buf) : 0;
}

static bool ensureSensorAgentLocked(void) {
    if (g_subscribe && g_activate) return true;
    g_sensorLib = dlopen("/system/lib64/platformsdk/libsensor_agent.z.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_sensorLib) g_sensorLib = dlopen("libsensor_agent.z.so", RTLD_NOW | RTLD_LOCAL);
    void *h = g_sensorLib ? g_sensorLib : RTLD_DEFAULT;
    g_subscribe = (FnSub)dlsym(h, "SubscribeSensor");
    g_unsubscribe = (FnSub)dlsym(h, "UnsubscribeSensor");
    g_setBatch = (FnBatch)dlsym(h, "SetBatch");
    g_activate = (FnAct)dlsym(h, "ActivateSensor");
    g_deactivate = (FnAct)dlsym(h, "DeactivateSensor");
    return g_subscribe && g_unsubscribe && g_setBatch && g_activate && g_deactivate;
}

static int32_t computeStatusFromGravity(float gx, float gy, float gz, int32_t prevStatus, float *outDeg) {
    float xy2 = gx * gx + gy * gy;
    float norm2 = xy2 + gz * gz;
    /* Ignore near-flat posture (tablet lying on desk within ~28 deg of horizontal) */
    if (norm2 < 1.0f || xy2 * 3.5f < gz * gz) {
        *outDeg = -1.0f;
        return prevStatus;
    }
    /* Map gravity (gx, gy) to HarmonyOS HandleDeviceSensorRotation clockwise angle:
     * 0=up(+Y), 90=right(+X -> status 3), 180=down(-Y -> status 2), 270=left(-X -> status 1). */
    float deg = atan2f(gx, gy) * (180.0f / 3.14159265f);
    deg += (float)readRotOffsetDeg();
    while (deg < 0.0f) deg += 360.0f;
    while (deg >= 360.0f) deg -= 360.0f;
    *outDeg = deg;

    /* Candidate quadrant centers: status 0->0deg, 1->270deg, 2->180deg, 3->90deg */
    static const float kCenters[4] = {0.0f, 270.0f, 180.0f, 90.0f};
    if (prevStatus >= 0 && prevStatus <= 3) {
        float diff = fabsf(deg - kCenters[prevStatus]);
        if (diff > 180.0f) diff = 360.0f - diff;
        if (diff < 60.0f) return prevStatus; /* 15-deg hysteresis beyond 45-deg boundary */
    }
    if (deg >= 315.0f || deg < 45.0f) return 0;
    if (deg >= 45.0f && deg < 135.0f) return 3;
    if (deg >= 135.0f && deg < 225.0f) return 2;
    return 1;
}

static void onGravityEvent(SensorEvent *ev) {
    if (!ev || !ev->data || ev->dataLen < 12) return;
    float g[3] = {0.0f, 0.0f, 0.0f};
    memcpy(g, ev->data, sizeof(g));

    CbEntry targets[MAX_CBS];
    size_t targetCount = 0;
    int32_t emitStatus = -1;
    float deg = -1.0f;

    pthread_mutex_lock(&g_mu);
    int32_t cand = computeStatusFromGravity(g[0], g[1], g[2], g_lastStatus, &deg);
    if (cand < 0 || cand == g_lastStatus) {
        g_pendingStatus = -1;
        g_pendingCount = 0;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (cand == g_pendingStatus) {
        g_pendingCount++;
    } else {
        g_pendingStatus = cand;
        g_pendingCount = 1;
    }
    if (g_pendingCount < 2) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    g_lastStatus = cand;
    g_pendingCount = 0;
    emitStatus = cand;
    targetCount = g_cbCount;
    if (targetCount > 0) {
        memcpy(targets, g_cbs, targetCount * sizeof(CbEntry));
    }
    pthread_mutex_unlock(&g_mu);

    rlog("[HM2Q_ROT] gravity=(%.2f,%.2f,%.2f) deg=%.1f -> status=%d cbs=%zu",
         g[0], g[1], g[2], deg, emitStatus, targetCount);
    for (size_t i = 0; i < targetCount; i++) {
        if (targets[i].cb &&
            (targets[i].type == MOTION_ROTATION || targets[i].type == MOTION_SMART_ROT)) {
            MotionSensorEvent mev;
            memset(&mev, 0, sizeof(mev));
            mev.type = targets[i].type;
            mev.status = emitStatus;
            targets[i].cb(&mev);
        }
    }
}

static bool hasRotationListenersLocked(void) {
    for (size_t i = 0; i < g_cbCount; i++) {
        if (g_cbs[i].type == MOTION_ROTATION || g_cbs[i].type == MOTION_SMART_ROT) {
            return true;
        }
    }
    return false;
}

static bool tryStartSensorLocked(void) {
    if (g_sensorActive) return true;
    if (!ensureSensorAgentLocked()) {
        rlog("[HM2Q_ROT] failed to resolve libsensor_agent.z.so");
        return false;
    }
    memset(&g_user, 0, sizeof(g_user));
    snprintf(g_user.name, sizeof(g_user.name), "hm2q_rot");
    g_user.callback = onGravityEvent;

    const int32_t ids[2] = {SENSOR_GRAVITY, SENSOR_ACCEL};
    for (int i = 0; i < 2; i++) {
        int32_t id = ids[i];
        if (g_subscribe(id, &g_user) == 0) {
            (void)g_setBatch(id, &g_user, 100000000LL, 100000000LL); /* 10 Hz */
            if (g_activate(id, &g_user) == 0) {
                g_activeSensorId = id;
                g_sensorActive = true;
                g_lastStatus = -1;
                g_pendingStatus = -1;
                g_pendingCount = 0;
                rlog("[HM2Q_ROT] started sensorId=%d @ 10Hz", id);
                return true;
            }
            (void)g_unsubscribe(id, &g_user);
        }
    }
    return false;
}

static void *retryThreadFn(void *arg) {
    (void)arg;
    for (int attempt = 0; attempt < 20; attempt++) {
        sleep(1);
        pthread_mutex_lock(&g_mu);
        if (g_sensorActive || !hasRotationListenersLocked()) {
            g_retryRunning = false;
            pthread_mutex_unlock(&g_mu);
            return NULL;
        }
        bool ok = tryStartSensorLocked();
        if (ok) {
            g_retryRunning = false;
            pthread_mutex_unlock(&g_mu);
            return NULL;
        }
        pthread_mutex_unlock(&g_mu);
    }
    pthread_mutex_lock(&g_mu);
    g_retryRunning = false;
    pthread_mutex_unlock(&g_mu);
    rlog("[HM2Q_ROT] gave up waiting for gravity/accel sensor after 20s");
    return NULL;
}

static void startSensorLocked(void) {
    if (tryStartSensorLocked()) return;
    rlog("[HM2Q_ROT] initial sensor start failed, spawning retry thread");
    if (!g_retryRunning) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, retryThreadFn, NULL) == 0) {
            pthread_detach(tid);
            g_retryRunning = true;
        }
    }
}

static void stopSensorLocked(void) {
    if (!g_sensorActive) return;
    if (g_deactivate) (void)g_deactivate(g_activeSensorId, &g_user);
    if (g_unsubscribe) (void)g_unsubscribe(g_activeSensorId, &g_user);
    g_sensorActive = false;
    rlog("[HM2Q_ROT] stopped sensorId=%d", g_activeSensorId);
}

__attribute__((visibility("default")))
bool MotionSubscribeCallback(int32_t motionType, MotionCb cb) {
    if (!cb) return false;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_cbCount; i++) {
        if (g_cbs[i].type == motionType && g_cbs[i].cb == cb) {
            pthread_mutex_unlock(&g_mu);
            return true;
        }
    }
    if (g_cbCount < MAX_CBS) {
        g_cbs[g_cbCount].type = motionType;
        g_cbs[g_cbCount].cb = cb;
        g_cbCount++;
    }
    rlog("[HM2Q_ROT] MotionSubscribeCallback type=%d cb=%p total=%zu",
         motionType, (void *)cb, g_cbCount);
    if (hasRotationListenersLocked()) startSensorLocked();
    pthread_mutex_unlock(&g_mu);
    return true;
}

__attribute__((visibility("default")))
bool MotionUnsubscribeCallback(int32_t motionType, MotionCb cb) {
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_cbCount; i++) {
        if (g_cbs[i].type == motionType && (!cb || g_cbs[i].cb == cb)) {
            g_cbs[i] = g_cbs[g_cbCount - 1];
            g_cbCount--;
            break;
        }
    }
    rlog("[HM2Q_ROT] MotionUnsubscribeCallback type=%d remaining=%zu",
         motionType, g_cbCount);
    if (!hasRotationListenersLocked()) stopSensorLocked();
    pthread_mutex_unlock(&g_mu);
    return true;
}

__attribute__((visibility("default")))
bool SubscribeCallback(int32_t motionType, MotionCb cb) {
    return MotionSubscribeCallback(motionType, cb);
}

__attribute__((visibility("default")))
bool UnsubscribeCallback(int32_t motionType, MotionCb cb) {
    return MotionUnsubscribeCallback(motionType, cb);
}

__attribute__((visibility("default")))
int32_t SetMotionConfig(int32_t motionType, const void *data, uint32_t dataLen) {
    (void)motionType;
    (void)data;
    (void)dataLen;
    return 0;
}
