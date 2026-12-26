# OnePlus Pad Pro (`OPD2404` / Qualcomm SM8650) — Commercial HarmonyOS 7.0 Port

Complete board support package, native VDIs/daemons, overlays, and partition builder for running **Commercial HarmonyOS 7.0 (`QXS-W20 207.0.0.130(SP12C00E130R6P5)`)** on the **OnePlus Pad Pro (`OPD2404`, Qualcomm SM8650 `pineapple`, Adreno 750, 12.1" 3000×2120 144Hz IPS LCD, Linux `6.1.141`)**.

Every feature listed below has been **cold-boot verified on real hardware** (`fastboot reboot` → HarmonyOS 7.0 Desktop in ~15s, zero manual intervention, zero new faultlogs, userdata preserved across `super` flashes).

---

## Cold-Boot Verified Hardware Matrix

| Subsystem | Implementation | Live Hardware Status |
| :--- | :--- | :--- |
| **Display & GPU** | `src/display/{composer_vdi.cpp,msm_drm_display.c,allocator_vdi.cpp}` + Adreno 750 Turnip Vulkan (`patches/turnip_ohos_nv12.patch` + `patches/turnip_tu_ohos.cc`) + 10-bit `libEGL_mesa.so` patch | ✅ 3000×2120 @ 60/90/120/144Hz DFPS, zero-copy `msm_drm` scanout, `BUILT_IN_TYPE`, 10-bit `RGBA_1010102` EGL (unblocks HiNote PenKit), real backlight sleep/wake |
| **Hardware Video Codec** | `src/codec/{opd2404_omx_core.cpp,opd2404_v4l2_component.{h,cpp}}` + stock `/vendor/firmware/vpu33_4v.mbn` | ✅ SM8650 Iris 3.3 (`/dev/video32` dec + `/dev/video33` enc), zero-dep `libOMX_Core.z.so` (`NEEDED: libc.so`), QXS `OMX.hisi.video.{decoder,encoder}.{avc,hevc}` + `0x6fa00010`/`0x6fa0002b` indices, NV12+UV-swap for Iris NV21, 10-bit P010 downconversion |
| **6-Speaker Audio & Stereo Mic** | `src/audio/{opd2404_audio_hal.c,opd2404_pald.c,opd2404_audioroute.c}` + stock `aw882xx_acf.bin` & AudioReach XML/ACDB | ✅ All 6 Awinic `aw882xx` Smart PAs calibrated (`mCalibrated: 1`) with idle auto-standby + stereo builtin mic capture (`PAL_DEVICE_IN_SPEAKER_MIC=28`) |
| **7 ADSP Hardware Sensors** | `src/sensors/{opd2404_sensor_vdi.cpp,opd2404_bionic_log.c}` + stock Bionic `sscrpcd` over read-only `persist` + `overlayfs` | ✅ Accel, Gyro, ALS (auto-brightness), Mag, Hall (smart cover), Gravity, Rotation Vector via native `AF_QIPCRTR` `SNS_CLIENT_SVC (400)` |
| **Auto-Rotation** | `src/sensors/opd2404_motion_rotation.cpp` (`libopd_rot_ag.z.so`) + `libscreen_session_manager.z.so` `0x9CACF` patch | ✅ Gravity-driven 4-way auto-rotation @ 10Hz with hysteresis & flat-table deadzone |
| **Wi-Fi & WoWLAN** | Stock `WCN7850 Kiwi v2` (`qca_cld3_kiwi_v2.ko` + `cnss2.ko`) + `src/power/opd2404_wowlan.c` | ✅ Auto-connects Wi-Fi + zero-polling `NETLINK_ROUTE` `SET_WOWLAN` (`rc=0`) for `s2idle` |
| **Bluetooth 5.4 & `s2idle` Sleep** | `src/bt/opd2404_bt_vendor.c` (`WCN7850 Hamilton v2.0` @ 3.2Mbps + Qualcomm SIBS GENI UART PM) | ✅ A2DP/SCO verified + SIBS `MSM_GENI_TIOCPMPUT`/`TIOCPMGET` eliminates permanent `898000.qcom,qup_uart` wakelock (`active_since=0` when idle) |
| **USB-C Smart Role (OTG + HDC)** | `overlays/vendor/opd_usb_watch.sh` + `usb_host` `sandbox=0` | ✅ Unconditional wired root `hdc` in `[device]` mode; auto-switches `a600000.ssusb` to OTG `[host]` (storage/HID/USB-C Audio DAC) when Type-C partner negotiates `[host]` |
| **Touchscreen & Linear Haptics** | `pad3pro_tp_bridge -r 270` (from `Qcom-OpenHarmony/device_board_oneplus`) + `src/vibrator/opd2404_vibrator_vdi.cpp` | ✅ `NT36532` multi-touch + `qcom-hv-haptics` (`/dev/input/event1`) |
| **Battery & USB-PD Charging** | Stock `oplus_chg_v2` + ADSP `remoteproc0` + `power_host` sync | ✅ Real capacity, voltage, charging status, and USB-PD negotiation |
| **HMDFS Local-View & Security** | `overlays/vendor/opd_usb_watch.sh` (`/mnt/hmdfs/100` bind views) + `src/security/huks_hdi_service_sw.c` | ✅ Exposes local `distributedfiles` & `device_view/local` for 184+ native apps (fixes HiNote sandbox exit) with intact UID isolation |

---

## Generic Commercial HMOS 7.0 Fixes Included (Also Useful on SM8850 / `OPD2513`)

1. **10-bit `RGBA_1010102` Mesa Zink EGL (`scripts/03_patch_partitions.py`)**: Patches `libEGL_mesa.so` (`0x144B0`: `{20, 54}` → `{34, 112}`, `0xEF76`: `/usr1/.../etc/drirc` → `/system/etc/drirc`) and enables `allow_rgb10_configs=true` in `/system/etc/drirc` so wide-gamut 10-bit GLES apps (e.g., HiNote `PenKit` `InfiniteEngine`) initialize cleanly.
2. **System-Wide `/mnt/hmdfs/100` Local-View Emulation (`overlays/vendor/opd_usb_watch.sh`)**: When `const.distributed_file_property.enabled=false`, bind-mounting `/data/service/el2/100/hmdfs/account` onto `/mnt/hmdfs/100/account/{merge_view,device_view/local}` lets `appspawn`'s unmodified common sandbox rules satisfy `fs.accessSync(..., LOCAL)` for all native apps (e.g. `com.huawei.hmos.hinote`) without weakening per-app UID permissions.
3. **Commercial QXS `libhcodec.z.so` OMX Extension Indices (`src/codec/opd2404_v4l2_component.cpp`)**: Handles QXS 7.0's shifted `OMX_IndexParamLowLatency` (`0x6fa00010`), `OMX_IndexParamLppMode` (`0x6fa0002b`), `SetLppTargetPts` (`0x6fa0002d`), `FreezeBuffers` (`0x6fa00022`), `DecreaseFreq` (`0x6fa00023`), and `SetUsageToVendor` (`0x6fa00035`) directly under QXS's registered `OMX.hisi.video.*` component names without rebuilding `hdf_default.hcb`.
4. **Gravity Auto-Rotation Without Kirin MSDP (`src/sensors/opd2404_motion_rotation.cpp`)**: Lightweight `libopd_rot_ag.z.so` drop-in redirected from `libscreen_session_manager.z.so` (`0x9CACF`), subscribing directly to `SENSOR_TYPE_GRAVITY (257)`.
5. **Qualcomm SIBS GENI UART Wakelock Release (`src/bt/opd2404_bt_vendor.c`)**: Enables WCN7850 SIBS (`TAG 17 |= 0x81`, `TAG 27 |= 0x01`) and votes `MSM_GENI_TIOCPMPUT` / `TIOCPMGET` inside the H4 pump thread so BT idles with zero kernel wakelock.

---

## Directory Layout

```text
devices/opd2404/
├── config/
│   └── opd2404_qxs_w20_7.0.0.130.json   # Target manifest (super_device_size = 15032385536)
├── overlays/
│   ├── ramdisk/fstab.required
│   ├── sys_prod/{display_manager_config.xml,hgm_policy_config.xml}
│   └── vendor/{freedreno_icd.aarch64.json,fstab.opd2404,init.opd2404.cfg,init.opd2404.usb.cfg,opd_usb_watch.sh,tee_unavailable.cfg}
├── scripts/
│   └── build_hm7_parts.py               # Parameterized EROFS builder (system/sys_prod/preload/vendor/chip_prod)
└── src/
    ├── audio/                           # Primary Audio HAL + in-process Bionic PAL daemon + minimal audioroute
    ├── boot/                            # Early init (LP super + watchdog), modload, pd_mapper, boot_ok marker
    ├── bt/                              # WCN7850 Hamilton v2.0 vendor lib with SIBS UART PM
    ├── codec/                           # SM8650 Iris 3.3 V4L2 OMX Core (zero-dep)
    ├── display/                         # 144Hz msm_drm composer VDI + 10-bit DMA-BUF allocator VDI
    ├── power/                           # Zero-polling netlink WoWLAN daemon
    ├── security/                        # Pure-SW HUKS 1.2 HDI bridge
    ├── sensors/                         # ADSP QRTR 7-sensor VDI + gravity rotation agent + Bionic log shim
    └── vibrator/                        # qcom-hv-haptics FF vibrator VDI
```

---

## Building & Repacking (`super.img`)

1. **Fetch & unpack QXS-W20 207.0.0.130** using the root `./scripts/01_fetch_hmos.py --config devices/opd2404/config/opd2404_qxs_w20_7.0.0.130.json` and extract stock OPD2404 (`6.1.141`) `vendor.img`, `system.img`, and ODM assets (`aw882xx_acf.bin`, `/odm/etc/{sensor,acdbdata,mixer_paths.xml,resourcemanager.xml}`) into your assets workspace.
2. **Build Turnip Vulkan ICD** with root `patches/turnip_ohos_nv12.patch` + `patches/turnip_tu_ohos.cc` for Adreno 750 (`libvulkan_freedreno.so`).
3. **Compile OPD2404 native binaries** in `devices/opd2404/src/` using OpenHarmony NDK `clang`/`clang++` (`--target=aarch64-linux-ohos`; `opd2404_pald` & `opd2404_audioroute` use Android NDK/Bionic symbols to run under `/vendor/bionic/linker64`; `opd2404_tp_bridge` is built directly from `Qcom-OpenHarmony/device_board_oneplus`'s `pad3pro_tp_bridge.c`).
4. **Build EROFS partitions** (Linux host / Lima VM with `erofs-utils`):
   ```bash
   python3 devices/opd2404/scripts/build_hm7_parts.py \
     --assets-root /path/to/opd2404-assets \
     --qxs-dir /path/to/qxs-unpacked \
     --work-dir /tmp/opd2404-work \
     --out-dir out/opd2404
   ```
5. **Pack sparse `super.img`** using the root `scripts/mksuper_sparse.py` with OPD2404's 14 GiB (`15032385536`) `super` geometry:
   ```bash
   python3 scripts/mksuper_sparse.py \
     --device-size 15032385536 --alignment 1048576 \
     --group ohos_dynamic_partitions --slot-suffix _a \
     --partition system=out/opd2404/system.img \
     --partition vendor=out/opd2404/vendor.img \
     --partition sys_prod=out/opd2404/sys_prod.img \
     --partition chip_prod=out/opd2404/chip_prod.img \
     --partition cust=out/opd2404/cust.img \
     --partition version=out/opd2404/version.img \
     --partition preload=out/opd2404/preload.img \
     --partition patch_hw=out/opd2404/patch_hw.img \
     --partition anco_hmos=out/opd2404/anco_hmos.img \
     --partition vendor_dlkm=out/opd2404/vendor_dlkm.img \
     --partition system_dlkm=out/opd2404/system_dlkm.img \
     --output out/opd2404/super.img
   ```
6. **Flash** (only `boot_a`, `init_boot_a`, `super`; preserve `userdata` on dirty updates; never touch bootloader/GPT partitions):
   ```bash
   fastboot flash super out/opd2404/super.img
   fastboot set_active a
   fastboot reboot
   ```

---

## Known Limitations

- **Theme Market Online Wallpapers (`LiteDRM` / `OUCS`)**: Huawei Theme Market requests `HksSendAnonAttestRequest` (`12000012` → `100007`), which requires a factory-burned Huawei Kirin TEE attestation keybox absent on Qualcomm devices. Local images from Browser/Gallery can be set as wallpaper normally.
- **External USB-C DisplayPort (`card0-DP-1`)**: Single-display DSI composer is shipped for stability; multi-CRTC DP-1 hotplug is left for future hardware validation.
