# Linux 6.18 out-of-tree modules for Xiaomi Mi 11 Lite 5G (`renoir`, SM7350)

Vendor and out-of-tree kernel modules for the **Xiaomi Mi 11 Lite 5G**
(`renoir`, Snapdragon 780G / SM7350 `shima`) on Linux 6.18.

This repository provides the vendor and out-of-tree modules shipped
alongside the in-tree kernel modules.

## Repositories

| Repository | Contents |
|---|---|
| [android_device_xiaomi_renoir-kernel-6.18](https://github.com/wannqn/android_device_xiaomi_renoir-kernel-6.18) | Core Linux 6.18 kernel and SM7350 in-tree drivers |
| **android_device_xiaomi_renoir-kernel-6.18-modules** (this one) | Qualcomm techpack and `renoir` board modules |
| [android_device_xiaomi_renoir-kernel-6.18-devicetrees](https://github.com/wannqn/android_device_xiaomi_renoir-kernel-6.18-devicetrees) | SM7350 (`shima`) and `renoir` devicetrees |

## Layout

| Directory | Key Modules | Hardware / Purpose |
|---|---|---|
| `display-drivers` | `msm_drm` | Snapdragon SDE/DSI display, K9 AMOLED panels (`36_02_0a` / `42_02_0b`, 90 Hz, DSC, AOD/doze, `mi_disp`) |
| `graphics-kernel` | `msm_kgsl` | Adreno 642 GPU (KGSL) |
| `mm-drivers` | `msm_ext_display` | External display glue for display and audio |
| `audio-kernel` | `machine_dlkm`, `q6_dlkm`, `bolero_cdc_dlkm`, `wcd938x_dlkm`, `wsa883x_dlkm`, `apr_dlkm`, … | SM7350 audio (ADSP/APR, Bolero, WCD, SoundWire), Elliptic Labs ultrasound proximity, LDAC ABR (`MAX_ABR_LEVELS=6`) & LHDC support |
| `camera-kernel` | `camera` | Spectra ISP camera stack and SMMU integration for `renoir` |
| `securemsm-kernel` | `qseecom_dlkm`, `smcinvoke_dlkm`, `qce50_dlkm`, `qcedev_mod_dlkm`, `qcrypto_msm_dlkm`, `qrng_dlkm`, `hdcp_qseecom_dlkm`, `smmu_proxy_dlkm` | TrustZone clients and crypto engine |
| `wlan` | `wlan` (`qcacld-3.0`), `cnss2`, `cnss_*`, `wlan_firmware_service` | Qualcomm QCA6490 Wi-Fi 6 (PCIe/MHI, `bd_k9gl.elf`) |
| `dataipa` | `ipam`, `ipanetm`, `gsim` | IPA hardware offload |
| `datarmnet`, `datarmnet-ext` | `rmnet_core`, `rmnet_ctl`, `rmnet_mem`, `rmnet_offload`, `rmnet_shs` | RMNET mobile data, offload, and smart hashing |
| `nfc-driver` | `nxp_nci` | NXP NFC |
| `renoir` | Board & compat drivers (see below) | `renoir` board hardware drivers and 5.4 userspace shims |

### Board & compatibility drivers (`renoir/`)

| Module | Hardware / Purpose |
|---|---|
| `focaltech_touch`, `xiaomi_touch` | FocalTech touchscreen (K9 panel) with gestures and Xiaomi touch interface |
| `fpc1020_tee` | FPC1020 side-mounted fingerprint sensor |
| `tfa98xx_dlkm` | NXP TFA98xx smart speaker amplifier |
| `msm_cvp`, `synx_driver` | Computer Vision Processor (CVP) and Synx synchronization for SM7350 camera/video |
| `msm_vidc` | Video codecs (`msm_vidc`, vendor Codec2 V4L2 ABI) |
| `btpower`, `bt_fm_slim` | QCA6490 Bluetooth power control and BT/FM SLIMbus audio link |
| `frpc_adsprpc` | Legacy FastRPC (`/dev/adsprpc-smd`) for vendor `libadsprpc` |
| `ir_spi` | IR blaster |
| `mi_thermal` | Xiaomi thermal interface (`/sys/class/thermal/thermal_message`) |
| `subsys_compat`, `ioncompat` | Shims for 5.4-era vendor userspace interfaces |
| `usbrole` | USB controller role helper |
| `sched_cass` | Capacity-aware scheduler helper |

## Key fixes for `renoir`

- **Audio / Bluetooth LDAC ABR:** Restored `MAX_ABR_LEVELS = 6` in `apr_audio-v2.h` and LHDC encoder handling in `q6afe.c` / `msm-dai-q6-v2.c` to match stock `liba2dpoffload.so` (101-byte `SLIM_7_RX Encoder Config`), eliminating LDAC A2DP buffer overflows (`OverFlow: 0`) under 2.4 GHz Wi-Fi coexistence.
- **Ultrasound proximity:** Ported Elliptic Labs APR ultrasound proximity driver into `audio-kernel`.
- **Speaker amp & camera:** Added `tfa98xx`, `msm_cvp`, and `synx_driver`, plus SM7350 camera SMMU/memory fixes.
- **Display & touch:** Ported K9 DSI panel DSC/FOD/doze handling and FocalTech touch/gesture support.
- **WLAN:** Adapted QCA6490 `cnss2` (PCIe/power/QMI BDF selection) and `qcacld-3.0` for SM7350.

## Notes

- **Strict vermagic:** Rebuild all out-of-tree modules whenever the kernel version changes.
- **IPA support:** `datarmnet` must be built with `CONFIG_IPA3` enabled.

## License

GPL-2.0, like the drivers themselves. Each subdirectory retains its own license headers.
