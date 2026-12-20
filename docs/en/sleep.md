# Deep Sleep (X1E-78-100 / Yoga Slim 7x)

[简体中文](../zh-CN/sleep.md) · [繁體中文](../zh-TW/sleep.md) · **English**

This document describes the native deep sleep architecture, boot arguments, and measured hardware results on Lenovo Yoga Slim 7x Gen 9 (Qualcomm `X1E-78-100` / Hamoa) running macOS 27.3 (Build `26C60`).

## Architecture Overview

1. **Full Driver Power-Tree Integration**: Wi-Fi (AWDL quiesce + WMI WoW + MHI M3 without asserting `PERST#`), GPU (GMU Slumber + GX/CX GDSC power-down), Display (DPU stop + eDP DPCD D3/D0 link retrain), NVMe (Flush + PS3/PS4 + ASPM L1), USB (halt 3 xHCI threads + DWC3 gate), Bluetooth, Audio, I2C-HID, and ALS all hook cleanly into `IOPower`.
2. **Board-Level Power Gating**: Tiered GCC 18-GDSC collapse/restore (`X1EBoardPower.h`) and spec-ordered PCIe ASPM L1/L1SS entry/exit.
3. **Native Zero-Trampoline Power-Down (`pd_mode=4`)**: All 11 secondary cores power off via native XNU `processor_sleep -> PSCI_CPU_OFF`. In the single-core IRQ-masked window, the boot core arms Lid PDC pin 138 (`INTID 756`) and a 30 s always-on QTMR slice (`0x17801000`, `INTID 38`) to service the 45 s SBSA GWDT, programs APPS RSC DRV2 (`0x17520000`) `SLEEP TCS 3..4` / `WAKE TCS 5..6` (`rpmh_mask=0x42`, 11 BCMs matching stock Ubuntu 6.17 `deep` while leaving `MMCX`/`XO` untouched), and enters `PSCI_SYSTEM_SUSPEND` for full APSS cluster power-down.
4. **Cross-Sleep 19.2 MHz -> 24 MHz Clock Compensation**: `x1e_cntvct_delta_to_ns()` converts raw `CNTVCT` ticks overflow-free into the 24 MHz XNU timebase, eliminating the 20% offline wake-clock skew.

## Measured Results (Measured on Hardware)

> Machine: Lenovo Yoga Slim 7x Gen 9 (`X1E-78-100`, macOS 27.3 `26C60`, BIOS `Flip to Boot = Disabled`).

| Stage | Measured Clamshell Power (Battery) | APSS Power-Down Ratio | Notes |
| :--- | ---: | ---: | :--- |
| Initial S2Idle baseline (measured) | `10 – 13 W` | `0%` | Warm chassis; sporadic Wi-Fi `-108` hang on wake |
| Driver power tree + Retention (measured) | `7.57 W` | `0%` | 5.57 h stable without hangs |
| Stock Ubuntu 6.17 `deep` reference (measured) | `~3.05 W` | `apss` increments | `aosd/cxsd/ddr` also stay 0 |
| Board GDSC + ASPM + eDP (`pd_mode=0`, measured) | `1.84 – 2.36 W` | `0%` | `22 mAh` in `279.1 s`, battery cooled `-0.11 °C` |
| **This PR (`pd_mode=4` + `rpmh_mask=0x42`, measured)** | **Gross `0.81 W` / Pure `~0.53–0.62 W`** | **`99.89%`** | `20 mAh` over 12 min (24 slices, flat `29.7 °C`); 9h06m overnight (1,092 slices) with 0 spurious wakes, 0 errors, `WakeTime = 0.225 s` |

## Boot Arguments & Rollback

* Enable: append `x1e-sleep=1 x1e-gpu-slumber=1` (defaults to `pd_mode=4`, `rpmh_mask=0x42`, `pdc_mode=3`).
* Live hot rollback (no reboot, no `sudo`):
  ```bash
  sysctl -w debug.x1e_sleep_rpmh_mask=0
  sysctl -w debug.x1e_sleep_pd_mode=0
  ```
* Boot-arg rollback: add `x1e-sleep-pd=0 x1e-sleep-rpmh-mask=0 x1e-sleep-pdc=0` (or `x1e-sleep=0`).
