// opd2404_early_init.c - First-stage init (/init and /bin/init_early) inside init_boot_a
// for OnePlus Pad Pro (OPD2404, SM8650 pineapple, Linux 6.1.141) + Commercial HarmonyOS 7.0.
//
// Safety guarantee:
//   - Loads vendor_boot's SPMI + SDAM + qcom-reboot-reason modules first so reboot("bootloader")
//     reliably returns OPD2404 to fastboot without physical buttons.
//   - Any fatal stage-1 error OR failing to see /data/.opd_boot_ok within 150s automatically
//     reboots straight into fastboot (LINUX_REBOOT_CMD_RESTART2, "bootloader").
//   - Parses Android LP v10.2 super metadata (3 slots, _a) on 1d84000.ufshc, maps all HMOS 7.0
//     logical partitions via dm-linear, mounts system(erofs) -> /usr, switch_root, mounts all
//     remaining partitions, and execs /bin/init --second-stage <uptime_us>.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/major.h>
#include <linux/reboot.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define LP_GEOMETRY_MAGIC 0x616c4467U
#define LP_HEADER_MAGIC   0x414C5030U
#define LP_RESERVED_BYTES 4096U
#define LP_GEOMETRY_SIZE  4096U
#define LP_TARGET_LINEAR  0U
#define LP_MAX_NAME_LEN   36U

#define DM_CTRL_PATH      "/dev/mapper/control"
#define DM_ALIGN_MASK     7U
#define DM_ALIGN(x)       (((x) + DM_ALIGN_MASK) & ~DM_ALIGN_MASK)

#define UFS_BY_NAME_DIR   "/dev/block/platform/soc/1d84000.ufshc/by-name"
#define BY_NAME_DIR       "/dev/block/by-name"
#define MAPPER_DIR        "/dev/block/mapper"
#define SUPER_PATH        "/dev/block/by-name/super"
#define SUPER_UFS_PATH    "/dev/block/platform/soc/1d84000.ufshc/by-name/super"

#ifndef MODULE_INIT_IGNORE_MODVERSIONS
#define MODULE_INIT_IGNORE_MODVERSIONS 1
#endif
#ifndef MODULE_INIT_IGNORE_VERMAGIC
#define MODULE_INIT_IGNORE_VERMAGIC 2
#endif

#define MAX_MOD_ENTRIES 1024
#define MAX_BLOCKLIST   128
#define MAX_SOFTDEPS    128
#define WATCHDOG_SECS   150

static int g_kmsg_fd = -1;

static void klog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    buf[n] = '\0';
    if (g_kmsg_fd >= 0) { if (write(g_kmsg_fd, buf, (size_t)n) < 0) {} }
}

static int write_str(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, s, strlen(s));
    int err = (n < 0) ? -errno : 0;
    close(fd);
    return err;
}

static void dump_dmesg_over_usb_acm_before_fastboot(void) {
    // Only works if /lib/modules still exists (before switch_root); safe no-op after switch_root.
    if (access("/sys/devices/platform/soc/a600000.ssusb/mode", F_OK) != 0 &&
        access("/lib/modules/dwc3-msm.ko", F_OK) == 0) {
        // Best-effort load USB gadget deps if not loaded yet
        static const char *const kUsbMods[] = {
            "/lib/modules/qcom-ipcc.ko", "/lib/modules/qcom_glink.ko", "/lib/modules/qcom_glink_smem.ko",
            "/lib/modules/qcom_smd.ko", "/lib/modules/rproc_qcom_common.ko", "/lib/modules/qmi_helpers.ko",
            "/lib/modules/pdr_interface.ko", "/lib/modules/pmic_glink.ko", "/lib/modules/ucsi_glink.ko",
            "/lib/modules/msm_gpi.ko", "/lib/modules/i2c-msm-geni.ko", "/lib/modules/redriver.ko",
            "/lib/modules/repeater.ko", "/lib/modules/oplus_mm_kevent.ko", "/lib/modules/oplus_mm_kevent_fb.ko",
            "/lib/modules/ufcs_class.ko", "/lib/modules/oplus_chg_v2.ko", "/lib/modules/wcd_usbss_i2c.ko",
            "/lib/modules/phy-generic.ko", "/lib/modules/phy-msm-ssusb-qmp.ko", "/lib/modules/eud.ko",
            "/lib/modules/repeater-qti-pmic-eusb2.ko", "/lib/modules/phy-msm-snps-eusb2.ko",
            "/lib/modules/nb7vpq904m.ko", "/lib/modules/dwc3-msm.ko",
        };
        for (size_t i = 0; i < sizeof(kUsbMods) / sizeof(kUsbMods[0]); i++) {
            int fd = open(kUsbMods[i], O_RDONLY | O_CLOEXEC);
            if (fd >= 0) { (void)syscall(__NR_finit_module, fd, "", 0); close(fd); }
        }
        usleep(500000);
    }
    if (access("/sys/devices/platform/soc/a600000.ssusb/mode", F_OK) != 0) return;
    (void)write_str("/sys/devices/platform/soc/a600000.ssusb/mode", "peripheral\n");
    (void)write_str("/sys/class/usb_role/a600000.ssusb-role-switch/role", "device\n");
    (void)write_str("/sys/class/usb_role/a600000.dwc3-role-switch/role", "device\n");
    for (int i = 0; i < 30 && access("/sys/class/udc/a600000.dwc3", F_OK) != 0; i++) usleep(100000);
    if (access("/sys/class/udc/a600000.dwc3", F_OK) != 0) return;

    mkdir("/config", 0755);
    (void)mount("none", "/config", "configfs", 0, NULL);
    (void)write_str("/config/usb_gadget/g1/UDC", "\n");
    usleep(200000);
    mkdir("/config/usb_gadget/err", 0755);
    mkdir("/config/usb_gadget/err/strings/0x409", 0755);
    mkdir("/config/usb_gadget/err/functions/acm.gs0", 0755);
    mkdir("/config/usb_gadget/err/configs/c.1", 0755);
    mkdir("/config/usb_gadget/err/configs/c.1/strings/0x409", 0755);
    (void)write_str("/config/usb_gadget/err/idVendor", "0x18d1\n");
    (void)write_str("/config/usb_gadget/err/idProduct", "0x4ee1\n");
    (void)write_str("/config/usb_gadget/err/bcdUSB", "0x0200\n");
    (void)write_str("/config/usb_gadget/err/strings/0x409/serialnumber", "OPD2404ERR\n");
    (void)write_str("/config/usb_gadget/err/strings/0x409/manufacturer", "OnePlus\n");
    (void)write_str("/config/usb_gadget/err/strings/0x409/product", "OPD2404 Stage1 Error ACM\n");
    (void)write_str("/config/usb_gadget/err/configs/c.1/strings/0x409/configuration", "acm\n");
    if (symlink("/config/usb_gadget/err/functions/acm.gs0", "/config/usb_gadget/err/configs/c.1/acm.gs0") < 0) {}
    if (write_str("/config/usb_gadget/err/UDC", "a600000.dwc3\n") != 0) return;

    usleep(500000);
    FILE *fp = fopen("/sys/class/tty/ttyGS0/dev", "r");
    if (fp) {
        unsigned maj = 0, min = 0;
        if (fscanf(fp, "%u:%u", &maj, &min) == 2) {
            unlink("/dev/ttyGS0");
            mknod("/dev/ttyGS0", S_IFCHR | 0666, makedev(maj, min));
        }
        fclose(fp);
    }
    char *kbuf = malloc(131072);
    int klen = kbuf ? klogctl(3, kbuf, 131071) : 0;
    if (klen < 0) klen = 0;
    if (kbuf) kbuf[klen] = '\0';
    for (int s = 0; s < 15; s++) {
        int tfd = open("/dev/ttyGS0", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (tfd >= 0) {
            const char *hdr = "\n=== OPD2404 HM7 ERR LOG START ===\n";
            if (write(tfd, hdr, strlen(hdr)) > 0 && kbuf && klen > 0) {
                int off = (klen > 32768) ? (klen - 32768) : 0;
                while (off < klen) {
                    ssize_t w = write(tfd, kbuf + off, (size_t)(klen - off));
                    if (w > 0) off += (int)w; else break;
                }
            }
            const char *ftr = "\n=== OPD2404 HM7 ERR LOG END ===\n";
            if (write(tfd, ftr, strlen(ftr)) < 0) {}
            close(tfd);
        }
        sleep(1);
    }
    free(kbuf);
}

static void reboot_to_fastboot(const char *reason) {
    klog("[OPD_HM7] AUTO-FASTBOOT triggered: %s", reason);
    dump_dmesg_over_usb_acm_before_fastboot();
    sync();
    sleep(1);
    syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_RESTART2, "bootloader");
    reboot(RB_AUTOBOOT);
    _exit(1);
}

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t struct_size;
    uint8_t checksum[32];
    uint32_t metadata_max_size;
    uint32_t metadata_slot_count;
    uint32_t logical_block_size;
} LpGeometry;

typedef struct __attribute__((packed)) {
    uint32_t offset;
    uint32_t num_entries;
    uint32_t entry_size;
} LpTableDesc;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t major_version;
    uint16_t minor_version;
    uint32_t header_size;
    uint8_t header_checksum[32];
    uint32_t tables_size;
    uint8_t tables_checksum[32];
    LpTableDesc partitions;
    LpTableDesc extents;
    LpTableDesc groups;
    LpTableDesc block_devices;
} LpHeader;

typedef struct __attribute__((packed)) {
    char name[LP_MAX_NAME_LEN];
    uint32_t attributes;
    uint32_t first_extent_index;
    uint32_t num_extents;
    uint32_t group_index;
} LpPartition;

typedef struct __attribute__((packed)) {
    uint64_t num_sectors;
    uint32_t target_type;
    uint64_t target_data;
    uint32_t target_source;
} LpExtent;

typedef struct {
    char key[96];
    char path[192];
    char *deps;
    uint8_t state;
} ModDepEntry;

typedef struct {
    char mod[96];
    char pre[192];
} ModSoftDep;

typedef struct {
    ModDepEntry *entries;
    int numEntries;
    char blocklist[MAX_BLOCKLIST][96];
    int numBlocklist;
    ModSoftDep softdeps[MAX_SOFTDEPS];
    int numSoftdeps;
    int totalLoaded;
} ModLoaderCtx;

static void NormalizeModName(const char *src, char *dst, size_t dstLen) {
    const char *base = strrchr(src, '/');
    base = base ? (base + 1) : src;
    size_t i = 0;
    while (base[i] != '\0' && i + 1 < dstLen) {
        if (strcmp(base + i, ".ko") == 0) break;
        dst[i] = (base[i] == '-') ? '_' : base[i];
        i++;
    }
    dst[i] = '\0';
}

static char g_cmdline[16384] = {0};

static void ReadCmdline(void) {
    g_cmdline[0] = '\0';
    size_t pos = 0;
    const char *files[] = {"/proc/cmdline", "/proc/bootconfig"};
    for (int f = 0; f < 2; f++) {
        int fd = open(files[f], O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        if (pos > 0 && pos + 2 < sizeof(g_cmdline)) g_cmdline[pos++] = ' ';
        ssize_t n = read(fd, g_cmdline + pos, sizeof(g_cmdline) - pos - 1);
        close(fd);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                char c = g_cmdline[pos + (size_t)i];
                if (c == '\n' || c == '\r') g_cmdline[pos + (size_t)i] = ' ';
            }
            pos += (size_t)n;
            g_cmdline[pos] = '\0';
        }
    }
}

static void BuildModParams(const char *modKey, char *out, size_t outLen) {
    out[0] = '\0';
    if (!g_cmdline[0] || !modKey[0]) return;
    size_t outPos = 0;
    const char *p = g_cmdline;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p;
        bool inQ = false;
        while (*p && (inQ || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') inQ = !inQ;
            p++;
        }
        size_t tlen = (size_t)(p - start);
        const char *dot = memchr(start, '.', tlen);
        const char *eq = memchr(start, '=', tlen);
        if (dot && (!eq || dot < eq)) {
            size_t plen = (size_t)(dot - start);
            if (plen > 0 && plen < 96) {
                char tm[96];
                for (size_t i = 0; i < plen; i++) tm[i] = (start[i] == '-') ? '_' : start[i];
                tm[plen] = '\0';
                if (strcmp(tm, modKey) == 0) {
                    const char *ps = dot + 1;
                    size_t pl = (size_t)(start + tlen - ps);
                    if (pl > 0 && ps[pl - 1] != '=' && outPos + pl + 2 < outLen) {
                        if (outPos > 0) out[outPos++] = ' ';
                        memcpy(out + outPos, ps, pl);
                        outPos += pl;
                        out[outPos] = '\0';
                    }
                }
            }
        }
    }
}

static int LoadOneModule(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char norm[96], params[1024];
    NormalizeModName(path, norm, sizeof(norm));
    BuildModParams(norm, params, sizeof(params));
    long rc = syscall(__NR_finit_module, fd, params, 0);
    int err = errno;
    if (rc != 0 && err != EEXIST && (err == ENOEXEC || err == EINVAL)) {
        rc = syscall(__NR_finit_module, fd, params,
                     MODULE_INIT_IGNORE_MODVERSIONS | MODULE_INIT_IGNORE_VERMAGIC);
        err = errno;
    }
    close(fd);
    return (rc == 0 || err == EEXIST) ? 0 : -1;
}

static bool IsBlocklisted(const ModLoaderCtx *ctx, const char *normName) {
    static const char *const kHardBlocklist[] = {
        "oplus_bsp_dfr_init_watchdog",
        "oplus_bsp_dfr_phoenix",
        "oplus_bsp_dfr_pmic_watchdog",
        "oplus_bsp_dfr_qcom_enhance_watchdog",
        "oplus_bsp_dfr_kp_freeze_detect",
        "oplus_bsp_dfr_hung_task_enhance",
        "oplus_bsp_dfr_shutdown_detect",
        "oplus_bsp_dfr_theia",
        "oplus_secure_guard_new",
        "qcom_wdt_core",
        "qcom_enhance_watchdog",
        "gh_virt_wdt",
        "mtk_wdt",
        "core_hang_detect",
        "qcom_dload_mode",
        "gh_panic_notifier",
        "oplus_bsp_dfr_force_shutdown",
        "oplus_bsp_dfr_pmic_monitor",
        "msm_kgsl",
    };
    for (size_t i = 0; i < sizeof(kHardBlocklist) / sizeof(kHardBlocklist[0]); i++) {
        if (strcmp(kHardBlocklist[i], normName) == 0) return true;
    }
    for (int i = 0; i < ctx->numBlocklist; i++) {
        if (strcmp(ctx->blocklist[i], normName) == 0) return true;
    }
    return false;
}

static ModDepEntry *FindModEntry(ModLoaderCtx *ctx, const char *normName) {
    for (int i = 0; i < ctx->numEntries; i++) {
        if (strcmp(ctx->entries[i].key, normName) == 0) return &ctx->entries[i];
    }
    return NULL;
}

static int LoadModuleRecursive(ModLoaderCtx *ctx, const char *modRef, int depth) {
    if (depth > 16) return -1;
    char norm[96];
    NormalizeModName(modRef, norm, sizeof(norm));
    if (norm[0] == '\0' || IsBlocklisted(ctx, norm)) return 0;

    ModDepEntry *ent = FindModEntry(ctx, norm);
    if (ent) {
        if (ent->state == 2 || ent->state == 1) return 0;
        ent->state = 1;
    }
    for (int i = 0; i < ctx->numSoftdeps; i++) {
        if (strcmp(ctx->softdeps[i].mod, norm) == 0) {
            char preCopy[192];
            strncpy(preCopy, ctx->softdeps[i].pre, sizeof(preCopy) - 1);
            preCopy[sizeof(preCopy) - 1] = '\0';
            char *save = NULL;
            for (char *tok = strtok_r(preCopy, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
                (void)LoadModuleRecursive(ctx, tok, depth + 1);
            }
        }
    }
    if (ent && ent->deps && ent->deps[0]) {
        char *depsCopy = strdup(ent->deps);
        if (depsCopy) {
            char *toks[128];
            int ntok = 0;
            char *save = NULL;
            for (char *tok = strtok_r(depsCopy, " \t", &save); tok && ntok < 128; tok = strtok_r(NULL, " \t", &save)) {
                toks[ntok++] = tok;
            }
            for (int i = ntok - 1; i >= 0; i--) {
                (void)LoadModuleRecursive(ctx, toks[i], depth + 1);
            }
            free(depsCopy);
        }
    }
    char path[256];
    if (ent) snprintf(path, sizeof(path), "%.255s", ent->path);
    else if (modRef[0] == '/') snprintf(path, sizeof(path), "%.255s", modRef);
    else snprintf(path, sizeof(path), "/lib/modules/%.200s", modRef);

    int rc = LoadOneModule(path);
    if (ent) ent->state = (rc == 0) ? 2 : 3;
    if (rc == 0) ctx->totalLoaded++;
    return rc;
}

static void ParseModulesMetadata(ModLoaderCtx *ctx) {
    FILE *fp = fopen("/lib/modules/modules.blocklist", "r");
    if (fp) {
        char line[256];
        while (ctx->numBlocklist < MAX_BLOCKLIST && fgets(line, sizeof(line), fp)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "blocklist", 9) == 0 && (p[9] == ' ' || p[9] == '\t')) {
                p += 9;
                while (*p == ' ' || *p == '\t') p++;
                p[strcspn(p, " \t\r\n")] = '\0';
                if (*p) NormalizeModName(p, ctx->blocklist[ctx->numBlocklist++], sizeof(ctx->blocklist[0]));
            }
        }
        fclose(fp);
    }
    fp = fopen("/lib/modules/modules.softdep", "r");
    if (fp) {
        char line[384];
        while (ctx->numSoftdeps < MAX_SOFTDEPS && fgets(line, sizeof(line), fp)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "softdep ", 8) != 0) continue;
            p += 8;
            char *pre = strstr(p, "pre:");
            if (!pre) continue;
            size_t ml = strcspn(p, " \t");
            if (ml == 0 || ml >= 95) continue;
            char raw[96];
            memcpy(raw, p, ml); raw[ml] = '\0';
            NormalizeModName(raw, ctx->softdeps[ctx->numSoftdeps].mod, sizeof(ctx->softdeps[0].mod));
            pre += 4;
            while (*pre == ' ' || *pre == '\t') pre++;
            char *post = strstr(pre, "post:");
            if (post) *post = '\0';
            pre[strcspn(pre, "\r\n")] = '\0';
            strncpy(ctx->softdeps[ctx->numSoftdeps].pre, pre, sizeof(ctx->softdeps[0].pre) - 1);
            ctx->numSoftdeps++;
        }
        fclose(fp);
    }
    fp = fopen("/lib/modules/modules.dep", "r");
    if (fp) {
        char line[4096];
        while (ctx->numEntries < MAX_MOD_ENTRIES && fgets(line, sizeof(line), fp)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
            char *colon = strchr(line, ':');
            if (!colon) continue;
            *colon = '\0';
            char *deps = colon + 1;
            while (*deps == ' ' || *deps == '\t') deps++;
            ModDepEntry *ent = &ctx->entries[ctx->numEntries++];
            NormalizeModName(line, ent->key, sizeof(ent->key));
            if (line[0] == '/') snprintf(ent->path, sizeof(ent->path), "%.191s", line);
            else snprintf(ent->path, sizeof(ent->path), "/lib/modules/%.170s", line);
            ent->deps = (*deps) ? strdup(deps) : NULL;
            ent->state = 0;
        }
        fclose(fp);
    }
}

static void LoadFirstStageModules(void) {
    ReadCmdline();
    // Use modules.load.recovery (456 modules) — exact same proven list as Phase A stage_live.c
    // which brought up a600000.ssusb/a600000.dwc3, OPD2404LIVE USB HDC, msm_drm, and nt36532 live!
    FILE *fp = fopen("/lib/modules/modules.load.recovery", "r");
    if (!fp) fp = fopen("/lib/modules/modules.load", "r");
    if (!fp) {
        klog("[OPD_HM7] WARN: no /lib/modules/modules.load.recovery or modules.load");
        return;
    }
    char (*lines)[128] = calloc(640, 128);
    if (!lines) { fclose(fp); return; }
    int count = 0;
    while (count < 640 && fgets(lines[count], 128, fp)) {
        size_t len = strlen(lines[count]);
        while (len > 0 && (lines[count][len - 1] == '\n' || lines[count][len - 1] == '\r')) lines[count][--len] = '\0';
        if (len > 0 && lines[count][0] != '#') count++;
    }
    fclose(fp);

    ModLoaderCtx *ctx = calloc(1, sizeof(ModLoaderCtx));
    if (!ctx) { free(lines); return; }
    ctx->entries = calloc(MAX_MOD_ENTRIES, sizeof(ModDepEntry));
    if (!ctx->entries) { free(lines); free(ctx); return; }

    ParseModulesMetadata(ctx);

    for (int pass = 0; pass < 2; pass++) {
        if (pass > 0) {
            for (int i = 0; i < ctx->numEntries; i++) {
                if (ctx->entries[i].state == 3) ctx->entries[i].state = 0;
            }
        }
        for (int i = 0; i < count; i++) {
            (void)LoadModuleRecursive(ctx, lines[i], 0);
        }
    }

    // Bring up USB peripheral mode immediately (proven in Phase A stage_live.c!)
    int udc_ok = 0;
    for (int t = 0; t < 40; t++) {
        if (access("/sys/devices/platform/soc/a600000.ssusb/mode", F_OK) == 0) {
            (void)write_str("/sys/devices/platform/soc/a600000.ssusb/mode", "peripheral\n");
            (void)write_str("/sys/class/usb_role/a600000.ssusb-role-switch/role", "device\n");
            (void)write_str("/sys/class/usb_role/a600000.dwc3-role-switch/role", "device\n");
        }
        if (access("/sys/class/udc/a600000.dwc3", F_OK) == 0) {
            udc_ok = 1;
            break;
        }
        usleep(100000);
    }

    ModDepEntry *ufsEnt = FindModEntry(ctx, "ufs_qcom");
    ModDepEntry *rrEnt = FindModEntry(ctx, "qcom_reboot_reason");
    ModDepEntry *usbEnt = FindModEntry(ctx, "dwc3_msm");
    klog("[OPD_HM7] Loaded %d first-stage modules from %d (ufs_qcom=%u reboot_reason=%u dwc3_msm=%u udc=%d)",
         ctx->totalLoaded, count,
         ufsEnt ? (unsigned)ufsEnt->state : 99U,
         rrEnt ? (unsigned)rrEnt->state : 99U,
         usbEnt ? (unsigned)usbEnt->state : 99U, udc_ok);

    for (int i = 0; i < ctx->numEntries; i++) free(ctx->entries[i].deps);
    free(ctx->entries);
    free(ctx);
    free(lines);
}

static bool PopulateBlockNodesFromSysfs(void) {
    DIR *dir = opendir("/sys/class/block");
    if (!dir) return false;
    mkdir("/dev/block", 0755);
    mkdir(BY_NAME_DIR, 0755);

    bool foundSuper = false;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char ueventPath[256];
        snprintf(ueventPath, sizeof(ueventPath), "/sys/class/block/%.200s/uevent", ent->d_name);
        FILE *fp = fopen(ueventPath, "r");
        if (!fp) continue;
        unsigned int maj = 0, min = 0;
        bool hasMaj = false, hasMin = false;
        char partName[64] = {0}, line[128];
        while (fgets(line, sizeof(line), fp)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
            if (strncmp(line, "MAJOR=", 6) == 0) { maj = (unsigned)strtoul(line + 6, NULL, 10); hasMaj = true; }
            else if (strncmp(line, "MINOR=", 6) == 0) { min = (unsigned)strtoul(line + 6, NULL, 10); hasMin = true; }
            else if (strncmp(line, "PARTNAME=", 9) == 0) strncpy(partName, line + 9, sizeof(partName) - 1);
        }
        fclose(fp);
        if (!hasMaj || !hasMin || partName[0] == '\0') continue;

        char rawDev[128], byNamePath[192];
        snprintf(rawDev, sizeof(rawDev), "/dev/block/%.100s", ent->d_name);
        if (access(rawDev, F_OK) != 0) mknod(rawDev, S_IFBLK | 0600, makedev(maj, min));
        snprintf(byNamePath, sizeof(byNamePath), "%s/%.63s", BY_NAME_DIR, partName);
        if (access(byNamePath, F_OK) != 0) { if (symlink(rawDev, byNamePath) < 0) {} }
        if (strcmp(partName, "super") == 0) foundSuper = true;
    }
    closedir(dir);
    return foundSuper;
}

static bool WaitForSuperDevice(void) {
    for (int i = 0; i < 200; i++) {
        if (PopulateBlockNodesFromSysfs() && access(SUPER_PATH, F_OK) == 0) {
            klog("[OPD_HM7] Found super after %d ms", i * 50);
            return true;
        }
        if (access(SUPER_UFS_PATH, F_OK) == 0) {
            mkdir("/dev/block", 0755);
            if (symlink(UFS_BY_NAME_DIR, BY_NAME_DIR) < 0) {}
            if (access(SUPER_PATH, F_OK) == 0) return true;
        }
        usleep(50000);
    }
    klog("[OPD_HM7] FATAL: timed out waiting for super");
    return false;
}

static void InitDmHeader(struct dm_ioctl *io, const char *name, uint32_t dataSize) {
    memset(io, 0, sizeof(*io));
    io->version[0] = 4;
    io->data_size = dataSize;
    io->data_start = sizeof(struct dm_ioctl);
    io->flags = DM_READONLY_FLAG;
    strncpy(io->name, name, DM_NAME_LEN - 1);
}

static int CreateLinearDmPartition(const char *partName, const char *baseName,
                                   unsigned int superMajor, unsigned int superMinor,
                                   const LpExtent *extents, uint32_t numExtents) {
    int ctrl = open(DM_CTRL_PATH, O_RDWR | O_CLOEXEC);
    if (ctrl < 0) {
        klog("[OPD_HM7] open %s failed errno=%d", DM_CTRL_PATH, errno);
        return -1;
    }
    struct dm_ioctl io;
    InitDmHeader(&io, partName, sizeof(io));
    if (ioctl(ctrl, DM_DEV_CREATE, &io) != 0) {
        klog("[OPD_HM7] DM_DEV_CREATE %s failed errno=%d", partName, errno);
        close(ctrl);
        return -1;
    }

    size_t bufSize = sizeof(struct dm_ioctl) + numExtents * (sizeof(struct dm_target_spec) + 96) + 256;
    uint8_t *buf = calloc(1, bufSize);
    if (!buf) { close(ctrl); return -1; }
    struct dm_ioctl *loadIo = (struct dm_ioctl *)buf;
    InitDmHeader(loadIo, partName, (uint32_t)bufSize);
    loadIo->target_count = numExtents;

    size_t pos = sizeof(struct dm_ioctl);
    uint64_t logicalSector = 0;
    for (uint32_t i = 0; i < numExtents; i++) {
        struct dm_target_spec *spec = (struct dm_target_spec *)(buf + pos);
        spec->sector_start = logicalSector;
        spec->length = extents[i].num_sectors;
        strncpy(spec->target_type, "linear", DM_MAX_TYPE_NAME - 1);
        char *params = (char *)(buf + pos + sizeof(struct dm_target_spec));
        int plen = snprintf(params, 80, "%u:%u %llu",
                            superMajor, superMinor, (unsigned long long)extents[i].target_data);
        size_t entryLen = DM_ALIGN(sizeof(struct dm_target_spec) + (size_t)plen + 1);
        spec->next = (i + 1 < numExtents) ? (uint32_t)entryLen : 0;
        pos += entryLen;
        logicalSector += extents[i].num_sectors;
    }
    if (ioctl(ctrl, DM_TABLE_LOAD, loadIo) != 0) {
        klog("[OPD_HM7] DM_TABLE_LOAD %s failed errno=%d", partName, errno);
        free(buf); close(ctrl); return -1;
    }
    free(buf);

    InitDmHeader(&io, partName, sizeof(io));
    io.flags = 0;
    if (ioctl(ctrl, DM_DEV_SUSPEND, &io) != 0) {
        klog("[OPD_HM7] DM_DEV_SUSPEND %s failed errno=%d", partName, errno);
        close(ctrl); return -1;
    }
    unsigned int dmMaj = major(io.dev), dmMin = minor(io.dev);
    close(ctrl);

    char dmPath[64], linkPath[128];
    snprintf(dmPath, sizeof(dmPath), "/dev/block/dm-%u", dmMin);
    mkdir("/dev/block", 0755);
    mkdir(MAPPER_DIR, 0755);
    if (access(dmPath, F_OK) != 0) mknod(dmPath, S_IFBLK | 0600, makedev(dmMaj, dmMin));
    snprintf(linkPath, sizeof(linkPath), "%s/%.63s", MAPPER_DIR, partName);
    unlink(linkPath); if (symlink(dmPath, linkPath) < 0) {}
    if (baseName && strcmp(baseName, partName) != 0) {
        snprintf(linkPath, sizeof(linkPath), "%s/%.63s", MAPPER_DIR, baseName);
        unlink(linkPath); if (symlink(dmPath, linkPath) < 0) {}
    }
    klog("[OPD_HM7] Mapped %s (%s) -> %s", partName, baseName ? baseName : "-", dmPath);
    return 0;
}

static int ParseAndMapSuper(const char *superPath) {
    int fd = open(superPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    unsigned int superMajor = major(st.st_rdev), superMinor = minor(st.st_rdev);

    LpGeometry geom;
    if (pread(fd, &geom, sizeof(geom), LP_RESERVED_BYTES) != sizeof(geom) ||
        geom.magic != LP_GEOMETRY_MAGIC) {
        if (pread(fd, &geom, sizeof(geom), LP_RESERVED_BYTES + LP_GEOMETRY_SIZE) != sizeof(geom) ||
            geom.magic != LP_GEOMETRY_MAGIC) {
            klog("[OPD_HM7] Bad LP geometry magic=0x%x", geom.magic);
            close(fd); return -1;
        }
    }
    off_t hdrOff = (off_t)(LP_RESERVED_BYTES + 2 * LP_GEOMETRY_SIZE);
    LpHeader hdr;
    if (pread(fd, &hdr, sizeof(hdr), hdrOff) != sizeof(hdr) || hdr.magic != LP_HEADER_MAGIC) {
        klog("[OPD_HM7] Bad LP header magic=0x%x", hdr.magic);
        close(fd); return -1;
    }
    uint8_t *tables = malloc(hdr.tables_size);
    if (!tables) { close(fd); return -1; }
    if (pread(fd, tables, hdr.tables_size, hdrOff + (off_t)hdr.header_size) != (ssize_t)hdr.tables_size) {
        free(tables); close(fd); return -1;
    }
    close(fd);

    for (uint32_t i = 0; i < hdr.partitions.num_entries; i++) {
        size_t pOff = hdr.partitions.offset + i * hdr.partitions.entry_size;
        if (pOff + sizeof(LpPartition) > hdr.tables_size) break;
        const LpPartition *part = (const LpPartition *)(tables + pOff);
        if (part->num_extents == 0) continue;
        char pname[LP_MAX_NAME_LEN + 1], baseName[LP_MAX_NAME_LEN + 1];
        memcpy(pname, part->name, LP_MAX_NAME_LEN); pname[LP_MAX_NAME_LEN] = '\0';
        strncpy(baseName, pname, sizeof(baseName) - 1); baseName[sizeof(baseName) - 1] = '\0';
        size_t plen = strlen(pname);
        if (plen > 2 && (strcmp(pname + plen - 2, "_a") == 0 || strcmp(pname + plen - 2, "_b") == 0)) {
            baseName[plen - 2] = '\0';
        }
        LpExtent *exts = calloc(part->num_extents, sizeof(LpExtent));
        if (!exts) continue;
        bool ok = true;
        for (uint32_t e = 0; e < part->num_extents; e++) {
            size_t eOff = hdr.extents.offset + (part->first_extent_index + e) * hdr.extents.entry_size;
            if (eOff + sizeof(LpExtent) > hdr.tables_size) { ok = false; break; }
            memcpy(&exts[e], tables + eOff, sizeof(LpExtent));
            if (exts[e].target_type != LP_TARGET_LINEAR) { ok = false; break; }
        }
        if (ok) CreateLinearDmPartition(pname, baseName, superMajor, superMinor, exts, part->num_extents);
        free(exts);
    }
    free(tables);
    return 0;
}

static void MountBasicFs(void) {
    mkdir("/dev", 0755);
    if (access("/dev/null", F_OK) != 0) {
        (void)mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
    }
    (void)mknod("/dev/kmsg", S_IFCHR | 0666, makedev(MEM_MAJOR, 11));
    chmod("/dev/kmsg", 0666);
    g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

    (void)mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));
    (void)mknod("/dev/null", S_IFCHR | 0666, makedev(MEM_MAJOR, 3));
    (void)mknod("/dev/zero", S_IFCHR | 0666, makedev(MEM_MAJOR, 5));
    (void)mknod("/dev/random", S_IFCHR | 0666, makedev(MEM_MAJOR, 8));
    (void)mknod("/dev/urandom", S_IFCHR | 0666, makedev(MEM_MAJOR, 9));

    mkdir("/dev/pts", 0755);
    (void)mount("devpts", "/dev/pts", "devpts", 0, NULL);

    mkdir("/mnt", 0755);
    (void)mount("tmpfs", "/mnt", "tmpfs", MS_NOSUID, "mode=0755");
    (void)mount(NULL, "/mnt", NULL, MS_SLAVE, NULL);
    mkdir("/mnt/data", 0755);
    (void)mount("tmpfs", "/mnt/data", "tmpfs", MS_NOSUID, "mode=0755");
    (void)mount(NULL, "/mnt/data", NULL, MS_SHARED, NULL);

    mkdir("/storage", 0755);
    (void)mount("tmpfs", "/storage", "tmpfs", MS_NOEXEC | MS_NODEV | MS_NOSUID, "mode=0755");

    mkdir("/proc", 0755);
    (void)mount("proc", "/proc", "proc", 0, "gid=3009,hidepid=2");

    mkdir("/sys", 0755);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    (void)mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL);

    int kfd = open("/proc/sys/kernel/printk_devkmsg", O_WRONLY | O_CLOEXEC);
    if (kfd >= 0) {
        if (write(kfd, "on\n", 3) < 0) {}
        close(kfd);
    }

    mkdir("/dev/binderfs", 0755);
    if (mount("binder", "/dev/binderfs", "binder", 0, NULL) == 0 || errno == EBUSY) {
        chmod("/dev/binderfs/binder", 0666);
        chmod("/dev/binderfs/hwbinder", 0666);
        chmod("/dev/binderfs/vndbinder", 0666);
        unlink("/dev/binder"); unlink("/dev/hwbinder"); unlink("/dev/vndbinder");
        if (symlink("/dev/binderfs/binder", "/dev/binder") < 0) {}
        if (symlink("/dev/binderfs/hwbinder", "/dev/hwbinder") < 0) {}
        if (symlink("/dev/binderfs/vndbinder", "/dev/vndbinder") < 0) {}
    }

    // Populate misc nodes needed early (device-mapper, ashmem, access_token_id, uinput)
    mkdir("/dev/mapper", 0755);
    FILE *f = fopen("/proc/misc", "r");
    if (f) {
        unsigned minor = 0;
        char name[80];
        while (fscanf(f, "%u %79s", &minor, name) == 2) {
            if (!strcmp(name, "device-mapper")) {
                unlink(DM_CTRL_PATH);
                mknod(DM_CTRL_PATH, S_IFCHR | 0600, makedev(10, minor));
            } else if (!strcmp(name, "ashmem")) {
                unlink("/dev/ashmem");
                mknod("/dev/ashmem", S_IFCHR | 0666, makedev(10, minor));
                chmod("/dev/ashmem", 0666);
            } else if (!strcmp(name, "access_token_id")) {
                unlink("/dev/access_token_id");
                mknod("/dev/access_token_id", S_IFCHR | 0666, makedev(10, minor));
                chmod("/dev/access_token_id", 0666);
            } else if (!strcmp(name, "uinput")) {
                unlink("/dev/uinput");
                mknod("/dev/uinput", S_IFCHR | 0660, makedev(10, minor));
                chmod("/dev/uinput", 0660);
            }
        }
        fclose(f);
    }
}

static int DoSwitchRoot(const char *newRoot) {
    static const char *const kMoveMounts[] = {"/dev", "/mnt", "/storage", "/proc", "/sys"};
    for (size_t i = 0; i < sizeof(kMoveMounts) / sizeof(kMoveMounts[0]); i++) {
        char dst[128];
        snprintf(dst, sizeof(dst), "%s%s", newRoot, kMoveMounts[i]);
        if (mount(kMoveMounts[i], dst, NULL, MS_MOVE, NULL) != 0) {
            klog("[OPD_HM7] WARN: MS_MOVE %s -> %s errno=%d", kMoveMounts[i], dst, errno);
        }
    }
    if (chdir(newRoot) != 0) return -1;
    if (mount(newRoot, "/", NULL, MS_MOVE, NULL) != 0) return -1;
    if (chroot(".") != 0) return -1;
    if (chdir("/") != 0) return -1;
    klog("[OPD_HM7] SwitchRoot to %s complete", newRoot);
    return 0;
}

static void MountPartAuto(const char *dev, const char *mnt) {
    if (access(dev, F_OK) != 0) return;
    mkdir(mnt, 0755);
    if (mount(dev, mnt, "erofs", MS_RDONLY, NULL) == 0) {
        klog("[OPD_HM7] Mounted %s -> %s (erofs)", dev, mnt);
        return;
    }
    if (mount(dev, mnt, "ext4", MS_RDONLY, "barrier=1") == 0) {
        klog("[OPD_HM7] Mounted %s -> %s (ext4)", dev, mnt);
        return;
    }
    klog("[OPD_HM7] WARN: mount %s -> %s failed errno=%d", dev, mnt, errno);
}

static void __attribute__((unused)) stage1_acm_beacon(int secs) {
    if (access("/sys/class/udc/a600000.dwc3", F_OK) != 0) return;
    mkdir("/config", 0755);
    (void)mount("none", "/config", "configfs", 0, NULL);
    const char *G = "/config/usb_gadget/diag";
    mkdir(G, 0755);
    mkdir("/config/usb_gadget/diag/strings/0x409", 0755);
    mkdir("/config/usb_gadget/diag/functions/acm.gs0", 0755);
    mkdir("/config/usb_gadget/diag/configs/c.1", 0755);
    mkdir("/config/usb_gadget/diag/configs/c.1/strings/0x409", 0755);
    (void)write_str("/config/usb_gadget/diag/idVendor", "0x18d1\n");
    (void)write_str("/config/usb_gadget/diag/idProduct", "0x4ee1\n");
    (void)write_str("/config/usb_gadget/diag/bcdUSB", "0x0200\n");
    (void)write_str("/config/usb_gadget/diag/strings/0x409/serialnumber", "OPD2404DIAG\n");
    (void)write_str("/config/usb_gadget/diag/strings/0x409/manufacturer", "OnePlus\n");
    (void)write_str("/config/usb_gadget/diag/strings/0x409/product", "OPD2404 Stage1 ACM\n");
    (void)write_str("/config/usb_gadget/diag/configs/c.1/strings/0x409/configuration", "acm\n");
    (void)write_str("/config/usb_gadget/diag/configs/c.1/MaxPower", "500\n");
    if (symlink("/config/usb_gadget/diag/functions/acm.gs0", "/config/usb_gadget/diag/configs/c.1/acm.gs0") < 0) {}
    if (write_str("/config/usb_gadget/diag/UDC", "a600000.dwc3\n") != 0) return;

    usleep(500000);
    FILE *fp = fopen("/sys/class/tty/ttyGS0/dev", "r");
    if (fp) {
        unsigned maj = 0, min = 0;
        if (fscanf(fp, "%u:%u", &maj, &min) == 2) {
            unlink("/dev/ttyGS0");
            mknod("/dev/ttyGS0", S_IFCHR | 0666, makedev(maj, min));
        }
        fclose(fp);
    }
    char *kbuf = malloc(131072);
    int klen = kbuf ? klogctl(3, kbuf, 131071) : 0;
    if (klen < 0) klen = 0;
    if (kbuf) kbuf[klen] = '\0';
    for (int s = 0; s < secs; s++) {
        int tfd = open("/dev/ttyGS0", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (tfd >= 0) {
            const char *hdr = "\n=== OPD2404 STAGE1 ACM START ===\n";
            if (write(tfd, hdr, strlen(hdr)) > 0 && kbuf && klen > 0) {
                int off = (klen > 24576) ? (klen - 24576) : 0;
                while (off < klen) {
                    ssize_t w = write(tfd, kbuf + off, (size_t)(klen - off));
                    if (w > 0) off += (int)w; else break;
                }
            }
            const char *ftr = "\n=== OPD2404 STAGE1 ACM END ===\n";
            if (write(tfd, ftr, strlen(ftr)) < 0) {}
            close(tfd);
        }
        sleep(1);
    }
    free(kbuf);

    (void)write_str("/config/usb_gadget/diag/UDC", "\n");
    usleep(300000);
    unlink("/config/usb_gadget/diag/configs/c.1/acm.gs0");
    rmdir("/config/usb_gadget/diag/configs/c.1/strings/0x409");
    rmdir("/config/usb_gadget/diag/configs/c.1");
    rmdir("/config/usb_gadget/diag/functions/acm.gs0");
    rmdir("/config/usb_gadget/diag/strings/0x409");
    rmdir(G);
    umount("/config");
}

static void run_stage2_acm_root_console(void) {
    // Runs in switched root if USB HDC hasn't bound by T=40s.
    // Binds pure-kernel CDC-ACM (/dev/ttyGS0) and serves line-oriented root shell commands
    // (plus special `reboot-fb` command) over USB serial so Mac can diagnose/fix everything live!
    klog("[OPD_HM7] Starting Stage-2 USB ACM root console fallback");
    if (access("/sys/devices/platform/soc/a600000.ssusb/mode", F_OK) == 0) {
        (void)write_str("/sys/devices/platform/soc/a600000.ssusb/mode", "peripheral\n");
        (void)write_str("/sys/class/usb_role/a600000.ssusb-role-switch/role", "device\n");
    }
    for (int i = 0; i < 30 && access("/sys/class/udc/a600000.dwc3", F_OK) != 0; i++) usleep(100000);
    if (access("/sys/class/udc/a600000.dwc3", F_OK) != 0) {
        klog("[OPD_HM7] Stage-2 ACM: a600000.dwc3 still missing!");
        return;
    }

    mkdir("/config", 0755);
    (void)mount("none", "/config", "configfs", 0, NULL);
    (void)write_str("/config/usb_gadget/g1/UDC", "\n");
    usleep(200000);

    const char *G = "/config/usb_gadget/sh";
    mkdir(G, 0755);
    mkdir("/config/usb_gadget/sh/strings/0x409", 0755);
    mkdir("/config/usb_gadget/sh/functions/acm.gs0", 0755);
    mkdir("/config/usb_gadget/sh/configs/c.1", 0755);
    mkdir("/config/usb_gadget/sh/configs/c.1/strings/0x409", 0755);
    (void)write_str("/config/usb_gadget/sh/idVendor", "0x18d1\n");
    (void)write_str("/config/usb_gadget/sh/idProduct", "0x4ee2\n");
    (void)write_str("/config/usb_gadget/sh/bcdUSB", "0x0200\n");
    (void)write_str("/config/usb_gadget/sh/strings/0x409/serialnumber", "OPD2404SH\n");
    (void)write_str("/config/usb_gadget/sh/strings/0x409/manufacturer", "OnePlus\n");
    (void)write_str("/config/usb_gadget/sh/strings/0x409/product", "OPD2404 Root Console\n");
    (void)write_str("/config/usb_gadget/sh/configs/c.1/strings/0x409/configuration", "acm\n");
    (void)write_str("/config/usb_gadget/sh/configs/c.1/MaxPower", "500\n");
    if (symlink("/config/usb_gadget/sh/functions/acm.gs0", "/config/usb_gadget/sh/configs/c.1/acm.gs0") < 0) {}
    if (write_str("/config/usb_gadget/sh/UDC", "a600000.dwc3\n") != 0) {
        klog("[OPD_HM7] Stage-2 ACM UDC bind failed errno=%d", errno);
        return;
    }
    usleep(500000);
    FILE *fp = fopen("/sys/class/tty/ttyGS0/dev", "r");
    if (fp) {
        unsigned maj = 0, min = 0;
        if (fscanf(fp, "%u:%u", &maj, &min) == 2) {
            unlink("/dev/ttyGS0");
            mknod("/dev/ttyGS0", S_IFCHR | 0666, makedev(maj, min));
        }
        fclose(fp);
    }

    int tfd = -1;
    char line[1024];
    size_t pos = 0;
    for (;;) {
        if (access("/dev/.opd_hdc_ok", F_OK) == 0) {
            if (tfd >= 0) { close(tfd); tfd = -1; }
            _exit(0);
        }
        // Keep UDC bound to sh only while rescue console is active (and hdc not ready)
        char cur_udc[64] = {0};
        int ufd = open("/config/usb_gadget/sh/UDC", O_RDONLY | O_CLOEXEC);
        if (ufd >= 0) {
            ssize_t n = read(ufd, cur_udc, sizeof(cur_udc) - 1);
            close(ufd);
            if (n <= 1) {
                (void)write_str("/sys/devices/platform/soc/a600000.ssusb/mode", "peripheral\n");
                (void)write_str("/config/usb_gadget/g1/UDC", "\n");
                (void)write_str("/config/usb_gadget/sh/UDC", "a600000.dwc3\n");
            }
        }
        if (tfd < 0) {
            tfd = open("/dev/ttyGS0", O_RDWR | O_NOCTTY | O_CLOEXEC);
            if (tfd < 0) { usleep(200000); continue; }
            struct termios tio;
            if (tcgetattr(tfd, &tio) == 0) {
                cfmakeraw(&tio);
                tcsetattr(tfd, TCSANOW, &tio);
            }
            const char *banner = "\nOPD2404_SH_READY\n";
            if (write(tfd, banner, strlen(banner)) < 0) {}
        }
        char ch;
        ssize_t r = read(tfd, &ch, 1);
        if (r <= 0) {
            // Reopen ttyGS0 on EOF/EIO (e.g. after USB unplug or PD_CONNECT_HARD_RESET TTY_HUPPED)
            close(tfd);
            tfd = -1;
            pos = 0;
            usleep(200000);
            continue;
        }
        if (ch == '\r') continue;
        if (ch == '\n') {
            line[pos] = '\0';
            pos = 0;
            if (line[0] == '\0') continue;
            if (strcmp(line, "ping") == 0) {
                const char *pong = "OPD2404_PONG\n";
                if (write(tfd, pong, strlen(pong)) < 0) {}
                continue;
            }
            if (strcmp(line, "reboot-fb") == 0) {
                const char *msg = "REBOOTING_TO_FASTBOOT\n";
                if (write(tfd, msg, strlen(msg)) < 0) {}
                sync();
                sleep(1);
                syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                        LINUX_REBOOT_CMD_RESTART2, "bootloader");
                continue;
            }
            // Run via /system/bin/sh -c and stream stdout+stderr back framed with markers
            const char *s_hdr = "===CMD_START===\n";
            if (write(tfd, s_hdr, strlen(s_hdr)) < 0) {}
            int pfd[2];
            if (pipe(pfd) == 0) {
                pid_t cp = fork();
                if (cp == 0) {
                    close(pfd[0]);
                    dup2(pfd[1], 1);
                    dup2(pfd[1], 2);
                    close(pfd[1]);
                    setenv("PATH", "/system/bin:/vendor/bin:/bin", 1);
                    execl("/system/bin/sh", "sh", "-c", line, (char *)NULL);
                    _exit(127);
                }
                close(pfd[1]);
                char obuf[1024];
                ssize_t rn;
                while ((rn = read(pfd[0], obuf, sizeof(obuf))) > 0) {
                    ssize_t off = 0;
                    while (off < rn) {
                        ssize_t w = write(tfd, obuf + off, (size_t)(rn - off));
                        if (w > 0) off += w; else break;
                    }
                }
                close(pfd[0]);
                int st = 0;
                if (cp > 0) waitpid(cp, &st, 0);
            }
            const char *s_ftr = "\n===CMD_END===\n";
            if (write(tfd, s_ftr, strlen(s_ftr)) < 0) {}
        } else if (pos + 1 < sizeof(line)) {
            line[pos++] = ch;
        }
    }
}

static void StartAutoFastbootWatchdog(void) {
    // Fork Stage-2 USB ACM root console helper: waits 45s for HDC; if HDC didn't connect,
    // exposes pure-kernel CDC-ACM (/dev/ttyGS0, serial OPD2404SH) for instant live root debugging!
    if (fork() == 0) {
        setsid();
        for (int s = 0; s < 45; s++) {
            sleep(1);
            if (access("/dev/.opd_hdc_ok", F_OK) == 0) _exit(0);
        }
        if (access("/dev/.opd_hdc_ok", F_OK) != 0) {
            run_stage2_acm_root_console();
        }
        _exit(0);
    }

    // Disarmable auto-fastboot safety watchdog (runs in real switched root!)
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        klog("[OPD_HM7] Auto-fastboot watchdog armed (%ds)", WATCHDOG_SECS);
        for (int sec = 0; sec < WATCHDOG_SECS; sec++) {
            sleep(1);
            if (access("/data/.opd_boot_ok", F_OK) == 0 ||
                access("/dev/.opd_boot_ok", F_OK) == 0) {
                klog("[OPD_HM7] Boot-ok sentinel detected at %ds; auto-fastboot watchdog disarmed", sec);
                _exit(0);
            }
        }
        reboot_to_fastboot("boot timeout without /data/.opd_boot_ok or /dev/.opd_boot_ok");
    }
}

int main(void) {
    (void)signal(SIGPIPE, SIG_IGN);
    MountBasicFs();
    klog("[OPD_HM7] First-stage early init starting (OPD2404 SM8650 + HMOS 7.0.0.130)");

    LoadFirstStageModules();
    if (!WaitForSuperDevice()) {
        reboot_to_fastboot("super block device missing");
    }

    mkdir("/dev/mapper", 0755);
    if (access(DM_CTRL_PATH, F_OK) != 0) {
        (void)mknod(DM_CTRL_PATH, S_IFCHR | 0600, makedev(10, 236));
    }
    int mapRc = -1;
    if (access(SUPER_PATH, F_OK) == 0) mapRc = ParseAndMapSuper(SUPER_PATH);
    else if (access(SUPER_UFS_PATH, F_OK) == 0) mapRc = ParseAndMapSuper(SUPER_UFS_PATH);
    if (mapRc != 0 || access("/dev/block/mapper/system", F_OK) != 0) {
        reboot_to_fastboot("LP super parse/map failed");
    }

    mkdir("/usr", 0755);
    if (mount("/dev/block/mapper/system", "/usr", "erofs", MS_RDONLY, NULL) != 0) {
        klog("[OPD_HM7] FATAL: mount system(erofs) -> /usr failed errno=%d", errno);
        reboot_to_fastboot("mount system erofs failed");
    }
    klog("[OPD_HM7] Mounted /dev/block/mapper/system -> /usr (erofs)");

    if (DoSwitchRoot("/usr") != 0) {
        reboot_to_fastboot("switch_root /usr failed");
    }

    MountPartAuto("/dev/block/mapper/vendor", "/vendor");
    MountPartAuto("/dev/block/mapper/sys_prod", "/sys_prod");
    MountPartAuto("/dev/block/mapper/chip_prod", "/chip_prod");
    MountPartAuto("/dev/block/mapper/cust", "/cust");
    MountPartAuto("/dev/block/mapper/version", "/version");
    MountPartAuto("/dev/block/mapper/preload", "/preload");
    MountPartAuto("/dev/block/mapper/patch_hw", "/patch_hw");
    MountPartAuto("/dev/block/mapper/anco_hmos", "/anco_hmos");
    MountPartAuto("/dev/block/mapper/vendor_dlkm", "/vendor/dlkm");
    MountPartAuto("/dev/block/mapper/system_dlkm", "/system_dlkm");

    // Disarmable 150s auto-fastboot safety watchdog (runs in real switched root!)
    StartAutoFastbootWatchdog();

    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char uptimeBuf[64];
    snprintf(uptimeBuf, sizeof(uptimeBuf), "%lld",
             (long long)ts.tv_sec * 1000000LL + (long long)(ts.tv_nsec / 1000LL));

    klog("[OPD_HM7] Handing off to /bin/init --second-stage %s", uptimeBuf);
    if (g_kmsg_fd >= 0) { close(g_kmsg_fd); g_kmsg_fd = -1; }

    char *const args[] = {"/bin/init", "--second-stage", uptimeBuf, NULL};
    execv("/bin/init", args);
    char *const args2[] = {"/system/bin/init", "--second-stage", uptimeBuf, NULL};
    execv("/system/bin/init", args2);

    g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    klog("[OPD_HM7] FATAL: execv(/bin/init) failed errno=%d", errno);
    reboot_to_fastboot("execv /bin/init failed");
    return 1;
}
