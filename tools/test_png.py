#!/usr/bin/env python3
"""PNG on the host: the real image.c decodes PNGs of every colour type, bit depth, row filter and
compression the format allows, finds pictures made of the panel's own shades, and refuses broken
files without reading out of bounds (built with the address sanitizer)."""
import random
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

try:
    import numpy as np
    from PIL import Image, ImageOps
except ImportError:
    print('SKIP: numpy and Pillow are needed')
    sys.exit(0)

ROOT = Path(__file__).resolve().parents[1]
OK, PNG_UNSUPPORTED, PNG_BAD, TOO_BIG = 0, 4, 5, 6
EXACT_NONE, EXACT_BW, EXACT_GRAY = 0, 1, 2

CODE = r'''
#include <stdio.h>
#include <stdlib.h>
#include "image.h"

static size_t file_read(void *ctx, uint8_t *buf, size_t len)
{
    FILE *f = ctx;
    if (!buf) return fseek(f, (long)len, SEEK_CUR) ? 0 : len;
    return fread(buf, 1, len, f);
}

int main(int argc, char **argv)
{
    /* in.png whole(0/1) out.gray out.packed */
    if (argc != 5) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    static uint8_t gray[IMAGE_PIXELS], packed[IMAGE_GRAY_BYTES];
    unsigned w = 0, h = 0;
    const image_status_t s = image_decode_png(file_read, f, atoi(argv[2]) != 0, gray, &w, &h);
    fclose(f);
    const image_exact_t exact = s == IMAGE_OK ? image_exact(gray) : IMAGE_EXACT_NONE;
    printf("%d %u %u %d\n", s, w, h, exact);
    if (s != IMAGE_OK) return 0;
    if (exact != IMAGE_EXACT_NONE) image_pack_exact(gray, exact, packed);
    FILE *out = fopen(argv[3], "wb"); fwrite(gray, 1, sizeof(gray), out); fclose(out);
    out = fopen(argv[4], "wb"); fwrite(packed, 1, exact == IMAGE_EXACT_BW ? IMAGE_BW_BYTES : IMAGE_GRAY_BYTES, out); fclose(out);
    return 0;
}
'''


def fail(message):
    sys.exit(f'FAIL: {message}')


def chunk(name, data):
    return struct.pack('>I', len(data)) + name + data + struct.pack('>I', zlib.crc32(name + data) & 0xffffffff)


def filtered(raw_rows, bpp, rng):
    """Each row with a random filter, so every unfilter path is used."""
    out, prev = bytearray(), bytes(len(raw_rows[0]))
    for row in raw_rows:
        f = rng.randrange(5)
        enc = bytearray(len(row))
        for i, x in enumerate(row):
            a = row[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 0: p = 0
            elif f == 1: p = a
            elif f == 2: p = b
            elif f == 3: p = (a + b) // 2
            else:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                p = a if pa <= pb and pa <= pc else b if pb <= pc else c
            enc[i] = (x - p) & 255
        out += bytes([f]) + enc
        prev = row
    return bytes(out)


def make_png(samples, color_type, depth, rng, level=6, strategy=zlib.Z_DEFAULT_STRATEGY, palette=None, trns=None,
             interlace=0):
    """samples: (h, w, channels) integers at the given depth."""
    h, w, ch = samples.shape
    rows = []
    for y in range(h):
        flat = samples[y].reshape(-1)
        if depth == 16:
            rows.append(b''.join(struct.pack('>H', int(v)) for v in flat))
        elif depth == 8:
            rows.append(bytes(int(v) for v in flat))
        else:
            bits = ''.join(format(int(v), f'0{depth}b') for v in flat)
            bits += '0' * (-len(bits) % 8)
            rows.append(bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8)))
    bpp = max(1, ch * depth // 8)
    co = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
    data = co.compress(filtered(rows, bpp, rng)) + co.flush()
    out = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, depth, color_type, 0, 0, interlace))
    out += chunk(b'tEXt', b'Comment\x00made by test_png.py')
    if palette is not None:
        out += chunk(b'PLTE', bytes(np.asarray(palette, np.uint8).reshape(-1)))
    if trns is not None:
        out += chunk(b'tRNS', trns)
    # Split the data over several IDAT chunks, as encoders may.
    for i in range(0, len(data), 997):
        out += chunk(b'IDAT', data[i:i + 997])
    return out + chunk(b'IEND', b'')


def luma(r, g, b):
    return (r * 77 + g * 150 + b * 29 + 128) >> 8


def on_white(g, a):
    return (g * a + 255 * (255 - a) + 127) // 255


def to8(v, depth):
    return v >> 8 if depth == 16 else v if depth == 8 else v * 255 // ((1 << depth) - 1)


with tempfile.TemporaryDirectory(prefix='png-') as tmp:
    tmp = Path(tmp)
    (tmp / 'test.c').write_text(CODE)
    binary = tmp / 'test'
    if subprocess.run(['cc', '-std=c11', '-O1', '-g', '-w', '-fsanitize=address,undefined', f'-I{ROOT / "components/tjpgd"}',
                       '-c', str(ROOT / 'components/tjpgd/tjpgd.c'), '-o', str(tmp / 'tjpgd.o')]).returncode:
        fail('tjpgd did not compile')
    if subprocess.run(['cc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                       f'-I{ROOT / "main"}', f'-I{ROOT / "components/tjpgd"}', str(tmp / 'test.c'),
                       str(ROOT / 'main/image.c'), str(tmp / 'tjpgd.o'), '-o', str(binary), '-lm']).returncode:
        fail('image.c did not compile')

    def run(data, whole=False):
        path, g, q = tmp / 'in.png', tmp / 'g', tmp / 'q'
        path.write_bytes(data)
        out = subprocess.run([str(binary), str(path), '1' if whole else '0', str(g), str(q)], capture_output=True,
                             text=True, timeout=60)
        if out.returncode:
            fail(f'exit {out.returncode}\n{out.stderr[-3000:]}')
        status, w, h, exact = map(int, out.stdout.split())
        if status:
            return status, None, exact, None
        return status, np.fromfile(g, np.uint8).reshape(200, 200).astype(int), exact, np.fromfile(q, np.uint8)

    rng = random.Random(7)
    nrng = np.random.default_rng(7)
    y, x = np.mgrid[0:200, 0:200]
    ramp = (x + y) * 255 // 398

    # Every colour type and bit depth, at 200x200 so the expected picture is known pixel for pixel.
    cases = []
    for depth in (1, 2, 4, 8, 16):
        m = (1 << depth) - 1
        v = (ramp * m // 255 + (nrng.integers(0, 2, (200, 200)) if depth < 16 else 0)).clip(0, m)
        cases.append((f'gray{depth}', v[..., None], 0, depth, {}, np.vectorize(lambda s, d=depth: to8(int(s), d))(v)))
    for depth in (8, 16):
        m = (1 << depth) - 1
        rgb = np.stack([ramp * m // 255, (255 - ramp) * m // 255, nrng.integers(0, m + 1, (200, 200))], -1)
        r8, g8, b8 = (np.vectorize(lambda s, d=depth: to8(int(s), d))(rgb[..., i]) for i in range(3))
        cases.append((f'rgb{depth}', rgb, 2, depth, {}, luma(r8, g8, b8)))
        a = nrng.integers(0, m + 1, (200, 200))
        a8 = np.vectorize(lambda s, d=depth: to8(int(s), d))(a)
        cases.append((f'rgba{depth}', np.concatenate([rgb, a[..., None]], -1), 6, depth, {},
                      np.where(a8 == 255, luma(r8, g8, b8), on_white(luma(r8, g8, b8), a8))))
        gray = ramp * m // 255
        g8 = np.vectorize(lambda s, d=depth: to8(int(s), d))(gray)
        cases.append((f'gray-alpha{depth}', np.stack([gray, a], -1), 4, depth, {},
                      np.where(a8 == 255, g8, on_white(g8, a8))))
    for depth in (1, 2, 4, 8):
        n = 1 << depth
        pal = nrng.integers(0, 256, (n, 3))
        alpha = nrng.integers(0, 256, n)
        idx = nrng.integers(0, n, (200, 200))
        pl = luma(pal[:, 0], pal[:, 1], pal[:, 2])
        cases.append((f'palette{depth}', idx[..., None], 3, depth,
                      {'palette': pal, 'trns': bytes(alpha.astype(np.uint8))},
                      np.where(alpha[idx] == 255, pl[idx], on_white(pl[idx], alpha[idx]))))
    key = (ramp == 128)
    cases.append(('gray-key', ramp[..., None], 0, 8, {'trns': struct.pack('>H', 128)}, np.where(key, 255, ramp)))

    for name, samples, ctype, depth, extra, expected in cases:
        for level, strategy, label in ((0, zlib.Z_DEFAULT_STRATEGY, 'stored'), (1, zlib.Z_FIXED, 'fixed'),
                                       (9, zlib.Z_DEFAULT_STRATEGY, 'dynamic')):
            status, got, _, _ = run(make_png(samples, ctype, depth, rng, level, strategy, **extra))
            if status:
                fail(f'{name} {label}: status {status}')
            bad = np.abs(got - expected)
            if bad.max() > 1:
                ys, xs = np.nonzero(bad > 1)
                fail(f'{name} {label}: {len(ys)} pixels wrong, first at {ys[0]},{xs[0]}: {got[ys[0], xs[0]]} vs {expected[ys[0], xs[0]]}')
        print(f'  {name}: exact in stored, fixed and dynamic blocks')

    # Other sizes are cropped or letterboxed like JPEGs; Pillow's box filter is the reference.
    for size, whole in (((640, 480), False), ((640, 480), True), ((150, 300), False), ((1001, 777), True)):
        img = Image.fromarray(nrng.integers(0, 256, (8, 8), dtype=np.uint8)).resize(size, Image.BILINEAR)
        path = tmp / 'ref.png'
        img.save(path)
        status, got, _, _ = run(path.read_bytes(), whole)
        ref = (ImageOps.pad(img, (200, 200), method=Image.BOX, color=255) if whole
               else ImageOps.fit(img, (200, 200), method=Image.BOX))
        error = np.abs(got - np.asarray(ref, dtype=int))
        if status or error.mean() > 3 or np.percentile(error, 98) > 30:
            fail(f'{size} whole={whole}: status {status}, mean error {error.mean():.1f}')
        print(f'  {size[0]}x{size[1]} {"whole" if whole else "fill"}: mean error {error.mean():.2f}')

    # Pictures of the panel's own shades are found and packed as they are; anything else is not exact.
    levels = nrng.integers(0, 4, (200, 200))
    status, _, exact, packed = run(make_png(levels[..., None], 0, 2, rng))
    codes = np.stack([(packed >> s) & 3 for s in (0, 2, 4, 6)], -1).reshape(200, 200)
    if status or exact != EXACT_GRAY or not (codes == 3 - levels).all():
        fail('two-bit gray PNG should be shown as exactly its four shades')
    bw = nrng.integers(0, 2, (200, 200))
    status, _, exact, packed = run(make_png(bw[..., None], 0, 1, rng))
    if status or exact != EXACT_BW or not (np.unpackbits(packed).reshape(200, 200) == bw).all():
        fail('one-bit PNG should be shown as exactly its black and white')
    near = np.choose(levels, [8, 80, 178, 240])  # a little off, as an editor may save them
    if run(make_png(near[..., None], 0, 8, rng))[2] != EXACT_GRAY:
        fail('shades a little off should still be exact')
    if run(make_png((levels % 2 * 85)[..., None], 0, 8, rng))[2] != EXACT_GRAY:
        fail('black and dark gray only is a four-gray picture')
    if run(make_png((bw * 255)[..., None], 0, 8, rng))[2] != EXACT_BW:
        fail('8-bit black and white should be exact black and white')
    if run(make_png(ramp[..., None], 0, 8, rng))[2] != EXACT_NONE:
        fail('a gradient is not exact')
    print('  exact four-gray and black-and-white pictures found and packed')

    # Refusals: interlaced, too large, not a PNG; and broken files never read out of bounds.
    small = make_png(levels[..., None], 0, 2, rng)
    interlaced = small[:8] + chunk(b'IHDR', struct.pack('>IIBBBBB', 200, 200, 2, 0, 0, 0, 1)) + small[33:]
    if run(interlaced)[0] != PNG_UNSUPPORTED:
        fail('interlaced PNG should be IMAGE_PNG_UNSUPPORTED')
    huge = small[:8] + chunk(b'IHDR', struct.pack('>IIBBBBB', 4000, 3000, 8, 2, 0, 0, 0)) + small[33:]
    if run(huge)[0] != TOO_BIG:
        fail('a 12 megapixel PNG should be IMAGE_TOO_BIG')
    if run(b'\xff\xd8\xff\xe0' + bytes(100))[0] != PNG_BAD or run(b'')[0] != PNG_BAD:
        fail('a JPEG or an empty file named .png should be IMAGE_PNG_BAD')
    photo = make_png(np.stack([ramp, 255 - ramp, ramp // 2], -1), 2, 8, rng, 9)
    for cut in sorted({rng.randrange(len(photo)) for _ in range(60)} | {8, 33, len(photo) - 12}):
        if run(photo[:cut])[0] == OK:
            fail(f'a PNG cut at {cut} of {len(photo)} bytes should not decode')
    start = photo.index(b'IDAT') + 4
    for _ in range(200):
        broken = bytearray(photo)
        for _ in range(rng.randrange(1, 4)):
            broken[rng.randrange(start, len(photo) - 12)] = rng.randrange(256)
        run(bytes(broken))  # any status, but no crash and nothing out of bounds
    print('  refusals: interlaced, too large, not a PNG; 260 cut or damaged files handled')
print('PASS: PNG decode of every colour type and depth, cropping, exact shades and refusals')
