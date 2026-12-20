# 深度睡眠（X1E-78-100 / Yoga Slim 7x）

**简体中文** · [繁體中文](../zh-TW/sleep.md) · [English](../en/sleep.md)

本文记录 Lenovo Yoga Slim 7x Gen 9（Qualcomm `X1E-78-100` / Hamoa）在 macOS 27.3（Build `26C60`）上的原生深度睡眠架构、启动参数与实机测量数据。

## 架构概览

1. **全驱动电源树与挂起协同**：Wi-Fi（AWDL 静默 + WMI WoW + MHI M3，绝不拉低 `PERST#`）、GPU（GMU Slumber + GX/CX GDSC 关断）、显示（DPU 停扫描 + eDP DPCD D3/D0 重训）、NVMe（Flush + PS3/PS4 + ASPM L1）、USB（3 控制器停线程 + DWC3 门控）、Bluetooth、Audio、I2C-HID 与 ALS 全部接入 `IOPower` 生命周期。
2. **板级外设电源门控**：GCC Tier1/2/3 共 18 组 GDSC 分级门控（`X1EBoardPower.h`）与 PCIe ASPM L1/L1SS 严格按规范顺序进出。
3. **原生零跳板深度断电 (`pd_mode=4`)**：11 个次核通过 XNU 原生 `processor_sleep → PSCI_CPU_OFF` 断电，主核在关中断单核区武装 Lid PDC 138 (`INTID 756`) 与 30 s 常电 QTMR 喂狗切片 (`0x17801000`, `INTID 38`)，编程 APPS RSC DRV2 (`0x17520000`) `SLEEP TCS 3..4` / `WAKE TCS 5..6`（`rpmh_mask=0x42`，11 条 BCM，对齐实机 Ubuntu 6.17 `deep` 行为，不触碰 `MMCX` 与 `XO`），随后进入 `PSCI_SYSTEM_SUSPEND` 实现 APSS 整簇硬件断电。
4. **跨深睡 19.2 MHz → 24 MHz 时钟补偿**：`x1e_cntvct_delta_to_ns()` 将硬件 `CNTVCT` 差值无溢出换算至 XNU 24 MHz timebase，消除离线长睡醒后时钟偏慢 20%。

## 实机测量数据（实测）

> 测试机型：Lenovo Yoga Slim 7x Gen 9（`X1E-78-100`，macOS 27.3 `26C60`，BIOS `Flip to Boot = Disabled`）。

| 阶段 | 实测离电合盖功耗 | APSS 硬件断电占比 | 备注 |
| :--- | ---: | ---: | :--- |
| 初始 S2Idle 基线（实测） | `10 – 13 W` | `0%` | 机身发热，醒后 Wi-Fi 偶发 `-108` 卡死 |
| 驱动电源树 + Retention（实测） | `7.57 W` | `0%` | 5.57 h 稳定不死机 |
| 原厂 Ubuntu 6.17 `deep` 对照（实测） | `~3.05 W` | `apss` 递增 | `aosd/cxsd/ddr` 同为 0 |
| 板级 GDSC + ASPM + eDP（`pd_mode=0`，实测） | `1.84 – 2.36 W` | `0%` | `279.1 s` 掉 `22 mAh`，电池降温 `-0.11 °C` |
| **本 PR（`pd_mode=4` + `rpmh_mask=0x42`，实测）** | **毛 `0.81 W` / 纯深睡 `~0.53–0.62 W`** | **`99.89%`** | 12 分钟（24 切片）掉 `20 mAh`（恒温 `29.7 °C`）；整晚 9h06m（1,092 切片）0 误醒 0 报错，开盖 `WakeTime = 0.225 s` |

## 启动参数与回退方法

* 启用：`x1e-sleep=1 x1e-gpu-slumber=1`（开箱默认 `pd_mode=4`、`rpmh_mask=0x42`、`pdc_mode=3`）。
* 在线热降级（免重启、免 `sudo`）：
  ```bash
  sysctl -w debug.x1e_sleep_rpmh_mask=0
  sysctl -w debug.x1e_sleep_pd_mode=0
  ```
* 引导参数回退：加入 `x1e-sleep-pd=0 x1e-sleep-rpmh-mask=0 x1e-sleep-pdc=0`（或 `x1e-sleep=0`）。
