# 参与贡献

感谢对赛博喵伴（cyber-vocat）的关注与贡献！

## 开发环境

- ESP-IDF 5.5.x（推荐 `5.5.2`）
- Python 3.x（用于 `scripts/release.py` 及资源脚本）
- 硬件目标：`esp32s3`（16MB Flash，Octal PSRAM）

## 本地构建与验证

```bash
# 默认板型：cyber-vocat（Brookesia UI + BluFi / NimBLE）
idf.py set-target esp32s3
idf.py build

# 使用发布脚本按板型构建
python scripts/release.py --list-boards
python scripts/release.py cyber-vocat --name cyber-vocat
```

涉及引脚、音频通道、电源控制或触摸/IMU 驱动的改动，请先对照 [docs/hardware/README.md](docs/hardware/README.md) 中对应硬件版本的原理图。

## 代码与文档规范

- C/C++ 代码遵循仓库根目录的 `.clang-format` 与 [docs/code_style_zh.md](docs/code_style_zh.md) / [docs/code_style.md](docs/code_style.md)。
- 修改默认配置时请优先修改 `sdkconfig.defaults` / `sdkconfig.defaults.esp32s3` 和 `main/Kconfig.projbuild`，并同步更新对应板级的 `config.json` 与 `README.md`。
- 请勿在提交中包含私密密钥、Wi-Fi 密码、本地构建目录（`build/`）或临时测试素材。

## 提交 Issue 与 Pull Request

- 提交 Bug 或功能建议时请使用 `.github/ISSUE_TEMPLATE/` 下对应的模板，并注明板型、硬件版本、提交哈希与串口日志。
- Pull Request 请填写 `.github/PULL_REQUEST_TEMPLATE.md` 中的验证清单。
