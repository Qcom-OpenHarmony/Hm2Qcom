/*
 * hm2qcom_early_init.c - Self-contained first-stage init for HarmonyOS 7.0 on Qualcomm SM8850 (OnePlus Pad 3 Pro).
 *
 * Replaces OH7 init_early (whose supportedFileSystems[] lacks "erofs") and Huawei init_early
 * (which requires Kirin HVB/RVT and lacks SM8850 GKI module loading + Android LP super parsing).
 *
 * Flow:
 *   1. Mount basic filesystems (/dev, /dev/pts, /mnt, /mnt/data, /storage, /proc, /sys, /sys/fs/selinux)
 *      and create basic device nodes (/dev/null, /dev/random, /dev/urandom, /dev/kmsg)
 *   2. Mount /dev/binderfs and symlink /dev/{binder,hwbinder,vndbinder}
 *   3. Preload first-stage GKI 6.12 kernel modules from /lib/modules/modules.load
 *      (with qcom_dynamic_ramoops.ko first and Oplus Android-only watchdog blocklist)
 *   4. Wait for /dev/block/by-name/super, parse Android LP v10.x metadata, create dm-linear
 *      devices under /dev/block/mapper/<name>
 *   5. Mount /dev/block/mapper/system (erofs) on /usr, switch_root to /usr
 *   6. Mount /vendor, /sys_prod, /chip_prod, /cust, /version, /preload, /patch_hw, /anco_hmos, /vendor/dlkm
 *   7. execv("/bin/init", {"/bin/init", "--second-stage", "<uptime_us>", NULL})
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/major.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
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

static int g_kmsg_fd = -1;

static void klog(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n >= sizeof(buf) - 2) {
        n = (int)sizeof(buf) - 2;
    }
    buf[n++] = '\n';
    buf[n] = '\0';
    if (g_kmsg_fd >= 0) {
        (void)write(g_kmsg_fd, buf, (size_t)n);
    }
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
    char path[160];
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

static void NormalizeModName(const char *src, char *dst, size_t dstLen)
{
    const char *base = strrchr(src, '/');
    base = (base != NULL) ? (base + 1) : src;
    size_t i = 0;
    while (base[i] != '\0' && i + 1 < dstLen) {
        if (strcmp(base + i, ".ko") == 0) {
            break;
        }
        dst[i] = (base[i] == '-') ? '_' : base[i];
        i++;
    }
    dst[i] = '\0';
}

static int LoadOneModule(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    long rc = syscall(__NR_finit_module, fd, "", 0);
    int err = errno;
    if (rc != 0 && err != EEXIST && (err == ENOEXEC || err == EINVAL)) {
        rc = syscall(__NR_finit_module, fd, "",
            MODULE_INIT_IGNORE_MODVERSIONS | MODULE_INIT_IGNORE_VERMAGIC);
        err = errno;
    }
    close(fd);
    return (rc == 0 || err == EEXIST) ? 0 : -1;
}

static bool IsBlocklisted(const ModLoaderCtx *ctx, const char *normName)
{
    static const char *const kHardBlocklist[] = {
        "oplus_bsp_dfr_init_watchdog",
        "oplus_bsp_dfr_phoenix",
        "oplus_bsp_dfr_pmic_watchdog",
        "oplus_bsp_dfr_qcom_enhance_watchdog",
        "oplus_bsp_dfr_kp_freeze_detect",
        "oplus_bsp_dfr_hung_task_enhance",
        "oplus_bsp_dfr_shutdown_detect",
        "oplus_bsp_dfr_theia",
    };
    for (size_t i = 0; i < sizeof(kHardBlocklist) / sizeof(kHardBlocklist[0]); i++) {
        if (strcmp(kHardBlocklist[i], normName) == 0) {
            return true;
        }
    }
    for (int i = 0; i < ctx->numBlocklist; i++) {
        if (strcmp(ctx->blocklist[i], normName) == 0) {
            return true;
        }
    }
    return false;
}

static ModDepEntry *FindModEntry(ModLoaderCtx *ctx, const char *normName)
{
    for (int i = 0; i < ctx->numEntries; i++) {
        if (strcmp(ctx->entries[i].key, normName) == 0) {
            return &ctx->entries[i];
        }
    }
    return NULL;
}

static int LoadModuleRecursive(ModLoaderCtx *ctx, const char *modRef, int depth)
{
    if (depth > 16) {
        return -1;
    }
    char norm[96];
    NormalizeModName(modRef, norm, sizeof(norm));
    if (norm[0] == '\0' || IsBlocklisted(ctx, norm)) {
        return 0;
    }

    ModDepEntry *ent = FindModEntry(ctx, norm);
    if (ent != NULL) {
        if (ent->state == 2 || ent->state == 1) {
            return 0;
        }
        ent->state = 1;
    }

    for (int i = 0; i < ctx->numSoftdeps; i++) {
        if (strcmp(ctx->softdeps[i].mod, norm) == 0) {
            char preCopy[192];
            strncpy(preCopy, ctx->softdeps[i].pre, sizeof(preCopy) - 1);
            preCopy[sizeof(preCopy) - 1] = '\0';
            char *save = NULL;
            char *tok = strtok_r(preCopy, " \t", &save);
            while (tok != NULL) {
                (void)LoadModuleRecursive(ctx, tok, depth + 1);
                tok = strtok_r(NULL, " \t", &save);
            }
        }
    }

    if (ent != NULL && ent->deps != NULL && ent->deps[0] != '\0') {
        char *depsCopy = strdup(ent->deps);
        if (depsCopy != NULL) {
            char *toks[128];
            int ntok = 0;
            char *save = NULL;
            char *tok = strtok_r(depsCopy, " \t", &save);
            while (tok != NULL && ntok < 128) {
                toks[ntok++] = tok;
                tok = strtok_r(NULL, " \t", &save);
            }
            for (int i = ntok - 1; i >= 0; i--) {
                (void)LoadModuleRecursive(ctx, toks[i], depth + 1);
            }
            free(depsCopy);
        }
    }

    char path[256];
    if (ent != NULL) {
        snprintf(path, sizeof(path), "%s", ent->path);
    } else if (modRef[0] == '/') {
        snprintf(path, sizeof(path), "%s", modRef);
    } else {
        snprintf(path, sizeof(path), "/lib/modules/%s", modRef);
    }

    int rc = LoadOneModule(path);
    if (ent != NULL) {
        ent->state = (rc == 0) ? 2 : 3;
    }
    if (rc == 0) {
        ctx->totalLoaded++;
    }
    return rc;
}

static void ParseModulesBlocklist(ModLoaderCtx *ctx)
{
    FILE *fp = fopen("/lib/modules/modules.blocklist", "r");
    if (!fp) return;
    char line[256];
    while (ctx->numBlocklist < MAX_BLOCKLIST && fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "blocklist", 9) == 0 && (p[9] == ' ' || p[9] == '\t')) {
            p += 9;
            while (*p == ' ' || *p == '\t') p++;
            size_t len = strcspn(p, " \t\r\n");
            p[len] = '\0';
            if (len > 0) {
                NormalizeModName(p, ctx->blocklist[ctx->numBlocklist++], sizeof(ctx->blocklist[0]));
            }
        }
    }
    fclose(fp);
}

static void ParseModulesSoftdep(ModLoaderCtx *ctx)
{
    FILE *fp = fopen("/lib/modules/modules.softdep", "r");
    if (!fp) return;
    char line[384];
    while (ctx->numSoftdeps < MAX_SOFTDEPS && fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "softdep ", 8) != 0) continue;
        p += 8;
        char *pre = strstr(p, "pre:");
        if (!pre) continue;
        size_t modLen = strcspn(p, " \t");
        if (modLen == 0 || modLen >= 95) continue;
        char rawMod[96];
        memcpy(rawMod, p, modLen);
        rawMod[modLen] = '\0';
        NormalizeModName(rawMod, ctx->softdeps[ctx->numSoftdeps].mod, sizeof(ctx->softdeps[0].mod));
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

static void ParseModulesDep(ModLoaderCtx *ctx)
{
    FILE *fp = fopen("/lib/modules/modules.dep", "r");
    if (!fp) return;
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
        if (line[0] == '/') snprintf(ent->path, sizeof(ent->path), "%s", line);
        else snprintf(ent->path, sizeof(ent->path), "/lib/modules/%s", line);
        ent->deps = (*deps != '\0') ? strdup(deps) : NULL;
        ent->state = 0;
    }
    fclose(fp);
}

static void LoadFirstStageModules(void)
{
    int ramoopsRc = LoadOneModule("/lib/modules/qcom_dynamic_ramoops.ko");
    klog("[HM2QCOM] Early qcom_dynamic_ramoops.ko rc=%d", ramoopsRc);

    FILE *fp = fopen("/lib/modules/modules.load", "r");
    if (!fp) {
        klog("[HM2QCOM] No /lib/modules/modules.load found");
        return;
    }
    char lines[256][128];
    int count = 0;
    while (count < 256 && fgets(lines[count], sizeof(lines[count]), fp)) {
        size_t len = strlen(lines[count]);
        while (len > 0 && (lines[count][len - 1] == '\n' || lines[count][len - 1] == '\r')) {
            lines[count][--len] = '\0';
        }
        if (len > 0 && lines[count][0] != '#') count++;
    }
    fclose(fp);

    ModLoaderCtx *ctx = calloc(1, sizeof(ModLoaderCtx));
    if (!ctx) return;
    ctx->entries = calloc(MAX_MOD_ENTRIES, sizeof(ModDepEntry));
    if (!ctx->entries) { free(ctx); return; }

    ParseModulesBlocklist(ctx);
    ParseModulesSoftdep(ctx);
    ParseModulesDep(ctx);

    if (ramoopsRc == 0) {
        ModDepEntry *re = FindModEntry(ctx, "qcom_dynamic_ramoops");
        if (re) re->state = 2;
    }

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

    ModDepEntry *ufsEnt = FindModEntry(ctx, "ufs_qcom");
    klog("[HM2QCOM] Loaded %d first-stage modules (ufs_qcom=%u)",
        ctx->totalLoaded, ufsEnt ? (unsigned)ufsEnt->state : 99U);

    for (int i = 0; i < ctx->numEntries; i++) free(ctx->entries[i].deps);
    free(ctx->entries);
    free(ctx);
}

static bool PopulateBlockNodesFromSysfs(void)
{
    DIR *dir = opendir("/sys/class/block");
    if (!dir) return false;
    mkdir("/dev/block", 0755);
    mkdir(BY_NAME_DIR, 0755);

    bool foundSuper = false;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char ueventPath[256];
        snprintf(ueventPath, sizeof(ueventPath), "/sys/class/block/%s/uevent", ent->d_name);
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
        snprintf(rawDev, sizeof(rawDev), "/dev/block/%s", ent->d_name);
        if (access(rawDev, F_OK) != 0) mknod(rawDev, S_IFBLK | 0600, makedev(maj, min));
        snprintf(byNamePath, sizeof(byNamePath), "%s/%s", BY_NAME_DIR, partName);
        if (access(byNamePath, F_OK) != 0) symlink(rawDev, byNamePath);
        if (strcmp(partName, "super") == 0) foundSuper = true;
    }
    closedir(dir);
    return foundSuper;
}

static void WaitForSuperDevice(void)
{
    for (int i = 0; i < 200; i++) {
        if (PopulateBlockNodesFromSysfs() && access(SUPER_PATH, F_OK) == 0) {
            klog("[HM2QCOM] Found super after %d ms", i * 50);
            return;
        }
        if (access(SUPER_UFS_PATH, F_OK) == 0) {
            mkdir("/dev/block", 0755);
            symlink(UFS_BY_NAME_DIR, BY_NAME_DIR);
            if (access(SUPER_PATH, F_OK) == 0) return;
        }
        usleep(50000);
    }
    klog("[HM2QCOM] ERROR: timed out waiting for super");
}

static void InitDmHeader(struct dm_ioctl *io, const char *name, uint32_t dataSize)
{
    memset(io, 0, sizeof(*io));
    io->version[0] = 4;
    io->data_size = dataSize;
    io->data_start = sizeof(struct dm_ioctl);
    io->flags = DM_READONLY_FLAG;
    strncpy(io->name, name, DM_NAME_LEN - 1);
}

static int CreateLinearDmPartition(const char *partName, const char *baseName,
    unsigned int superMajor, unsigned int superMinor,
    const LpExtent *extents, uint32_t numExtents)
{
    int ctrl = open(DM_CTRL_PATH, O_RDWR | O_CLOEXEC);
    if (ctrl < 0) {
        klog("[HM2QCOM] open %s failed errno=%d", DM_CTRL_PATH, errno);
        return -1;
    }
    struct dm_ioctl io;
    InitDmHeader(&io, partName, sizeof(io));
    if (ioctl(ctrl, DM_DEV_CREATE, &io) != 0) {
        klog("[HM2QCOM] DM_DEV_CREATE %s failed errno=%d", partName, errno);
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
        klog("[HM2QCOM] DM_TABLE_LOAD %s failed errno=%d", partName, errno);
        free(buf); close(ctrl); return -1;
    }
    free(buf);

    InitDmHeader(&io, partName, sizeof(io));
    io.flags = 0;
    if (ioctl(ctrl, DM_DEV_SUSPEND, &io) != 0) {
        klog("[HM2QCOM] DM_DEV_SUSPEND %s failed errno=%d", partName, errno);
        close(ctrl); return -1;
    }
    unsigned int dmMaj = major(io.dev), dmMin = minor(io.dev);
    close(ctrl);

    char dmPath[64], linkPath[128];
    snprintf(dmPath, sizeof(dmPath), "/dev/block/dm-%u", dmMin);
    mkdir("/dev/block", 0755);
    mkdir(MAPPER_DIR, 0755);
    if (access(dmPath, F_OK) != 0) mknod(dmPath, S_IFBLK | 0600, makedev(dmMaj, dmMin));
    snprintf(linkPath, sizeof(linkPath), "%s/%s", MAPPER_DIR, partName);
    unlink(linkPath); symlink(dmPath, linkPath);
    if (baseName && strcmp(baseName, partName) != 0) {
        snprintf(linkPath, sizeof(linkPath), "%s/%s", MAPPER_DIR, baseName);
        unlink(linkPath); symlink(dmPath, linkPath);
    }
    klog("[HM2QCOM] Mapped %s (%s) -> %s", partName, baseName ? baseName : "-", dmPath);
    return 0;
}

static int ParseAndMapSuper(const char *superPath)
{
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
            klog("[HM2QCOM] Bad LP geometry magic=0x%x", geom.magic);
            close(fd); return -1;
        }
    }
    off_t hdrOff = (off_t)(LP_RESERVED_BYTES + 2 * LP_GEOMETRY_SIZE);
    LpHeader hdr;
    if (pread(fd, &hdr, sizeof(hdr), hdrOff) != sizeof(hdr) || hdr.magic != LP_HEADER_MAGIC) {
        klog("[HM2QCOM] Bad LP header magic=0x%x", hdr.magic);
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

static void MountBasicFs(void)
{
    mkdir("/dev", 0755);
    if (access("/dev/null", F_OK) != 0) {
        (void)mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
    }
    (void)mknod("/dev/kmsg", S_IFCHR | 0600, makedev(MEM_MAJOR, 11));
    g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

    (void)mknod("/dev/null", S_IFCHR | 0666, makedev(MEM_MAJOR, 3));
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
        (void)write(kfd, "on\n", 3);
        close(kfd);
    }

    mkdir("/dev/binderfs", 0755);
    if (mount("binder", "/dev/binderfs", "binder", 0, NULL) == 0 || errno == EBUSY) {
        chmod("/dev/binderfs/binder", 0666);
        chmod("/dev/binderfs/hwbinder", 0666);
        chmod("/dev/binderfs/vndbinder", 0666);
        unlink("/dev/binder"); unlink("/dev/hwbinder"); unlink("/dev/vndbinder");
        symlink("/dev/binderfs/binder", "/dev/binder");
        symlink("/dev/binderfs/hwbinder", "/dev/hwbinder");
        symlink("/dev/binderfs/vndbinder", "/dev/vndbinder");
    }
}

static int DoSwitchRoot(const char *newRoot)
{
    static const char *const kMoveMounts[] = {"/dev", "/mnt", "/storage", "/proc", "/sys"};
    for (size_t i = 0; i < sizeof(kMoveMounts) / sizeof(kMoveMounts[0]); i++) {
        char dst[128];
        snprintf(dst, sizeof(dst), "%s%s", newRoot, kMoveMounts[i]);
        if (mount(kMoveMounts[i], dst, NULL, MS_MOVE, NULL) != 0) {
            klog("[HM2QCOM] WARN: MS_MOVE %s -> %s errno=%d", kMoveMounts[i], dst, errno);
        }
    }
    if (chdir(newRoot) != 0) {
        klog("[HM2QCOM] ERROR: chdir(%s) errno=%d", newRoot, errno);
        return -1;
    }
    if (mount(newRoot, "/", NULL, MS_MOVE, NULL) != 0) {
        klog("[HM2QCOM] ERROR: MS_MOVE %s -> / errno=%d", newRoot, errno);
        return -1;
    }
    if (chroot(".") != 0) {
        klog("[HM2QCOM] ERROR: chroot(.) errno=%d", errno);
        return -1;
    }
    (void)chdir("/");
    klog("[HM2QCOM] SwitchRoot to %s complete", newRoot);
    return 0;
}

static void MountPart(const char *dev, const char *mnt, const char *fstype, unsigned long flags, const char *opts)
{
    if (mount(dev, mnt, fstype, flags, opts) != 0) {
        klog("[HM2QCOM] WARN: mount %s -> %s (%s) failed errno=%d", dev, mnt, fstype, errno);
    } else {
        klog("[HM2QCOM] Mounted %s -> %s (%s)", dev, mnt, fstype);
    }
}

int main(void)
{
    (void)signal(SIGPIPE, SIG_IGN);
    MountBasicFs();
    klog("[HM2QCOM] First-stage early init starting (SM8850 + HMOS 7.0.0.130)");

    LoadFirstStageModules();
    WaitForSuperDevice();

    mkdir("/dev/mapper", 0755);
    if (access(DM_CTRL_PATH, F_OK) != 0) {
        (void)mknod(DM_CTRL_PATH, S_IFCHR | 0600, makedev(10, 236));
    }
    if (access(SUPER_PATH, F_OK) == 0) {
        ParseAndMapSuper(SUPER_PATH);
    } else if (access(SUPER_UFS_PATH, F_OK) == 0) {
        ParseAndMapSuper(SUPER_UFS_PATH);
    }

    mkdir("/usr", 0755);
    if (mount("/dev/block/mapper/system", "/usr", "erofs", MS_RDONLY, NULL) != 0) {
        klog("[HM2QCOM] FATAL: mount system(erofs) -> /usr failed errno=%d", errno);
        sleep(10);
        return 1;
    }
    klog("[HM2QCOM] Mounted /dev/block/mapper/system -> /usr (erofs)");

    if (DoSwitchRoot("/usr") != 0) {
        sleep(10);
        return 1;
    }

    MountPart("/dev/block/mapper/vendor", "/vendor", "ext4", MS_RDONLY, "barrier=1");
    MountPart("/dev/block/mapper/sys_prod", "/sys_prod", "erofs", MS_RDONLY, NULL);
    MountPart("/dev/block/mapper/chip_prod", "/chip_prod", "ext4", MS_RDONLY, "barrier=1");
    MountPart("/dev/block/mapper/cust", "/cust", "erofs", MS_RDONLY, NULL);
    MountPart("/dev/block/mapper/version", "/version", "erofs", MS_RDONLY, NULL);
    MountPart("/dev/block/mapper/preload", "/preload", "erofs", MS_RDONLY, NULL);
    MountPart("/dev/block/mapper/patch_hw", "/patch_hw", "erofs", MS_RDONLY, NULL);
    MountPart("/dev/block/mapper/anco_hmos", "/anco_hmos", "erofs", MS_RDONLY, NULL);
    MountPart("/dev/block/mapper/vendor_dlkm", "/vendor/dlkm", "ext4", MS_RDONLY, "barrier=1");

    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char uptimeBuf[64];
    snprintf(uptimeBuf, sizeof(uptimeBuf), "%lld",
        (long long)ts.tv_sec * 1000000LL + (long long)(ts.tv_nsec / 1000LL));

    klog("[HM2QCOM] Handing off to /bin/init --second-stage %s", uptimeBuf);
    if (g_kmsg_fd >= 0) {
        close(g_kmsg_fd);
        g_kmsg_fd = -1;
    }

    char *const args[] = {"/bin/init", "--second-stage", uptimeBuf, NULL};
    execv("/bin/init", args);
    /* Fallback to /system/bin/init if /bin symlink failed */
    char *const args2[] = {"/system/bin/init", "--second-stage", uptimeBuf, NULL};
    execv("/system/bin/init", args2);

    g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    klog("[HM2QCOM] FATAL: execv(/bin/init) failed errno=%d", errno);
    sleep(10);
    return 1;
}
