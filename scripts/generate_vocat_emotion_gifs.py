#!/usr/bin/env python3
"""Generate Vocat-native emotion GIFs for the Brookesia round LCD UI.

Style: minimalist white shapes on transparent background, 240x240, supersampled
anti-aliasing. Regenerate with:

    python3 scripts/generate_vocat_emotion_gifs.py
"""

from __future__ import annotations

import math
import os
from typing import Callable, List, Tuple

from PIL import Image, ImageDraw

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
OUT_DIR = os.path.join(SCRIPT_DIR, "..", "assets", "vocat_emotions")

SIZE = 240
SCALE = 4
SS = SIZE * SCALE
WHITE = (255, 255, 255, 255)
TRANSPARENT = (0, 0, 0, 0)

DrawFn = Callable[[ImageDraw.ImageDraw, int, float], None]


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def ease_in_out(t: float) -> float:
    return t * t * (3.0 - 2.0 * t)


def supersample(draw_fn: DrawFn, phase: float) -> Image.Image:
    img = Image.new("RGBA", (SS, SS), TRANSPARENT)
    draw = ImageDraw.Draw(img)
    draw_fn(draw, SS, phase)
    return img.resize((SIZE, SIZE), Image.Resampling.LANCZOS)


def rgba_frames_to_gif(frames: List[Image.Image], path: str, duration_ms: int) -> None:
    palette_frames: List[Image.Image] = []
    for frame in frames:
        rgba = frame.convert("RGBA")
        alpha = rgba.getchannel("A")
        rgb = rgba.convert("RGB")
        p = rgb.quantize(colors=255, method=Image.Quantize.MEDIANCUT)
        mask = Image.eval(alpha, lambda a: 255 if a < 128 else 0)
        p.paste(255, mask)
        palette_frames.append(p)

    palette_frames[0].save(
        path,
        save_all=True,
        append_images=palette_frames[1:],
        duration=duration_ms,
        loop=0,
        disposal=2,
        transparency=255,
        optimize=True,
    )


def draw_eye_oval(draw: ImageDraw.ImageDraw, ss: int, cx: float, cy: float, rx: float, ry: float,
                  fill=WHITE) -> None:
    s = ss / SIZE
    bbox = (cx * s - rx * s, cy * s - ry * s, cx * s + rx * s, cy * s + ry * s)
    draw.ellipse(bbox, fill=fill)


def draw_eye_rounded(draw: ImageDraw.ImageDraw, ss: int, cx: float, cy: float, w: float, h: float,
                     fill=WHITE) -> None:
    s = ss / SIZE
    rx = w / 2
    ry = h / 2
    bbox = (cx * s - rx * s, cy * s - ry * s, cx * s + rx * s, cy * s + ry * s)
    draw.rounded_rectangle(bbox, radius=min(rx, ry) * s, fill=fill)


def draw_arc_smile(draw: ImageDraw.ImageDraw, ss: int, cx: float, cy: float, radius: float,
                   start_deg: float, end_deg: float, width: int = 6) -> None:
    s = ss / SIZE
    bbox = (cx * s - radius * s, cy * s - radius * s, cx * s + radius * s, cy * s + radius * s)
    draw.arc(bbox, start=start_deg, end=end_deg, fill=WHITE, width=max(2, int(width * s / SIZE)))


def draw_arc_eyes_happy(draw: ImageDraw.ImageDraw, ss: int, left_cx: float, right_cx: float, cy: float,
                        radius: float, width: int = 7) -> None:
    s = ss / SIZE
    w = max(2, int(width * s / SIZE))
    for cx in (left_cx, right_cx):
        bbox = (cx * s - radius * s, cy * s - radius * s, cx * s + radius * s, cy * s + radius * s)
        draw.arc(bbox, start=200, end=340, fill=WHITE, width=w)


def draw_brow(draw: ImageDraw.ImageDraw, ss: int, x1: float, y1: float, x2: float, y2: float,
              width: int = 6) -> None:
    s = ss / SIZE
    draw.line((x1 * s, y1 * s, x2 * s, y2 * s), fill=WHITE, width=max(2, int(width * s / SIZE)))


def render_sequence(draw_fn: DrawFn, frame_count: int, duration_ms: int) -> List[Image.Image]:
    return [supersample(draw_fn, i / frame_count) for i in range(frame_count)]


def draw_idle(draw: ImageDraw.ImageDraw, ss: int, phase: float) -> None:
    blink = 0.0
    cycle = phase * 2.0 * math.pi
    t = (math.sin(cycle) + 1.0) * 0.5
    if t > 0.92:
        blink = ease_in_out((t - 0.92) / 0.08)
        if blink > 0.5:
            blink = 1.0 - ease_in_out((blink - 0.5) * 2.0)

    eye_h = lerp(34.0, 4.0, blink)
    draw_eye_rounded(draw, ss, 88, 108, 30, eye_h)
    draw_eye_rounded(draw, ss, 152, 108, 30, eye_h)
    draw_arc_smile(draw, ss, 120, 150, 22, 25, 155, width=5)


def draw_happy(draw: ImageDraw.ImageDraw, ss: int, phase: float) -> None:
    bounce = math.sin(phase * 2.0 * math.pi) * 3.0
    draw_arc_eyes_happy(draw, ss, 88, 152, 102 + bounce, 20, width=8)
    draw_arc_smile(draw, ss, 120, 148 + bounce, 30, 20, 160, width=7)


def draw_sad(draw: ImageDraw.ImageDraw, ss: int, phase: float) -> None:
    droop = math.sin(phase * 2.0 * math.pi) * 2.0
    draw_eye_rounded(draw, ss, 88, 112 + droop, 26, 28)
    draw_eye_rounded(draw, ss, 152, 112 + droop, 26, 28)
    draw_brow(draw, ss, 72, 88 + droop, 104, 96 + droop, width=5)
    draw_brow(draw, ss, 136, 96 + droop, 168, 88 + droop, width=5)
    draw_arc_smile(draw, ss, 120, 168 + droop, 24, 200, 340, width=6)


def draw_angry(draw: ImageDraw.ImageDraw, ss: int, phase: float) -> None:
    pulse = math.sin(phase * 2.0 * math.pi) * 2.0
    draw_brow(draw, ss, 68, 82 + pulse, 104, 96 + pulse, width=7)
    draw_brow(draw, ss, 136, 96 + pulse, 172, 82 + pulse, width=7)
    draw_eye_rounded(draw, ss, 88, 114 + pulse, 28, 18)
    draw_eye_rounded(draw, ss, 152, 114 + pulse, 28, 18)
    draw_arc_smile(draw, ss, 120, 162 + pulse, 20, 200, 340, width=6)


def draw_surprised(draw: ImageDraw.ImageDraw, ss: int, phase: float) -> None:
    pop = ease_in_out(min(1.0, phase * 3.0)) if phase < 0.35 else 1.0
    eye_r = lerp(18.0, 26.0, pop)
    draw_eye_oval(draw, ss, 88, 108, eye_r, eye_r * 1.15)
    draw_eye_oval(draw, ss, 152, 108, eye_r, eye_r * 1.15)
    mouth_h = lerp(6.0, 14.0, pop)
    draw_eye_oval(draw, ss, 120, 156, 10, mouth_h)


def draw_thinking(draw: ImageDraw.ImageDraw, ss: int, phase: float) -> None:
    shift = lerp(0.0, 10.0, ease_in_out(min(1.0, phase * 2.0)))
    draw_eye_rounded(draw, ss, 88 + shift, 108, 28, 30)
    draw_eye_rounded(draw, ss, 152 + shift, 108, 28, 30)
    dot_phase = (phase * 3.0) % 1.0
    for i, dx in enumerate((0, 14, 28)):
        if phase > 0.15 + i * 0.12:
            alpha = 255 if dot_phase > i / 3.0 else 180
            draw.ellipse(
                ((168 + dx) * ss / SIZE - 4, 150 * ss / SIZE - 4, (168 + dx) * ss / SIZE + 4,
                 150 * ss / SIZE + 4),
                fill=(255, 255, 255, alpha),
            )


def main() -> None:
    os.makedirs(OUT_DIR, exist_ok=True)
    specs: List[Tuple[str, DrawFn, int, int]] = [
        ("vocat_idle.gif", draw_idle, 48, 90),
        ("vocat_happy.gif", draw_happy, 36, 80),
        ("vocat_sad.gif", draw_sad, 36, 100),
        ("vocat_angry.gif", draw_angry, 32, 90),
        ("vocat_surprised.gif", draw_surprised, 28, 85),
        ("vocat_thinking.gif", draw_thinking, 48, 95),
    ]

    for filename, draw_fn, frames, duration in specs:
        out_path = os.path.join(OUT_DIR, filename)
        sequence = render_sequence(draw_fn, frames, duration)
        rgba_frames_to_gif(sequence, out_path, duration)
        size_kb = os.path.getsize(out_path) / 1024.0
        print(f"Wrote {out_path} ({frames} frames, {size_kb:.1f} KB)")


if __name__ == "__main__":
    main()
