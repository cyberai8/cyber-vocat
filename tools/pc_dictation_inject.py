#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Listen for TCP JSON lines from the ESP dictation forwarder and print them.

Optional: inject into the frontmost app's focused field (macOS) by copying to
clipboard then Cmd+A, Cmd+V (replace whole field — works best for single-line inputs).

Optional: show a small live subtitle window (macOS/Linux/Windows; tkinter).

Device NVS namespace "dictation", keys: pc_host, pc_port (or menuconfig defaults
DICTATION_FORWARD_DEFAULT_HOST / DICTATION_FORWARD_DEFAULT_PORT).

Run on PC (same LAN as the device):
  python3 tools/pc_dictation_inject.py --port 2323
  python3 tools/pc_dictation_inject.py --port 2323 --inject   # macOS only

Grant the terminal (or Python) Accessibility permission if --inject is used.
"""

from __future__ import annotations

import argparse
import json
import socket
import subprocess
import sys
import time
from typing import Optional


def mac_replace_field(text: str) -> None:
    subprocess.run(["pbcopy"], input=text.encode("utf-8"), check=True)
    script = r"""
tell application "System Events"
    keystroke "a" using command down
    delay 0.05
    keystroke "v" using command down
end tell
"""
    subprocess.run(["osascript", "-e", script], check=False)


class SubtitleWindow:
    def __init__(self) -> None:
        import tkinter as tk

        self._tk = tk.Tk()
        self._tk.title("Dictation")
        self._tk.attributes("-topmost", True)
        self._tk.geometry("560x140+40+40")
        self._tk.configure(bg="black")
        self._tk.wm_attributes("-alpha", 0.92)

        self._text = tk.StringVar()
        self._label = tk.Label(
            self._tk,
            textvariable=self._text,
            font=("PingFang SC", 20),
            fg="white",
            bg="black",
            wraplength=520,
            justify="left",
            anchor="nw",
        )
        self._label.pack(fill="both", expand=True, padx=16, pady=12)

        self._last_update = 0.0

    def set_text(self, text: str) -> None:
        # Throttle UI updates a bit to avoid flicker.
        now = time.time()
        if now - self._last_update < 0.03:
            return
        self._last_update = now
        self._text.set(text)
        self._tk.update_idletasks()
        self._tk.update()


def _join_committed(committed: list[str]) -> str:
    s = "".join(committed).strip()
    return s


def handle_payload(
    line: str,
    inject: bool,
    ui: Optional[SubtitleWindow],
    committed: list[str],
    last_partial: list[str],
) -> None:
    line = line.strip()
    if not line:
        return
    try:
        obj = json.loads(line)
    except json.JSONDecodeError:
        print("non-json:", line, flush=True)
        return
    print(obj, flush=True)
    msg_type = obj.get("type")
    if msg_type == "control" and obj.get("event") == "clear":
        committed.clear()
        last_partial[:] = ["", ""]
        if ui is not None:
            ui.set_text("")
        if inject and sys.platform == "darwin":
            mac_replace_field("")
        return
    text = obj.get("text")
    is_final = bool(obj.get("final", False))
    if isinstance(text, str):
        text = text.strip()
    if not isinstance(text, str) or not text:
        return

    # Display strategy:
    # - committed: confirmed text (final=true), never removed
    # - last_partial[0]: streaming buffer, "only grows" even if ASR rewrites/shrinks
    # - last_partial[1]: previous raw partial (for detecting appended suffix)
    if is_final:
        stream = last_partial[0].strip()
        if stream:
            # If final is an extension of the current stream, append delta.
            if text.startswith(stream):
                stream += text[len(stream) :]
            elif not stream.endswith(text):
                # Fallback: put final as its own line.
                stream += ("\n" + text)
            committed.append(stream.strip())
            committed.append("\n")
        else:
            committed.append(text)
            committed.append("\n")
        last_partial[:] = ["", ""]
    else:
        stream = last_partial[0]
        prev_raw = last_partial[1]
        if prev_raw and text.startswith(prev_raw):
            # Typical case: partial extends; only append the new suffix.
            stream += text[len(prev_raw) :]
        elif prev_raw and prev_raw.startswith(text):
            # Partial got shorter due to rewrite; ignore shrink (keep stream).
            stream = stream
        else:
            # Different hypothesis; keep monotonic growth by adding a separator.
            if stream and not stream.endswith((" ", "\n")):
                stream += " "
            stream += text
        last_partial[:] = [stream, text]

    merged = _join_committed(committed)
    show = merged + last_partial[0].lstrip()
    if ui is not None:
        ui.set_text(show)
    if not inject or not isinstance(text, str) or not text:
        return
    if sys.platform == "darwin":
        # For injection, write the same text as the subtitle window (committed + preview),
        # so the field does not "shrink" when interim ASR rewrites.
        mac_replace_field(show)
    else:
        print(
            "warning: --inject is only wired for macOS; on Windows try AutoHotkey / pynput.",
            file=sys.stderr,
            flush=True,
        )


def serve(bind: str, port: int, inject: bool, ui: bool) -> None:
    win: Optional[SubtitleWindow] = SubtitleWindow() if ui else None
    committed: list[str] = []
    # last_partial[0] = streaming buffer (monotonic), last_partial[1] = previous raw partial
    last_partial: list[str] = ["", ""]
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((bind, port))
    s.listen(8)
    print(f"listening tcp://{bind}:{port} inject={inject} ui={ui}", flush=True)
    buf = bytearray()
    while True:
        c, addr = s.accept()
        print("client", addr, flush=True)
        with c:
            buf.clear()
            while True:
                chunk = c.recv(8192)
                if not chunk:
                    break
                buf.extend(chunk)
                while True:
                    try:
                        i = buf.index(b"\n")
                    except ValueError:
                        break
                    raw = bytes(buf[:i]).decode("utf-8", errors="replace")
                    del buf[: i + 1]
                    handle_payload(raw, inject, win, committed, last_partial)


def main() -> None:
    ap = argparse.ArgumentParser(description="ESP dictation TCP receiver + optional paste")
    ap.add_argument("--bind", default="0.0.0.0", help="listen address")
    ap.add_argument("--port", type=int, default=2323)
    ap.add_argument(
        "--inject",
        action="store_true",
        help="replace focused field via clipboard (macOS; needs Accessibility)",
    )
    ap.add_argument(
        "--ui",
        action="store_true",
        help="show live subtitle window (tkinter)",
    )
    args = ap.parse_args()
    serve(args.bind, args.port, args.inject, args.ui)


if __name__ == "__main__":
    main()
