# 深度睡眠（X1E-78-100 / Yoga Slim 7x）

[简体中文](../zh-CN/sleep.md) · **繁體中文** · [English](../en/sleep.md)

本文記錄 Lenovo Yoga Slim 7x Gen 9（Qualcomm `X1E-78-100` / Hamoa）在 macOS 27.3（Build `26C60`）上的原生深度睡眠架構、啟動參數與實機測量數據。

## 架構概覽

1. **全驅動電源樹與掛起協同**：Wi-Fi（AWDL 靜默 + WMI WoW + MHI M3，絕不拉低 `PERST#`）、GPU（GMU Slumber + GX/CX GDSC 關斷）、顯示（DPU 停掃描 + eDP DPCD D3/D0 重訓）、NVMe（Flush + PS3/PS4 + ASPM L1）、USB（3 控制器停執行緒 + DWC3 門控）、Bluetooth、Audio、I2C-HID 與 ALS 全部接入 `IOPower` 生命週期。
2. **板級外設電源門控**：GCC Tier1/2/3 共 18 組 GDSC 分級門控（`X1EBoardPower.h`）與 PCIe ASPM L1/L1SS 嚴格按規範順序進出。
3. **原生零跳板深度斷電 (`pd_mode=4`)**：11 個次核透過 XNU 原生 `processor_sleep → PSCI_CPU_OFF` 斷電，主核在關中斷單核區武裝 Lid PDC 138 (`INTID 756`) 與 30 s 常電 QTMR 餵狗切片 (`0x17801000`, `INTID 38`)，編程 APPS RSC DRV2 (`0x17520000`) `SLEEP TCS 3..4` / `WAKE TCS 5..6`（`rpmh_mask=0x42`，11 條 BCM，對齊實機 Ubuntu 6.17 `deep` 行為，不觸碰 `MMCX` 與 `XO`），隨後進入 `PSCI_SYSTEM_SUSPEND` 實現 APSS 整簇硬體斷電。
4. **跨深睡 19.2 MHz → 24 MHz 時鐘補償**：`x1e_cntvct_delta_to_ns()` 將硬體 `CNTVCT` 差值無溢位換算至 XNU 24 MHz timebase，消除離線長睡醒後時鐘偏慢 20%。

## 實機測量數據（實測）

> 測試機型：Lenovo Yoga Slim 7x Gen 9（`X1E-78-100`，macOS 27.3 `26C60`，BIOS `Flip to Boot = Disabled`）。

| 階段 | 實測離電合蓋功耗 | APSS 硬體斷電佔比 | 備註 |
| :--- | ---: | ---: | :--- |
| 初始 S2Idle 基線（實測） | `10 – 13 W` | `0%` | 機身發熱，醒後 Wi-Fi 偶發 `-108` 卡死 |
| 驅動電源樹 + Retention（實測） | `7.57 W` | `0%` | 5.57 h 穩定不當機 |
| 原廠 Ubuntu 6.17 `deep` 對照（實測） | `~3.05 W` | `apss` 遞增 | `aosd/cxsd/ddr` 同為 0 |
| 板級 GDSC + ASPM + eDP（`pd_mode=0`，實測） | `1.84 – 2.36 W` | `0%` | `279.1 s` 掉 `22 mAh`，電池降溫 `-0.11 °C` |
| **本 PR（`pd_mode=4` + `rpmh_mask=0x42`，實測）** | **毛 `0.81 W` / 純深睡 `~0.53–0.62 W`** | **`99.89%`** | 12 分鐘（24 切片）掉 `20 mAh`（恆溫 `29.7 °C`）；整晚 9h06m（1,092 切片）0 誤醒 0 報錯，開蓋 `WakeTime = 0.225 s` |

## 啟動參數與回退方法

* 啟用：`x1e-sleep=1 x1e-gpu-slumber=1`（開箱預設 `pd_mode=4`、`rpmh_mask=0x42`、`pdc_mode=3`）。
* 線上熱降級（免重啟、免 `sudo`）：
  ```bash
  sysctl -w debug.x1e_sleep_rpmh_mask=0
  sysctl -w debug.x1e_sleep_pd_mode=0
  ```
* 引導參數回退：加入 `x1e-sleep-pd=0 x1e-sleep-rpmh-mask=0 x1e-sleep-pdc=0`（或 `x1e-sleep=0`）。
