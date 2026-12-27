// opd2404_pd_mapper.c - Lightweight zero-dependency Qualcomm Protection Domain Mapper
// (QMI SERVREG_LOCATOR_SERVICE 0x40 v1 inst 1 over AF_QIPCRTR) for OPD2404 (SM8650).
//
// Reads Qualcomm *.jsn service registry descriptors from /vendor/firmware_mnt/image
// (and optional /vendor/dsp) and answers kernel pdr_interface.ko SERVREG_GET_DOMAIN_LIST_REQ
// queries so ADSP charger_pd (pmic_glink + oplus_chg_v2), audio_pd, sensor_pd, and root_pd
// come up cleanly.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define QRTR_PORT_CTRL 0xfffffffeu
#define QRTR_TYPE_NEW_SERVER 4u

#define SERVREG_LOCATOR_SERVICE 0x40u
#define SERVREG_LOC_IND_REG_REQ 0x0020u
#define SERVREG_LOC_GET_DOMAIN_LIST_REQ 0x0021u
#define SERVREG_LOC_PFR_REQ 0x0022u

#define QMI_REQUEST  0u
#define QMI_RESPONSE 2u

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

typedef struct {
    char service[65];   // e.g. "tms/servreg"
    char domain[65];    // e.g. "msm/adsp/charger_pd"
    uint32_t instance;  // e.g. 74
    uint8_t data_valid;
    uint32_t data;
} PdEntry;

#define MAX_ENTRIES 64
static PdEntry g_entries[MAX_ENTRIES];
static int g_num_entries = 0;

static void klog(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, msg, strlen(msg)) < 0) {}
        close(fd);
    }
    fprintf(stderr, "%s", msg);
}

static int json_get_str(const char *start, const char *end, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(start, pat);
    if (!p || p >= end) return -1;
    p += strlen(pat);
    while (p < end && (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n')) p++;
    if (p >= end || *p != '"') return -1;
    p++;
    size_t i = 0;
    while (p < end && *p != '"' && i + 1 < out_sz) out[i++] = *p++;
    out[i] = '\0';
    return (i > 0) ? 0 : -1;
}

static int json_get_u32(const char *start, const char *end, const char *key, uint32_t *out) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(start, pat);
    if (!p || p >= end) return -1;
    p += strlen(pat);
    while (p < end && (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n')) p++;
    if (p >= end) return -1;
    char *ep = NULL;
    unsigned long v = strtoul(p, &ep, 0);
    if (ep == p) return -1;
    *out = (uint32_t)v;
    return 0;
}

static void parse_jsn_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    const char *dom = strstr(buf, "\"sr_domain\"");
    if (!dom) return;
    const char *dom_open = strchr(dom, '{');
    const char *dom_close = dom_open ? strchr(dom_open, '}') : NULL;
    if (!dom_open || !dom_close) return;

    char soc[32] = {0}, domain[32] = {0}, sub[32] = {0};
    uint32_t inst = 0;
    if (json_get_str(dom_open, dom_close, "soc", soc, sizeof(soc)) != 0 ||
        json_get_str(dom_open, dom_close, "domain", domain, sizeof(domain)) != 0 ||
        json_get_str(dom_open, dom_close, "subdomain", sub, sizeof(sub)) != 0 ||
        json_get_u32(dom_open, dom_close, "qmi_instance_id", &inst) != 0) {
        return;
    }

    const char *svcs = strstr(buf, "\"sr_service\"");
    if (!svcs) return;
    const char *arr_open = strchr(svcs, '[');
    const char *arr_close = arr_open ? strchr(arr_open, ']') : NULL;
    if (!arr_open || !arr_close) return;

    const char *cur = arr_open;
    while (cur < arr_close && g_num_entries < MAX_ENTRIES) {
        const char *obj_open = strchr(cur, '{');
        if (!obj_open || obj_open >= arr_close) break;
        const char *obj_close = strchr(obj_open, '}');
        if (!obj_close || obj_close > arr_close) break;

        char prov[32] = {0}, svc[32] = {0};
        uint32_t sdv = 0, sd = 0;
        if (json_get_str(obj_open, obj_close, "provider", prov, sizeof(prov)) == 0 &&
            json_get_str(obj_open, obj_close, "service", svc, sizeof(svc)) == 0) {
            (void)json_get_u32(obj_open, obj_close, "service_data_valid", &sdv);
            (void)json_get_u32(obj_open, obj_close, "service_data", &sd);
            PdEntry *e = &g_entries[g_num_entries];
            snprintf(e->service, sizeof(e->service), "%.30s/%.30s", prov, svc);
            snprintf(e->domain, sizeof(e->domain), "%.20s/%.20s/%.20s", soc, domain, sub);
            e->instance = inst;
            e->data_valid = (uint8_t)(sdv ? 1 : 0);
            e->data = sd;
            // Deduplicate identical service+domain+instance
            int dup = 0;
            for (int i = 0; i < g_num_entries; i++) {
                if (strcmp(g_entries[i].service, e->service) == 0 &&
                    strcmp(g_entries[i].domain, e->domain) == 0 &&
                    g_entries[i].instance == e->instance) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) g_num_entries++;
        }
        cur = obj_close + 1;
    }
}

static void load_jsn_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        if (len > 4 && strcmp(de->d_name + len - 4, ".jsn") == 0) {
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
            parse_jsn_file(full);
        }
    }
    closedir(d);
}

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void send_simple_ok(int fd, const struct sockaddr_qrtr *to, uint16_t txn_id, uint16_t msg_id) {
    uint8_t out[64];
    struct qmi_hdr *h = (struct qmi_hdr *)out;
    h->type = QMI_RESPONSE;
    h->txn_id = txn_id;
    h->msg_id = msg_id;
    size_t pos = sizeof(*h);
    out[pos++] = 0x02;
    put_u16(out + pos, 4); pos += 2;
    put_u16(out + pos, 0); pos += 2; // result = SUCCESS
    put_u16(out + pos, 0); pos += 2; // error = NONE
    h->msg_len = (uint16_t)(pos - sizeof(*h));
    (void)sendto(fd, out, pos, 0, (const struct sockaddr *)to, sizeof(*to));
}

static void handle_get_domain_list(int fd, const struct sockaddr_qrtr *to,
                                   uint16_t txn_id, const uint8_t *payload, size_t plen) {
    char svc_name[65] = {0};
    uint32_t offset = 0;

    size_t p = 0;
    while (p + 3 <= plen) {
        uint8_t t = payload[p];
        uint16_t l = get_u16(payload + p + 1);
        p += 3;
        if (p + l > plen) break;
        if (t == 0x01) {
            size_t cp = (l < sizeof(svc_name) - 1) ? l : sizeof(svc_name) - 1;
            memcpy(svc_name, payload + p, cp);
            svc_name[cp] = '\0';
        } else if (t == 0x10 && l >= 4) {
            offset = get_u32(payload + p);
        }
        p += l;
    }

    int match_idx[MAX_ENTRIES];
    int total = 0;
    for (int i = 0; i < g_num_entries; i++) {
        if (strcmp(g_entries[i].service, svc_name) == 0) {
            match_idx[total++] = i;
        }
    }

    uint8_t out[4096];
    struct qmi_hdr *h = (struct qmi_hdr *)out;
    h->type = QMI_RESPONSE;
    h->txn_id = txn_id;
    h->msg_id = SERVREG_LOC_GET_DOMAIN_LIST_REQ;
    size_t pos = sizeof(*h);

    // TLV 0x02: qmi_response_type_v01
    out[pos++] = 0x02;
    put_u16(out + pos, 4); pos += 2;
    put_u16(out + pos, 0); pos += 2; // result = SUCCESS
    put_u16(out + pos, 0); pos += 2; // error = NONE

    // TLV 0x10: total_domains (u16)
    out[pos++] = 0x10;
    put_u16(out + pos, 2); pos += 2;
    put_u16(out + pos, (uint16_t)total); pos += 2;

    // TLV 0x11: db_rev_count (u16)
    out[pos++] = 0x11;
    put_u16(out + pos, 2); pos += 2;
    put_u16(out + pos, 1); pos += 2;

    // TLV 0x12: domain_list (u8 count + entries)
    if ((int)offset < total) {
        size_t tlv_start = pos;
        out[pos++] = 0x12;
        size_t len_pos = pos;
        pos += 2;
        size_t cnt_pos = pos++;
        uint8_t cnt = 0;
        for (int i = (int)offset; i < total && cnt < 32; i++) {
            const PdEntry *e = &g_entries[match_idx[i]];
            size_t dlen = strlen(e->domain);
            if (dlen > 64) dlen = 64;
            if (pos + 1 + dlen + 4 + 1 + 4 > sizeof(out)) break;
            out[pos++] = (uint8_t)dlen;
            memcpy(out + pos, e->domain, dlen); pos += dlen;
            put_u32(out + pos, e->instance); pos += 4;
            out[pos++] = e->data_valid;
            put_u32(out + pos, e->data); pos += 4;
            cnt++;
        }
        out[cnt_pos] = cnt;
        put_u16(out + len_pos, (uint16_t)(pos - (tlv_start + 3)));
    }

    h->msg_len = (uint16_t)(pos - sizeof(*h));
    (void)sendto(fd, out, pos, 0, (const struct sockaddr *)to, sizeof(*to));

    char logbuf[192];
    snprintf(logbuf, sizeof(logbuf), "[OPD_PD] GET_DOMAIN_LIST svc='%s' off=%u -> total=%d\n",
             svc_name, offset, total);
    klog(logbuf);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    // Wait briefly for /vendor/firmware_mnt/image to be mounted if launched early
    for (int i = 0; i < 30 && g_num_entries == 0; i++) {
        load_jsn_dir("/vendor/firmware_mnt/image");
        load_jsn_dir("/vendor/dsp");
        if (g_num_entries == 0) usleep(200000);
    }

    char msg[256];
    snprintf(msg, sizeof(msg), "[OPD_PD] loaded %d service-domain entries\n", g_num_entries);
    klog(msg);
    for (int i = 0; i < g_num_entries; i++) {
        snprintf(msg, sizeof(msg), "[OPD_PD]   %.64s -> %.64s (inst=%u)\n",
                 g_entries[i].service, g_entries[i].domain, g_entries[i].instance);
        klog(msg);
    }

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(msg, sizeof(msg), "[OPD_PD] socket(AF_QIPCRTR) failed: %d (%s)\n", errno, strerror(errno));
        klog(msg);
        return 1;
    }

    struct sockaddr_qrtr sq;
    socklen_t slen = sizeof(sq);
    memset(&sq, 0, sizeof(sq));
    if (getsockname(fd, (struct sockaddr *)&sq, &slen) < 0) {
        snprintf(msg, sizeof(msg), "[OPD_PD] getsockname failed: %d\n", errno);
        klog(msg);
        close(fd);
        return 1;
    }

    struct qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_SERVER;
    pkt.service = SERVREG_LOCATOR_SERVICE;
    pkt.instance = (1u << 8) | 1u; // instance=1, version=1
    pkt.node = sq.sq_node;
    pkt.port = sq.sq_port;

    struct sockaddr_qrtr ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.sq_family = AF_QIPCRTR;
    ctrl.sq_node = sq.sq_node;
    ctrl.sq_port = QRTR_PORT_CTRL;

    if (sendto(fd, &pkt, sizeof(pkt), 0, (const struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        snprintf(msg, sizeof(msg), "[OPD_PD] NEW_SERVER announce failed: %d (%s)\n", errno, strerror(errno));
        klog(msg);
        close(fd);
        return 1;
    }

    snprintf(msg, sizeof(msg), "[OPD_PD] serving QMI 0x%x v1 inst 1 on qrtr %u:%u\n",
             SERVREG_LOCATOR_SERVICE, sq.sq_node, sq.sq_port);
    klog(msg);

    uint8_t buf[4096];
    for (;;) {
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
        if (n < 0) {
            if (errno == EINTR) continue;
            usleep(10000);
            continue;
        }
        if (from.sq_port == QRTR_PORT_CTRL) continue;
        if ((size_t)n < sizeof(struct qmi_hdr)) continue;

        const struct qmi_hdr *h = (const struct qmi_hdr *)buf;
        if (h->type != QMI_REQUEST) continue;

        const uint8_t *payload = buf + sizeof(*h);
        size_t plen = (size_t)n - sizeof(*h);
        if (h->msg_len < plen) plen = h->msg_len;

        if (h->msg_id == SERVREG_LOC_GET_DOMAIN_LIST_REQ) {
            handle_get_domain_list(fd, &from, h->txn_id, payload, plen);
        } else if (h->msg_id == SERVREG_LOC_IND_REG_REQ || h->msg_id == SERVREG_LOC_PFR_REQ) {
            send_simple_ok(fd, &from, h->txn_id, h->msg_id);
        }
    }
    return 0;
}
