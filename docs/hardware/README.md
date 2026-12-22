# 硬件资料

![赛博喵伴](cybervoc.png)

赛博喵伴由主控板、电源板、麦克风板三块 PCB 组成。每个硬件版本的原理图如下，修改引脚、音频通道、电源控制等硬件相关代码前请先对照对应版本。

## 原理图

| 硬件版本 | 主控板 | 电源板 | 麦克风板 |
|----------|--------|--------|----------|
| V1.2 | [V1.2-主控板.pdf](schematics/1.2/V1.2-主控板.pdf) | [V1.2-电源板.pdf](schematics/1.2/V1.2-电源板.pdf) | [V1.2-麦克风板.pdf](schematics/1.2/V1.2-麦克风板.pdf) |
| V2.0 | [V2.0-主控板.pdf](schematics/2.0/V2.0-主控板.pdf) | [V2.0-电源板.pdf](schematics/2.0/V2.0-电源板.pdf) | [V2.0-麦克风板.pdf](schematics/2.0/V2.0-麦克风板.pdf) |
| V2.1 | [V2.1-主控板.pdf](schematics/2.1/V2.1-主控板.pdf) | [V2.1-电源板.pdf](schematics/2.1/V2.1-电源板.pdf) | [V2.1-麦克风板.pdf](schematics/2.1/V2.1-麦克风板.pdf) |

> **说明**：V1.2 与 V2.0 为 Espressif EchoEar 参考设计（仅供改版对照），V2.1 为赛博喵伴 2.0 对应原理图。喵伴公版硬件可参考[立创开源项目](https://oshwhub.com/esp-college/echoear)。

## 硬件版本与固件板型

| 硬件版本 | 固件板型 | 板级目录 | 主要差异与说明 |
|----------|----------|----------|----------------|
| V1.2 | `BOARD_TYPE_ESP_VOCAT_V1_2`（ESP-VoCat 1.2） | [main/boards/esp-vocat-v1_2/](../../main/boards/esp-vocat-v1_2/README.md) | 姿态传感器 BMI270（`0x68`），触摸 CST816T，BQ27220 电量计与 SAM8108 电源管理位于电源板；目录名保持 `esp-vocat-v1_2`。 |
| V2.0 | `BOARD_TYPE_ESP_VOCAT`（ESP-VoCat 2.0） | [main/boards/esp-vocat/](../../main/boards/esp-vocat/README.md) | 姿态传感器 QMI8658A（`0x6A`），BQ27220（`0x55`）位于电源板；目录名保持 `esp-vocat`。 |
| V2.1 | `BOARD_TYPE_CYBER_VOCAT`（赛博喵伴 2.0） | [main/boards/cyber-vocat/](../../main/boards/cyber-vocat/README.md) | 本仓库默认板型。PG1 关机键接 GPIO40，PG2 断电控制接 GPIO38，姿态传感器 QMA6100P（`0x12`），BQ27220（`0x55`）位于主控板，4G 模组 ML307 使用 GPIO17/18/8，说话指示灯接 GPIO19。 |

## 主要器件

- 主控：ESP32-S3，16MB Flash（注：V1.2/V2.0 原理图符号标注为 `ESP32-S3-WROOM-1-N32R8`）
- 显示：1.85 寸 QSPI 圆形触摸屏（ST77916）
- 音频：ES7210 双麦克风采集、ES8311 播放、NS4150B 功放
- 网络：Wi-Fi，部分版本支持 ML307 4G 模组

## 硬件资料许可说明

硬件原理图文件未在本仓库根 `LICENSE`（MIT 软件协议）之外单独指定硬件开源协议（如 CERN-OHL 或 CC BY-SA）；再分发或商用前请先核对对应参考设计的授权条款，详见 [THIRD_PARTY_LICENSES.md](../../THIRD_PARTY_LICENSES.md)。
