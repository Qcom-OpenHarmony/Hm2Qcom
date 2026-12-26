// OPD2404 Linear Haptics Vibrator VDI for Commercial HarmonyOS 7.0 (QXS-W20).
// Bridges HarmonyOS HDF vibrator_host (libvibrator_interface_service_2.0.z.so)
// to Qualcomm SM8650 qcom-hv-haptics Linux force-feedback evdev (/dev/input/event*).
//
// Exact ABI verified against QXS-W20 libvibrator_interface_service_2.0.z.so and
// libhdi_vibrator_impl.z.so (35-slot IVibratorInterfaceVdi vtable, VdiWrapperVibrator
// offset +32, moduleVersion = 1, hdfVdiDesc pointer export).
#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace OHOS::HDI::Vibrator {

namespace V2_0 {
struct DeviceVibratorInfo {
    int32_t deviceId = -1;
    int32_t vibratorId = 1;
};

struct HdfWaveInformation {
    int32_t waveId = 0;
    float duration = 0.0f;
    float intensity = 0.0f;
    float frequency = 0.0f;
    float reserved = 0.0f;
};

struct VibratorPackage {
    std::string patternName;
    int32_t packageDuration = 0;
    std::vector<uint8_t> raw;
};
} // namespace V2_0

namespace V1_1 {

enum HdfVibratorModeVdi : int32_t {
    HDF_VIBRATOR_MODE_ONCE = 0,
    HDF_VIBRATOR_MODE_PRESET = 1,
    HDF_VIBRATOR_MODE_HDHAPTIC = 2,
    HDF_VIBRATOR_MODE_BUTT = 3,
};

struct HdfVibratorInfoVdi {
    bool isSupportIntensity = true;
    bool isSupportFrequency = false;
    uint16_t intensityMaxValue = 100;
    uint16_t intensityMinValue = 1;
    int16_t frequencyMaxValue = 0;
    int16_t frequencyMinValue = 0;
    int32_t deviceId = -1;
    int32_t vibratorId = 1;
    int32_t position = 0;
    int32_t isLocal = 1;
};
static_assert(sizeof(HdfVibratorInfoVdi) == 28, "HdfVibratorInfoVdi size mismatch");
static_assert(offsetof(HdfVibratorInfoVdi, intensityMaxValue) == 2, "intensityMaxValue offset");
static_assert(offsetof(HdfVibratorInfoVdi, deviceId) == 12, "deviceId offset");
static_assert(offsetof(HdfVibratorInfoVdi, position) == 20, "position offset");

struct HdfEffectInfoVdi {
    int32_t duration = 0;
    bool isSupportEffect = false;
};
static_assert(sizeof(HdfEffectInfoVdi) == 8, "HdfEffectInfoVdi size mismatch");
static_assert(offsetof(HdfEffectInfoVdi, isSupportEffect) == 4, "isSupportEffect offset");

struct HapticCapacityVdi {
    bool isSupportHdHaptic = false;
    bool isSupportPresetMapping = true;
    bool isSupportTimeDelay = true;
};
static_assert(sizeof(HapticCapacityVdi) == 3, "HapticCapacityVdi size mismatch");

struct CurvePointVdi {
    int32_t time = 0;
    int32_t intensity = 0;
    int32_t frequency = 0;
};
static_assert(sizeof(CurvePointVdi) == 12, "CurvePointVdi size mismatch");

struct HapticEventVdi {
    int32_t type = 0;
    int32_t time = 0;
    int32_t id = 0;
    int32_t duration = 0;
    int32_t intensity = 0;
    int32_t frequency = 0;
    int32_t pointNum = 0;
    std::vector<CurvePointVdi> points;
};
static_assert(sizeof(HapticEventVdi) == 56, "HapticEventVdi size mismatch");
static_assert(offsetof(HapticEventVdi, pointNum) == 24, "pointNum offset");
static_assert(offsetof(HapticEventVdi, points) == 32, "points offset");

struct HapticPaketVdi {
    int32_t time = 0;
    int32_t eventNum = 0;
    std::vector<HapticEventVdi> events;
};
static_assert(offsetof(HapticPaketVdi, events) == 8, "events offset");

struct HdfCompositeEffectVdi {
    int32_t type = 0;
    std::vector<uint8_t> opaque;
};

struct OpaqueSptr {
    void *ptr = nullptr;
};

// Exact 35-slot vtable matching QXS libvibrator_interface_service_2.0.z.so.
class IVibratorInterfaceVdi {
public:
    virtual ~IVibratorInterfaceVdi() = default;                                                                             // +0x000 / +0x008
    virtual int32_t Init() = 0;                                                                                             // +0x010
    virtual int32_t StartOnce(uint32_t duration) = 0;                                                                       // +0x018
    virtual int32_t Start(const std::string &effectType) = 0;                                                               // +0x020
    virtual int32_t Stop(HdfVibratorModeVdi mode) = 0;                                                                      // +0x028
    virtual int32_t GetVibratorInfo(std::vector<HdfVibratorInfoVdi> &vibratorInfo) = 0;                                     // +0x030
    virtual int32_t GetDeviceVibratorInfoV1(const V2_0::DeviceVibratorInfo &dev,
                                            std::vector<HdfVibratorInfoVdi> &info) = 0;                                     // +0x038
    virtual int32_t EnableVibratorModulation(uint32_t duration, uint16_t intensity, int16_t frequency) = 0;                 // +0x040
    virtual int32_t EnableCompositeEffect(const HdfCompositeEffectVdi &effect) = 0;                                         // +0x048
    virtual int32_t GetEffectInfo(const std::string &effectType, HdfEffectInfoVdi &effectInfo) = 0;                         // +0x050
    virtual int32_t IsVibratorRunning(bool &state) = 0;                                                                     // +0x058
    virtual int32_t PlayHapticPattern(const HapticPaketVdi &pkg) = 0;                                                       // +0x060
    virtual int32_t GetHapticCapacity(HapticCapacityVdi &capacity) = 0;                                                     // +0x068
    virtual int32_t GetHapticStartUpTime(int32_t mode, int32_t &startUpTime) = 0;                                           // +0x070
    virtual int32_t StartByIntensity(const std::string &effectType, uint16_t intensity) = 0;                                // +0x078
    virtual int32_t GetAllWaveInfo(int32_t vibratorId, std::vector<V2_0::HdfWaveInformation> &info) = 0;                    // +0x080
    // V2_0 overloads (+0x088 .. +0x110)
    virtual int32_t StartOnce(const V2_0::DeviceVibratorInfo &dev, uint32_t duration) = 0;                                  // +0x088
    virtual int32_t Start(const V2_0::DeviceVibratorInfo &dev, const std::string &effectType) = 0;                          // +0x090
    virtual int32_t Stop(const V2_0::DeviceVibratorInfo &dev, HdfVibratorModeVdi mode) = 0;                                 // +0x098
    virtual int32_t EnableVibratorModulation(const V2_0::DeviceVibratorInfo &dev, uint32_t duration,
                                             uint16_t intensity, int16_t frequency) = 0;                                    // +0x0a0
    virtual int32_t EnableCompositeEffect(const V2_0::DeviceVibratorInfo &dev, const HdfCompositeEffectVdi &effect) = 0;    // +0x0a8
    virtual int32_t GetEffectInfo(const V2_0::DeviceVibratorInfo &dev, const std::string &effectType,
                                  HdfEffectInfoVdi &effectInfo) = 0;                                                        // +0x0b0
    virtual int32_t IsVibratorRunning(const V2_0::DeviceVibratorInfo &dev, bool &state) = 0;                                // +0x0b8
    virtual int32_t PlayHapticPattern(const V2_0::DeviceVibratorInfo &dev, const HapticPaketVdi &pkg) = 0;                  // +0x0c0
    virtual int32_t GetHapticCapacity(const V2_0::DeviceVibratorInfo &dev, HapticCapacityVdi &capacity) = 0;                // +0x0c8
    virtual int32_t GetHapticStartUpTime(const V2_0::DeviceVibratorInfo &dev, int32_t mode, int32_t &startUpTime) = 0;      // +0x0d0
    virtual int32_t StartByIntensity(const V2_0::DeviceVibratorInfo &dev, const std::string &effectType,
                                     uint16_t intensity) = 0;                                                               // +0x0d8
    virtual int32_t GetAllWaveInfo(const V2_0::DeviceVibratorInfo &dev,
                                   std::vector<V2_0::HdfWaveInformation> &info) = 0;                                        // +0x0e0
    virtual int32_t GetDeviceVibratorInfo(const V2_0::DeviceVibratorInfo &dev,
                                          std::vector<HdfVibratorInfoVdi> &info) = 0;                                       // +0x0e8
    virtual int32_t RegVibratorPlugCallback(const OpaqueSptr &cb) = 0;                                                      // +0x0f0
    virtual int32_t UnRegVibratorPlugCallback(const OpaqueSptr &cb) = 0;                                                    // +0x0f8
    virtual int32_t PlayPatternBySessionId(const V2_0::DeviceVibratorInfo &dev, uint32_t sessionId,
                                           const HapticPaketVdi &pkg) = 0;                                                  // +0x100
    virtual int32_t PlayPackageBySession(const V2_0::DeviceVibratorInfo &dev, uint32_t sessionId,
                                         const V2_0::VibratorPackage &pkg) = 0;                                             // +0x108
    virtual int32_t StopVibrateBySessionId(const V2_0::DeviceVibratorInfo &dev, uint32_t sessionId) = 0;                    // +0x110
};

namespace {

int g_kmsg = -1;
void vlog(const char *fmt, ...) {
    if (g_kmsg < 0) {
        g_kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    if (g_kmsg >= 0) {
        (void)write(g_kmsg, buf, (size_t)n);
    }
}

uint64_t monotonicMs() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

struct PresetSpec {
    const char *prefix;
    uint32_t durationMs;
    uint16_t intensity; // 1..100
};

// Curated linear-actuator haptic tuning for OnePlus Pad Pro (qcom-hv-haptics).
constexpr PresetSpec kPresets[] = {
    {"haptic.clock.timer", 14, 55},
    {"haptic.effect.soft", 18, 45},
    {"haptic.effect.hard", 28, 90},
    {"haptic.effect.sharp", 16, 85},
    {"haptic.slide", 12, 40},
    {"haptic.scroll", 12, 40},
    {"haptic.threshold", 20, 70},
    {"haptic.drag", 22, 65},
    {"haptic.long_press", 35, 80},
    {"haptic.notice.warning", 55, 85},
    {"haptic.notice.fail", 65, 90},
    {"haptic.notice.success", 32, 70},
    {"haptic.notice", 40, 75},
    {"haptic.fail", 60, 85},
    {"haptic.charging", 45, 75},
    {"haptic.click", 16, 65},
    {"haptic.common", 20, 65},
    {"haptic.camera", 18, 70},
    {"haptic.keyboard", 14, 55},
    {"haptic.ringtone", 120, 85},
    {"haptic.alarm", 150, 95},
};

void lookupPreset(const std::string &effectType, uint32_t &durationMs, uint16_t &intensity) {
    for (const auto &p : kPresets) {
        if (effectType.find(p.prefix) != std::string::npos) {
            durationMs = p.durationMs;
            intensity = p.intensity;
            return;
        }
    }
    if (effectType.find("soft") != std::string::npos || effectType.find("light") != std::string::npos) {
        durationMs = 16;
        intensity = 45;
    } else if (effectType.find("heavy") != std::string::npos || effectType.find("hard") != std::string::npos) {
        durationMs = 35;
        intensity = 90;
    } else {
        durationMs = 24;
        intensity = 70;
    }
}

bool hasBit(const unsigned long *bits, int bit) {
    return (bits[bit / (sizeof(unsigned long) * 8)] >> (bit % (sizeof(unsigned long) * 8))) & 1UL;
}

class Opd2404VibratorImpl final : public IVibratorInterfaceVdi {
public:
    ~Opd2404VibratorImpl() override {
        std::lock_guard<std::mutex> lock(mu_);
        stopLocked();
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    int32_t Init() override {
        std::lock_guard<std::mutex> lock(mu_);
        if (ensureOpenLocked()) {
            return 0;
        }
        vlog("[OPD_VIB] Init: haptics device not ready yet (will retry lazily)");
        return 0; // Non-fatal so vibrator_host stays online even if evdev perms settle late
    }

    int32_t StartOnce(uint32_t duration) override {
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(duration, 75);
    }

    int32_t Start(const std::string &effectType) override {
        uint32_t dur = 24;
        uint16_t inten = 70;
        lookupPreset(effectType, dur, inten);
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(dur, inten);
    }

    int32_t Stop(HdfVibratorModeVdi /*mode*/) override {
        std::lock_guard<std::mutex> lock(mu_);
        stopLocked();
        return 0;
    }

    int32_t GetVibratorInfo(std::vector<HdfVibratorInfoVdi> &vibratorInfo) override {
        vibratorInfo.clear();
        HdfVibratorInfoVdi info {};
        info.isSupportIntensity = true;
        info.isSupportFrequency = false;
        info.intensityMaxValue = 100;
        info.intensityMinValue = 1;
        info.frequencyMaxValue = 0;
        info.frequencyMinValue = 0;
        info.deviceId = -1;
        info.vibratorId = 1;
        info.position = 0;
        info.isLocal = 1;
        vibratorInfo.push_back(info);
        return 0;
    }

    int32_t GetDeviceVibratorInfoV1(const V2_0::DeviceVibratorInfo & /*dev*/,
                                    std::vector<HdfVibratorInfoVdi> &info) override {
        return GetVibratorInfo(info);
    }

    int32_t EnableVibratorModulation(uint32_t duration, uint16_t intensity, int16_t /*frequency*/) override {
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(duration, intensity);
    }

    int32_t EnableCompositeEffect(const HdfCompositeEffectVdi & /*effect*/) override {
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(25, 70);
    }

    int32_t GetEffectInfo(const std::string &effectType, HdfEffectInfoVdi &effectInfo) override {
        uint32_t dur = 24;
        uint16_t inten = 70;
        lookupPreset(effectType, dur, inten);
        effectInfo.duration = (int32_t)dur;
        effectInfo.isSupportEffect = !effectType.empty();
        return 0;
    }

    int32_t IsVibratorRunning(bool &state) override {
        std::lock_guard<std::mutex> lock(mu_);
        state = (activeEffectId_ >= 0) && (monotonicMs() < runningUntilMs_);
        return 0;
    }

    int32_t PlayHapticPattern(const HapticPaketVdi &pkg) override {
        uint32_t dur = 24;
        uint16_t peakIntensity = 70;
        if (!pkg.events.empty()) {
            uint32_t endMs = 0;
            uint16_t maxInten = 0;
            for (const auto &ev : pkg.events) {
                uint32_t evDur = ev.duration > 0 ? (uint32_t)ev.duration : 20U;
                uint32_t evEnd = (ev.time > 0 ? (uint32_t)ev.time : 0U) + evDur;
                if (evEnd > endMs) endMs = evEnd;
                if (ev.intensity > maxInten) {
                    maxInten = (uint16_t)std::min(ev.intensity, 100);
                }
            }
            if (endMs > 0) dur = std::min(endMs, 2000U);
            if (maxInten > 0) peakIntensity = maxInten;
        }
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(dur, peakIntensity);
    }

    int32_t GetHapticCapacity(HapticCapacityVdi &capacity) override {
        capacity.isSupportHdHaptic = false;
        capacity.isSupportPresetMapping = true;
        capacity.isSupportTimeDelay = true;
        return 0;
    }

    int32_t GetHapticStartUpTime(int32_t /*mode*/, int32_t &startUpTime) override {
        startUpTime = 5;
        return 0;
    }

    int32_t StartByIntensity(const std::string &effectType, uint16_t intensity) override {
        uint32_t dur = 24;
        uint16_t defInten = 70;
        lookupPreset(effectType, dur, defInten);
        uint16_t useInten = (intensity > 0) ? intensity : defInten;
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(dur, useInten);
    }

    int32_t GetAllWaveInfo(int32_t /*vibratorId*/, std::vector<V2_0::HdfWaveInformation> &info) override {
        info.clear();
        return 0;
    }

    // V2_0 overloads delegate cleanly to single local linear actuator
    int32_t StartOnce(const V2_0::DeviceVibratorInfo &, uint32_t duration) override {
        return StartOnce(duration);
    }
    int32_t Start(const V2_0::DeviceVibratorInfo &, const std::string &effectType) override {
        return Start(effectType);
    }
    int32_t Stop(const V2_0::DeviceVibratorInfo &, HdfVibratorModeVdi mode) override {
        return Stop(mode);
    }
    int32_t EnableVibratorModulation(const V2_0::DeviceVibratorInfo &, uint32_t duration,
                                     uint16_t intensity, int16_t frequency) override {
        return EnableVibratorModulation(duration, intensity, frequency);
    }
    int32_t EnableCompositeEffect(const V2_0::DeviceVibratorInfo &, const HdfCompositeEffectVdi &effect) override {
        return EnableCompositeEffect(effect);
    }
    int32_t GetEffectInfo(const V2_0::DeviceVibratorInfo &, const std::string &effectType,
                          HdfEffectInfoVdi &effectInfo) override {
        return GetEffectInfo(effectType, effectInfo);
    }
    int32_t IsVibratorRunning(const V2_0::DeviceVibratorInfo &, bool &state) override {
        return IsVibratorRunning(state);
    }
    int32_t PlayHapticPattern(const V2_0::DeviceVibratorInfo &, const HapticPaketVdi &pkg) override {
        return PlayHapticPattern(pkg);
    }
    int32_t GetHapticCapacity(const V2_0::DeviceVibratorInfo &, HapticCapacityVdi &capacity) override {
        return GetHapticCapacity(capacity);
    }
    int32_t GetHapticStartUpTime(const V2_0::DeviceVibratorInfo &, int32_t mode, int32_t &startUpTime) override {
        return GetHapticStartUpTime(mode, startUpTime);
    }
    int32_t StartByIntensity(const V2_0::DeviceVibratorInfo &, const std::string &effectType,
                             uint16_t intensity) override {
        return StartByIntensity(effectType, intensity);
    }
    int32_t GetAllWaveInfo(const V2_0::DeviceVibratorInfo &dev,
                           std::vector<V2_0::HdfWaveInformation> &info) override {
        return GetAllWaveInfo(dev.vibratorId, info);
    }
    int32_t GetDeviceVibratorInfo(const V2_0::DeviceVibratorInfo &,
                                  std::vector<HdfVibratorInfoVdi> &info) override {
        return GetVibratorInfo(info);
    }
    int32_t RegVibratorPlugCallback(const OpaqueSptr &) override { return 0; }
    int32_t UnRegVibratorPlugCallback(const OpaqueSptr &) override { return 0; }
    int32_t PlayPatternBySessionId(const V2_0::DeviceVibratorInfo &, uint32_t /*sessionId*/,
                                   const HapticPaketVdi &pkg) override {
        return PlayHapticPattern(pkg);
    }
    int32_t PlayPackageBySession(const V2_0::DeviceVibratorInfo &, uint32_t /*sessionId*/,
                                 const V2_0::VibratorPackage &pkg) override {
        uint32_t dur = pkg.packageDuration > 0 ? (uint32_t)std::min(pkg.packageDuration, 2000) : 30U;
        std::lock_guard<std::mutex> lock(mu_);
        return playLocked(dur, 75);
    }
    int32_t StopVibrateBySessionId(const V2_0::DeviceVibratorInfo &, uint32_t /*sessionId*/) override {
        std::lock_guard<std::mutex> lock(mu_);
        stopLocked();
        return 0;
    }

private:
    bool ensureOpenLocked() {
        if (fd_ >= 0) return true;
        for (int i = 0; i < 16; ++i) {
            char path[32];
            snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            char name[128] = {0};
            (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
            unsigned long evBits[(EV_MAX / (sizeof(unsigned long) * 8)) + 1] = {0};
            int effects = 0;
            bool hasFf = (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits) >= 0) && hasBit(evBits, EV_FF);
            bool hasEffects = (ioctl(fd, EVIOCGEFFECTS, &effects) == 0) && effects > 0;
            if (hasFf && hasEffects) {
                fd_ = fd;
                activeEffectId_ = -1;
                vlog("[OPD_VIB] bound %s name='%s' max_effects=%d", path, name, effects);
                return true;
            }
            close(fd);
        }
        return false;
    }

    void stopLocked() {
        runningUntilMs_ = 0;
        if (fd_ < 0 || activeEffectId_ < 0) return;
        struct input_event stopEv {};
        stopEv.type = EV_FF;
        stopEv.code = (uint16_t)activeEffectId_;
        stopEv.value = 0;
        (void)write(fd_, &stopEv, sizeof(stopEv));
        (void)ioctl(fd_, EVIOCRMFF, activeEffectId_);
        activeEffectId_ = -1;
    }

    int32_t playLocked(uint32_t durationMs, uint16_t intensity) {
        if (!ensureOpenLocked()) {
            vlog("[OPD_VIB] play failed: no EV_FF device open (errno=%d)", errno);
            return -ENODEV;
        }
        if (durationMs < 5) durationMs = 5;
        if (durationMs > 5000) durationMs = 5000;
        if (intensity < 1) intensity = 1;
        if (intensity > 100) intensity = 100;

        stopLocked();

        uint16_t gain = (uint16_t)(((uint32_t)intensity * 0xFFFFU) / 100U);
        struct input_event gainEv {};
        gainEv.type = EV_FF;
        gainEv.code = FF_GAIN;
        gainEv.value = (int32_t)gain;
        (void)write(fd_, &gainEv, sizeof(gainEv));

        struct ff_effect eff {};
        eff.type = FF_CONSTANT;
        eff.id = -1;
        eff.replay.length = (uint16_t)durationMs;
        eff.replay.delay = 0;
        eff.u.constant.level = 0x7FFF;
        if (ioctl(fd_, EVIOCSFF, &eff) < 0) {
            int e = errno;
            vlog("[OPD_VIB] EVIOCSFF failed dur=%u errno=%d", durationMs, e);
            if (e == ENODEV || e == EBADF) {
                close(fd_);
                fd_ = -1;
            }
            return -e;
        }
        activeEffectId_ = eff.id;

        struct input_event playEv {};
        playEv.type = EV_FF;
        playEv.code = (uint16_t)eff.id;
        playEv.value = 1;
        if (write(fd_, &playEv, sizeof(playEv)) != (ssize_t)sizeof(playEv)) {
            int e = errno;
            vlog("[OPD_VIB] EV_FF play write failed id=%d errno=%d", eff.id, e);
            (void)ioctl(fd_, EVIOCRMFF, eff.id);
            activeEffectId_ = -1;
            return -e;
        }
        runningUntilMs_ = monotonicMs() + durationMs;
        if (++playCount_ <= 10 || (playCount_ % 50) == 0) {
            vlog("[OPD_VIB] play #%u dur=%ums intensity=%u%% gain=0x%x id=%d",
                 playCount_, durationMs, (unsigned)intensity, (unsigned)gain, eff.id);
        }
        return 0;
    }

    std::mutex mu_;
    int fd_ = -1;
    int activeEffectId_ = -1;
    uint64_t runningUntilMs_ = 0;
    uint32_t playCount_ = 0;
};

struct HdfVdiBase {
    uint32_t moduleVersion;
    const char *moduleName;
    int (*CreateVdiInstance)(HdfVdiBase *vdiBase);
    int (*DestoryVdiInstance)(HdfVdiBase *vdiBase);
};

struct VdiWrapperVibrator {
    HdfVdiBase base;
    IVibratorInterfaceVdi *vibratorModule;
};
static_assert(offsetof(VdiWrapperVibrator, vibratorModule) == 32, "vibratorModule must be at +32");

Opd2404VibratorImpl &singleton() {
    static Opd2404VibratorImpl impl;
    return impl;
}

int CreateVibratorVdiInstance(HdfVdiBase *vdiBase) {
    if (!vdiBase) return -1;
    auto *wrapper = reinterpret_cast<VdiWrapperVibrator *>(vdiBase);
    wrapper->vibratorModule = &singleton();
    vlog("[OPD_VIB] CreateVibratorVdiInstance ok (%p)", (void *)wrapper->vibratorModule);
    return 0;
}

int DestroyVibratorVdiInstance(HdfVdiBase *vdiBase) {
    if (!vdiBase) return -1;
    auto *wrapper = reinterpret_cast<VdiWrapperVibrator *>(vdiBase);
    wrapper->vibratorModule = nullptr;
    return 0;
}

VdiWrapperVibrator g_vdiWrapper = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "vibrator_service",
        .CreateVdiInstance = CreateVibratorVdiInstance,
        .DestoryVdiInstance = DestroyVibratorVdiInstance,
    },
    .vibratorModule = nullptr,
};

} // namespace
} // namespace V1_1
} // namespace OHOS::HDI::Vibrator

extern "C" __attribute__((visibility("default")))
OHOS::HDI::Vibrator::V1_1::HdfVdiBase *hdfVdiDesc = &OHOS::HDI::Vibrator::V1_1::g_vdiWrapper.base;
