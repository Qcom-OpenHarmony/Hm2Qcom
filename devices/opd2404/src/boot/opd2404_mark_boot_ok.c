// opd2404_mark_boot_ok.c - Disarm early-init auto-fastboot watchdog upon boot completion
// and notify oplus_chg_v2 that userspace boot completed.
// Strictly touches only /data/.opd_boot_ok, /dev/.opd_boot_ok, and oplus_chg sysfs
// (never touches GPT or low-level boot partitions).
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void touch_sentinel(const char *path) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        if (write(fd, "1\n", 2) < 0) {}
        fsync(fd);
        close(fd);
    }
}

static void write_existing(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, val, strlen(val)) < 0) {}
        close(fd);
    }
}

int main(void) {
    touch_sentinel("/dev/.opd_boot_ok");
    touch_sentinel("/data/.opd_boot_ok");
    write_existing("/sys/class/oplus_chg/common/boot_completed", "1\n");
    write_existing("/dev/kmsg", "[OPD_HM7] opd2404_mark_boot_ok: boot completed sentinel written\n");
    return 0;
}
