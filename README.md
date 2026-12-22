# 赛博喵伴（cyber-vocat）

![赛博喵伴](docs/hardware/cybervoc.png)

赛博喵伴是基于 ESP32-S3 的 AI 语音助手固件，面向喵伴（ESP-VoCat）系列圆形屏硬件：1.85 寸 QSPI 圆形触摸屏、双麦克风阵列、离线语音唤醒、声源定位（DOA）与多页面交互界面。

本项目基于开源项目 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（小智）开发，界面使用 ESP-Brookesia，遵循 MIT 许可证。

## 主要特性

- **语音交互与音频链路**：基于 `ES7210` 双麦采集 + `ES8311` 播放，支持离线唤醒词（ESP-SR）、设备端 AEC、降噪及声源定位。
- **圆形屏交互 UI**：默认使用 `Brookesia` UI（`CONFIG_USE_BROOKESIA_UI=y`），也可切换为 `Emote` 表情动画、`Default` 或 `WeChat` 消息风格。
- **蓝牙配网与网络**：默认启用 `BluFi`（NimBLE 协议栈，内存优先分配到 PSRAM），支持 Wi-Fi 与部分版本 `ML307` 4G 模组。
- **设备能力与扩展**：支持 MCP 协议、OTA 升级、电量计（BQ27220）、姿态传感器（按板型适配）、本地 SD 卡音频播放以及可选在线音乐搜索。

## 支持的板型

在 `menuconfig` → `Xiaozhi Assistant` → `Board Type` 中选择：

| 板型 | 配置项 | 板级目录 | 板级说明 |
|------|--------|----------|----------|
| 赛博喵伴 2.0（默认） | `BOARD_TYPE_CYBER_VOCAT` | `main/boards/cyber-vocat/` | [README](main/boards/cyber-vocat/README.md) |
| ESP-VoCat 2.0 | `BOARD_TYPE_ESP_VOCAT` | `main/boards/esp-vocat/` | [README](main/boards/esp-vocat/README.md) |
| ESP-VoCat 1.2 | `BOARD_TYPE_ESP_VOCAT_V1_2` | `main/boards/esp-vocat-v1_2/` | [README](main/boards/esp-vocat-v1_2/README.md) |

`esp-vocat` 对应 ESP-VoCat 2.0，`esp-vocat-v1_2` 对应 ESP-VoCat 1.2，目录名保持不变。赛博喵伴 2.0 对应硬件版本 V2.1。各版本的主控板、电源板、麦克风板原理图与硬件差异见 [docs/hardware](docs/hardware/README.md)。喵伴公版硬件可参考[立创开源项目](https://oshwhub.com/esp-college/echoear)。

## 环境要求

- ESP-IDF 5.5.x（开发与 CI 均使用 5.5.2）
- 目标芯片 ESP32-S3，16MB Flash，Octal PSRAM

## 编译与烧录

```bash
idf.py set-target esp32s3
idf.py build
idf.py flash monitor
```

默认配置由 [sdkconfig.defaults](sdkconfig.defaults) 与 [sdkconfig.defaults.esp32s3](sdkconfig.defaults.esp32s3) 统一定义，执行 `idf.py set-target esp32s3` 会按以下默认项生成 `sdkconfig`：

- 板型：`BOARD_TYPE_CYBER_VOCAT`（赛博喵伴 2.0）
- 界面：`CONFIG_USE_BROOKESIA_UI=y`（Brookesia 圆形屏 UI）
- 资源：`CONFIG_FLASH_EXPRESSION_ASSETS=y`、`CONFIG_MMAP_FILE_NAME_LENGTH=32`
- 配网：`CONFIG_USE_BLUFI_NET_CONFIGURING=y`（BluFi，使用 NimBLE 协议栈并优先分配到 PSRAM）

如需切换板型、界面风格（如 `USE_EMOTE_MESSAGE_STYLE`）或配网方式，运行 `idf.py menuconfig` 修改后再编译；如不想覆盖当前本地 `sdkconfig`，可直接运行 `idf.py build`。

CI（[.github/workflows/build.yml](.github/workflows/build.yml)）通过 [scripts/release.py](scripts/release.py) 读取各板型目录下的 `config.json`，默认构建 Brookesia + BluFi（NimBLE）版本：

```bash
python scripts/release.py --list-boards
python scripts/release.py cyber-vocat --name cyber-vocat
```

## 服务端与可选扩展配置

- **OTA 与绑定地址**：在 `menuconfig` → `Xiaozhi Assistant` → `Default OTA URL` 中配置；如需对接自建小智服务端，请同步修改相关后端地址配置（见 `main/ota.cc`、`main/boards/common/wifi_board.cc`、`main/application.cc`）。
- **在线音乐**：默认关闭。搜索接口和播放参数需要在 `menuconfig` → `Xiaozhi Assistant` → `Online Music` 中填写：
  - `MUSIC_API_URLS`：搜索接口地址，多个地址用英文逗号分隔，按顺序重试。固件会在地址后追加 `&name=<歌名>`。
  - `MUSIC_MEDIA_QUERY`：追加到音频和歌词地址后的查询参数，可留空。
  - 地址为空或仍是占位值 `YOUR_API_KEY` 时，在线音乐保持关闭。
- **OpenClaw / 听写转发（可选）**：`menuconfig` → `Dictation TCP forward (STT to PC)` 及 `OpenClaw` 页面用于对接配套 Connector / 云端转发服务（可通过 `CONFIG_DICTATION_RELAY_VIA_CLOUD` 切换云端转发或局域网 TCP 直连，辅助脚本见 `tools/pc_dictation_inject.py`）。

## 目录结构

| 目录 | 说明 |
|------|------|
| `main/` | 应用代码：协议、音频、显示、板级支持 |
| `main/boards/cyber-vocat/` | 赛博喵伴 2.0（硬件 V2.1）板级代码 |
| `main/boards/esp-vocat/` | ESP-VoCat 2.0 板级代码 |
| `main/boards/esp-vocat-v1_2/` | ESP-VoCat 1.2 板级代码 |
| `main/display/brookesia/` | Brookesia 圆形屏界面实现 |
| `components/` | 本地组件（含修改过的 `esp-wifi-connect`、`uart-uhci`、`libjpeg-turbo` 及 `blufi_wificfg`） |
| `managed_components/` | 组件管理器依赖（已随仓库保留，便于锁定版本与离线构建） |
| `partitions/` | 分区表（默认 `partitions/v2/16m.csv`） |
| `scripts/`、`tools/` | 发布打包、资源生成与调试脚本 |
| `docs/` | 协议说明、代码规范与开发文档 |
| `docs/hardware/` | 产品图和各版本原理图 |

## 参与贡献与文档

- 贡献指南：[CONTRIBUTING.md](CONTRIBUTING.md)
- 安全反馈：[SECURITY.md](SECURITY.md)
- 第三方许可与来源说明：[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)
- 代码规范：[docs/code_style_zh.md](docs/code_style_zh.md) / [docs/code_style.md](docs/code_style.md)
- 协议文档：[WebSocket](docs/websocket_zh.md)、[MQTT+UDP](docs/mqtt-udp_zh.md)、[MCP](docs/mcp-protocol_zh.md)

## 许可证

本项目代码以 MIT 许可证发布，详见 [LICENSE](LICENSE)。上游项目版权归 Shenzhen Xinzhi Future Technology Co., Ltd. 及贡献者所有。第三方组件及硬件原理图说明见 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)。
