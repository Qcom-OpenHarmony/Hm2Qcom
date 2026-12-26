/*
 * pad3pro_tablet_sw.c - Virtual SW_TABLET_MODE=1 (kickstand open) uinput daemon
 *
 * HarmonyOS 7.0 (QXS-W20 / MatePad Edge) SceneBoard FourFingerSwipeController
 * and vm_manager query MMI LIBINPUT_SWITCH_TABLET_MODE (Linux EV_SW / SW_TABLET_MODE)
 * to verify the MatePad Edge cooling kickstand is open before allowing fullscreen
 * Windows VM mode. Without a switch device reporting SW_TABLET_MODE=1, SceneBoard
 * immediately minimizes the VM back to HarmonyOS ("QXS back cover Not correct").
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int fd = -1;
    for (int i = 0; i < 60 && !g_stop; i++) {
        fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
        if (fd >= 0) break;
        usleep(250000);
    }
    if (fd < 0) {
        fprintf(stderr, "pad3pro_tablet_sw: open /dev/uinput failed: %s\n", strerror(errno));
        return 1;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_SW) < 0 ||
        ioctl(fd, UI_SET_SWBIT, SW_TABLET_MODE) < 0) {
        fprintf(stderr, "pad3pro_tablet_sw: UI_SET_SWBIT failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    snprintf(us.name, UINPUT_MAX_NAME_SIZE, "pad3pro_tablet_sw");
    us.id.bustype = BUS_VIRTUAL;
    us.id.vendor = 0x12d1;
    us.id.product = 0x0001;
    us.id.version = 1;

    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "pad3pro_tablet_sw: UI_DEV_CREATE failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    usleep(300000);

    struct input_event ev[2];
    memset(ev, 0, sizeof(ev));
    ev[0].type = EV_SW;
    ev[0].code = SW_TABLET_MODE;
    ev[0].value = 0;  /* 0 = kickstand open (laptop/desktop mode), 1 = kickstand closed (tablet mode) */
    ev[1].type = EV_SYN;
    ev[1].code = SYN_REPORT;
    ev[1].value = 0;
    if (write(fd, ev, sizeof(ev)) < 0) {
        fprintf(stderr, "pad3pro_tablet_sw: write failed: %s\n", strerror(errno));
    }

    while (!g_stop) {
        pause();
    }

    ioctl(fd, UI_DEV_DESTROY);
    close(fd);
    return 0;
}
