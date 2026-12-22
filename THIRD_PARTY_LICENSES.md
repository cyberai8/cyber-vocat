# 第三方组件与参考资料许可说明

本仓库主代码基于 MIT 许可证发布（见 [LICENSE](LICENSE)），并保留上游项目版权声明：
- 上游项目：[xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（Copyright (c) 2025 Shenzhen Xinzhi Future Technology Co., Ltd. & Project Contributors，MIT）

## `components/` 本地组件清单

下表根据仓库内各组件的 `idf_component.yml` 及随附许可文件整理：

| 组件目录 | 许可证 | 来源 / 说明 |
|----------|--------|-------------|
| `components/78__esp-ml307` | Apache-2.0 | `https://github.com/78/esp-ml307`（目录内含 `LICENSE`） |
| `components/78__esp-wifi-connect` | MIT | `https://github.com/78/esp-wifi-connect`（本地修改版；见 `idf_component.yml`） |
| `components/78__uart-uhci` | Apache-2.0 | `https://github.com/78/uart-uhci`（本地修改版；见 `idf_component.yml`） |
| `components/blufi_wificfg` | `Unlicense OR CC0-1.0`（部分文件待补声明） | `blufi_init.c` 与 `blufi_security.c` 标注 `Copyright 2021-2025 Espressif Systems (Shanghai) CO LTD`（`Unlicense OR CC0-1.0`）；`blufi_wificfg.c` / `blufi_wificfg.h` 无独立文件头或 `LICENSE`，再分发前请确认来源并补齐声明 |
| `components/brookesia_core` | Apache-2.0 | `https://github.com/espressif/esp-brookesia`（目录内含 `license.txt`） |
| `components/espfriends__audio_doa` | Apache-2.0 | `https://github.com/Zhang-HongZe/audio_doa`（见 `idf_component.yml`） |
| `components/espressif2022__echoear_base_control` | Apache-2.0 | `https://github.com/espressif2022/echoear_base_control`（见 `idf_component.yml`） |
| `components/espressif2022__esp_emote_assets` | Apache-2.0 | `https://github.com/espressif2022/esp_emote_assets`（见 `idf_component.yml`） |
| `components/espressif2022__esp_emote_expression` | Apache-2.0 | ESP-Brookesia-Expression-Emote（见 `idf_component.yml`） |
| `components/espressif2022__esp_emote_gfx` | Apache-2.0 | 目录内含 `LICENSE` |
| `components/espressif__esp_mmap_assets` | Apache-2.0 | `https://github.com/espressif/esp-iot-solution`（目录内含 `license.txt`） |
| `components/espressif__libjpeg-turbo` | BSD-style（见 `LICENSE`） | `https://github.com/espressif/idf-extra-components`（已调整 `CMakeLists.txt` 以兼容 IDF 5.5） |
| `components/lvgl__lvgl` | MIT | `https://github.com/lvgl/lvgl`（目录内含 `LICENCE.txt`） |

## `managed_components/`

`managed_components/` 下保留了 ESP-IDF 组件管理器拉取的传递依赖，各项许可请以对应组件目录内的 `LICENSE` / `idf_component.yml` 为准。

## 硬件原理图（`docs/hardware/schematics/`）

- `V1.2` 与 `V2.0` 为 Espressif EchoEar 参考设计。
- `V2.1` 为赛博喵伴 2.0 对应原理图。
- 硬件资料尚未单独附带硬件开源协议文件；公开发布、修改生产或商用前，请确认硬件资料本身的授权范围。
