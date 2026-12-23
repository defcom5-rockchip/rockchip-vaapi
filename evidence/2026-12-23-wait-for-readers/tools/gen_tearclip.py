#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 defcom5-rockchip
"""Test clip for torn pictures: the frame number in nine places (3 x 3 grid), on a moving background.
A picture that is partly one frame and partly another shows different numbers in different places.

usage: gen_tearclip.py NFRAMES [W H [BITS]]  > out.y4m      (BITS 10 = yuv420p10le, 8 = yuv420p)

Each code block: 16 cells in a row, CELL_W x CELL_H pixels each: sync 1 0 1, then 13 bits of the frame number
(most significant first). White / black luma (10-bit limited range) Y_HI / Y_LO, chroma neutral.
Block positions (top-left corners) are in BLOCKS; tearread.py has the same table."""
import sys
import numpy as np

N = int(sys.argv[1])
W = int(sys.argv[2]) if len(sys.argv) > 2 else 3840
H = int(sys.argv[3]) if len(sys.argv) > 3 else 2160
BITS = int(sys.argv[4]) if len(sys.argv) > 4 else 10
FPS = 60

CELL_W, CELL_H, CELLS = 24, 48, 16
BW = CELL_W * CELLS
M = 48
XS = (M, (W - BW) // 2, W - M - BW)
YS = (M, (H - CELL_H) // 2, H - M - CELL_H)
BLOCKS = [(x, y) for y in YS for x in XS]
Y_HI, Y_LO = 700, 64            # 10-bit code values
SH = 0 if BITS == 10 else 2      # 8-bit: >> 2

xs = np.arange(W, dtype=np.int32)
ys = np.arange(H, dtype=np.int32)
xx, yy = np.meshgrid(xs, ys)
diag = xx + yy
cxx, cyy = np.meshgrid(np.arange(W // 2, dtype=np.int32), np.arange(H // 2, dtype=np.int32))

# moving squares: (period_x, period_y, phase, size, luma)
SPR = [(97, 131, 0.0, 300, 600), (61, 79, 1.3, 220, 300), (149, 113, 2.1, 380, 480), (43, 59, 0.7, 160, 650)]

dt = np.uint16 if BITS == 10 else np.uint8
out = sys.stdout.buffer
out.write(f"YUV4MPEG2 W{W} H{H} F{FPS}:1 Ip A1:1 C{'420p10' if BITS == 10 else '420mpeg2'} XYSCSS={'420P10' if BITS == 10 else '420MPEG2'}\n".encode())
for n in range(N):
    Y = ((diag + n * 24) % 384 + 160).astype(np.int32)          # scrolling stripes: motion everywhere
    for i, (px, py, ph, sz, lv) in enumerate(SPR):
        cx = int((W - sz) / 2 * (1 + np.sin(2 * np.pi * n / px + ph)))
        cy = int((H - sz) / 2 * (1 + np.cos(2 * np.pi * n / py + ph)))
        Y[cy:cy + sz, cx:cx + sz] = lv
    code = [1, 0, 1] + [(n >> b) & 1 for b in range(12, -1, -1)]
    for (bx, by) in BLOCKS:
        for c, bit in enumerate(code):
            Y[by:by + CELL_H, bx + c * CELL_W:bx + (c + 1) * CELL_W] = Y_HI if bit else Y_LO
    U = np.full((H // 2, W // 2), 512, np.int32)
    V = ((cxx + cyy + n * 8) % 128 + 448).astype(np.int32)
    for (bx, by) in BLOCKS:
        V[by // 2:(by + CELL_H) // 2, bx // 2:(bx + BW) // 2] = 512
    out.write(b"FRAME\n")
    for P in (Y, U, V):
        out.write((P >> SH).astype(dt).tobytes())
