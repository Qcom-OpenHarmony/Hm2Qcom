#!/system/bin/sh
# Keep unconditional root USB FunctionFS HDC bound to a600000.dwc3 (running with sandbox=0
# in PID 1's mount namespace so /dev/usb-ffs/hdc matches hdcd's mount namespace).
# Also recovers ssusb peripheral mode after ADSP PD_CONNECT_HARD_RESET and keeps
# /data/service/el0/battery/charger_type synced for HarmonyOS BatteryService.
export PATH=/system/bin:/vendor/bin:/bin
log() { echo "[OPD_USB] $*" > /dev/kmsg 2>/dev/null || true; }

log "hm7 watcher starting (root mount ns)"
mkdir -p /config /dev/usb-ffs /dev/usb-ffs/hdc /data/service/el0/battery
mount -t configfs none /config 2>/dev/null || true

G=/config/usb_gadget/g1
ensure_gadget() {
    mkdir -p "$G" "$G/strings/0x409" "$G/functions/ffs.hdc" "$G/configs/b.1/strings/0x409" 2>/dev/null || true
    echo 0x12d1 > "$G/idVendor" 2>/dev/null || true
    echo 0x5000 > "$G/idProduct" 2>/dev/null || true
    echo 1 > "$G/os_desc/use" 2>/dev/null || true
    echo 0x0440 > "$G/bcdDevice" 2>/dev/null || true
    echo 0x0200 > "$G/bcdUSB" 2>/dev/null || true
    echo "OPD2404HM7" > "$G/strings/0x409/serialnumber" 2>/dev/null || true
    echo "OnePlus" > "$G/strings/0x409/manufacturer" 2>/dev/null || true
    echo "OnePlus Pad Pro HMOS 7.0" > "$G/strings/0x409/product" 2>/dev/null || true
    echo 0x1 > "$G/os_desc/b_vendor_code" 2>/dev/null || true
    echo "MSFT100" > "$G/os_desc/qw_sign" 2>/dev/null || true
    echo 500 > "$G/configs/b.1/MaxPower" 2>/dev/null || true
    echo "hdc" > "$G/configs/b.1/strings/0x409/configuration" 2>/dev/null || true
    ln -sf "$G/configs/b.1" "$G/os_desc/b.1" 2>/dev/null || true
    if [ ! -e "$G/configs/b.1/f1" ] && [ ! -e "$G/configs/b.1/ffs.hdc" ]; then
        ln -sf "$G/functions/ffs.hdc" "$G/configs/b.1/f1" 2>/dev/null || true
    fi
    if [ ! -e /dev/usb-ffs/hdc/ep0 ]; then
        mount -t functionfs hdc /dev/usb-ffs/hdc -o uid=2000,gid=2000 2>/dev/null || true
    fi
}

ensure_gadget
chmod 0666 /dev/dri/card0 /dev/dri/renderD128 /dev/kgsl-3d0 /dev/dma_heap/system /dev/wlan /dev/ttyHS0 /dev/btpower /dev/input/event1 /dev/video32 /dev/video33 2>/dev/null || true
chmod 0666 /sys/class/backlight/panel0-backlight/brightness 2>/dev/null || true
hilog -b I 2>/dev/null || true
service_control stop nearlink_service 2>/dev/null || true
service_control stop updater_sa 2>/dev/null || true

tick=0
usb_last_role=""
wifi_nudge_tick=-1
wifi_nudge_cnt=0
sscrpcd_last_tick=-10
sscrpcd_launches=0
pald_last_tick=-10
pald_launches=0
while true; do
    # Smart USB-C auto role switching:
    # - When Type-C negotiates [host] with an attached OTG partner (hub/storage/HID/USB-C audio DAC),
    #   unbind FunctionFS gadget and switch ssusb to host mode with world-rw /dev/bus/usb nodes.
    # - Otherwise (PC host [device], charger-only, or unplugged), keep ssusb in peripheral mode
    #   and FunctionFS HDC bound so wired root HDC stays 100% reliable (even after PD hard reset).
    want_host=0
    if [ -d /sys/class/typec/port0-partner ] && [ -r /sys/class/typec/port0/data_role ]; then
        case "$(cat /sys/class/typec/port0/data_role 2>/dev/null || true)" in
            *"[host]"*) want_host=1 ;;
        esac
    fi

    if [ "$want_host" -eq 1 ]; then
        cur_udc=$(cat "$G/UDC" 2>/dev/null || true)
        if [ -n "$cur_udc" ]; then
            echo "" > "$G/UDC" 2>/dev/null || true
        fi
        if [ -e /sys/class/usb_role/a600000.ssusb-role-switch/role ]; then
            cur_r=$(cat /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null || true)
            if [ "$cur_r" != "host" ]; then
                echo host > /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null || true
            fi
        fi
        if [ -e /sys/devices/platform/soc/a600000.ssusb/mode ]; then
            cur_m=$(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || true)
            if [ "$cur_m" != "host" ]; then
                echo host > /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || true
            fi
        fi
        chmod 0666 /dev/bus/usb/*/* 2>/dev/null || true
        if [ "$usb_last_role" != "host" ]; then
            usb_last_role="host"
            log "Type-C partner negotiated [host] -> OTG host mode active (tick=$tick)"
        fi
    else
        if [ -e /sys/devices/platform/soc/a600000.ssusb/mode ]; then
            cur_m=$(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || true)
            if [ "$cur_m" != "peripheral" ]; then
                echo peripheral > /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null && \
                    log "forced ssusb mode=peripheral (was '$cur_m')"
            fi
        fi
        if [ -e /sys/class/usb_role/a600000.ssusb-role-switch/role ]; then
            cur_r=$(cat /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null || true)
            if [ "$cur_r" != "device" ]; then
                echo device > /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null || true
            fi
        fi

        # Keep gadget symlink & functionfs mount intact
        ensure_gadget

        # NEVER call `param set persist.hdc.mode.usb enable` in a loop (hdcd.cfg runs `reset hdcd`!).
        # Only start hdcd if it is not running, or restart once if ep0 exists without ep1.
        if [ -z "$(pidof hdcd 2>/dev/null)" ]; then
            service_control start hdcd 2>/dev/null || true
            log "started hdcd (tick=$tick)"
        elif [ -e /dev/usb-ffs/hdc/ep0 ] && [ ! -e /dev/usb-ffs/hdc/ep1 ] && [ $((tick % 5)) -eq 4 ]; then
            service_control stop hdcd 2>/dev/null || true
            sleep 1
            service_control start hdcd 2>/dev/null || true
            log "restarted hdcd to open ep0 (tick=$tick)"
        fi

        # Bind UDC whenever a600000.dwc3 and ffs ep1 are ready
        if [ -e /sys/class/udc/a600000.dwc3 ] && [ -e /dev/usb-ffs/hdc/ep1 ]; then
            cur=$(cat "$G/UDC" 2>/dev/null || true)
            if [ "$cur" != "a600000.dwc3" ]; then
                echo "" > /config/usb_gadget/sh/UDC 2>/dev/null || true
                echo "" > "$G/UDC" 2>/dev/null || true
                ln -sf "$G/functions/ffs.hdc" "$G/configs/b.1/f1" 2>/dev/null || true
                if echo "a600000.dwc3" > "$G/UDC" 2>/dev/null; then
                    touch /dev/.opd_hdc_ok 2>/dev/null || true
                    log "bound UDC a600000.dwc3 -> g1 (hdc ready, tick=$tick)"
                else
                    log "UDC write failed (tick=$tick)"
                fi
            elif [ ! -e /dev/.opd_hdc_ok ]; then
                touch /dev/.opd_hdc_ok 2>/dev/null || true
            fi
        fi
        if [ "$usb_last_role" != "peripheral" ]; then
            usb_last_role="peripheral"
            log "Type-C peripheral mode active (tick=$tick)"
        fi
    fi

    # Trigger WCN7850 Kiwi v2 calibration once qca_cld3_kiwi_v2.ko and firmware_mnt are ready.
    # (OHOS init `exec opd2404_modload` is async, so init.opd2404.cfg writes fs_ready before cnss2 probes.)
    if [ ! -e /dev/.opd_wifi_ready ]; then
        if [ -e /sys/class/net/wlan0 ]; then
            chmod 0666 /dev/wlan 2>/dev/null || true
            touch /dev/.opd_wifi_ready 2>/dev/null || true
            log "wlan0 ready (tick=$tick)"
        elif [ -d /sys/module/qca_cld3_kiwi_v2 ] && \
             [ -e /vendor/firmware_mnt/image/kiwi/amss.bin ] && \
             [ -e /sys/devices/platform/soc/b0000000.qcom,cnss-kiwi/fs_ready ]; then
            if [ "$wifi_nudge_cnt" -lt 2 ] && { [ "$wifi_nudge_tick" -lt 0 ] || [ $((tick - wifi_nudge_tick)) -ge 15 ]; }; then
                echo 1 > /sys/devices/platform/soc/b0000000.qcom,cnss-kiwi/fs_ready 2>/dev/null && \
                    log "nudged cnss-kiwi fs_ready=1 (tick=$tick)"
                wifi_nudge_tick=$tick
                wifi_nudge_cnt=$((wifi_nudge_cnt + 1))
            fi
        fi
    fi

    # System-wide HMDFS local-view emulation (when const.distributed_file_property.enabled=false):
    # Binds /data/service/el2/100/hmdfs/{account,non_account} into /mnt/hmdfs/100/... so appspawn's
    # existing common sandbox rules expose /data/storage/el2/distributedfiles and
    # /mnt/hmdfs/100/account/device_view/local/data/<pkg> for ALL 184+ native apps with intact UID isolation.
    if [ -d /mnt/hmdfs/100/account ] && [ -d /data/service/el2/100/hmdfs/account ] && \
       ! grep -q " /mnt/hmdfs/100/account/merge_view " /proc/mounts 2>/dev/null; then
        mkdir -p /mnt/hmdfs/100/account/merge_view /mnt/hmdfs/100/account/device_view/local \
                 /mnt/hmdfs/100/non_account/merge_view 2>/dev/null || true
        chmod 0711 /mnt/hmdfs/100/account /mnt/hmdfs/100/account/device_view /mnt/hmdfs/100/non_account 2>/dev/null || true
        mount -o bind /data/service/el2/100/hmdfs/account /mnt/hmdfs/100/account/merge_view 2>/dev/null || true
        mount -o bind /data/service/el2/100/hmdfs/account /mnt/hmdfs/100/account/device_view/local 2>/dev/null || true
        if [ -d /data/service/el2/100/hmdfs/non_account ]; then
            mount -o bind /data/service/el2/100/hmdfs/non_account /mnt/hmdfs/100/non_account/merge_view 2>/dev/null || true
        fi
        log "mounted system-wide /mnt/hmdfs/100 local views (tick=$tick)"
    fi

    # Ensure /dev/btpower and /dev/ttyHS0 stay accessible once btpower.ko loads asynchronously
    if [ ! -e /dev/.opd_bt_perm ] && [ -e /dev/btpower ] && [ -e /dev/ttyHS0 ]; then
        chmod 0666 /dev/btpower /dev/ttyHS0 2>/dev/null || true
        touch /dev/.opd_bt_perm 2>/dev/null || true
        log "btpower + ttyHS0 ready (tick=$tick)"
    fi

    # Ensure SM8650 Iris 3.3 /dev/video32 (decoder) & /dev/video33 (encoder) are accessible
    # to both codec_host and av_codec_service once msm_video.ko probes
    if [ ! -e /dev/.opd_vpu_perm ] && [ -e /dev/video32 ] && [ -e /dev/video33 ]; then
        chmod 0666 /dev/video32 /dev/video33 2>/dev/null || true
        touch /dev/.opd_vpu_perm 2>/dev/null || true
        log "msm_vidc video32 + video33 ready (tick=$tick)"
    fi

    # Ensure ADSP boots, enable SSR recovery, and keep Bionic sscrpcd sensorspd alive
    if [ $((tick % 5)) -eq 0 ]; then
        if [ -r /sys/class/remoteproc/remoteproc0/state ]; then
            st=$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true)
            if [ "$st" = "offline" ] && [ -e /sys/kernel/boot_adsp/boot ]; then
                echo 1 > /sys/kernel/boot_adsp/boot 2>/dev/null && log "nudged boot_adsp=1"
            fi
        fi
    fi

    # Start SM8650 ADSP sensorspd (Bionic sscrpcd) with safe writable overlay on /mnt/vendor/persist/sensors
    if [ -x /vendor/bionic/linker64 ] && [ -x /vendor/bionic/sscrpcd ] && \
       [ -e /dev/adsprpc-smd ] && [ -d /mnt/vendor/persist/sensors ] && [ -d /data/vendor ] && \
       [ "$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true)" = "running" ]; then
        if ! ps -ef 2>/dev/null | grep -q '[s]scrpcd sensorspd'; then
            if [ $((tick - sscrpcd_last_tick)) -ge 5 ] && [ "$sscrpcd_launches" -lt 10 ]; then
                echo enabled > /sys/class/remoteproc/remoteproc0/recovery 2>/dev/null || true
                mkdir -p /data/vendor/sensors/persist_up /data/vendor/sensors/persist_wk 2>/dev/null || true
                if ! grep -q " /mnt/vendor/persist/sensors overlay " /proc/mounts 2>/dev/null; then
                    mount -t overlay overlay \
                        -o lowerdir=/mnt/vendor/persist/sensors,upperdir=/data/vendor/sensors/persist_up,workdir=/data/vendor/sensors/persist_wk \
                        /mnt/vendor/persist/sensors 2>/dev/null && \
                        log "mounted writable overlay on /mnt/vendor/persist/sensors"
                fi
                mkdir -p /mnt/vendor/persist/sensors/registry/registry 2>/dev/null || true
                chmod 0666 /dev/adsprpc-smd /dev/adsprpc-smd-secure 2>/dev/null || true
                LD_LIBRARY_PATH=/vendor/bionic/lib64 \
                ADSP_LIBRARY_PATH="/vendor/dsp/adsp;/vendor/bionic/lib64" \
                setsid /vendor/bionic/linker64 /vendor/bionic/sscrpcd sensorspd \
                    </dev/null >/dev/null 2>&1 &
                sscrpcd_last_tick=$tick
                sscrpcd_launches=$((sscrpcd_launches + 1))
                log "launched Bionic sscrpcd sensorspd (#$sscrpcd_launches, tick=$tick)"
            fi
        fi
    fi

    # Start SM8650 AudioReach PAL daemon (6x aw882xx speakers + stereo mic) once ADSP & ALSA card0 are up
    if [ -x /vendor/bionic/linker64 ] && [ -x /vendor/bionic/opd2404_pald ] && \
       [ -e /dev/snd/controlC0 ] && [ -e /dev/aud_pasthru_adsp ] && [ -d /data/vendor ] && \
       [ "$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true)" = "running" ]; then
        if ! ps -ef 2>/dev/null | grep -q '[o]pd2404_pald'; then
            if [ $((tick - pald_last_tick)) -ge 5 ] && [ "$pald_launches" -lt 10 ]; then
                mkdir -p /data/vendor/audio/acdbdata/delta 2>/dev/null || true
                chmod 0666 /dev/snd/* /dev/aud_pasthru_adsp /dev/msm_audio_ion* 2>/dev/null || true
                LD_LIBRARY_PATH=/vendor/bionic/lib64 \
                setsid /vendor/bionic/linker64 /vendor/bionic/opd2404_pald \
                    </dev/null >/dev/null 2>&1 &
                pald_last_tick=$tick
                pald_launches=$((pald_launches + 1))
                log "launched Bionic opd2404_pald (#$pald_launches, tick=$tick)"
            fi
        fi
    fi

    if [ -e /sys/class/power_supply/battery/capacity ] && [ -e /sys/class/power_supply/usb/online ]; then
        chmod 0664 /sys/class/power_supply/battery/uevent 2>/dev/null || true
        if [ ! -e /dev/.opd_batt_synced ]; then
            touch /dev/.opd_batt_synced 2>/dev/null || true
            if [ -n "$(pidof power_host 2>/dev/null)" ]; then
                sleep 1
                killall power_host 2>/dev/null || true
                log "restarted power_host once after battery+usb psy appeared (tick=$tick)"
            else
                log "battery+usb psy ready before power_host started (tick=$tick)"
            fi
        elif [ -e /dev/.opd_boot_ok ] && [ ! -e /dev/.opd_batt_verified ]; then
            if hidumper -s 3302 -a '-i' 2>/dev/null | grep -q 'present: 0'; then
                killall power_host 2>/dev/null || true
                log "restarted power_host on post-boot mock-battery fallback (tick=$tick)"
            fi
            touch /dev/.opd_batt_verified 2>/dev/null || true
        fi
    fi

    tick=$((tick + 1))
    sleep 2
done
