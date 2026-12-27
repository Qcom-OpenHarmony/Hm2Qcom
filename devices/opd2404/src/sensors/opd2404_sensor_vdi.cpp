// OPD2404 ADSP Sensor VDI for Commercial HarmonyOS 7.0 (QXS-W20).
// Bridges HarmonyOS HDF sensor_host (libsensor_interface_service_3.1.z.so)
// to Qualcomm SM8650 ADSP SEE (SNS_CLIENT_SVC = 400) over native AF_QIPCRTR.
//
// Exposes all 7 verified OPD2404 hardware / ADSP fusion sensors:
//   1:   ACCELEROMETER     ("accel",         ICM4x607, 3 floats m/s^2)
//   2:   GYROSCOPE         ("gyro",          ICM4x607, 3 floats rad/s)
//   5:   AMBIENT_LIGHT     ("ambient_light", TCS3701,  3 floats [lux, 0, 0])
//   6:   MAGNETIC_FIELD    ("mag",           MMC56x3x, 3 floats uT)
//   10:  HALL              ("hall",          BU52053,  1 float  [0=far, 1=near])
//   257: GRAVITY           ("gravity",       QTI ADSP, 3 floats m/s^2)
//   259: ROTATION_VECTOR   ("rotv",          QTI ADSP, 4 floats [x, y, z, w])
//
// Exact ABI verified against QXS-W20 libsensor_interface_service_3.1.z.so and
// libhdi_sensor_impl.z.so:
//   - 22-slot ISensorInterfaceVdi vtable (+0x000..+0x0a8)
//   - HdfSensorInformationVdi = 160 bytes (0xa0)
//   - V3_0::HdfSensorEvents = 72 bytes (0x48), dispatched to ISensorCallbackVdi
//     vtable slot 3 (+0x18 = SensorCallbackVdi::OnDataEvent)
//   - VdiWrapperSensor: moduleVersion = 1, sensorModule at offset +32
//   - OHOS::RefBase::IncStrongRef/DecStrongRef resolved via dlsym(RTLD_DEFAULT)
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

namespace OHOS::HDI::Sensor {

struct SensorHandle {
    int32_t deviceId = -1;
    int32_t sensorType = 0;
    int32_t sensorId = 0;
    int32_t location = 1;
};
static_assert(sizeof(SensorHandle) == 16, "SensorHandle size mismatch");

namespace V3_0 {

struct HdfSensorEvents {
    int32_t deviceId = -1;
    int32_t sensorType = 0;
    int32_t sensorId = 0;
    int32_t location = 1;
    int32_t version = 1;
    int32_t pad0 = 0;
    int64_t timestamp = 0;
    uint32_t option = 3;
    int32_t mode = 1;
    std::vector<uint8_t> data;
    uint32_t dataLen = 0;
    uint32_t pad1 = 0;
};
static_assert(sizeof(HdfSensorEvents) == 72, "V3_0::HdfSensorEvents size mismatch");
static_assert(offsetof(HdfSensorEvents, version) == 16, "version offset");
static_assert(offsetof(HdfSensorEvents, timestamp) == 24, "timestamp offset");
static_assert(offsetof(HdfSensorEvents, option) == 32, "option offset");
static_assert(offsetof(HdfSensorEvents, data) == 40, "data offset");
static_assert(offsetof(HdfSensorEvents, dataLen) == 64, "dataLen offset");

} // namespace V3_0

namespace V1_1 {

struct HdfSensorInformationVdi {
    std::string sensorName;
    std::string vendorName;
    std::string firmwareVersion;
    std::string hardwareVersion;
    int32_t sensorTypeId = 0;
    int32_t sensorId = 0;
    int32_t deviceId = -1;
    int32_t sensorType = 0;
    int32_t sensorSubId = 0;
    int32_t location = 1;
    float maxRange = 0.0f;
    float accuracy = 0.0f;
    float power = 0.0f;
    int64_t minDelay = 0;
    int64_t maxDelay = 0;
    uint32_t fifoMaxEventCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(HdfSensorInformationVdi) == 160, "HdfSensorInformationVdi size mismatch");
static_assert(offsetof(HdfSensorInformationVdi, sensorTypeId) == 0x60, "sensorTypeId offset");
static_assert(offsetof(HdfSensorInformationVdi, sensorId) == 0x64, "sensorId offset");
static_assert(offsetof(HdfSensorInformationVdi, deviceId) == 0x68, "deviceId offset");
static_assert(offsetof(HdfSensorInformationVdi, sensorType) == 0x6c, "sensorType offset");
static_assert(offsetof(HdfSensorInformationVdi, maxRange) == 0x78, "maxRange offset");
static_assert(offsetof(HdfSensorInformationVdi, minDelay) == 0x88, "minDelay offset");
static_assert(offsetof(HdfSensorInformationVdi, fifoMaxEventCount) == 0x98, "fifoMaxEventCount offset");

struct SdcSensorInfoVdi {
    uint64_t offset = 0;
    int32_t sensorId = 0;
    int32_t ddrSize = 0;
    int32_t minRateLevel = 0;
    int32_t maxRateLevel = 0;
    uint64_t memAddr = 0;
    int32_t reserved = 0;
};

struct OpaqueSptr {
    void *ptr = nullptr;
};

// Exact 22-slot vtable matching QXS libsensor_interface_service_3.1.z.so & libhdi_sensor_impl.z.so.
class ISensorInterfaceVdi {
public:
    virtual ~ISensorInterfaceVdi() = default;                                                                    // +0x000/+0x008
    virtual int32_t Init() = 0;                                                                                  // +0x010
    virtual int32_t GetAllSensorInfo(std::vector<HdfSensorInformationVdi> &info) = 0;                            // +0x018
    virtual int32_t Enable(int32_t sensorId) = 0;                                                                // +0x020
    virtual int32_t Disable(int32_t sensorId) = 0;                                                               // +0x028
    virtual int32_t SetBatch(int32_t sensorId, int64_t samplingInterval, int64_t reportInterval) = 0;            // +0x030
    virtual int32_t SetMode(int32_t sensorId, int32_t mode) = 0;                                                 // +0x038
    virtual int32_t SetOption(int32_t sensorId, uint32_t option) = 0;                                            // +0x040
    virtual int32_t Register(int32_t groupId, const OpaqueSptr &callbackObj) = 0;                                // +0x048
    virtual int32_t Unregister(int32_t groupId, const OpaqueSptr &callbackObj) = 0;                              // +0x050
    virtual int32_t SetSaBatch(int32_t sensorId, int64_t samplingInterval, int64_t reportInterval) = 0;          // +0x058
    virtual int32_t GetDeviceSensorInfo(int32_t deviceId, std::vector<HdfSensorInformationVdi> &info) = 0;       // +0x060
    virtual int32_t GetSdcSensorInfo(std::vector<SdcSensorInfoVdi> &info) = 0;                                   // +0x068
    virtual int32_t Enable(SensorHandle sensorHandle) = 0;                                                       // +0x070
    virtual int32_t Disable(SensorHandle sensorHandle) = 0;                                                      // +0x078
    virtual int32_t SetBatch(SensorHandle sensorHandle, int64_t samplingInterval, int64_t reportInterval) = 0;   // +0x080
    virtual int32_t SetMode(SensorHandle sensorHandle, int32_t mode) = 0;                                        // +0x088
    virtual int32_t SetOption(SensorHandle sensorHandle, uint32_t option) = 0;                                   // +0x090
    virtual int32_t RegSensorPlugCallBack(const OpaqueSptr &callbackObj) = 0;                                    // +0x098
    virtual int32_t UnRegSensorPlugCallBack(const OpaqueSptr &callbackObj) = 0;                                  // +0x0a0
    virtual int32_t SetSaBatch(SensorHandle sensorHandle, int64_t samplingInterval, int64_t reportInterval) = 0; // +0x0a8
};

namespace {

// ---- Logging ----
int g_kmsg = -1;
void slog(const char *fmt, ...) {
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

int64_t boottimeNs() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

uint64_t monotonicMs() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

// ---- OHOS::RefBase dynamic helper (zero link-time dependency on libutils.z.so) ----
using RefFn = void (*)(void *refBase, const void *id);
RefFn g_incStrong = nullptr;
RefFn g_decStrong = nullptr;
bool g_refResolved = false;

void resolveRefFns() {
    if (g_refResolved) return;
    g_refResolved = true;
    g_incStrong = reinterpret_cast<RefFn>(dlsym(RTLD_DEFAULT, "_ZN4OHOS7RefBase12IncStrongRefEPKv"));
    g_decStrong = reinterpret_cast<RefFn>(dlsym(RTLD_DEFAULT, "_ZN4OHOS7RefBase12DecStrongRefEPKv"));
}

void *callbackToRefBase(void *cbPtr) {
    if (!cbPtr) return nullptr;
    const char *vptr = *reinterpret_cast<const char *const *>(cbPtr);
    if (!vptr) return nullptr;
    ptrdiff_t vbaseOff = *reinterpret_cast<const ptrdiff_t *>(vptr - 24);
    if (vbaseOff < 8 || vbaseOff > 4096 || (vbaseOff & 7) != 0) return nullptr;
    return reinterpret_cast<char *>(cbPtr) + vbaseOff;
}

void cbIncRef(void *cbPtr, const void *owner) {
    resolveRefFns();
    if (!g_incStrong || !cbPtr) return;
    if (void *rb = callbackToRefBase(cbPtr)) {
        g_incStrong(rb, owner);
    }
}

void cbDecRef(void *cbPtr, const void *owner) {
    resolveRefFns();
    if (!g_decStrong || !cbPtr) return;
    if (void *rb = callbackToRefBase(cbPtr)) {
        g_decStrong(rb, owner);
    }
}

// Invoke ISensorCallbackVdi vtable slot 3 (+0x18) = SensorCallbackVdi::OnDataEvent(const V3_0::HdfSensorEvents &).
int32_t invokeOnDataEvent(void *cbPtr, const V3_0::HdfSensorEvents &ev) {
    if (!cbPtr) return -1;
    using OnDataEventFn = int32_t (*)(void *, const V3_0::HdfSensorEvents &);
    void **vtable = *reinterpret_cast<void ***>(cbPtr);
    if (!vtable || !vtable[3]) return -1;
    auto fn = reinterpret_cast<OnDataEventFn>(vtable[3]);
    return fn(cbPtr, ev);
}

// ---- QRTR / QMI / SEE Protobuf wire layer ----
constexpr uint32_t kQrtrPortCtrl = 0xfffffffeU;
constexpr uint32_t kQrtrTypeNewServer = 4U;
constexpr uint32_t kQrtrTypeNewLookup = 10U;
constexpr uint32_t kSnsClientSvc = 400U;

constexpr uint8_t kQmiTypeReq = 0;
constexpr uint8_t kQmiTypeInd = 4;
constexpr uint16_t kSnsClientReqMsg = 0x0020;
constexpr uint16_t kSnsClientReportInd = 0x0021;
constexpr uint16_t kSnsClientJumboInd = 0x0022;

constexpr uint64_t kSuidLookupLo = 0xababababababababULL;
constexpr uint64_t kSuidLookupHi = 0xababababababababULL;
constexpr uint32_t kMsgIdSuidReq = 512;
constexpr uint32_t kMsgIdSuidEvent = 768;
constexpr uint32_t kMsgIdStdSensorConfig = 513;
constexpr uint32_t kMsgIdStdOnChangeConfig = 514;
constexpr uint32_t kMsgIdStdSensorEvent = 1025;
constexpr uint32_t kMsgIdHallEvent = 770;
constexpr uint32_t kMsgIdClientDisableReq = 120;

struct sockaddr_qrtr {
    sa_family_t sq_family;
    uint32_t sq_node;
    uint32_t sq_port;
};

struct qrtr_ctrl_pkt {
    uint32_t cmd;
    uint32_t service;
    uint32_t instance;
    uint32_t node;
    uint32_t port;
} __attribute__((packed));

struct qmi_hdr {
    uint8_t type;
    uint16_t txn_id;
    uint16_t msg_id;
    uint16_t msg_len;
} __attribute__((packed));

// Minimal protobuf writer
void pbPutVarint(std::vector<uint8_t> &out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back((uint8_t)((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back((uint8_t)v);
}

void pbPutFixed32(std::vector<uint8_t> &out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back((uint8_t)((v >> (i * 8)) & 0xff));
}

void pbPutFixed64(std::vector<uint8_t> &out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back((uint8_t)((v >> (i * 8)) & 0xff));
}

void pbPutBytes(std::vector<uint8_t> &out, uint8_t tag, const uint8_t *data, size_t len) {
    out.push_back(tag);
    pbPutVarint(out, len);
    out.insert(out.end(), data, data + len);
}

std::vector<uint8_t> buildSnsClientReqPb(uint64_t suidLo, uint64_t suidHi, uint32_t msgId,
                                         const std::vector<uint8_t> &innerPayload) {
    // Field 1: sns_std_suid
    std::vector<uint8_t> suid;
    suid.push_back(0x09);
    pbPutFixed64(suid, suidLo);
    suid.push_back(0x11);
    pbPutFixed64(suid, suidHi);

    // Field 3: suspend_config (proc=APSS(0), delivery=WAKEUP(0))
    std::vector<uint8_t> susp = {0x08, 0x00, 0x10, 0x00};

    // Field 4: sns_std_request { field 2 (0x12): payload }
    std::vector<uint8_t> stdReq;
    if (!innerPayload.empty()) {
        pbPutBytes(stdReq, 0x12, innerPayload.data(), innerPayload.size());
    }

    std::vector<uint8_t> req;
    pbPutBytes(req, 0x0a, suid.data(), suid.size());
    req.push_back(0x15); // field 2 = msg_id (fixed32!)
    pbPutFixed32(req, msgId);
    pbPutBytes(req, 0x1a, susp.data(), susp.size());
    pbPutBytes(req, 0x22, stdReq.data(), stdReq.size());
    return req;
}

bool sendSnsQmiReq(int fd, uint32_t node, uint32_t port, uint16_t txnId,
                   const std::vector<uint8_t> &pb) {
    if (pb.size() > 60000) return false;
    uint16_t pbLen = (uint16_t)pb.size();
    uint16_t tlv1Len = (uint16_t)(2 + pbLen);
    // TLV 0x01: [1B type][2B len][2B pbLen][pb]
    // TLV 0x10: [1B type][2B len=1][1B 0]
    uint16_t msgLen = (uint16_t)(3 + tlv1Len + 4);
    std::vector<uint8_t> pkt(sizeof(qmi_hdr) + msgLen);
    auto *hdr = reinterpret_cast<qmi_hdr *>(pkt.data());
    hdr->type = kQmiTypeReq;
    hdr->txn_id = txnId;
    hdr->msg_id = kSnsClientReqMsg;
    hdr->msg_len = msgLen;
    size_t off = sizeof(qmi_hdr);
    pkt[off++] = 0x01;
    pkt[off++] = (uint8_t)(tlv1Len & 0xff);
    pkt[off++] = (uint8_t)(tlv1Len >> 8);
    pkt[off++] = (uint8_t)(pbLen & 0xff);
    pkt[off++] = (uint8_t)(pbLen >> 8);
    memcpy(pkt.data() + off, pb.data(), pbLen);
    off += pbLen;
    pkt[off++] = 0x10;
    pkt[off++] = 0x01;
    pkt[off++] = 0x00;
    pkt[off++] = 0x00;

    struct sockaddr_qrtr dst {};
    dst.sq_family = AF_QIPCRTR;
    dst.sq_node = node;
    dst.sq_port = port;
    ssize_t rc = sendto(fd, pkt.data(), pkt.size(), 0,
                        reinterpret_cast<const struct sockaddr *>(&dst), sizeof(dst));
    return rc == (ssize_t)pkt.size();
}

// Minimal protobuf reader
bool pbReadVarint(const uint8_t *buf, size_t len, size_t &pos, uint64_t &val) {
    val = 0;
    int shift = 0;
    while (pos < len && shift < 64) {
        uint8_t b = buf[pos++];
        val |= (uint64_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
    }
    return false;
}

bool pbSkipField(const uint8_t *buf, size_t len, size_t &pos, uint32_t wire) {
    if (wire == 0) {
        uint64_t dummy = 0;
        return pbReadVarint(buf, len, pos, dummy);
    } else if (wire == 1) {
        if (pos + 8 > len) return false;
        pos += 8;
        return true;
    } else if (wire == 2) {
        uint64_t n = 0;
        if (!pbReadVarint(buf, len, pos, n) || pos + n > len) return false;
        pos += (size_t)n;
        return true;
    } else if (wire == 5) {
        if (pos + 4 > len) return false;
        pos += 4;
        return true;
    }
    return false;
}

uint32_t rdU32LE(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint64_t rdU64LE(const uint8_t *p) {
    return (uint64_t)rdU32LE(p) | ((uint64_t)rdU32LE(p + 4) << 32);
}

float rdF32LE(const uint8_t *p) {
    uint32_t u = rdU32LE(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

bool parseSuid(const uint8_t *buf, size_t len, uint64_t &lo, uint64_t &hi) {
    size_t pos = 0;
    bool hasLo = false, hasHi = false;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(buf, len, pos, tag)) break;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7);
        if (fn == 1 && wt == 1 && pos + 8 <= len) {
            lo = rdU64LE(buf + pos);
            pos += 8;
            hasLo = true;
        } else if (fn == 2 && wt == 1 && pos + 8 <= len) {
            hi = rdU64LE(buf + pos);
            pos += 8;
            hasHi = true;
        } else {
            if (!pbSkipField(buf, len, pos, wt)) break;
        }
    }
    return hasLo && hasHi;
}

bool lookupSnsService(uint32_t &outNode, uint32_t &outPort) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_qrtr local {};
    socklen_t slen = sizeof(local);
    if (getsockname(fd, reinterpret_cast<struct sockaddr *>(&local), &slen) < 0) {
        close(fd);
        return false;
    }

    struct qrtr_ctrl_pkt req {};
    req.cmd = kQrtrTypeNewLookup;
    req.service = kSnsClientSvc;
    struct sockaddr_qrtr ctrl {};
    ctrl.sq_family = AF_QIPCRTR;
    ctrl.sq_node = local.sq_node;
    ctrl.sq_port = kQrtrPortCtrl;
    if (sendto(fd, &req, sizeof(req), 0,
               reinterpret_cast<const struct sockaddr *>(&ctrl), sizeof(ctrl)) < 0) {
        close(fd);
        return false;
    }

    bool found = false;
    uint64_t deadline = monotonicMs() + 1000;
    while (monotonicMs() < deadline) {
        struct pollfd pfd {fd, POLLIN, 0};
        int rem = (int)(deadline - monotonicMs());
        if (rem <= 0) break;
        int pr = poll(&pfd, 1, rem);
        if (pr <= 0) break;
        struct qrtr_ctrl_pkt rsp {};
        ssize_t n = recv(fd, &rsp, sizeof(rsp), 0);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (rsp.cmd == kQrtrTypeNewServer) {
            if (rsp.service == 0 && rsp.node == 0 && rsp.port == 0) break; // end marker
            if (rsp.service == kSnsClientSvc && rsp.port != 0) {
                outNode = rsp.node;
                outPort = rsp.port;
                found = true;
            }
        }
    }
    close(fd);
    return found;
}

// Extract protobuf payload from QMI SNS_CLIENT_REPORT_IND (0x0021/0x0022) TLV 0x02.
bool extractIndPb(const uint8_t *pkt, size_t pktLen, const uint8_t *&outPb, size_t &outLen) {
    if (pktLen < sizeof(qmi_hdr)) return false;
    const auto *hdr = reinterpret_cast<const qmi_hdr *>(pkt);
    if (hdr->type != kQmiTypeInd) return false;
    if (hdr->msg_id != kSnsClientReportInd && hdr->msg_id != kSnsClientJumboInd) return false;
    size_t pos = sizeof(qmi_hdr);
    size_t end = std::min(pktLen, sizeof(qmi_hdr) + (size_t)hdr->msg_len);
    while (pos + 3 <= end) {
        uint8_t t = pkt[pos];
        uint16_t l = (uint16_t)(pkt[pos + 1] | ((uint16_t)pkt[pos + 2] << 8));
        pos += 3;
        if (pos + l > end) break;
        if (t == 0x02 && l >= 2) {
            uint16_t pbl16 = (uint16_t)(pkt[pos] | ((uint16_t)pkt[pos + 1] << 8));
            if (2 + (size_t)pbl16 <= l) {
                outPb = pkt + pos + 2;
                outLen = pbl16;
                return true;
            }
            if (l >= 4) {
                uint32_t pbl32 = rdU32LE(pkt + pos);
                if (4 + (size_t)pbl32 <= l) {
                    outPb = pkt + pos + 4;
                    outLen = pbl32;
                    return true;
                }
            }
        }
        pos += l;
    }
    return false;
}

bool querySuid(uint32_t node, uint32_t port, const char *dataType, uint64_t &outLo, uint64_t &outHi) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    std::vector<uint8_t> inner;
    pbPutBytes(inner, 0x0a, reinterpret_cast<const uint8_t *>(dataType), strlen(dataType));
    auto pb = buildSnsClientReqPb(kSuidLookupLo, kSuidLookupHi, kMsgIdSuidReq, inner);
    if (!sendSnsQmiReq(fd, node, port, 1, pb)) {
        close(fd);
        return false;
    }

    uint8_t buf[4096];
    uint64_t deadline = monotonicMs() + 1000;
    bool found = false;
    while (!found && monotonicMs() < deadline) {
        struct pollfd pfd {fd, POLLIN, 0};
        int rem = (int)(deadline - monotonicMs());
        if (rem <= 0) break;
        if (poll(&pfd, 1, rem) <= 0) break;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) continue;
        const uint8_t *evPb = nullptr;
        size_t evLen = 0;
        if (!extractIndPb(buf, (size_t)n, evPb, evLen)) continue;

        // Parse sns_client_event_msg -> repeated field 2 (sns_client_event)
        size_t pos = 0;
        while (pos < evLen && !found) {
            uint64_t tag = 0;
            if (!pbReadVarint(evPb, evLen, pos, tag)) break;
            uint32_t fn = (uint32_t)(tag >> 3);
            uint32_t wt = (uint32_t)(tag & 7);
            if (fn == 2 && wt == 2) {
                uint64_t subLen = 0;
                if (!pbReadVarint(evPb, evLen, pos, subLen) || pos + subLen > evLen) break;
                const uint8_t *sub = evPb + pos;
                pos += (size_t)subLen;

                uint32_t mid = 0;
                const uint8_t *pl = nullptr;
                size_t plLen = 0;
                size_t sp = 0;
                while (sp < subLen) {
                    uint64_t st = 0;
                    if (!pbReadVarint(sub, (size_t)subLen, sp, st)) break;
                    uint32_t sfn = (uint32_t)(st >> 3);
                    uint32_t swt = (uint32_t)(st & 7);
                    if (sfn == 1 && swt == 0) {
                        uint64_t v = 0;
                        if (pbReadVarint(sub, (size_t)subLen, sp, v)) mid = (uint32_t)v;
                    } else if (sfn == 1 && swt == 5 && sp + 4 <= subLen) {
                        mid = rdU32LE(sub + sp);
                        sp += 4;
                    } else if (sfn == 3 && swt == 2) {
                        uint64_t n3 = 0;
                        if (!pbReadVarint(sub, (size_t)subLen, sp, n3) || sp + n3 > subLen) break;
                        pl = sub + sp;
                        plLen = (size_t)n3;
                        sp += (size_t)n3;
                    } else {
                        if (!pbSkipField(sub, (size_t)subLen, sp, swt)) break;
                    }
                }
                if (mid == kMsgIdSuidEvent && pl && plLen > 0) {
                    size_t pp = 0;
                    while (pp < plLen) {
                        uint64_t pt = 0;
                        if (!pbReadVarint(pl, plLen, pp, pt)) break;
                        uint32_t pfn = (uint32_t)(pt >> 3);
                        uint32_t pwt = (uint32_t)(pt & 7);
                        if (pfn == 2 && pwt == 2) {
                            uint64_t sl = 0;
                            if (!pbReadVarint(pl, plLen, pp, sl) || pp + sl > plLen) break;
                            if (parseSuid(pl + pp, (size_t)sl, outLo, outHi)) {
                                found = true;
                                break;
                            }
                            pp += (size_t)sl;
                        } else {
                            if (!pbSkipField(pl, plLen, pp, pwt)) break;
                        }
                    }
                }
            } else {
                if (!pbSkipField(evPb, evLen, pos, wt)) break;
            }
        }
    }
    close(fd);
    return found;
}

// ---- Sensor Descriptor Table ----
struct SensorSpec {
    int32_t ohosId;
    const char *seeType;
    const char *name;
    const char *vendor;
    bool onChange;
    uint32_t outFloats;
    float maxRange;
    float accuracy;
    float power;
    int64_t minDelayNs;
    int64_t maxDelayNs;
};

constexpr SensorSpec kSensors[] = {
    {1,   "accel",         "icm4x607 Accelerometer",    "TDK InvenSense", false, 3, 156.9064f, 0.0048f, 0.25f,  5000000LL, 200000000LL},
    {2,   "gyro",          "icm4x607 Gyroscope",        "TDK InvenSense", false, 3, 34.9066f,  0.0011f, 0.65f,  5000000LL, 200000000LL},
    {5,   "ambient_light", "tcs3701 Ambient Light",     "AMS-OSRAM",      true,  3, 65535.0f,  1.0f,    0.20f, 100000000LL, 1000000000LL},
    {6,   "mag",           "mmc56x3x Magnetometer",     "MEMSIC",         false, 3, 3000.0f,   0.0625f, 0.40f, 10000000LL, 200000000LL},
    {10,  "hall",          "bu52053nvx Hall Effect",    "ROHM",           true,  1, 1.0f,      1.0f,    0.05f, 100000000LL, 1000000000LL},
    {257, "gravity",       "QTI Gravity",               "Qualcomm",       false, 3, 19.6133f,  0.0048f, 0.30f, 10000000LL, 200000000LL},
    {259, "rotv",          "QTI Rotation Vector",       "Qualcomm",       false, 4, 1.0f,      0.001f,  0.90f, 10000000LL, 200000000LL},
};
constexpr size_t kNumSensors = sizeof(kSensors) / sizeof(kSensors[0]);

struct SensorSlot {
    bool suidValid = false;
    uint64_t suidLo = 0;
    uint64_t suidHi = 0;
    bool desiredEnabled = false;
    bool active = false;
    int64_t samplingNs = 20000000LL; // 50 Hz default
    float appliedHz = 0.0f;
    int32_t mode = 1;
    int fd = -1;
    uint16_t txnId = 1;
    uint64_t eventCount = 0;
    int64_t lastEmitNs = 0;
};

struct CallbackEntry {
    int32_t groupId = 0;
    void *ptr = nullptr;
};

class Opd2404SensorImpl final : public ISensorInterfaceVdi {
public:
    ~Opd2404SensorImpl() override {
        stopWorker();
        std::lock_guard<std::mutex> lock(cbMu_);
        for (const auto &c : callbacks_) {
            cbDecRef(c.ptr, this);
        }
        callbacks_.clear();
    }

    int32_t Init() override {
        std::lock_guard<std::mutex> lock(mu_);
        if (inited_) return 0;
        inited_ = true;
        wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        stopFlag_.store(false);
        worker_ = std::thread([this]() { workerLoop(); });
        slog("[OPD_SNS] Init ok (%zu sensors configured, lazy ADSP SEE attach)", kNumSensors);
        return 0;
    }

    int32_t GetAllSensorInfo(std::vector<HdfSensorInformationVdi> &info) override {
        info.clear();
        info.reserve(kNumSensors);
        for (size_t i = 0; i < kNumSensors; ++i) {
            const auto &s = kSensors[i];
            HdfSensorInformationVdi item {};
            item.sensorName = s.name;
            item.vendorName = s.vendor;
            item.firmwareVersion = "1.0.0";
            item.hardwareVersion = "OPD2404";
            item.sensorTypeId = s.ohosId;
            item.sensorId = s.ohosId;
            item.deviceId = -1;
            item.sensorType = s.ohosId;
            item.sensorSubId = 0;
            item.location = 1;
            item.maxRange = s.maxRange;
            item.accuracy = s.accuracy;
            item.power = s.power;
            item.minDelay = s.minDelayNs;
            item.maxDelay = s.maxDelayNs;
            item.fifoMaxEventCount = 0;
            item.reserved = 0;
            info.push_back(std::move(item));
        }
        return 0;
    }

    int32_t Enable(int32_t sensorId) override {
        int idx = findIndex(sensorId);
        if (idx < 0) return -EINVAL;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!inited_) {
                inited_ = true;
                wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                stopFlag_.store(false);
                worker_ = std::thread([this]() { workerLoop(); });
            }
            slots_[idx].desiredEnabled = true;
            configDirty_ = true;
        }
        wakeWorker();
        slog("[OPD_SNS] Enable sensorId=%d (%s) interval=%lldns",
             sensorId, kSensors[idx].seeType, (long long)slots_[idx].samplingNs);
        return 0;
    }

    int32_t Disable(int32_t sensorId) override {
        int idx = findIndex(sensorId);
        if (idx < 0) return -EINVAL;
        {
            std::lock_guard<std::mutex> lock(mu_);
            slots_[idx].desiredEnabled = false;
            configDirty_ = true;
        }
        wakeWorker();
        slog("[OPD_SNS] Disable sensorId=%d (%s)", sensorId, kSensors[idx].seeType);
        return 0;
    }

    int32_t SetBatch(int32_t sensorId, int64_t samplingInterval, int64_t /*reportInterval*/) override {
        int idx = findIndex(sensorId);
        if (idx < 0) return -EINVAL;
        int64_t clamped = samplingInterval;
        if (clamped <= 0) clamped = 20000000LL;
        clamped = std::max(clamped, kSensors[idx].minDelayNs);
        clamped = std::min(clamped, kSensors[idx].maxDelayNs);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (slots_[idx].samplingNs != clamped) {
                slots_[idx].samplingNs = clamped;
                if (slots_[idx].desiredEnabled) configDirty_ = true;
            }
        }
        wakeWorker();
        return 0;
    }

    int32_t SetMode(int32_t sensorId, int32_t mode) override {
        int idx = findIndex(sensorId);
        if (idx < 0) return -EINVAL;
        std::lock_guard<std::mutex> lock(mu_);
        slots_[idx].mode = mode;
        return 0;
    }

    int32_t SetOption(int32_t sensorId, uint32_t /*option*/) override {
        return (findIndex(sensorId) >= 0) ? 0 : -EINVAL;
    }

    int32_t Register(int32_t groupId, const OpaqueSptr &callbackObj) override {
        if (!callbackObj.ptr) return -EINVAL;
        std::lock_guard<std::mutex> lock(cbMu_);
        for (const auto &c : callbacks_) {
            if (c.groupId == groupId && c.ptr == callbackObj.ptr) {
                return 0;
            }
        }
        cbIncRef(callbackObj.ptr, this);
        callbacks_.push_back({groupId, callbackObj.ptr});
        slog("[OPD_SNS] Register group=%d cb=%p total=%zu", groupId, callbackObj.ptr, callbacks_.size());
        return 0;
    }

    int32_t Unregister(int32_t groupId, const OpaqueSptr &callbackObj) override {
        if (!callbackObj.ptr) return -EINVAL;
        std::lock_guard<std::mutex> lock(cbMu_);
        for (auto it = callbacks_.begin(); it != callbacks_.end(); ++it) {
            if (it->groupId == groupId && it->ptr == callbackObj.ptr) {
                void *p = it->ptr;
                callbacks_.erase(it);
                cbDecRef(p, this);
                slog("[OPD_SNS] Unregister group=%d cb=%p remaining=%zu", groupId, p, callbacks_.size());
                return 0;
            }
        }
        return 0;
    }

    int32_t SetSaBatch(int32_t sensorId, int64_t samplingInterval, int64_t reportInterval) override {
        return SetBatch(sensorId, samplingInterval, reportInterval);
    }

    int32_t GetDeviceSensorInfo(int32_t /*deviceId*/, std::vector<HdfSensorInformationVdi> &info) override {
        return GetAllSensorInfo(info);
    }

    int32_t GetSdcSensorInfo(std::vector<SdcSensorInfoVdi> &info) override {
        info.clear();
        return 0;
    }

    int32_t Enable(SensorHandle h) override { return Enable(h.sensorType); }
    int32_t Disable(SensorHandle h) override { return Disable(h.sensorType); }
    int32_t SetBatch(SensorHandle h, int64_t s, int64_t r) override { return SetBatch(h.sensorType, s, r); }
    int32_t SetMode(SensorHandle h, int32_t mode) override { return SetMode(h.sensorType, mode); }
    int32_t SetOption(SensorHandle h, uint32_t opt) override { return SetOption(h.sensorType, opt); }
    int32_t RegSensorPlugCallBack(const OpaqueSptr &) override { return 0; }
    int32_t UnRegSensorPlugCallBack(const OpaqueSptr &) override { return 0; }
    int32_t SetSaBatch(SensorHandle h, int64_t s, int64_t r) override { return SetBatch(h.sensorType, s, r); }

private:
    static int findIndex(int32_t ohosId) {
        for (size_t i = 0; i < kNumSensors; ++i) {
            if (kSensors[i].ohosId == ohosId) return (int)i;
        }
        return -1;
    }

    void wakeWorker() {
        if (wakeFd_ >= 0) {
            uint64_t v = 1;
            (void)write(wakeFd_, &v, sizeof(v));
        }
    }

    void stopWorker() {
        stopFlag_.store(true);
        wakeWorker();
        if (worker_.joinable()) {
            worker_.join();
        }
        for (size_t i = 0; i < kNumSensors; ++i) {
            if (slots_[i].fd >= 0) {
                close(slots_[i].fd);
                slots_[i].fd = -1;
            }
        }
        if (wakeFd_ >= 0) {
            close(wakeFd_);
            wakeFd_ = -1;
        }
    }

    bool ensureServiceReady() {
        if (snsPort_ != 0) return true;
        uint64_t now = monotonicMs();
        if (now < nextLookupMs_) return false;
        nextLookupMs_ = now + 1000;
        uint32_t node = 0, port = 0;
        if (!lookupSnsService(node, port)) return false;
        snsNode_ = node;
        snsPort_ = port;
        slog("[OPD_SNS] Attached ADSP SNS_CLIENT_SVC at qrtr %u:%u", snsNode_, snsPort_);
        return true;
    }

    bool ensureSuid(size_t idx) {
        if (slots_[idx].suidValid) return true;
        if (!ensureServiceReady()) return false;
        uint64_t lo = 0, hi = 0;
        if (!querySuid(snsNode_, snsPort_, kSensors[idx].seeType, lo, hi)) {
            return false;
        }
        slots_[idx].suidLo = lo;
        slots_[idx].suidHi = hi;
        slots_[idx].suidValid = true;
        slog("[OPD_SNS] Resolved SUID %s -> %016llx:%016llx",
             kSensors[idx].seeType, (unsigned long long)lo, (unsigned long long)hi);
        return true;
    }

    void closeSensorFd(size_t idx) {
        if (slots_[idx].fd >= 0) {
            if (slots_[idx].suidValid && snsPort_ != 0) {
                auto pb = buildSnsClientReqPb(slots_[idx].suidLo, slots_[idx].suidHi,
                                              kMsgIdClientDisableReq, {});
                (void)sendSnsQmiReq(slots_[idx].fd, snsNode_, snsPort_, ++slots_[idx].txnId, pb);
            }
            close(slots_[idx].fd);
            slots_[idx].fd = -1;
        }
        slots_[idx].active = false;
        slots_[idx].appliedHz = 0.0f;
    }

    bool applySensorConfig(size_t idx, int64_t samplingNs) {
        if (!ensureSuid(idx)) return false;
        if (slots_[idx].fd < 0) {
            slots_[idx].fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (slots_[idx].fd < 0) return false;
        }
        const auto &spec = kSensors[idx];
        std::vector<uint8_t> inner;
        uint32_t msgId = kMsgIdStdOnChangeConfig;
        float hz = 0.0f;
        if (!spec.onChange) {
            msgId = kMsgIdStdSensorConfig;
            hz = (float)(1e9 / (double)samplingNs);
            if (hz < 5.0f) hz = 5.0f;
            if (hz > 100.0f) hz = 100.0f;
            uint32_t bits = 0;
            memcpy(&bits, &hz, sizeof(bits));
            inner.push_back(0x0d);
            pbPutFixed32(inner, bits);
        }
        auto pb = buildSnsClientReqPb(slots_[idx].suidLo, slots_[idx].suidHi, msgId, inner);
        if (!sendSnsQmiReq(slots_[idx].fd, snsNode_, snsPort_, ++slots_[idx].txnId, pb)) {
            close(slots_[idx].fd);
            slots_[idx].fd = -1;
            slots_[idx].active = false;
            snsPort_ = 0;
            return false;
        }
        slots_[idx].active = true;
        slots_[idx].appliedHz = hz;
        slog("[OPD_SNS] Streaming %s (id=%d) %s%.1fHz fd=%d",
             spec.seeType, spec.ohosId, spec.onChange ? "on-change " : "", hz, slots_[idx].fd);
        return true;
    }

    void syncDesiredState(bool &hasPendingAttach) {
        bool desired[kNumSensors];
        int64_t intervals[kNumSensors];
        {
            std::lock_guard<std::mutex> lock(mu_);
            configDirty_ = false;
            for (size_t i = 0; i < kNumSensors; ++i) {
                desired[i] = slots_[i].desiredEnabled;
                intervals[i] = slots_[i].samplingNs;
            }
        }
        hasPendingAttach = false;
        for (size_t i = 0; i < kNumSensors; ++i) {
            if (!desired[i]) {
                if (slots_[i].active || slots_[i].fd >= 0) {
                    closeSensorFd(i);
                }
                continue;
            }
            float wantHz = kSensors[i].onChange ? 0.0f
                           : std::clamp((float)(1e9 / (double)intervals[i]), 5.0f, 100.0f);
            bool needApply = !slots_[i].active ||
                             (!kSensors[i].onChange && fabsf(wantHz - slots_[i].appliedHz) > 0.5f);
            if (needApply) {
                if (!applySensorConfig(i, intervals[i])) {
                    hasPendingAttach = true;
                }
            }
        }
    }

    void dispatchEvent(size_t idx, const float *vals, size_t nVals, uint32_t accuracy) {
        const auto &spec = kSensors[idx];
        int64_t nowNs = boottimeNs();
        if (!spec.onChange) {
            int64_t minGap = slots_[idx].samplingNs * 7 / 10;
            if (slots_[idx].lastEmitNs != 0 && (nowNs - slots_[idx].lastEmitNs) < minGap) {
                return;
            }
        }
        slots_[idx].lastEmitNs = nowNs;
        slots_[idx].eventCount++;

        float packed[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        size_t copyN = std::min(nVals, (size_t)spec.outFloats);
        for (size_t i = 0; i < copyN; ++i) packed[i] = vals[i];

        V3_0::HdfSensorEvents ev {};
        ev.deviceId = -1;
        ev.sensorType = spec.ohosId;
        ev.sensorId = 0;
        ev.location = 1;
        ev.version = 1;
        ev.timestamp = nowNs;
        ev.option = (accuracy <= 3) ? accuracy : 3U;
        ev.mode = spec.onChange ? 2 : 1;
        size_t byteLen = (size_t)spec.outFloats * sizeof(float);
        ev.data.resize(byteLen);
        memcpy(ev.data.data(), packed, byteLen);
        ev.dataLen = (uint32_t)byteLen;

        // Snapshot callbacks with strong refs so OnDataEvent can safely re-enter Disable/Unregister
        std::vector<void *> targets;
        {
            std::lock_guard<std::mutex> lock(cbMu_);
            targets.reserve(callbacks_.size());
            for (const auto &c : callbacks_) {
                if (c.groupId == 0) { // TRADITIONAL_SENSOR_TYPE
                    cbIncRef(c.ptr, &targets);
                    targets.push_back(c.ptr);
                }
            }
        }
        for (void *cb : targets) {
            (void)invokeOnDataEvent(cb, ev);
            cbDecRef(cb, &targets);
        }

        if (slots_[idx].eventCount <= 3 || (slots_[idx].eventCount % 500) == 0) {
            slog("[OPD_SNS] ev #%llu %s(id=%d): [%.3f, %.3f, %.3f, %.3f] cbs=%zu",
                 (unsigned long long)slots_[idx].eventCount, spec.seeType, spec.ohosId,
                 packed[0], packed[1], packed[2], packed[3], targets.size());
        }
    }

    void handleSensorPacket(size_t idx, const uint8_t *pkt, size_t pktLen) {
        const uint8_t *evPb = nullptr;
        size_t evLen = 0;
        if (!extractIndPb(pkt, pktLen, evPb, evLen)) return;

        size_t pos = 0;
        while (pos < evLen) {
            uint64_t tag = 0;
            if (!pbReadVarint(evPb, evLen, pos, tag)) break;
            uint32_t fn = (uint32_t)(tag >> 3);
            uint32_t wt = (uint32_t)(tag & 7);
            if (fn == 2 && wt == 2) {
                uint64_t subLen = 0;
                if (!pbReadVarint(evPb, evLen, pos, subLen) || pos + subLen > evLen) break;
                const uint8_t *sub = evPb + pos;
                pos += (size_t)subLen;

                uint32_t mid = 0;
                const uint8_t *pl = nullptr;
                size_t plLen = 0;
                size_t sp = 0;
                while (sp < subLen) {
                    uint64_t st = 0;
                    if (!pbReadVarint(sub, (size_t)subLen, sp, st)) break;
                    uint32_t sfn = (uint32_t)(st >> 3);
                    uint32_t swt = (uint32_t)(st & 7);
                    if (sfn == 1 && swt == 0) {
                        uint64_t v = 0;
                        if (pbReadVarint(sub, (size_t)subLen, sp, v)) mid = (uint32_t)v;
                    } else if (sfn == 1 && swt == 5 && sp + 4 <= subLen) {
                        mid = rdU32LE(sub + sp);
                        sp += 4;
                    } else if (sfn == 3 && swt == 2) {
                        uint64_t n3 = 0;
                        if (!pbReadVarint(sub, (size_t)subLen, sp, n3) || sp + n3 > subLen) break;
                        pl = sub + sp;
                        plLen = (size_t)n3;
                        sp += (size_t)n3;
                    } else {
                        if (!pbSkipField(sub, (size_t)subLen, sp, swt)) break;
                    }
                }
                if (!pl || plLen == 0) continue;

                if (mid == kMsgIdStdSensorEvent) {
                    float vals[8] = {};
                    size_t nVals = 0;
                    uint32_t status = 3;
                    size_t pp = 0;
                    while (pp < plLen) {
                        uint64_t pt = 0;
                        if (!pbReadVarint(pl, plLen, pp, pt)) break;
                        uint32_t pfn = (uint32_t)(pt >> 3);
                        uint32_t pwt = (uint32_t)(pt & 7);
                        if (pfn == 1 && pwt == 5 && pp + 4 <= plLen) {
                            if (nVals < 8) vals[nVals++] = rdF32LE(pl + pp);
                            pp += 4;
                        } else if (pfn == 1 && pwt == 2) {
                            uint64_t bl = 0;
                            if (!pbReadVarint(pl, plLen, pp, bl) || pp + bl > plLen) break;
                            for (size_t k = 0; k + 4 <= (size_t)bl && nVals < 8; k += 4) {
                                vals[nVals++] = rdF32LE(pl + pp + k);
                            }
                            pp += (size_t)bl;
                        } else if (pfn == 2 && pwt == 0) {
                            uint64_t sv = 3;
                            if (pbReadVarint(pl, plLen, pp, sv)) status = (uint32_t)sv;
                        } else {
                            if (!pbSkipField(pl, plLen, pp, pwt)) break;
                        }
                    }
                    if (nVals > 0) {
                        dispatchEvent(idx, vals, nVals, status);
                    }
                } else if (mid == kMsgIdHallEvent && kSensors[idx].ohosId == 10) {
                    uint64_t hallType = 2; // 1=NEAR(closed), 2=FAR(open)
                    size_t pp = 0;
                    while (pp < plLen) {
                        uint64_t pt = 0;
                        if (!pbReadVarint(pl, plLen, pp, pt)) break;
                        uint32_t pfn = (uint32_t)(pt >> 3);
                        uint32_t pwt = (uint32_t)(pt & 7);
                        if (pfn == 1 && pwt == 0) {
                            (void)pbReadVarint(pl, plLen, pp, hallType);
                        } else {
                            if (!pbSkipField(pl, plLen, pp, pwt)) break;
                        }
                    }
                    float v = (hallType == 1) ? 1.0f : 0.0f;
                    dispatchEvent(idx, &v, 1, 3);
                }
            } else {
                if (!pbSkipField(evPb, evLen, pos, wt)) break;
            }
        }
    }

    void workerLoop() {
        uint8_t rxBuf[8192];
        bool pendingAttach = false;
        while (!stopFlag_.load()) {
            bool dirty = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                dirty = configDirty_;
            }
            if (dirty || pendingAttach) {
                syncDesiredState(pendingAttach);
            }

            struct pollfd pfds[kNumSensors + 1];
            int mapIdx[kNumSensors + 1];
            nfds_t nfds = 0;
            if (wakeFd_ >= 0) {
                pfds[nfds] = {wakeFd_, POLLIN, 0};
                mapIdx[nfds++] = -1;
            }
            for (size_t i = 0; i < kNumSensors; ++i) {
                if (slots_[i].fd >= 0) {
                    pfds[nfds] = {slots_[i].fd, POLLIN, 0};
                    mapIdx[nfds++] = (int)i;
                }
            }

            int timeoutMs = pendingAttach ? 1000 : 5000;
            int pr = poll(pfds, nfds, timeoutMs);
            if (pr <= 0) continue;

            for (nfds_t k = 0; k < nfds; ++k) {
                if (!(pfds[k].revents & (POLLIN | POLLERR | POLLHUP))) continue;
                int idx = mapIdx[k];
                if (idx < 0) {
                    uint64_t dummy = 0;
                    while (read(wakeFd_, &dummy, sizeof(dummy)) > 0) {}
                    continue;
                }
                while (true) {
                    ssize_t n = recv(slots_[idx].fd, rxBuf, sizeof(rxBuf), MSG_DONTWAIT);
                    if (n < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        slog("[OPD_SNS] QRTR recv err on %s (errno=%d), resetting ADSP link",
                             kSensors[idx].seeType, errno);
                        closeSensorFd((size_t)idx);
                        snsPort_ = 0;
                        slots_[idx].suidValid = false;
                        pendingAttach = true;
                        break;
                    }
                    if (n == 0) break;
                    handleSensorPacket((size_t)idx, rxBuf, (size_t)n);
                }
            }
        }
    }

    std::mutex mu_;
    std::mutex cbMu_;
    bool inited_ = false;
    bool configDirty_ = false;
    int wakeFd_ = -1;
    std::atomic<bool> stopFlag_{false};
    std::thread worker_;
    uint32_t snsNode_ = 0;
    uint32_t snsPort_ = 0;
    uint64_t nextLookupMs_ = 0;
    SensorSlot slots_[kNumSensors];
    std::vector<CallbackEntry> callbacks_;
};

// ---- HDF VDI Registration ----
struct HdfVdiBase {
    uint32_t moduleVersion;
    const char *moduleName;
    int (*CreateVdiInstance)(HdfVdiBase *vdiBase);
    int (*DestoryVdiInstance)(HdfVdiBase *vdiBase);
};

struct VdiWrapperSensor {
    HdfVdiBase base;
    ISensorInterfaceVdi *sensorModule;
};
static_assert(offsetof(VdiWrapperSensor, sensorModule) == 32, "sensorModule must be at +32");

Opd2404SensorImpl &singleton() {
    static Opd2404SensorImpl impl;
    return impl;
}

int CreateSensorVdiInstance(HdfVdiBase *vdiBase) {
    if (!vdiBase) return -1;
    auto *wrapper = reinterpret_cast<VdiWrapperSensor *>(vdiBase);
    wrapper->sensorModule = &singleton();
    slog("[OPD_SNS] CreateSensorVdiInstance ok (%p)", (void *)wrapper->sensorModule);
    return 0;
}

int DestroySensorVdiInstance(HdfVdiBase *vdiBase) {
    if (!vdiBase) return -1;
    auto *wrapper = reinterpret_cast<VdiWrapperSensor *>(vdiBase);
    wrapper->sensorModule = nullptr;
    return 0;
}

VdiWrapperSensor g_vdiWrapper = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "sensor_service",
        .CreateVdiInstance = CreateSensorVdiInstance,
        .DestoryVdiInstance = DestroySensorVdiInstance,
    },
    .sensorModule = nullptr,
};

} // namespace
} // namespace V1_1
} // namespace OHOS::HDI::Sensor

extern "C" __attribute__((visibility("default")))
OHOS::HDI::Sensor::V1_1::HdfVdiBase *hdfVdiDesc = &OHOS::HDI::Sensor::V1_1::g_vdiWrapper.base;
