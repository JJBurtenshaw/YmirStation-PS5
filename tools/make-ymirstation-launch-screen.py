#!/usr/bin/env python3
# YmirStation - the launch screen (pic1: what the PS5 shows while the app starts) as the splash opens on it.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes systems/saturn/sce_sys/launch-screen-source.png (3840x2160): the launch background darkened as
assets/splash_bg.jpg is (half its brightness), with the wordmark (assets/logo.png) at the size and place the
splash first draws it (src/ui/coverflow.c, shelf_screen: on a 1920x1080 screen, 70% of its width, centred,
12 px low as it starts to rise), so the launch screen goes into the splash with nothing moving.

    python3 tools/make-ymirstation-launch-screen.py && python3 tools/make_dds.py

make_dds.py then turns it into pic1.dds (pic0.dds, the home screen's, stays the plain background).
"""
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
SAT = ROOT / "systems" / "saturn"
W, H = 3840, 2160
SCALE = W / 1920.0  # the app draws on a 1920x1080 screen

bg = Image.open(SAT / "sce_sys" / "launch-background-source.png").convert("RGB").resize((W, H), Image.LANCZOS)
bg = Image.fromarray((np.asarray(bg, np.uint16) // 2).astype(np.uint8)).convert("RGBA")

logo = Image.open(SAT / "assets" / "logo.png").convert("RGBA")
lw, lh = logo.size
# coverflow.c: h = min(min(height * 0.6, 680), width * 0.7 * lh / lw); top = height / 2 - h / 2 + 12 * rise (rise 1)
h = min(min(1080 * 0.6, 680.0), 1920 * 0.7 * lh / lw)
w = h * lw / lh
top = 1080 * 0.5 - h * 0.5 + 12.0
size = (round(w * SCALE), round(h * SCALE))
pos = (round((960 - w * 0.5) * SCALE), round(top * SCALE))
bg.alpha_composite(logo.resize(size, Image.LANCZOS), pos)
out = SAT / "sce_sys" / "launch-screen-source.png"
bg.convert("RGB").save(out)
print(f"{out.relative_to(ROOT)}: the wordmark {size[0]}x{size[1]} at {pos}")
