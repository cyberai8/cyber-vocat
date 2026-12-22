# 字体加字（LVGL `lv_font_conv`）速查

本工程的部分中文字体（例如倒计时页用的 `font_hourglass_cn_28`）是 **按字符集裁剪** 生成的：如果某个字不在字符集里，就会“显示为空白/不显示”。

下面以 `main/display/font_hourglass_cn_28.c` 为例，说明如何给字体 **追加字形**。

---

## 1) 确认字体是怎么生成的

打开目标字体文件头部注释（例如 `main/display/font_hourglass_cn_28.c`），通常会带完整生成命令，类似：

```bash
--font managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf
--symbols 0123456789倒计时设置...
--lv-font-name font_hourglass_cn_28
```

核心点：

- **`--font`**：源字体（OTF/TTF）
- **`--symbols`**：字符集（只生成这些字符的字形）
- **`--size`** / **`--bpp`**：字号和位深
- **`--lv-font-name`**：生成的 LVGL 字体变量名

---

## 2) 添加新字符（推荐做法：直接改 `--symbols` 重生成）

例如要追加「退出」，就把 `--symbols` 字符串追加上 `退出`（至少包含缺的字，比如只缺「退」就加 `退`）。

在工程根目录执行（路径按你实际文件头注释为准）：

```bash
cd <工程根目录>

# 用 npx 临时拉取并运行 lv_font_conv（不需要全局安装）
npx --yes lv_font_conv \
  --bpp 4 \
  --size 28 \
  --no-compress \
  --font managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf \
  --symbols "0123456789倒计时设置正在已暂停继续取消结束共分秒开始重复关闭退出" \
  --format lvgl \
  --lv-font-name font_hourglass_cn_28 \
  -o "main/display/font_hourglass_cn_28.c"
```

然后编译验证：

```bash
source <ESP-IDF 目录>/export.sh
idf.py build
```

---

## 3) 如何验证是否真的包含了新字

最直接：烧录后看 UI 是否显示。

代码层面也可以用两种快速自检方式：

- **看文件头注释**：确认 `--symbols` 已包含新字
- **确认调用字体一致**：UI 是否真的在用这个字体变量（例如 `TitleFont()` 返回 `&font_hourglass_cn_28`）

---

## 4) 常见坑

- **只改 UI 文案，不改字体字符集**：字形依然不存在，显示还是空白
- **字体文件手工“加字”不可行**：`font_*.c` 内部是位图、索引、映射表，必须通过 `lv_font_conv` 重新生成
- **不同字体覆盖范围不同**：
  - `font_hourglass_cn_28` 这类“业务裁剪字体”往往只包含少量中文
  - `font_puhui_basic_30_4` 等通用字体覆盖更全，但体积更大

---

## 5) 建议

- 业务裁剪字体（如倒计时）继续用 `--symbols` 管理字符集：体积最小、最稳定
- 新增 UI 文案前先想好可能用到的字，把常用字一次性加全，避免频繁改字体文件

