#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 defcom5-rockchip
"""Count torn pictures on screen: read the nine frame numbers of the gen_tearclip.py clip straight from the buffer
the display is scanning out (run as root, reads only).

usage: tearread.py SECONDS LABEL [OUTFILE]

Each sample: find the plane on screen with a W x H buffer -> GETFB2 -> PRIME fd -> mmap -> read 3 pixels in the
middle of each of the 16 cells of each of the nine code blocks -> decode. The buffer id is read again after the
pixels: a sample during which the display moved to another buffer is thrown away (the compositor may already be
drawing the next picture into the one we read).
Per sample: "ok" (all nine numbers equal), "mixed" (two or more different numbers = a picture made of two
pictures), "unread" (a block without its sync pattern, e.g. torn inside the block or covered), "drawing" (the
buffer on screen still had the GPU's write fence: skipped, not read)."""
import ctypes, mmap, os, select, struct, sys, time, collections
class Busy(Exception): pass

SECS = float(sys.argv[1]); LABEL = sys.argv[2]; OUT = sys.argv[3] if len(sys.argv) > 3 else None
W, H = 3840, 2160
CELL_W, CELL_H, CELLS = 24, 48, 16
BW = CELL_W * CELLS
M = 48
XS = (M, (W - BW) // 2, W - M - BW)
YS = (M, (H - CELL_H) // 2, H - M - CELL_H)
BLOCKS = [(x, y) for y in YS for x in XS]          # row-major: TL TC TR, ML MC MR, BL BC BR
NAMES = ["TL", "TC", "TR", "ML", "MC", "MR", "BL", "BC", "BR"]

d = ctypes.CDLL("libdrm.so.2", use_errno=True)
class Plane(ctypes.Structure):
    _fields_ = [("count_formats", ctypes.c_uint32), ("formats", ctypes.POINTER(ctypes.c_uint32)),
                ("plane_id", ctypes.c_uint32), ("crtc_id", ctypes.c_uint32), ("fb_id", ctypes.c_uint32),
                ("crtc_x", ctypes.c_uint32), ("crtc_y", ctypes.c_uint32), ("x", ctypes.c_uint32),
                ("y", ctypes.c_uint32), ("possible_crtcs", ctypes.c_uint32), ("gamma_size", ctypes.c_uint32)]
class PlaneRes(ctypes.Structure):
    _fields_ = [("count_planes", ctypes.c_uint32), ("planes", ctypes.POINTER(ctypes.c_uint32))]
class FB2(ctypes.Structure):
    _fields_ = [("fb_id", ctypes.c_uint32), ("width", ctypes.c_uint32), ("height", ctypes.c_uint32),
                ("pixel_format", ctypes.c_uint32), ("modifier", ctypes.c_uint64), ("flags", ctypes.c_uint32),
                ("handles", ctypes.c_uint32 * 4), ("pitches", ctypes.c_uint32 * 4), ("offsets", ctypes.c_uint32 * 4)]
d.drmModeGetPlane.restype = ctypes.POINTER(Plane)
d.drmModeGetPlaneResources.restype = ctypes.POINTER(PlaneRes)
d.drmModeGetFB2.restype = ctypes.POINTER(FB2)
fd = os.open("/dev/dri/card0", os.O_RDWR | os.O_CLOEXEC)
d.drmSetClientCap(fd, 2, 1)                       # universal planes

def fourcc(s): return ord(s[0]) | ord(s[1]) << 8 | ord(s[2]) << 16 | ord(s[3]) << 24
F8 = {fourcc(x) for x in ("XR24", "AR24", "XB24", "AB24")}
F10 = {fourcc(x) for x in ("XR30", "AR30", "XB30", "AB30")}
F16 = {fourcc(x) for x in ("XB4H", "AB4H", "XR4H", "AR4H")}

def half(h):
    return struct.unpack("<e", struct.pack("<H", h))[0]

def green(m, off, pitch, fmt, x, y):
    if fmt in F8:
        return m[off + y * pitch + x * 4 + 1] / 255.0
    if fmt in F10:
        v = struct.unpack_from("<I", m, off + y * pitch + x * 4)[0]
        return ((v >> 10) & 0x3ff) / 1023.0
    if fmt in F16:
        return half(struct.unpack_from("<H", m, off + y * pitch + x * 8 + 2)[0])
    raise ValueError("format 0x%x" % fmt)

def planes():
    r = d.drmModeGetPlaneResources(fd)
    ids = [r.contents.planes[i] for i in range(r.contents.count_planes)]
    d.drmModeFreePlaneResources(r)
    return ids

def screen_fb():
    """(plane, fb id) of the plane scanning out a W x H buffer"""
    for pid in planes():
        p = d.drmModeGetPlane(fd, pid)
        if not p: continue
        fbid, crtc = p.contents.fb_id, p.contents.crtc_id
        d.drmModeFreePlane(p)
        if not fbid or not crtc: continue
        f = d.drmModeGetFB2(fd, fbid)
        if not f: continue
        w, h = f.contents.width, f.contents.height
        hds = set(x for x in f.contents.handles if x)
        d.drmModeFreeFB2(f)
        for hd in hds:
            d.drmCloseBufferHandle(fd, hd)
        if w == W and H <= h <= H + 8:      # a full-screen Firefox scans out its own window buffer, 3840x2161
            return pid
    return None

PLANE = screen_fb()
if PLANE is None:
    print(f"{LABEL}: no plane shows a {W}x{H} buffer"); sys.exit(2)

def fb_of(pid):
    p = d.drmModeGetPlane(fd, pid)
    if not p: return 0
    v = p.contents.fb_id; d.drmModeFreePlane(p); return v

def read_blocks(m, off, pitch, fmt):
    nums = []
    for (bx, by) in BLOCKS:
        yc = by + CELL_H // 2
        vals = []
        for c in range(CELLS):
            xc = bx + c * CELL_W + CELL_W // 2
            vals.append(sum(green(m, off, pitch, fmt, xc + dx, yc + dy) for dx, dy in ((-4, 0), (0, 0), (4, -8))) / 3)
        lo, hi = min(vals), max(vals)
        if hi - lo < 0.15:
            nums.append(None); continue
        t = (lo + hi) / 2
        bits = [1 if v > t else 0 for v in vals]
        amb = sum(1 for v in vals if abs(v - t) < (hi - lo) * 0.2)
        if bits[:3] != [1, 0, 1] or amb:
            nums.append(None); continue
        n = 0
        for b in bits[3:]: n = n * 2 + b
        nums.append(n)
    return nums

def sample():
    fb0 = fb_of(PLANE)
    if not fb0: return ("nofb", None, None)
    f = d.drmModeGetFB2(fd, fb0)
    if not f: return ("getfb2", None, None)
    fb = f.contents
    fmt, handle, pitch, off = fb.pixel_format, fb.handles[0], fb.pitches[0], fb.offsets[0]
    handles = set(x for x in fb.handles if x)
    d.drmModeFreeFB2(f)
    pfd = ctypes.c_int(-1); res = ("prime", None, fmt)
    try:
        if handle and d.drmPrimeHandleToFD(fd, handle, os.O_CLOEXEC, ctypes.byref(pfd)) == 0:
            size = os.lseek(pfd.value, 0, os.SEEK_END)
            # a buffer the GPU is still drawing into carries a write fence (POLLIN not ready): the compositor may put a
            # buffer on screen before its drawing is done; reading it would show a half-drawn picture of OUR making
            if not select.select([pfd.value], [], [], 0)[0]:
                raise Busy()
            m = mmap.mmap(pfd.value, size, mmap.MAP_SHARED, mmap.PROT_READ)
            nums = read_blocks(m, off, pitch, fmt)
            m.close()
            if fb_of(PLANE) != fb0:
                res = ("swapped", None, fmt)
            elif any(n is None for n in nums):
                res = ("unread", nums, fmt)
            elif len(set(nums)) == 1:
                res = ("ok", nums, fmt)
            else:
                res = ("mixed", nums, fmt)
    except Busy:
        res = ("drawing", None, fmt)
    except Exception as e:
        res = ("err:" + type(e).__name__ + ":" + str(e)[:60], None, fmt)
    finally:
        if pfd.value >= 0: os.close(pfd.value)
        for hd in handles: d.drmCloseBufferHandle(fd, hd)
    return res

out = []
t0 = time.monotonic()
while time.monotonic() - t0 < SECS:
    out.append((time.monotonic() - t0,) + sample())
    time.sleep(0.002)

kinds = collections.Counter(s[1].split(":")[0] if s[1].startswith("err") else s[1] for s in out)
fmts = collections.Counter("%08x" % s[3] for s in out if s[3])
mixed = [s for s in out if s[1] == "mixed"]
ok = [s for s in out if s[1] == "ok"]
seq = []
for s in ok:
    if not seq or seq[-1] != s[2][0]: seq.append(s[2][0])
steps = collections.Counter(b - a for a, b in zip(seq, seq[1:]))
# where the odd numbers sit: per block, how often it differs from the top-left block's number
odd = collections.Counter()
for s in mixed:
    ref = collections.Counter(s[2]).most_common(1)[0][0]
    for i, n in enumerate(s[2]):
        if n != ref: odd[NAMES[i]] += 1
n = len(out); dur = out[-1][0] - out[0][0] if n > 1 else 0
lines = [f"{LABEL}: {n} samples in {dur:.1f} s ({n / dur if dur else 0:.0f}/s), plane {PLANE}, formats {dict(fmts)}",
         f"   results {dict(kinds)}; MIXED {len(mixed)} ({100.0 * len(mixed) / max(1, len(mixed) + len(ok)):.2f} % of readable)",
         f"   blocks off the majority in mixed samples: {dict(odd)}",
         f"   distinct pictures seen {len(seq)}; steps {dict(sorted(steps.items()))}"]
for s in mixed[:12]:
    lines.append("   mixed at %.3f s: %s" % (s[0], " ".join(f"{NAMES[i]}={v}" for i, v in enumerate(s[2]))))
txt = "\n".join(lines)
print(txt)
if OUT:
    with open(OUT, "w") as f:
        f.write(txt + "\n")
        for s in out:
            f.write("%.4f %s %s\n" % (s[0], s[1], "" if s[2] is None else ",".join("-" if v is None else str(v) for v in s[2])))
