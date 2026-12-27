// OPD2404 Qualcomm WCN7850 (Hamilton v2.0) Bluetooth Vendor Library for HarmonyOS 7.0 blue_host
// Implements exact QXS-W20 BLUETOOTH_VENDOR_LIB_INTERFACE ABI verified from vendor/lib64/libbt_vendor.z.so
// and vendor/lib64/libhci_interface_service_1.0.z.so.
//
// Features:
// - /dev/btpower power-sequencing (BT_CMD_PWR_CTRL = 0xbfad)
// - /dev/ttyHS0 GENI UART clock voting (TIOCPMGET 0x54ED / TIOCPMPUT 0x54EE)
// - 3.2 Mbps (QCA code 0x11) via TCSETS2/BOTHER
// - WCN7850 Hamilton v2.0 TLV firmware (hmtbtfw20.tlv) + board-matched NVM (hmtnv20.*)
// - In-memory NVM patching (TAG 2 BD_ADDR, TAG 17 UART 3.2M, TAG 27 deep sleep)
// - Pure-H4 socketpair bridge thread handling Qualcomm SIBS (0xFD/0xFE/0xFC) and filtering 0x2EDC diag ACL
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define BT_CMD_PWR_CTRL         0xbfadU
#define MSM_GENI_TIOCPMGET      0x54EDU
#define MSM_GENI_TIOCPMPUT      0x54EEU

#define EDL_PATCH_VER_REQ_CMD   0x19
#define EDL_PATCH_TLV_REQ_CMD   0x1E
#define EDL_GET_BOARD_ID        0x23
#define EDL_PATCH_CONFIG_CMD    0x28
#define MAX_TLV_SEG             243

#define IBS_WAKE_ACK            0xFC
#define IBS_WAKE_IND            0xFD
#define IBS_SLEEP_IND           0xFE

#define MSG_STACK_TO_HC_HCI_CMD 0x2000

// Linux termios2 for 3,200,000 bps (BOTHER)
struct k_termios2 {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_line;
    uint8_t c_cc[19];
    uint32_t c_ispeed, c_ospeed;
};
#define K_TCGETS2 0x802c542aU
#define K_TCSETS2 0x402c542bU
#define K_BOTHER  0010000U
#define K_CBAUD   0010017U

// Exact OHOS bt_vendor_interface_t / bt_vendor_callbacks_t ABI (verified against QXS libbt_vendor.z.so)
typedef enum {
    BTC_OP_RESULT_SUCCESS = 0,
    BTC_OP_RESULT_FAIL = 1,
} BtOpResultT;

typedef enum {
    BT_OP_POWER_ON = 0,
    BT_OP_POWER_OFF = 1,
    BT_OP_HCI_CHANNEL_OPEN = 2,
    BT_OP_HCI_CHANNEL_CLOSE = 3,
    BT_OP_INIT = 4,
    BT_OP_GET_OP_CODEC_CONFIG = 5,
    BT_OP_LPM_ENABLE = 6,
    BT_OP_LPM_DISABLE = 7,
    BT_OP_WAKEUP_LOCK = 8,
    BT_OP_WAKEUP_UNLOCK = 9,
    BT_OP_EVENT_CALLBACK = 10,
} BtOpcodeT;

typedef void (*BtPacketReadCallback)(void *buf);

typedef struct {
    size_t size;                                                              // +0x00
    void (*onInitCallback)(BtOpResultT result);                               // +0x08
    void *(*alloc)(int size);                                                 // +0x10
    void (*dealloc)(void *p);                                                 // +0x18
    size_t (*transmit)(uint16_t opcode, void *buf, BtPacketReadCallback cb);  // +0x20
} BtVendorCallbacksT;

typedef struct {
    size_t size;                                                              // +0x00
    int (*init)(const BtVendorCallbacksT *callbacks, const unsigned char *localAddr); // +0x08
    int (*op)(BtOpcodeT opcode, void *param);                                 // +0x10
    void (*close)(void);                                                      // +0x18
} BtVendorInterfaceT;

typedef struct {
    uint16_t event;
    uint16_t len;
    uint16_t offset;
    uint16_t layer_specific;
    uint8_t data[];
} HcBtHdr;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static const BtVendorCallbacksT *g_cb = NULL;
static uint8_t g_bdaddr[6] = { 0x00, 0x92, 0x1b, 0xd0, 0x7c, 0xb8 };
static int g_pwr_fd = -1;
static int g_uart_fd = -1;
static int g_sock_host = -1;   // returned to blue_host (H4Protocol)
static int g_sock_pump = -1;   // owned by pump thread
static int g_stop_pipe[2] = { -1, -1 };
static pthread_t g_pump_tid;
static int g_pump_running = 0;
static volatile int g_uart_voted = 0;

static void btlog(const char *fmt, ...) {
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "[OPD_BT] ");
    if (n < 0) n = 0;
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m > 0) {
        size_t tot = (size_t)n + (size_t)m;
        if (tot >= sizeof(buf) - 1) tot = sizeof(buf) - 2;
        buf[tot++] = '\n';
        int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
        if (kfd >= 0) {
            (void)write(kfd, buf, tot);
            close(kfd);
        }
    }
}

static int write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t off = 0;
    while (off < len) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, timeout_ms);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -2;
        ssize_t n = read(fd, buf + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return (int)off;
}

static int set_uart_baud(int fd, uint32_t bps, int rtscts) {
    struct k_termios2 t2;
    memset(&t2, 0, sizeof(t2));
    if (ioctl(fd, K_TCGETS2, &t2) < 0) return -1;
    t2.c_cflag &= ~K_CBAUD;
    t2.c_cflag |= K_BOTHER | CLOCAL | CREAD | CS8;
    t2.c_cflag &= ~(PARENB | CSTOPB);
    if (rtscts) t2.c_cflag |= CRTSCTS;
    else t2.c_cflag &= ~CRTSCTS;
    t2.c_iflag = 0;
    t2.c_oflag = 0;
    t2.c_lflag = 0;
    t2.c_cc[VMIN] = 1;
    t2.c_cc[VTIME] = 0;
    t2.c_ispeed = bps;
    t2.c_ospeed = bps;
    if (ioctl(fd, K_TCSETS2, &t2) < 0) return -1;
    return 0;
}

static int read_init_hci_event(int fd, uint8_t *buf, size_t cap, int timeout_ms) {
    if (cap < 8) return -1;
    for (int tries = 0; tries < 128; tries++) {
        uint8_t b = 0;
        int r = read_exact(fd, &b, 1, timeout_ms);
        if (r < 0) return r;
        if (b == IBS_WAKE_IND) {
            uint8_t ack = IBS_WAKE_ACK;
            (void)write_all(fd, &ack, 1);
            continue;
        }
        if (b == IBS_SLEEP_IND || b == IBS_WAKE_ACK) continue;
        if (b == 0x04) {
            buf[0] = b;
            r = read_exact(fd, buf + 1, 2, timeout_ms);
            if (r < 0) return r;
            uint8_t plen = buf[2];
            if ((size_t)(3 + plen) > cap) return -3;
            if (plen > 0) {
                r = read_exact(fd, buf + 3, plen, timeout_ms);
                if (r < 0) return r;
            }
            return 3 + plen;
        }
        if (b == 0x02) {
            uint8_t hdr[4];
            if (read_exact(fd, hdr, 4, timeout_ms) < 0) return -1;
            uint16_t acl_len = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
            uint8_t dump[512];
            size_t rem = acl_len;
            while (rem > 0) {
                size_t chunk = rem > sizeof(dump) ? sizeof(dump) : rem;
                if (read_exact(fd, dump, chunk, timeout_ms) < 0) return -1;
                rem -= chunk;
            }
            continue;
        }
    }
    return -4;
}

static uint8_t *load_fw_file(const char *path, size_t *out_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) { close(fd); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0;
    while (off < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + off, (size_t)st.st_size - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        off += (size_t)n;
    }
    close(fd);
    *out_len = (size_t)st.st_size;
    return buf;
}

static void patch_nvm(uint8_t *data, size_t flen, uint8_t baud_code, const uint8_t bda[6]) {
    size_t off = 4;
    while (off + 12 <= flen) {
        uint16_t tag_id = (uint16_t)data[off] | ((uint16_t)data[off + 1] << 8);
        uint16_t tag_len = (uint16_t)data[off + 2] | ((uint16_t)data[off + 3] << 8);
        if (off + 12 + tag_len > flen) break;
        uint8_t *val = data + off + 12;
        if (tag_id == 2 && tag_len == 6) {
            for (int i = 0; i < 6; i++) val[i] = bda[5 - i];
        } else if (tag_id == 17 && tag_len >= 3) {
            val[0] |= 0x81; // Enable Qualcomm SIBS (bit 7) + UART transport (bit 0)
            val[2] = baud_code;
        } else if (tag_id == 27 && tag_len >= 1) {
            val[0] |= 0x01; // Enable WCN7850 deep sleep so GENI UART can release wakelock
        }
        off += 12 + tag_len;
    }
}

static int download_tlv(int ufd, const char *path, int is_patch) {
    size_t flen = 0;
    uint8_t *data = load_fw_file(path, &flen);
    if (!data || flen < 16) {
        btlog("cannot load %s (errno=%d)", path, errno);
        free(data);
        return -1;
    }
    uint8_t tlv_type = data[0];
    uint8_t dl_mode = is_patch ? data[14] : 0;
    if (!is_patch && tlv_type == 2) {
        patch_nvm(data, flen, 0x11, g_bdaddr);
    }
    size_t off = 0;
    uint8_t pkt[260], evt[260];
    while (off < flen) {
        size_t chunk = flen - off;
        if (chunk > MAX_TLV_SEG) chunk = MAX_TLV_SEG;
        pkt[0] = 0x01;
        pkt[1] = 0x00;
        pkt[2] = 0xFC;
        pkt[3] = (uint8_t)(chunk + 2);
        pkt[4] = EDL_PATCH_TLV_REQ_CMD;
        pkt[5] = (uint8_t)chunk;
        memcpy(pkt + 6, data + off, chunk);
        if (write_all(ufd, pkt, chunk + 6) < 0) {
            free(data);
            return -1;
        }
        int wait_evt = is_patch ? ((dl_mode & 0x03) != 0x03) : 1;
        if (wait_evt) {
            int n = read_init_hci_event(ufd, evt, sizeof(evt), 2000);
            if (n < 0) {
                btlog("TLV %s wait_evt err=%d at off=%zu", path, n, off);
                free(data);
                return -1;
            }
            if (evt[1] == 0xFF) (void)read_init_hci_event(ufd, evt, sizeof(evt), 300);
        }
        off += chunk;
    }
    if (is_patch && ((dl_mode & 0x03) == 0x03)) {
        for (int i = 0; i < 4; i++) {
            if (read_init_hci_event(ufd, evt, sizeof(evt), 250) <= 0) break;
        }
    }
    free(data);
    return 0;
}

static int init_wcn7850_uart(int ufd) {
    uint8_t evt[260];
    if (ioctl(ufd, MSM_GENI_TIOCPMGET) < 0) {
        btlog("TIOCPMGET failed errno=%d", errno);
        return -1;
    }
    g_uart_voted = 1;
    if (set_uart_baud(ufd, 115200, 1) < 0) return -1;
    tcflush(ufd, TCIOFLUSH);
    usleep(20000);

    // 1. Version request
    uint8_t ver_cmd[] = { 0x01, 0x00, 0xFC, 0x01, EDL_PATCH_VER_REQ_CMD };
    if (write_all(ufd, ver_cmd, sizeof(ver_cmd)) < 0) return -1;
    int n = read_init_hci_event(ufd, evt, sizeof(evt), 2000);
    if (n < 7) { btlog("VER_REQ failed n=%d", n); return -1; }
    if (evt[1] == 0xFF) (void)read_init_hci_event(ufd, evt, sizeof(evt), 300);

    // 2. Switch to 3,200,000 bps (QCA code 0x11)
    uint8_t baud_cmd[] = { 0x01, 0x48, 0xFC, 0x01, 0x11 };
    if (set_uart_baud(ufd, 115200, 0) < 0) return -1;
    if (write_all(ufd, baud_cmd, sizeof(baud_cmd)) < 0) return -1;
    usleep(20000);
    if (set_uart_baud(ufd, 3200000, 1) < 0) return -1;
    n = read_init_hci_event(ufd, evt, sizeof(evt), 2000);
    if (n < 4) { btlog("SET_BAUD 3.2M failed n=%d", n); return -1; }

    // 3. Query board ID
    uint16_t board_id = 0;
    uint8_t bid_cmd[] = { 0x01, 0x00, 0xFC, 0x01, EDL_GET_BOARD_ID };
    if (write_all(ufd, bid_cmd, sizeof(bid_cmd)) == 0) {
        n = read_init_hci_event(ufd, evt, sizeof(evt), 1000);
        if (n >= 11 && evt[1] == 0x0E) {
            board_id = ((uint16_t)evt[9] << 8) | evt[10];
        } else if (n >= 8 && evt[1] == 0xFF) {
            board_id = ((uint16_t)evt[6] << 8) | evt[7];
            (void)read_init_hci_event(ufd, evt, sizeof(evt), 300);
        }
    }

    // 4. Patch config
    uint8_t cfg_cmd[] = { 0x01, 0x00, 0xFC, 0x05, EDL_PATCH_CONFIG_CMD, 0x01, 0x00, 0x00, 0x00 };
    if (write_all(ufd, cfg_cmd, sizeof(cfg_cmd)) == 0) {
        n = read_init_hci_event(ufd, evt, sizeof(evt), 1000);
        if (n > 0 && evt[1] == 0xFF) (void)read_init_hci_event(ufd, evt, sizeof(evt), 300);
    }

    // 5. Download RAM patch & NVM
    if (download_tlv(ufd, "/vendor/bt_firmware/image/hmtbtfw20.tlv", 1) < 0) return -1;

    char nvm_path[128];
    struct stat st;
    snprintf(nvm_path, sizeof(nvm_path), "/vendor/bt_firmware/image/hmtnv20.b%02x", board_id);
    if (board_id == 0 || stat(nvm_path, &st) != 0) {
        snprintf(nvm_path, sizeof(nvm_path), "/vendor/bt_firmware/image/hmtnv20.b%04x", board_id);
        if (board_id == 0 || stat(nvm_path, &st) != 0) {
            snprintf(nvm_path, sizeof(nvm_path), "/vendor/bt_firmware/image/hmtnv20.bin");
        }
    }
    if (download_tlv(ufd, nvm_path, 0) < 0) return -1;

    // 6. Boot patched firmware with HCI_Reset
    usleep(80000);
    tcflush(ufd, TCIFLUSH);
    uint8_t rst_cmd[] = { 0x01, 0x03, 0x0C, 0x00 };
    if (write_all(ufd, rst_cmd, sizeof(rst_cmd)) < 0) return -1;
    n = read_init_hci_event(ufd, evt, sizeof(evt), 2500);
    if (n < 7 || evt[1] != 0x0E || evt[6] != 0x00) {
        btlog("HCI_Reset failed n=%d", n);
        return -1;
    }
    btlog("WCN7850 initialized @ 3.2Mbps (board=0x%04x nvm=%s bda=%02x:%02x:%02x:%02x:%02x:%02x)",
          board_id, nvm_path, g_bdaddr[0], g_bdaddr[1], g_bdaddr[2], g_bdaddr[3], g_bdaddr[4], g_bdaddr[5]);
    return 0;
}

static void uart_vote_on(int ufd, int *log_cnt) {
    if (!g_uart_voted) {
        if (ioctl(ufd, MSM_GENI_TIOCPMGET) == 0) {
            g_uart_voted = 1;
            if (log_cnt && *log_cnt < 6) {
                (*log_cnt)++;
                btlog("SIBS wake -> TIOCPMGET (#%d)", *log_cnt);
            }
        }
    }
}

static void uart_vote_off(int ufd, int *log_cnt) {
    if (g_uart_voted) {
        (void)tcdrain(ufd);
        if (ioctl(ufd, MSM_GENI_TIOCPMPUT) == 0) {
            g_uart_voted = 0;
            if (log_cnt && *log_cnt < 6) {
                (*log_cnt)++;
                btlog("SIBS sleep -> TIOCPMPUT (#%d)", *log_cnt);
            }
        }
    }
}

// Forward one framed H4 packet from UART -> socketpair while handling SIBS (0xFD/0xFE/0xFC)
// and dropping Qualcomm FW diagnostic ACL packets (handle 0x2EDC).
static int pump_uart_packet(int ufd, int sfd, int *rx_asleep, int *got_wake_ack) {
    uint8_t pkt_type = 0;
    ssize_t n = read(ufd, &pkt_type, 1);
    if (n <= 0) return (n < 0 && (errno == EINTR || errno == EAGAIN)) ? 0 : -1;

    if (pkt_type == IBS_WAKE_IND) {
        *rx_asleep = 0;
        uint8_t ack = IBS_WAKE_ACK;
        (void)write_all(ufd, &ack, 1);
        return 0;
    }
    if (pkt_type == IBS_SLEEP_IND) {
        *rx_asleep = 1;
        return 0;
    }
    if (pkt_type == IBS_WAKE_ACK) {
        if (got_wake_ack) *got_wake_ack = 1;
        return 0;
    }
    *rx_asleep = 0;

    uint8_t hdr[4];
    size_t hdr_len = 0, payload_len = 0;
    int drop = 0;

    if (pkt_type == 0x04) { // HCI Event: 2-byte header (evt, plen)
        hdr_len = 2;
        if (read_exact(ufd, hdr, hdr_len, 2000) < 0) return -1;
        payload_len = hdr[1];
    } else if (pkt_type == 0x02) { // HCI ACL: 4-byte header (handle[2], len[2])
        hdr_len = 4;
        if (read_exact(ufd, hdr, hdr_len, 2000) < 0) return -1;
        uint16_t handle = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
        payload_len = (size_t)hdr[2] | ((size_t)hdr[3] << 8);
        if ((handle & 0x0FFF) == 0x0EDC || handle == 0x2EDC) drop = 1;
    } else if (pkt_type == 0x03) { // HCI SCO: 3-byte header (handle[2], len[1])
        hdr_len = 3;
        if (read_exact(ufd, hdr, hdr_len, 2000) < 0) return -1;
        payload_len = hdr[2];
    } else if (pkt_type == 0x05) { // HCI ISO: 4-byte header (handle[2], len[2] 14-bit)
        hdr_len = 4;
        if (read_exact(ufd, hdr, hdr_len, 2000) < 0) return -1;
        payload_len = ((size_t)hdr[2] | ((size_t)hdr[3] << 8)) & 0x3FFF;
    } else {
        // Ignore stray unknown byte without breaking connection
        return 0;
    }

    uint8_t stack_buf[2048];
    uint8_t *buf = stack_buf;
    size_t total = 1 + hdr_len + payload_len;
    if (total > sizeof(stack_buf)) {
        buf = (uint8_t *)malloc(total);
        if (!buf) return -1;
    }
    buf[0] = pkt_type;
    memcpy(buf + 1, hdr, hdr_len);
    if (payload_len > 0) {
        if (read_exact(ufd, buf + 1 + hdr_len, payload_len, 2000) < 0) {
            if (buf != stack_buf) free(buf);
            return -1;
        }
    }
    int rc = 0;
    if (!drop) {
        rc = write_all(sfd, buf, total);
    }
    if (buf != stack_buf) free(buf);
    return rc;
}

static void *bt_pump_thread(void *arg) {
    (void)arg;
    int ufd = g_uart_fd;
    int sfd = g_sock_pump;
    int stop_fd = g_stop_pipe[0];
    int rx_asleep = 0;
    int tx_asleep = 0;
    int wake_log_cnt = 0;
    int sleep_log_cnt = 0;
    uint8_t txbuf[4096];

    while (1) {
        struct pollfd pfds[3] = {
            { .fd = stop_fd, .events = POLLIN },
            { .fd = ufd,     .events = POLLIN },
            { .fd = sfd,     .events = POLLIN },
        };
        // Zero-polling infinite wait once UART is voted off; 1000ms idle timer while awake.
        int timeout_ms = g_uart_voted ? 1000 : -1;
        int r = poll(pfds, 3, timeout_ms);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) {
            // 1s of UART inactivity: put TX path to sleep and release GENI UART clock if RX is also asleep.
            if (!tx_asleep) {
                uint8_t slp = IBS_SLEEP_IND;
                if (write_all(ufd, &slp, 1) == 0) {
                    tx_asleep = 1;
                }
            }
            if (tx_asleep && rx_asleep) {
                uart_vote_off(ufd, &sleep_log_cnt);
            }
            continue;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) break;
        if (pfds[1].revents & POLLIN) {
            uart_vote_on(ufd, &wake_log_cnt);
            int dummy_ack = 0;
            if (pump_uart_packet(ufd, sfd, &rx_asleep, &dummy_ack) < 0) {
                btlog("pump RX ended (errno=%d)", errno);
                break;
            }
            if (tx_asleep && rx_asleep) {
                uart_vote_off(ufd, &sleep_log_cnt);
            }
        }
        if (pfds[2].revents & POLLIN) {
            ssize_t tn = read(sfd, txbuf, sizeof(txbuf));
            if (tn <= 0) {
                if (tn < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                break;
            }
            uart_vote_on(ufd, &wake_log_cnt);
            if (tx_asleep) {
                uint8_t wake = IBS_WAKE_IND;
                int got_ack = 0;
                (void)write_all(ufd, &wake, 1);
                for (int tries = 0; tries < 20 && !got_ack; tries++) {
                    struct pollfd up = { .fd = ufd, .events = POLLIN };
                    int pr = poll(&up, 1, 10);
                    if (pr > 0 && (up.revents & POLLIN)) {
                        if (pump_uart_packet(ufd, sfd, &rx_asleep, &got_ack) < 0) break;
                    } else if (pr == 0 && tries == 10) {
                        (void)write_all(ufd, &wake, 1);
                    }
                }
                tx_asleep = 0;
            }
            if (write_all(ufd, txbuf, (size_t)tn) < 0) {
                btlog("pump TX failed (errno=%d)", errno);
                break;
            }
        }
        if ((pfds[1].revents | pfds[2].revents) & (POLLERR | POLLHUP | POLLNVAL)) break;
    }
    return NULL;
}

static void stop_channel_locked(void) {
    if (g_pump_running) {
        if (g_stop_pipe[1] >= 0) {
            uint8_t b = 1;
            (void)write(g_stop_pipe[1], &b, 1);
        }
        if (g_sock_pump >= 0) shutdown(g_sock_pump, SHUT_RDWR);
        pthread_join(g_pump_tid, NULL);
        g_pump_running = 0;
    }
    if (g_stop_pipe[0] >= 0) { close(g_stop_pipe[0]); g_stop_pipe[0] = -1; }
    if (g_stop_pipe[1] >= 0) { close(g_stop_pipe[1]); g_stop_pipe[1] = -1; }
    if (g_sock_pump >= 0) { close(g_sock_pump); g_sock_pump = -1; }
    if (g_sock_host >= 0) { close(g_sock_host); g_sock_host = -1; }
    if (g_uart_fd >= 0) {
        if (g_uart_voted) {
            (void)ioctl(g_uart_fd, MSM_GENI_TIOCPMPUT);
            g_uart_voted = 0;
        }
        close(g_uart_fd);
        g_uart_fd = -1;
    }
}

static void power_off_locked(void) {
    if (g_pwr_fd >= 0) {
        (void)ioctl(g_pwr_fd, BT_CMD_PWR_CTRL, 0);
        close(g_pwr_fd);
        g_pwr_fd = -1;
    }
}

static int opd_bt_init(const BtVendorCallbacksT *callbacks, const unsigned char *localAddr) {
    pthread_mutex_lock(&g_lock);
    if (!callbacks) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    g_cb = callbacks;
    if (localAddr) {
        int nonzero = 0;
        for (int i = 0; i < 6; i++) nonzero |= localAddr[i];
        if (nonzero) memcpy(g_bdaddr, localAddr, 6);
    }
    btlog("init ok (bda=%02x:%02x:%02x:%02x:%02x:%02x)",
          g_bdaddr[0], g_bdaddr[1], g_bdaddr[2], g_bdaddr[3], g_bdaddr[4], g_bdaddr[5]);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int opd_bt_op(BtOpcodeT opcode, void *param) {
    switch (opcode) {
    case BT_OP_POWER_ON: {
        pthread_mutex_lock(&g_lock);
        stop_channel_locked();
        power_off_locked();
        g_pwr_fd = open("/dev/btpower", O_RDWR | O_CLOEXEC);
        if (g_pwr_fd < 0) {
            btlog("open /dev/btpower failed errno=%d", errno);
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        (void)ioctl(g_pwr_fd, BT_CMD_PWR_CTRL, 0);
        usleep(100000);
        int r = ioctl(g_pwr_fd, BT_CMD_PWR_CTRL, 1);
        usleep(150000);
        btlog("BT_OP_POWER_ON -> %d", r);
        pthread_mutex_unlock(&g_lock);
        return (r < 0) ? -1 : 0;
    }

    case BT_OP_POWER_OFF: {
        pthread_mutex_lock(&g_lock);
        stop_channel_locked();
        power_off_locked();
        btlog("BT_OP_POWER_OFF done");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    case BT_OP_HCI_CHANNEL_OPEN: {
        int *fds = (int *)param;
        if (!fds) return -1;
        pthread_mutex_lock(&g_lock);
        stop_channel_locked();

        g_uart_fd = open("/dev/ttyHS0", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (g_uart_fd < 0) {
            btlog("open /dev/ttyHS0 failed errno=%d", errno);
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        if (init_wcn7850_uart(g_uart_fd) < 0) {
            stop_channel_locked();
            pthread_mutex_unlock(&g_lock);
            return -1;
        }

        int sv[2] = { -1, -1 };
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0 || pipe2(g_stop_pipe, O_CLOEXEC) < 0) {
            btlog("socketpair/pipe failed errno=%d", errno);
            if (sv[0] >= 0) close(sv[0]);
            if (sv[1] >= 0) close(sv[1]);
            stop_channel_locked();
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        int sz = 262144;
        (void)setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
        (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
        (void)setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
        (void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));

        g_sock_host = sv[0];
        g_sock_pump = sv[1];
        if (pthread_create(&g_pump_tid, NULL, bt_pump_thread, NULL) != 0) {
            btlog("pthread_create failed");
            stop_channel_locked();
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        g_pump_running = 1;
        fds[0] = fds[1] = fds[2] = fds[3] = g_sock_host;
        btlog("BT_OP_HCI_CHANNEL_OPEN ok -> fd=%d", g_sock_host);
        pthread_mutex_unlock(&g_lock);
        return 1; // H4 single channel
    }

    case BT_OP_HCI_CHANNEL_CLOSE: {
        pthread_mutex_lock(&g_lock);
        stop_channel_locked();
        btlog("BT_OP_HCI_CHANNEL_CLOSE done");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    case BT_OP_INIT: {
        // Send standard HCI_Reset (0x0C03) via OHOS H4Protocol so onInitCallback runs asynchronously
        // on HciWatcher thread after VendorInterface::Initialize releases mutex_.
        const BtVendorCallbacksT *cb = g_cb;
        if (!cb || !cb->onInitCallback) return -1;
        if (cb->alloc && cb->dealloc && cb->transmit) {
            HcBtHdr *hdr = (HcBtHdr *)cb->alloc((int)(sizeof(HcBtHdr) + 3));
            if (hdr) {
                hdr->event = MSG_STACK_TO_HC_HCI_CMD;
                hdr->len = 3;
                hdr->offset = 0;
                hdr->layer_specific = 0;
                hdr->data[0] = 0x03; // HCI_Reset LSB
                hdr->data[1] = 0x0C; // HCI_Reset MSB
                hdr->data[2] = 0x00; // param len 0
                btlog("BT_OP_INIT sending HCI_Reset via H4Protocol");
                cb->transmit(0x0C03, hdr, NULL);
                cb->dealloc(hdr);
                return 0;
            }
        }
        cb->onInitCallback(BTC_OP_RESULT_SUCCESS);
        return 0;
    }

    case BT_OP_EVENT_CALLBACK: {
        const HcBtHdr *evt = (const HcBtHdr *)param;
        const BtVendorCallbacksT *cb = g_cb;
        if (evt && cb && cb->onInitCallback && evt->len >= 6) {
            uint16_t cmd_op = (uint16_t)evt->data[3] | ((uint16_t)evt->data[4] << 8);
            if (cmd_op == 0x0C03) {
                btlog("BT_OP_EVENT_CALLBACK HCI_Reset complete (status=0x%02x) -> onInitCallback(SUCCESS)",
                      evt->data[5]);
                cb->onInitCallback(evt->data[5] == 0 ? BTC_OP_RESULT_SUCCESS : BTC_OP_RESULT_FAIL);
            }
        }
        return 0;
    }

    case BT_OP_GET_OP_CODEC_CONFIG:
    case BT_OP_LPM_ENABLE:
    case BT_OP_LPM_DISABLE:
    case BT_OP_WAKEUP_LOCK:
    case BT_OP_WAKEUP_UNLOCK:
    default:
        return 0;
    }
}

static void opd_bt_close(void) {
    pthread_mutex_lock(&g_lock);
    stop_channel_locked();
    power_off_locked();
    g_cb = NULL;
    btlog("cleanup done");
    pthread_mutex_unlock(&g_lock);
}

__attribute__((visibility("default")))
const BtVendorInterfaceT BLUETOOTH_VENDOR_LIB_INTERFACE = {
    .size = sizeof(BtVendorInterfaceT),
    .init = opd_bt_init,
    .op = opd_bt_op,
    .close = opd_bt_close,
};
