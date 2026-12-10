#!/usr/bin/env python3
"""Converter behaviour that does not need ffmpeg: tone curve, quantizer, packing and stability."""
import sys
from pathlib import Path

try:
    import numpy as np
except ImportError:
    print('SKIP: numpy is not installed (needed by tools/video_convert.py)')
    sys.exit(0)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import video_convert as vc

args = vc.build_parser().parse_args(['in.mp4', 'out.ibv'])
H = 64
ramp = np.tile(np.linspace(0, 1, vc.PANEL, dtype=np.float32), (H, 1))


def tone(image, **override):
    a = vc.build_parser().parse_args(['in.mp4', 'out.ibv'] + [x for k, v in override.items() for x in (f'--{k.replace("_", "-")}', str(v))])
    return vc.ToneMapper(a, H)(image, None)


# Tone: ends stay put, the curve is monotonic, and auto levels stretch a dull picture.
t = tone(ramp, auto_levels=0)
assert t[0, 0] == 0 and abs(t[0, -1] - 1) < 1e-6
assert np.all(np.diff(t[0]) >= -1e-6)
dull = 0.3 + 0.4 * ramp
stretched = tone(dull)
assert stretched.max() - stretched.min() > 0.8 > dull.max() - dull.min()
# Gain is capped: a very flat picture is widened only so far.
assert tone(0.45 + 0.1 * ramp).max() - tone(0.45 + 0.1 * ramp).min() < 0.5
flat = np.full((H, vc.PANEL), 0.5, dtype=np.float32)
assert np.all(np.isfinite(tone(flat))) and np.all(np.isfinite(tone(np.zeros_like(flat))))
# A black frame is not amplified into noise: the gain cap keeps it dark.
assert tone(np.zeros_like(flat) + 0.02).max() < 0.5

# Quantizer: 1-bit gives only two levels and a ramp's white share rises left to right.
q1 = vc.Quantizer([0.0, 1.0], 'bayer8', H, 0.0)
out = q1(ramp, 2.2)
assert set(np.unique(out)) == {0, 1}
cols = out.mean(axis=0)
assert cols[:20].mean() < 0.15 and cols[-20:].mean() > 0.85 and cols[90:110].mean() > 0.1
# 2-bit: all four levels appear and mid-grays use the panel's gray shades, not just black and white.
q2 = vc.Quantizer([0.0, 0.12, 0.42, 1.0], 'bayer4', H, 0.0)
levels = q2(ramp, 2.2)
assert set(np.unique(levels)) == {0, 1, 2, 3}
# Average reflectance of the dithered result follows the input (within dither error).
lin = ramp ** 2.2
mean = np.array([0.0, 0.12, 0.42, 1.0])[levels]
assert abs(mean.mean() - lin.mean()) < 0.03

# Stability: noise on a still picture must not flip pixels; real change must.
rng = np.random.default_rng(1)
base = np.clip(0.5 + 0.0 * ramp, 0, 1)
qs = vc.Quantizer([0.0, 0.12, 0.42, 1.0], 'bayer4', H, 0.12)
first = qs(base, 2.2)
flips = [np.count_nonzero(qs(np.clip(base + rng.normal(0, 0.01, base.shape), 0, 1).astype(np.float32), 2.2) != first) for _ in range(5)]
qn = vc.Quantizer([0.0, 0.12, 0.42, 1.0], 'bayer4', H, 0.0)
firstn = qn(base, 2.2)
noisy = [np.count_nonzero(qn(np.clip(base + rng.normal(0, 0.01, base.shape), 0, 1).astype(np.float32), 2.2) != firstn) for _ in range(5)]
assert sum(flips) < sum(noisy) / 2, (flips, noisy)
moved = qs(np.clip(base + 0.3, 0, 1).astype(np.float32), 2.2)
assert np.count_nonzero(moved != first) > H * vc.PANEL * 0.3

# Packing: 1-bit is MSB-first with 1 = white; 2-bit is four pixels per byte, leftmost in the low
# bits, 0 = white and 3 = black, the layout the display driver reads.
row = np.zeros((2, 8), dtype=np.uint8); row[0, 0] = 1; row[1, 7] = 1
assert vc.pack(row, 1) == bytes([0x80, 0x01])
lv = np.array([[3, 2, 1, 0, 0, 1, 2, 3]], dtype=np.uint8)
packed = vc.pack(lv, 2)
assert packed == bytes([0 | 1 << 2 | 2 << 4 | 3 << 6, 3 | 2 << 2 | 1 << 4 | 0 << 6]), packed.hex()

# Geometry: 16:9 fits with bars, 2-bit never exceeds the planner's 180 rows, fill crops.
h, f = vc.geometry(1920, 1080, 180, 'fit'); assert h == 112 and 'pad=200:112' in f
h, f = vc.geometry(1080, 1920, 180, 'fit'); assert h == 180 and 'pad=200:180' in f
h, f = vc.geometry(1920, 1080, 200, 'fill'); assert h == 200 and 'crop=200:200' in f
for src in ((640, 480), (1920, 800), (720, 576)):
    h, _ = vc.geometry(*src, 180, 'fit'); assert h % 2 == 0 and 2 <= h <= 180, (src, h)
print('PASS: converter tone curve, dither, stability, packing and geometry')
