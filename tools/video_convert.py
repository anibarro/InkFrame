#!/usr/bin/env python3
"""Convert a video into an InkFrame .ibv file for the SD card's /videos folder.

The board plays pre-converted frames: all tone mapping and dithering happens here, so it can be
tuned for the e-paper panel without reflashing. Needs ffmpeg/ffprobe on PATH and numpy.

  python3 tools/video_convert.py movie.mp4 /path/to/sd/videos/movie.ibv
  python3 tools/video_convert.py movie.mp4 movie.ibv --preview movie-preview.mp4 --duration 30
  python3 tools/video_convert.py --calibrate calibrate.ibv

Pipeline per frame (values are 0..1, black..white):
  1. ffmpeg: decode, cut, resample to --fps, scale to the panel (fit with bars, or fill by cropping),
     temporal denoise (film grain makes every pixel flicker on e-paper, which costs contrast).
  2. Auto levels: stretch each scene's dark/bright percentiles to the panel's black and white,
     smoothed over time so brightness does not pump, reset on scene cuts, with a gain cap.
  3. Tone curve: gamma, contrast S-curve, then unsharp mask (detail survives the 200 px panel).
  4. Quantize in linear reflectance, the way neighbouring pixels mix optically, onto the panel's
     levels: black/white (1-bit) or black, dark gray, light gray, white (2-bit). Ordered Bayer dither
     keeps a still image still; hysteresis keeps a pixel unchanged unless it really moved, which
     cuts the ghosting and flicker that error diffusion or noisy input would cause.

The panel's two gray shades are not halfway points. --gray-levels takes their reflectance as a
fraction between black (0) and white (1). Measure them on your board with --calibrate (see
docs/video.md).
"""
import argparse
import json
import math
import shutil
import struct
import subprocess
import sys

import numpy as np

MAGIC = b'IBV1'
HEADER_BYTES = 512
SECTOR = 512
PANEL = 200
AUDIO_RATE = 31250  # The board's audio clock: 31.25 kHz from the 40 MHz crystal.
MAX_FPS = 30        # The display driver samples a new image every 33.3 ms.
MOTION = 0.08  # reflectance change that counts as real motion, not noise
GRAY_MAX_HEIGHT = 180  # The pinned grayscale planner keeps at most 200x180 of 2-bit source.

BAYER4 = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], dtype=np.float32)


def bayer(n):
    m = np.zeros((1, 1), dtype=np.float32)
    while m.shape[0] < n:
        m = np.block([[4 * m, 4 * m + 2], [4 * m + 3, 4 * m + 1]])
    return m


def thresholds(kind, height, width):
    if kind == 'none':
        return np.full((height, width), 0.5, dtype=np.float32)
    size = 4 if kind == 'bayer4' else 8
    base = (bayer(size) + 0.5) / (size * size)
    return np.tile(base, (height // size + 1, width // size + 1))[:height, :width].astype(np.float32)


def probe(path):
    out = subprocess.run(['ffprobe', '-v', 'error', '-show_streams', '-show_format', '-of', 'json', path],
                         check=True, capture_output=True, text=True).stdout
    info = json.loads(out)
    video = next((s for s in info['streams'] if s.get('codec_type') == 'video'), None)
    if not video:
        sys.exit(f'{path}: no video stream')
    audio = any(s.get('codec_type') == 'audio' for s in info['streams'])
    sar = video.get('sample_aspect_ratio', '1:1')
    num, den = (int(x) for x in sar.split(':')) if ':' in sar and sar != '0:1' else (1, 1)
    width = int(video['width']) * num / den
    height = int(video['height'])
    rotation = 0
    for side in video.get('side_data_list', []):
        rotation = int(side.get('rotation', 0) or 0)
    if abs(rotation) % 180 == 90:
        width, height = height, width
    return width, height, audio


def geometry(src_w, src_h, max_h, fit):
    """Output frame size (always PANEL wide) and the ffmpeg filter that produces it."""
    if fit == 'fill':
        h = max_h
        return h, (f'scale={PANEL}:{h}:force_original_aspect_ratio=increase:flags=lanczos,'
                   f'crop={PANEL}:{h},setsar=1')
    scale = min(PANEL / src_w, max_h / src_h)
    w = max(2, min(PANEL, round(src_w * scale))) // 2 * 2
    h = max(2, min(max_h, round(src_h * scale))) // 2 * 2  # the file format wants an even height
    return h, f'scale={w}:{h}:flags=lanczos,setsar=1,pad={PANEL}:{h}:({PANEL}-iw)/2:0:black'


class ToneMapper:
    def __init__(self, args, height):
        self.a = args
        self.lo = self.hi = None
        self.previous_small = None
        self.alpha = 1.0 - math.exp(-1.0 / max(1e-3, args.level_smoothing * args.fps))

    def levels(self, img):
        """Smoothed black and white points; content flagged as the bars is excluded."""
        a = self.a
        if not a.auto_levels:
            return a.black_point, a.white_point
        lo, hi = np.percentile(img, [a.clip_dark, 100 - a.clip_bright])
        # A gain cap keeps dark, low-contrast scenes from turning sensor noise into dither noise.
        span, min_span = hi - lo, 1.0 / a.max_gain
        if span < min_span:
            mid = (lo + hi) / 2
            lo, hi = max(0.0, mid - min_span / 2), min(1.0, mid + min_span / 2)
            if hi - lo < min_span:
                lo, hi = (0.0, min_span) if lo == 0.0 else (1.0 - min_span, 1.0)
        small = img[::8, ::8]
        cut = self.previous_small is not None and float(np.mean(np.abs(small - self.previous_small))) > a.scene_cut
        self.previous_small = small
        if self.lo is None or cut:
            self.lo, self.hi = lo, hi
        else:
            self.lo += self.alpha * (lo - self.lo)
            self.hi += self.alpha * (hi - self.hi)
        # Blend toward full range so auto levels never fully override the source grading.
        s = a.auto_levels
        return s * self.lo, 1.0 - s * (1.0 - self.hi)

    def __call__(self, img, active):
        a = self.a
        region = img[:, active] if active is not None else img
        lo, hi = self.levels(region)
        v = (img - lo) / max(1e-4, hi - lo)
        v = np.clip(v + a.brightness, 0.0, 1.0)
        v = v ** (1.0 / a.gamma)
        if a.contrast:
            # Smooth S-curve around mid gray; contrast 1 is a strong curve, negative flattens.
            k = a.contrast * 4.0
            if k > 0:
                s = 1.0 / (1.0 + np.exp(-k * (v - 0.5)))
                s0, s1 = 1.0 / (1.0 + math.exp(k * 0.5)), 1.0 / (1.0 + math.exp(-k * 0.5))
                v = (s - s0) / (s1 - s0)
            else:
                v = 0.5 + (v - 0.5) * (1.0 + a.contrast)
        if a.sharpen:
            blur = box_blur(v, a.sharpen_radius)
            v = v + a.sharpen * (v - blur)
        return np.clip(v, 0.0, 1.0)


def box_blur(img, radius):
    """Separable box blur twice (close to Gaussian), edges clamped."""
    out = img
    for _ in range(2):
        for axis in (0, 1):
            pad = [(0, 0), (0, 0)]
            pad[axis] = (radius, radius)
            p = np.pad(out, pad, mode='edge')
            c = np.cumsum(p, axis=axis, dtype=np.float64)
            c = np.concatenate([np.zeros_like(np.take(c, [0], axis=axis)), c], axis=axis)
            n = out.shape[axis]
            out = ((np.take(c, range(2 * radius + 1, 2 * radius + 1 + n), axis=axis) -
                    np.take(c, range(0, n), axis=axis)) / (2 * radius + 1)).astype(np.float32)
    return out


class Quantizer:
    """Ordered dither onto the panel levels, in linear reflectance, with temporal hysteresis."""

    def __init__(self, levels, kind, height, stability):
        self.levels = np.array(levels, dtype=np.float32)  # linear reflectance, black..white
        self.thr = thresholds(kind, height, PANEL)
        self.stability = stability
        self.previous = None
        self.previous_lin = None

    def __call__(self, v, gamma):
        lin = v ** gamma  # perceived lightness -> reflectance; neighbouring dots mix linearly
        lv = self.levels
        k = np.clip(np.searchsorted(lv, lin, side='right') - 1, 0, len(lv) - 2)
        lower, upper = lv[k], lv[k + 1]
        t = (lin - lower) / np.maximum(upper - lower, 1e-6)
        thr = self.thr
        if self.previous is not None and self.stability:
            # Flipping a pixel costs drive and leaves a trace, so noise near a threshold keeps the old
            # dot. Real change (motion, cuts) re-dithers freshly, or the old pattern would linger.
            prev = self.previous
            still = np.abs(lin - self.previous_lin) < MOTION
            thr = np.where(still & (prev == k + 1), thr - self.stability,
                           np.where(still & (prev == k), thr + self.stability, thr))
        out = (k + (t > thr)).astype(np.uint8)
        self.previous = out
        self.previous_lin = lin
        return out  # level index: 0 = black .. len-1 = white


def pack(levels, bits):
    if bits == 1:
        return np.packbits(levels.astype(bool), axis=1).tobytes()  # MSB leftmost, 1 = white
    shade = (3 - levels).astype(np.uint8)  # driver convention: 0 = white .. 3 = black
    s = shade.reshape(shade.shape[0], -1, 4)
    return (s[..., 0] | (s[..., 1] << 2) | (s[..., 2] << 4) | (s[..., 3] << 6)).astype(np.uint8).tobytes()


def preview_rgb(levels, bits, scale):
    """Rough look of the panel: paper is not white and ink is not black."""
    paper, ink = 200.0, 40.0
    lv = np.linspace(0, 1, 2 if bits == 1 else 4)
    shades = (ink + (paper - ink) * lv).astype(np.uint8)
    img = shades[levels]
    return np.repeat(np.repeat(img, scale, axis=0), scale, axis=1)


class Writer:
    def __init__(self, path, bits, height, fps, audio, title):
        self.f = open(path, 'wb')
        self.bits, self.height, self.fps, self.audio = bits, height, fps, audio
        self.frame_bytes = PANEL * height * bits // 8
        self.audio_max = (math.ceil(AUDIO_RATE / fps) + 1) if audio else 0
        # Samples start 4-byte aligned in the chunk, so the board can use them in place.
        self.audio_offset = 4 + (self.frame_bytes + 3) // 4 * 4
        raw = self.audio_offset + 2 * self.audio_max
        self.chunk_bytes = (raw + SECTOR - 1) // SECTOR * SECTOR
        self.title = title.encode('utf-8', 'replace')[:31]
        self.frames = 0
        self.f.write(b'\0' * HEADER_BYTES)

    def samples_for(self, n):
        """Audio samples belonging to frame n, so the running total never drifts from the clock."""
        return round((n + 1) * AUDIO_RATE / self.fps) - round(n * AUDIO_RATE / self.fps)

    def add(self, frame, samples):
        count = len(samples) // 2
        assert count <= self.audio_max
        chunk = struct.pack('<HH', count, 0) + frame
        chunk += b'\0' * (self.audio_offset - len(chunk)) + samples
        self.f.write(chunk + b'\0' * (self.chunk_bytes - len(chunk)))
        self.frames += 1

    def close(self):
        header = struct.pack('<4sHBBHHHHIIIHH32s', MAGIC, HEADER_BYTES, self.bits, 0, PANEL, self.height,
                             self.fps, 1, self.frames, AUDIO_RATE if self.audio else 0, self.chunk_bytes,
                             self.audio_max, self.audio_offset if self.audio else 0, self.title)
        self.f.seek(0)
        self.f.write(header + b'\0' * (HEADER_BYTES - len(header)))
        self.f.close()


def read_exact(stream, size):
    data = bytearray()
    while len(data) < size:
        part = stream.read(size - len(data))
        if not part:
            break
        data += part
    return bytes(data)


def cut_args(args):
    out = []
    if args.start:
        out += ['-ss', str(args.start)]
    if args.duration:
        out += ['-t', str(args.duration)]
    return out


def convert(args):
    for tool in ('ffmpeg', 'ffprobe'):
        if not shutil.which(tool):
            sys.exit(f'{tool} not found on PATH')
    bits = args.bits
    max_h = GRAY_MAX_HEIGHT if bits == 2 else PANEL
    src_w, src_h, has_audio = probe(args.input)
    audio = has_audio and not args.no_audio
    height, scale = geometry(src_w, src_h, max_h, args.fit)
    filters = [f'fps={args.fps}', scale]
    if args.denoise:
        filters.append(f'hqdn3d={args.denoise}:{args.denoise * 0.75}:{args.denoise * 1.5}:{args.denoise * 1.5}')
    filters.append('format=gray16le')
    video = subprocess.Popen(['ffmpeg', '-v', 'error', *cut_args(args), '-i', args.input, '-an', '-sn',
                              '-vf', ','.join(filters), '-f', 'rawvideo', '-'], stdout=subprocess.PIPE)
    sound = None
    if audio:
        af = f'highpass=f={args.highpass},dynaudnorm=f=250:g=15:p=0.9' if args.normalize else f'highpass=f={args.highpass}'
        if args.volume != 1.0:
            af += f',volume={args.volume}'
        sound = subprocess.Popen(['ffmpeg', '-v', 'error', *cut_args(args), '-i', args.input, '-vn', '-sn',
                                  '-ac', '1', '-ar', str(AUDIO_RATE), '-af', af, '-f', 's16le', '-'],
                                 stdout=subprocess.PIPE)
    preview = None
    if args.preview:
        cmd = ['ffmpeg', '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'gray', '-s',
               f'{PANEL * 3}x{height * 3}', '-r', str(args.fps), '-i', '-']
        if audio:
            cmd += [*cut_args(args), '-i', args.input, '-map', '0:v', '-map', '1:a', '-c:a', 'aac', '-shortest']
        cmd += ['-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-crf', '18', args.preview]
        preview = subprocess.Popen(cmd, stdin=subprocess.PIPE)

    # Columns of real picture, so pillar-box bars do not count toward auto levels.
    active = None
    if args.fit == 'fit':
        w = round(src_w * min(PANEL / src_w, max_h / src_h))
        if w < PANEL:
            active = np.zeros(PANEL, dtype=bool)
            x0 = (PANEL - w) // 2
            active[x0:x0 + w] = True
    tone = ToneMapper(args, height)
    levels = [0.0, 1.0] if bits == 1 else [0.0, *args.gray_levels, 1.0]
    quant = Quantizer(levels, args.dither or ('bayer8' if bits == 1 else 'bayer4'), height, args.stability)
    title = args.title or args.input.rsplit('/', 1)[-1].rsplit('.', 1)[0]
    out = Writer(args.output, bits, height, args.fps, audio, title)
    frame_size = PANEL * height * 2
    changed = 0
    previous = None
    try:
        while True:
            raw = read_exact(video.stdout, frame_size)
            if len(raw) < frame_size:
                break
            img = np.frombuffer(raw, dtype='<u2').reshape(height, PANEL).astype(np.float32) / 65535.0
            q = quant(tone(img, active), args.panel_gamma)
            if active is not None:
                q[:, ~active] = 0  # bars stay black and never drive
            if previous is not None:
                changed += int(np.count_nonzero(q != previous))
            previous = q
            samples = b''
            if sound:
                want = out.samples_for(out.frames) * 2
                samples = read_exact(sound.stdout, want)
                samples += b'\0' * (want - len(samples))
            out.add(pack(q, bits), samples)
            if preview:
                preview.stdin.write(preview_rgb(q, bits, 3).tobytes())
            if out.frames % (args.fps * 10) == 0:
                print(f'\r{out.frames / args.fps:7.1f} s', end='', file=sys.stderr, flush=True)
    finally:
        out.close()
        video.stdout.close()
        video.wait()
        if sound:
            sound.stdout.close()
            sound.wait()
        if preview:
            preview.stdin.close()
            preview.wait()
    if not out.frames:
        sys.exit('no frames decoded')
    seconds = out.frames / args.fps
    churn = changed / max(1, out.frames - 1) / (PANEL * height) * 100
    print(f'\r{args.output}: {out.frames} frames, {seconds:.1f} s, {PANEL}x{height} {bits}-bit, '
          f'{"audio" if audio else "no audio"}, {out.chunk_bytes * args.fps / 1024:.0f} KiB/s, '
          f'{(HEADER_BYTES + out.frames * out.chunk_bytes) / 1e6:.1f} MB. '
          f'Pixels changing per frame: {churn:.1f}%', file=sys.stderr)


def calibrate(args):
    """A still 2-bit clip: each row puts a solid panel gray beside a black/white dither mix.

    Rows 1-5 test dark gray (D), rows 6-10 light gray (L). Note the row whose two halves look
    the same from arm's length, then pass both fractions to --gray-levels.
    """
    height = GRAY_MAX_HEIGHT
    fractions = CALIBRATION_D + CALIBRATION_L
    img = np.zeros((height, PANEL), dtype=np.uint8)
    thr = thresholds('bayer8', height, PANEL)
    row_h = height // len(fractions)
    for i, f in enumerate(fractions):
        y0, y1 = i * row_h, (i + 1) * row_h - 2
        img[y0:y1, 20:110] = 1 if i < len(CALIBRATION_D) else 2
        img[y0:y1, 110:200] = np.where(f > thr[y0:y1, 110:200], 3, 0)
        draw_number(img, i + 1, 2, y0 + (row_h - 9) // 2)
    out = Writer(args.output, 2, height, 1, False, 'calibration')
    for _ in range(args.duration or 60):
        out.add(pack(img, 2), b'')
    out.close()
    print('Rows:', file=sys.stderr)
    for i, f in enumerate(fractions):
        print(f'  {i + 1:2d}  {"D" if i < len(CALIBRATION_D) else "L"} vs {f:.2f}', file=sys.stderr)


CALIBRATION_D = [0.05, 0.09, 0.13, 0.18, 0.24]
CALIBRATION_L = [0.30, 0.37, 0.45, 0.53, 0.62]

DIGITS = ['111101101101111', '010110010010111', '111001111100111', '111001111001111', '101101111001001',
          '111100111001111', '111100111101111', '111001001001001', '111101111101111', '111101111001111']


def draw_number(img, n, x, y):
    for d in str(n):
        g = np.array([int(c) for c in DIGITS[int(d)]], dtype=np.uint8).reshape(5, 3)
        img[y:y + 10, x:x + 6] = np.where(np.kron(g, np.ones((2, 2), dtype=np.uint8)), 3, 0)
        x += 8


def fraction_pair(text):
    try:
        d, l = (float(x) for x in text.split(','))
    except ValueError:
        raise argparse.ArgumentTypeError('expected two numbers: dark,light')
    if not 0 < d < l < 1:
        raise argparse.ArgumentTypeError('need 0 < dark < light < 1')
    return [d, l]


def build_parser():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('input', nargs='?', help='any video ffmpeg can read')
    p.add_argument('output', nargs='?', help='.ibv file; copy it to the card\'s /videos folder')
    p.add_argument('--calibrate', metavar='OUT', help='write the gray calibration clip instead')
    g = p.add_argument_group('picture')
    g.add_argument('--bits', type=int, choices=(1, 2), default=2,
                   help='2: four panel shades, best with the board in grayscale mode (default). '
                        '1: black and white, best in dithered mode, sharper motion')
    g.add_argument('--fit', choices=('fit', 'fill'), default='fit',
                   help='fit: whole picture with black bars (default). fill: crop to fill the screen')
    g.add_argument('--fps', type=int, default=MAX_FPS, help=f'frames per second, at most {MAX_FPS} (default)')
    g.add_argument('--start', type=float, help='start time in seconds')
    g.add_argument('--duration', type=float, help='length in seconds')
    g.add_argument('--title', help='name shown on the board (default: file name)')
    t = p.add_argument_group('tone (tune these for your panel; check with --preview)')
    t.add_argument('--auto-levels', type=float, default=0.85,
                   help='0..1: how far to stretch each scene to full black/white (default 0.85)')
    t.add_argument('--clip-dark', type=float, default=1.0, help='percent of pixels allowed to crush to black')
    t.add_argument('--clip-bright', type=float, default=1.0, help='percent of pixels allowed to clip to white')
    t.add_argument('--max-gain', type=float, default=3.0, help='largest contrast stretch auto levels may apply')
    t.add_argument('--level-smoothing', type=float, default=0.6, help='seconds auto levels take to follow a change')
    t.add_argument('--scene-cut', type=float, default=0.18, help='frame difference that resets auto levels')
    t.add_argument('--black-point', type=float, default=0.0, help='fixed black point when --auto-levels 0')
    t.add_argument('--white-point', type=float, default=1.0, help='fixed white point when --auto-levels 0')
    t.add_argument('--brightness', type=float, default=0.0, help='-0.5..0.5 added after levels')
    t.add_argument('--gamma', type=float, default=1.15, help='>1 lifts shadows, which e-paper crushes (default 1.15)')
    t.add_argument('--contrast', type=float, default=0.35, help='S-curve strength, 0 off, negative flattens')
    t.add_argument('--sharpen', type=float, default=0.4, help='unsharp mask amount, 0 off')
    t.add_argument('--sharpen-radius', type=int, default=1, help='unsharp mask radius in pixels')
    t.add_argument('--denoise', type=float, default=3.0, help='ffmpeg hqdn3d strength, 0 off')
    q = p.add_argument_group('panel')
    q.add_argument('--gray-levels', type=fraction_pair, default=[0.12, 0.42], metavar='D,L',
                   help='reflectance of the dark and light gray between black 0 and white 1 (default 0.12,0.42)')
    q.add_argument('--panel-gamma', type=float, default=2.2, help='lightness-to-reflectance exponent')
    q.add_argument('--dither', choices=('bayer4', 'bayer8', 'none'),
                   help='ordered dither (default bayer4 for 2-bit, bayer8 for 1-bit)')
    q.add_argument('--stability', type=float, default=0.12,
                   help='0..0.5: how much a pixel must change before it flips (default 0.12)')
    a = p.add_argument_group('sound')
    a.add_argument('--no-audio', action='store_true')
    a.add_argument('--normalize', action=argparse.BooleanOptionalAction, default=True,
                   help='even out loud and quiet parts for the small speaker (default on)')
    a.add_argument('--highpass', type=int, default=120, help='cut bass the speaker cannot play (Hz)')
    a.add_argument('--volume', type=float, default=1.0)
    p.add_argument('--preview', metavar='MP4', help='also write a simulated panel video to check tuning on a PC')
    return p


def main():
    p = build_parser()
    args = p.parse_args()
    if args.calibrate:
        args.output = args.calibrate
        return calibrate(args)
    if not args.input or not args.output:
        p.error('input and output are required')
    if not 1 <= args.fps <= MAX_FPS:
        p.error(f'--fps must be 1..{MAX_FPS}')
    convert(args)


if __name__ == '__main__':
    main()
