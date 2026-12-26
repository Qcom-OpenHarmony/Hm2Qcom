// opd2404_modload.c - Second-stage kernel module loader for OPD2404 (SM8650, Linux 6.1.141).
// Loads /vendor/dlkm/lib/modules (and optional /system_dlkm) using modules.dep resolution,
// reads BOTH /proc/cmdline and /proc/bootconfig to forward msm_drm.dsi_display0=...,
// blocks Oplus/Qcom watchdogs and stock msm_kgsl (loads patched /vendor/lib/modules/msm_kgsl.ko),
// and forces a600000.ssusb peripheral mode for USB HDC.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MODULE_INIT_IGNORE_MODVERSIONS
#define MODULE_INIT_IGNORE_MODVERSIONS 1
#endif
#ifndef MODULE_INIT_IGNORE_VERMAGIC
#define MODULE_INIT_IGNORE_VERMAGIC 2
#endif

#define MAX_MODS      1024
#define MAX_BLOCKLIST 128

typedef struct {
    char key[96];
    char path[256];
    char *deps;
    uint8_t state; // 0=unloaded, 1=loading, 2=loaded, 3=failed
} DepEntry;

typedef struct {
    const char *dir;
    DepEntry *entries;
    int num_entries;
    char blocklist[MAX_BLOCKLIST][96];
    int num_blocklist;
    char cmdline[16384];
    int loaded;
} LoaderCtx;

static void norm_name(const char *src, char *dst, size_t dst_len) {
    const char *base = strrchr(src, '/');
    base = base ? (base + 1) : src;
    size_t i = 0;
    while (base[i] != '\0' && i + 1 < dst_len) {
        if (strcmp(base + i, ".ko") == 0) break;
        dst[i] = (base[i] == '-') ? '_' : base[i];
        i++;
    }
    dst[i] = '\0';
}

static void read_cmdline(LoaderCtx *ctx) {
    ctx->cmdline[0] = '\0';
    size_t pos = 0;
    const char *files[] = {"/proc/cmdline", "/proc/bootconfig"};
    for (int f = 0; f < 2; f++) {
        if (pos + 2 >= sizeof(ctx->cmdline)) break;
        int fd = open(files[f], O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        if (pos > 0) ctx->cmdline[pos++] = ' ';
        size_t avail = sizeof(ctx->cmdline) - pos - 1;
        ssize_t n = read(fd, ctx->cmdline + pos, avail);
        close(fd);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                char c = ctx->cmdline[pos + (size_t)i];
                if (c == '\n' || c == '\r') ctx->cmdline[pos + (size_t)i] = ' ';
            }
            pos += (size_t)n;
            ctx->cmdline[pos] = '\0';
        }
    }
}

static void build_mod_params(const LoaderCtx *ctx, const char *mod_key, char *out, size_t out_len) {
    out[0] = '\0';
    if (ctx->cmdline[0] == '\0' || mod_key[0] == '\0') return;
    size_t out_pos = 0;
    const char *p = ctx->cmdline;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;
        const char *start = p;
        bool in_quote = false;
        while (*p != '\0' && (in_quote || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') in_quote = !in_quote;
            p++;
        }
        size_t tok_len = (size_t)(p - start);
        const char *dot = memchr(start, '.', tok_len);
        const char *eq = memchr(start, '=', tok_len);
        if (dot != NULL && (eq == NULL || dot < eq)) {
            size_t prefix_len = (size_t)(dot - start);
            if (prefix_len > 0 && prefix_len < 96) {
                char tok_mod[96];
                for (size_t i = 0; i < prefix_len; i++) {
                    tok_mod[i] = (start[i] == '-') ? '_' : start[i];
                }
                tok_mod[prefix_len] = '\0';
                if (strcmp(tok_mod, mod_key) == 0) {
                    const char *param_start = dot + 1;
                    size_t param_len = (size_t)(start + tok_len - param_start);
                    // Skip empty value like `dsi_display0=`
                    if (param_len > 0 && !(param_start[param_len - 1] == '=')) {
                        if (out_pos + param_len + 2 < out_len) {
                            if (out_pos > 0) out[out_pos++] = ' ';
                            memcpy(out + out_pos, param_start, param_len);
                            out_pos += param_len;
                            out[out_pos] = '\0';
                        }
                    }
                }
            }
        }
    }
}

static int load_one(const LoaderCtx *ctx, const char *key, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char params[1024];
    build_mod_params(ctx, key, params, sizeof(params));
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

static bool is_blocked(const LoaderCtx *ctx, const char *key) {
    static const char *const kHardBlock[] = {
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
        "qca_cld3_qca6750", // OPD2404 uses WCN7850 kiwi_v2 (17cb:1107); skip 5s timeout probe
        "qca_cld3_peach",   // OPD2404 uses WCN7850 kiwi_v2 (17cb:1107); skip mismatch probe
        "msm_kgsl", // loaded separately from /vendor/lib/modules/msm_kgsl.ko
    };
    for (size_t i = 0; i < sizeof(kHardBlock) / sizeof(kHardBlock[0]); i++) {
        if (strcmp(kHardBlock[i], key) == 0) return true;
    }
    for (int i = 0; i < ctx->num_blocklist; i++) {
        if (strcmp(ctx->blocklist[i], key) == 0) return true;
    }
    return false;
}

static DepEntry *find_entry(LoaderCtx *ctx, const char *key) {
    for (int i = 0; i < ctx->num_entries; i++) {
        if (strcmp(ctx->entries[i].key, key) == 0) return &ctx->entries[i];
    }
    return NULL;
}

static int load_recursive(LoaderCtx *ctx, const char *ref, int depth) {
    if (depth > 16) return -1;
    char key[96];
    norm_name(ref, key, sizeof(key));
    if (key[0] == '\0' || is_blocked(ctx, key)) return 0;

    DepEntry *ent = find_entry(ctx, key);
    if (ent) {
        if (ent->state == 2 || ent->state == 1) return 0;
        ent->state = 1;
    }
    if (ent && ent->deps && ent->deps[0]) {
        char *copy = strdup(ent->deps);
        if (copy) {
            char *toks[128];
            int ntok = 0;
            char *save = NULL;
            for (char *tok = strtok_r(copy, " \t", &save); tok && ntok < 128; tok = strtok_r(NULL, " \t", &save)) {
                toks[ntok++] = tok;
            }
            for (int i = ntok - 1; i >= 0; i--) {
                (void)load_recursive(ctx, toks[i], depth + 1);
            }
            free(copy);
        }
    }
    char path[384];
    if (ent) snprintf(path, sizeof(path), "%.383s", ent->path);
    else if (ref[0] == '/') snprintf(path, sizeof(path), "%.383s", ref);
    else snprintf(path, sizeof(path), "%.180s/%.180s", ctx->dir, ref);

    int rc = load_one(ctx, key, path);
    if (ent) ent->state = (rc == 0) ? 2 : 3;
    if (rc == 0) ctx->loaded++;
    return rc;
}

static void parse_dep_file(LoaderCtx *ctx, const char *dir) {
    char dep_path[256];
    snprintf(dep_path, sizeof(dep_path), "%s/modules.dep", dir);
    FILE *fp = fopen(dep_path, "r");
    if (!fp) return;
    char line[4096];
    while (ctx->num_entries < MAX_MODS && fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *deps = colon + 1;
        while (*deps == ' ' || *deps == '\t') deps++;
        char key[96];
        norm_name(line, key, sizeof(key));
        if (find_entry(ctx, key)) continue;
        DepEntry *ent = &ctx->entries[ctx->num_entries++];
        strncpy(ent->key, key, sizeof(ent->key) - 1);
        const char *base = strrchr(line, '/');
        base = base ? (base + 1) : line;
        snprintf(ent->path, sizeof(ent->path), "%.120s/%.120s", dir, base);
        ent->deps = (*deps) ? strdup(deps) : NULL;
        ent->state = 0;
    }
    fclose(fp);
}

static void parse_blocklist(LoaderCtx *ctx, const char *dir) {
    char bl_path[256];
    snprintf(bl_path, sizeof(bl_path), "%s/modules.blocklist", dir);
    FILE *fp = fopen(bl_path, "r");
    if (!fp) return;
    char line[256];
    while (ctx->num_blocklist < MAX_BLOCKLIST && fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "blocklist", 9) == 0 && (p[9] == ' ' || p[9] == '\t')) {
            p += 9;
            while (*p == ' ' || *p == '\t') p++;
            p[strcspn(p, " \t\r\n")] = '\0';
            if (*p) norm_name(p, ctx->blocklist[ctx->num_blocklist++], sizeof(ctx->blocklist[0]));
        }
    }
    fclose(fp);
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/vendor/dlkm/lib/modules";
    char list_path[256];
    snprintf(list_path, sizeof(list_path), "%s/modules.load", dir);

    FILE *fp = fopen(list_path, "r");
    if (!fp) {
        fprintf(stderr, "opd2404_modload: cannot open %s (errno=%d)\n", list_path, errno);
        return 1;
    }

    char (*mods)[128] = calloc(MAX_MODS, 128);
    LoaderCtx *ctx = calloc(1, sizeof(LoaderCtx));
    if (!mods || !ctx) { fclose(fp); free(mods); free(ctx); return 1; }
    ctx->dir = dir;
    ctx->entries = calloc(MAX_MODS, sizeof(DepEntry));
    if (!ctx->entries) { fclose(fp); free(mods); free(ctx); return 1; }

    read_cmdline(ctx);
    parse_blocklist(ctx, dir);
    parse_dep_file(ctx, "/system_dlkm/flatten/lib/modules");
    parse_dep_file(ctx, "/system_dlkm/lib/modules");
    parse_dep_file(ctx, dir);
    parse_dep_file(ctx, "/lib/modules");

    // Preload system_dlkm GKI modules (rfkill, zram, etc.) BEFORE vendor_dlkm so
    // cfg80211 / mac80211 / btpower / qca_cld3_kiwi_v2 resolve rfkill symbols cleanly.
    const char *sdlkm_lists[] = {
        "/system_dlkm/flatten/lib/modules/modules.load",
        "/system_dlkm/lib/modules/modules.load",
    };
    for (int s = 0; s < 2; s++) {
        FILE *sfp = fopen(sdlkm_lists[s], "r");
        if (!sfp) continue;
        char sline[128];
        while (fgets(sline, sizeof(sline), sfp)) {
            size_t l = strlen(sline);
            while (l > 0 && (sline[l - 1] == '\n' || sline[l - 1] == '\r')) sline[--l] = '\0';
            if (l > 0 && sline[0] != '#') (void)load_recursive(ctx, sline, 0);
        }
        fclose(sfp);
        break;
    }

    // Load critical display / GPU / USB / touch modules FIRST so RS + HDC come up immediately
    static const char *const kFastMods[] = {
        "dwc3-msm.ko",
        "msm_drm.ko",
        "oplus_bsp_tp_custom.ko",
        "oplus_bsp_tp_nt36532_noflash.ko",
    };
    for (size_t i = 0; i < sizeof(kFastMods) / sizeof(kFastMods[0]); i++) {
        (void)load_recursive(ctx, kFastMods[i], 0);
    }
    if (load_one(ctx, "msm_kgsl", "/vendor/lib/modules/msm_kgsl.ko") == 0) {
        ctx->loaded++;
    }

    int count = 0;
    char line[128];
    while (count < MAX_MODS && fgets(line, sizeof(line), fp)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (l == 0 || line[0] == '#') continue;
        strncpy(mods[count++], line, 127);
    }
    fclose(fp);

    for (int pass = 0; pass < 2; pass++) {
        if (pass > 0) {
            for (int i = 0; i < ctx->num_entries; i++) {
                if (ctx->entries[i].state == 3) ctx->entries[i].state = 0;
            }
        }
        for (int i = 0; i < count; i++) {
            (void)load_recursive(ctx, mods[i], 0);
        }
    }

    // Load our patched OPD2404 Adreno 750 msm_kgsl.ko for Turnip Vulkan
    if (load_one(ctx, "msm_kgsl", "/vendor/lib/modules/msm_kgsl.ko") == 0) {
        ctx->loaded++;
    }

    // Force a600000.ssusb into peripheral mode for USB HDC
    int mfd = open("/sys/devices/platform/soc/a600000.ssusb/mode", O_WRONLY | O_CLOEXEC);
    if (mfd >= 0) {
        if (write(mfd, "peripheral\n", 11) < 0) {}
        close(mfd);
    }

    fprintf(stdout, "opd2404_modload: loaded %d modules (%d targets in %s)\n",
            ctx->loaded, count, dir);
    for (int i = 0; i < ctx->num_entries; i++) free(ctx->entries[i].deps);
    free(ctx->entries);
    free(ctx);
    free(mods);
    return 0;
}
