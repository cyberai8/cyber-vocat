# SPDX-FileCopyrightText: 2026
# SPDX-License-Identifier: Apache-2.0
"""
将 image 目录下每张 PNG 单独打成 mmap 资源 bin（与文件名对应，如 a.png -> a.bin）。

注意：assets_gen / spiffs_assets_gen 会清空「输出 bin 所在目录」，因此源资源目录
不能与输出目录相同；本脚本为每张图使用独立的 src / out 子目录。
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description="Batch PNG -> per-file mmap .bin")
    parser.add_argument(
        "--image-dir",
        type=Path,
        default=Path(__file__).resolve().parent / "image",
        help="仅包含待转换 PNG 的目录（默认 py_tool/image）",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=Path(__file__).resolve().parent / "image_bins",
        help="汇总输出各 stem.bin 的目录（默认 py_tool/image_bins）",
    )
    parser.add_argument(
        "--work-dir",
        type=Path,
        default=Path(__file__).resolve().parent / "_png_to_bin_work",
        help="临时构建目录（默认 py_tool/_png_to_bin_work，结束后删除）",
    )
    args = parser.parse_args()

    script_dir = Path(__file__).resolve().parent
    assets_gen = script_dir / "assets_gen.py"
    if not assets_gen.is_file():
        print(f"assets_gen.py not found: {assets_gen}", file=sys.stderr)
        return 1

    image_dir: Path = args.image_dir.resolve()
    if not image_dir.is_dir():
        print(f"image directory not found: {image_dir}", file=sys.stderr)
        return 1

    output_dir: Path = args.output_dir.resolve()
    work_root: Path = args.work_dir.resolve()

    pngs = sorted(image_dir.glob("*.png"))
    if not pngs:
        print(f"No PNG files in {image_dir}")
        return 0

    output_dir.mkdir(parents=True, exist_ok=True)
    if work_root.exists():
        shutil.rmtree(work_root, ignore_errors=True)

    python = sys.executable
    for png in pngs:
        stem = png.stem
        src_dir = work_root / "src" / stem
        out_wrap = work_root / "out" / stem
        src_dir.mkdir(parents=True, exist_ok=True)
        out_wrap.mkdir(parents=True, exist_ok=True)
        shutil.copy2(png, src_dir / png.name)

        out_bin = out_wrap / f"{stem}.bin"
        cmd = [
            python,
            str(assets_gen),
            "--assets-path",
            str(src_dir),
            "--output",
            str(out_bin),
            "--support-format",
            ".png",
        ]
        print(f"Building {stem}.bin ...")
        r = subprocess.run(cmd, cwd=str(script_dir))
        if r.returncode != 0:
            print(f"Failed: {stem}", file=sys.stderr)
            return r.returncode or 1
        if not out_bin.is_file():
            print(f"Missing output: {out_bin}", file=sys.stderr)
            return 1
        shutil.copy2(out_bin, output_dir / f"{stem}.bin")

    shutil.rmtree(work_root, ignore_errors=True)
    print(f"Done. {len(pngs)} file(s) -> {output_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
