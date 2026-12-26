// OPD2404 Rotation Motion Agent (libopd_rot_ag.z.so) for Commercial HarmonyOS 7.0.
// Replaces Kirin MSDP motion_agent for libscreen_session_manager.z.so:
// subscribes to SM8650 ADSP SENSOR_TYPE_GRAVITY (257) via libsensor_agent.z.so,
// computes smooth 4-way device orientation with hysteresis & flat-surface deadzone,
// and delivers MotionSensorEvent (type=700, status=0/1/2/3 -> 0/270/180/90 deg)
// directly to MotionManager::RotationMotionEventCallback.
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace {

constexpr int32_t kSensorGravity = 257;
constexpr int32_t kSensorAccel = 1;
constexpr int32_t kMotionRotation = 700;       // 0x2bc
constexpr int32_t kMotionSmartRotation = 701;  // 0x2bd

struct SensorEvent {
    int32_t sensorTypeId;
    int32_t version;
    int64_t timestamp;
    uint32_t option;
    int32_t mode;
    uint8_t *data;
    uint32_t dataLen;
};

struct SensorUser {
    char name[128];
    void (*callback)(SensorEvent *event);
    void *userData;
};

struct MotionSensorEvent {
    int32_t type;
    int32_t status; // 0->0deg, 1->270deg, 2->180deg, 3->90deg
    int32_t dataLen;
    int32_t pad;
    void *data;
};

using MotionCb = void (*)(const MotionSensorEvent &);
using FnSub = int32_t (*)(int32_t, const SensorUser *);
using FnBatch = int32_t (*)(int32_t, const SensorUser *, int64_t, int64_t);
using FnAct = int32_t (*)(int32_t, const SensorUser *);

int g_kmsg = -1;
void rlog(const char *fmt, ...) {
    if (g_kmsg < 0) g_kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    if (g_kmsg >= 0) (void)write(g_kmsg, buf, (size_t)n);
}

struct CbEntry {
    int32_t type;
    MotionCb cb;
};

std::mutex g_mu;
std::vector<CbEntry> g_cbs;
void *g_sensorLib = nullptr;
FnSub g_subscribe = nullptr;
FnSub g_unsubscribe = nullptr;
FnBatch g_setBatch = nullptr;
FnAct g_activate = nullptr;
FnAct g_deactivate = nullptr;
bool g_sensorActive = false;
int32_t g_activeSensorId = kSensorGravity;
int32_t g_lastStatus = -1;
int32_t g_pendingStatus = -1;
int g_pendingCount = 0;
SensorUser g_user {};

int readRotOffsetDeg() {
    int fd = open("/data/local/tmp/opd_rot_offset", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[32] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return (n > 0) ? atoi(buf) : 0;
}

bool ensureSensorAgentLocked() {
    if (g_subscribe && g_activate) return true;
    g_sensorLib = dlopen("/system/lib64/platformsdk/libsensor_agent.z.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_sensorLib) g_sensorLib = dlopen("libsensor_agent.z.so", RTLD_NOW | RTLD_LOCAL);
    void *h = g_sensorLib ? g_sensorLib : RTLD_DEFAULT;
    g_subscribe = reinterpret_cast<FnSub>(dlsym(h, "SubscribeSensor"));
    g_unsubscribe = reinterpret_cast<FnSub>(dlsym(h, "UnsubscribeSensor"));
    g_setBatch = reinterpret_cast<FnBatch>(dlsym(h, "SetBatch"));
    g_activate = reinterpret_cast<FnAct>(dlsym(h, "ActivateSensor"));
    g_deactivate = reinterpret_cast<FnAct>(dlsym(h, "DeactivateSensor"));
    return g_subscribe && g_unsubscribe && g_setBatch && g_activate && g_deactivate;
}

// Convert gravity (gx, gy, gz) in Android/OHOS sensor frame to HarmonyOS MotionSensorEvent::status:
// status 0 -> 0 deg, status 1 -> 270 deg, status 2 -> 180 deg, status 3 -> 90 deg.
int32_t computeStatusFromGravity(float gx, float gy, float gz, int32_t prevStatus, float &outDeg) {
    float xy2 = gx * gx + gy * gy;
    float norm2 = xy2 + gz * gz;
    // Ignore near-flat posture (tablet lying on desk within ~28 deg of horizontal)
    if (norm2 < 1.0f || xy2 * 3.5f < gz * gz) {
        outDeg = -1.0f;
        return prevStatus;
    }
    // Standard Android OrientationEventListener angle: 0=up(+Y), 90=left(-X), 180=down(-Y), 270=right(+X)
    float deg = atan2f(-gx, gy) * (180.0f / 3.14159265f);
    deg += (float)readRotOffsetDeg();
    while (deg < 0.0f) deg += 360.0f;
    while (deg >= 360.0f) deg -= 360.0f;
    outDeg = deg;

    // Candidate quadrant center: 0->0deg, 3->90deg, 2->180deg, 1->270deg
    static constexpr float kCenters[4] = {0.0f, 270.0f, 180.0f, 90.0f};
    if (prevStatus >= 0 && prevStatus <= 3) {
        float diff = fabsf(deg - kCenters[prevStatus]);
        if (diff > 180.0f) diff = 360.0f - diff;
        if (diff < 60.0f) return prevStatus; // 15-deg hysteresis beyond 45-deg boundary
    }
    if (deg >= 315.0f || deg < 45.0f) return 0;
    if (deg >= 45.0f && deg < 135.0f) return 3;
    if (deg >= 135.0f && deg < 225.0f) return 2;
    return 1;
}

void onGravityEvent(SensorEvent *ev) {
    if (!ev || !ev->data || ev->dataLen < 12) return;
    float g[3] = {0.0f, 0.0f, 0.0f};
    memcpy(g, ev->data, sizeof(g));

    std::vector<CbEntry> targets;
    int32_t emitStatus = -1;
    float deg = -1.0f;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        int32_t cand = computeStatusFromGravity(g[0], g[1], g[2], g_lastStatus, deg);
        if (cand < 0 || cand == g_lastStatus) {
            g_pendingStatus = -1;
            g_pendingCount = 0;
            return;
        }
        if (cand == g_pendingStatus) {
            g_pendingCount++;
        } else {
            g_pendingStatus = cand;
            g_pendingCount = 1;
        }
        // Require 2 consecutive samples (~200ms) to filter transient bumps
        if (g_pendingCount < 2) return;
        g_lastStatus = cand;
        g_pendingCount = 0;
        emitStatus = cand;
        targets = g_cbs;
    }

    rlog("[OPD_ROT] gravity=(%.2f,%.2f,%.2f) deg=%.1f -> status=%d cbs=%zu",
         g[0], g[1], g[2], deg, emitStatus, targets.size());
    for (const auto &entry : targets) {
        if (entry.cb && (entry.type == kMotionRotation || entry.type == kMotionSmartRotation)) {
            MotionSensorEvent mev {};
            mev.type = entry.type;
            mev.status = emitStatus;
            mev.dataLen = 0;
            mev.data = nullptr;
            entry.cb(mev);
        }
    }
}

void startSensorLocked() {
    if (g_sensorActive) return;
    if (!ensureSensorAgentLocked()) {
        rlog("[OPD_ROT] failed to resolve libsensor_agent.z.so");
        return;
    }
    memset(&g_user, 0, sizeof(g_user));
    snprintf(g_user.name, sizeof(g_user.name), "opd_rot");
    g_user.callback = onGravityEvent;

    int32_t ids[2] = {kSensorGravity, kSensorAccel};
    for (int32_t id : ids) {
        if (g_subscribe(id, &g_user) == 0) {
            (void)g_setBatch(id, &g_user, 100000000LL, 100000000LL); // 10 Hz
            if (g_activate(id, &g_user) == 0) {
                g_activeSensorId = id;
                g_sensorActive = true;
                g_lastStatus = -1;
                g_pendingStatus = -1;
                g_pendingCount = 0;
                rlog("[OPD_ROT] started sensorId=%d @ 10Hz", id);
                return;
            }
            (void)g_unsubscribe(id, &g_user);
        }
    }
    rlog("[OPD_ROT] failed to start gravity/accel sensor");
}

void stopSensorLocked() {
    if (!g_sensorActive) return;
    if (g_deactivate) (void)g_deactivate(g_activeSensorId, &g_user);
    if (g_unsubscribe) (void)g_unsubscribe(g_activeSensorId, &g_user);
    g_sensorActive = false;
    rlog("[OPD_ROT] stopped sensorId=%d", g_activeSensorId);
}

bool hasRotationListenersLocked() {
    for (const auto &c : g_cbs) {
        if (c.type == kMotionRotation || c.type == kMotionSmartRotation) return true;
    }
    return false;
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
bool MotionSubscribeCallback(int32_t motionType, MotionCb cb) {
    if (!cb) return false;
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto &c : g_cbs) {
        if (c.type == motionType && c.cb == cb) return true;
    }
    g_cbs.push_back({motionType, cb});
    rlog("[OPD_ROT] MotionSubscribeCallback type=%d cb=%p total=%zu", motionType, (void *)cb, g_cbs.size());
    if (hasRotationListenersLocked()) startSensorLocked();
    return true;
}

__attribute__((visibility("default")))
bool MotionUnsubscribeCallback(int32_t motionType, MotionCb cb) {
    std::lock_guard<std::mutex> lock(g_mu);
    for (auto it = g_cbs.begin(); it != g_cbs.end(); ++it) {
        if (it->type == motionType && (!cb || it->cb == cb)) {
            g_cbs.erase(it);
            break;
        }
    }
    rlog("[OPD_ROT] MotionUnsubscribeCallback type=%d remaining=%zu", motionType, g_cbs.size());
    if (!hasRotationListenersLocked()) stopSensorLocked();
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
int32_t SetMotionConfig(int32_t, const void *, uint32_t) { return 0; }

} // extern "C"
