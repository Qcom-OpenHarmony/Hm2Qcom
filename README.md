# Hm2Qcom

Reproducible porting toolkit for running commercial **HarmonyOS 7.0 (`QXS-W20 207.0.0.130`)** on Qualcomm Snapdragon tablets.

## Supported Devices

`Hm2Qcom` supports multiple Qualcomm devices through `devices/<id>/device.json` profiles across the two mainstream HarmonyOS porting paradigms:

1. **`oh-driver` (OpenHarmony native drivers / baseline port)**: layers commercial HarmonyOS 7.0 (`system`/`sys_prod`/`cust`/`version`/`preload`) over an OpenHarmony baseline (`vendor`/`chip_prod`/`vendor_dlkm`/`ramdisk`) using the unified 4-stage pipeline (`01_fetch_hmos.py` → `02_unpack_inputs.sh` → `03_patch_partitions.py` → `04_repack_images.sh`).
2. **`compat-shim` (hand-crafted compatibility libraries / standalone VDIs)**: builds directly over stock Linux/Android vendor + pruned QXS `chip_prod` with device-specific VDIs and daemons via `devices/<id>/scripts/` (`builder_script`).

| Device ID | Device | Model | SoC / GPU | Kernel | Port Mode | Status & Guide |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `opd2513` *(default)* | **OnePlus Pad 3 Pro** | `OPD2513` | SM8850 / Adreno 840 | GKI 6.12 | `oh-driver` | Primary target (`devices/opd2513/device.json`) |
| `opd2404` | **OnePlus Pad Pro** | `OPD2404` | SM8650 / Adreno 750 | Linux 6.1.141 | `compat-shim` | Full cold-boot port — see [`devices/opd2404/README.md`](devices/opd2404/README.md) |

## Features
- **Unified multi-device entrypoint**: `./scripts/hm2qcom.sh --device <id>` dispatches automatically based on `port_mode` (`oh-driver` or `compat-shim`), with per-device feature flags in `devices/<id>/device.json`.
- **Full `sys_prod` preserved by default** (EROFS LZ4) with selectable `huawei` (`QXS-W20`, default) or `oneplus` (`OPD2513`) branding and cloned `hw_oem/<model>` cust layer.
- **Zero kernel rebuild required** on SM8850 GKI 6.12:
  - `libcode_sign_utils.z.so` (9 sites): cleanly handles absent Huawei `fs/code_sign` / `/dev/code_sign` so all ~209 preinstalled apps install normally.
  - `libuserauthservice.z.so` (6 sites): cleanly handles absent Kirin TEE so `useriam` reaches `bootevent.useriam.fwkready=true` with 0 enrolled credentials (no "reboot requires password" lockscreen stall).
  - `libbms.z.so` (`CheckShellInstall`): enables `bm install` from shell.
  - `librender_service_base.z.so` (`CommitTransaction` `TF_ASYNC` → `TF_SYNC`): supplies binder sender PID on Linux binder.
  - `librender_service.z.so` (`PhysicalScreenInit`): classifies internal DSI panel properly.
  - `libEGL_mesa.so` (2 sites) + `allow_rgb10_configs` in `/system/etc/drirc` (**feature-gated via `mesa_rgb10`**: enabled by default on `opd2404`, disabled by default on `opd2513`; opt-in via `--enable-feature mesa_rgb10`): exposes native 10-bit `RGBA_1010102` EGL configs via Zink + Turnip.
  - `libmmi-server.z.so` (`GetDeviceSupportKey`, **feature-gated via `bt_keyboard_type_fix`**, enabled by default on `opd2513`): skips early `KEYCODE_HOME && BUS_BLUETOOTH` -> `REMOTECONTROL` classification before `KEYCODE_Q` so Bluetooth keyboards reporting `KEY_HOMEPAGE` (172) are recognized as `ALPHABETIC_KEYBOARD` (fixing persistent soft keyboard popups and enabling Chinese IME on BT keyboards). **Kernel-dependent**: upstream Linux / GKI `hid-generic` merges `Keyboard` + `ConsumerControl` into a single evdev node while other kernels may split them; consider enabling/disabling `--enable-feature bt_keyboard_type_fix` / `--disable-feature bt_keyboard_type_fix` if soft or physical keyboard behavior is abnormal.
  - Pure-SW RKC `libhuks_engine_core_standard.z.so` + fast-negative `tee_unavailable` responder.
- **Adreno 840 Turnip Vulkan NV12/YUV support**: patches in `patches/turnip_ohos_nv12.patch` + `patches/turnip_tu_ohos.cc` add `VkExternalFormatOHOS` (`VK_FORMAT_UNDEFINED` + `externalFormat`) in `tu_GetNativeBufferPropertiesOHOS`, `vk_ycbcr_conversion.c`, `vk_image.c`, and multi-plane layout re-initialization in `tu_image_bind` for NV12/NV21/I420/YV12/P010 video surfaces.
- **Native 3392×2400 @ 120Hz/144Hz IPS LCD display** + `pad3pro_tp_bridge -r 270` touch + Wi-Fi + USB/TCP root HDC (`SELINUX=permissive`).

## Usage

### List registered devices & porting modes
```bash
./scripts/hm2qcom.sh --list-devices
```

### Build images (`oh-driver` mode, default `opd2513`)
```bash
./scripts/hm2qcom.sh --skip-fetch --skip-unpack   # incremental rebuild for opd2513 from cached work/
./scripts/hm2qcom.sh                              # full end-to-end download + unpack + patch + repack
./scripts/hm2qcom.sh --device opd2513 --enable-feature mesa_rgb10 --skip-fetch --skip-unpack  # opt-in 10-bit EGL test
```

### Build images (`compat-shim` mode, e.g. `opd2404`)
```bash
./scripts/hm2qcom.sh --device opd2404 --skip-fetch -- --assets-root /path/to/assets --qxs-dir work/qxs
```

### Adding a new device
Create `devices/<id>/device.json` specifying `"port_mode": "oh-driver"` (with `overlays_dir`, `work_subdir`, `target`, `features`) or `"port_mode": "compat-shim"` (with `builder_script`, `target`, `features`).

### Stage to Windows & flash via fastboot
```bash
./scripts/flash_hm2qcom.sh --copy-only            # stage to C:\temp\pad3pro_hm2qcom\ only
./scripts/flash_hm2qcom.sh --wipe                 # wipe userdata and flash boot_a, init_boot_a, super
./scripts/flash_hm2qcom.sh                        # dirty-flash update (keeps /data)
```
