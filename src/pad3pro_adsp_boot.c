// Synchronous ADSP/CDSP remoteproc boot helper for OnePlus Pad 3 Pro (SM8850).
// Runs via `syncexec /vendor/bin/pad3pro_adsp_boot` in init.pad3pro.cfg post-fs-data
// right before `start pad3pro_hexagonrpcd` so ADSP + CDSP + SEE sensors are online
// and /sys/module/firmware_class/parameters/path is restored to /vendor/firmware
// before `boot` starts render_service (which loads gen80200_sqe.fw via KGSL).

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t len = strlen(val);
    ssize_t n = write(fd, val, len);
    close(fd);
    return (n == (ssize_t)len) ? 0 : -1;
}

static int read_line(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = '\0';
    }
    return 0;
}

int main(void) {
    (void)write_str("/sys/module/firmware_class/parameters/path", "/vendor/firmware_mnt/image");

    DIR *dir = opendir("/sys/class/remoteproc");
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (strncmp(ent->d_name, "remoteproc", 10) != 0) continue;
            char name_path[320], state_path[320], name[64];
            snprintf(name_path, sizeof(name_path), "/sys/class/remoteproc/%s/name", ent->d_name);
            if (read_line(name_path, name, sizeof(name)) == 0 &&
                (strcmp(name, "3000000.remoteproc-adsp") == 0 ||
                 strcmp(name, "32300000.remoteproc-cdsp") == 0)) {
                snprintf(state_path, sizeof(state_path), "/sys/class/remoteproc/%s/state", ent->d_name);
                (void)write_str(state_path, "start");
            }
        }
        closedir(dir);
    }

    (void)write_str("/sys/module/firmware_class/parameters/path", "/vendor/firmware");
    return 0;
}
