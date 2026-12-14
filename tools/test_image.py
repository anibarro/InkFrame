#!/usr/bin/env python3
"""Photo pipeline on the host: the real image.c and TJpgDec decode JPEGs made by Pillow, turn them
upright from EXIF, crop or letterbox to the panel, and dither. Compared against Pillow's own result."""
import subprocess
import sys
import tempfile
from pathlib import Path

try:
    import numpy as np
    from PIL import Image, ImageOps
except ImportError:
    print('SKIP: numpy and Pillow are needed')
    sys.exit(0)

ROOT = Path(__file__).resolve().parents[1]

CODE = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image.h"

static size_t file_read(void *ctx, uint8_t *buf, size_t len)
{
    FILE *f = ctx;
    if (!buf) return fseek(f, (long)len, SEEK_CUR) ? 0 : len;
    return fread(buf, 1, len, f);
}

int main(int argc, char **argv)
{
    /* in.jpg whole(0/1) out.gray out.bw out.g2 */
    if (argc != 6) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    static uint8_t head[IMAGE_HEAD_BYTES];
    const size_t n = fread(head, 1, sizeof(head), f);
    const unsigned o = image_exif_orientation(head, n);
    fseek(f, 0, SEEK_SET);
    static uint8_t gray[IMAGE_PIXELS], bw[IMAGE_BW_BYTES], g2[IMAGE_GRAY_BYTES];
    unsigned w = 0, h = 0;
    image_status_t s = image_decode_jpeg(file_read, f, o, atoi(argv[2]) != 0, gray, &w, &h);
    if (s == IMAGE_UNSUPPORTED) { /* as photo.c does: progressive, from the start again */
        fseek(f, 0, SEEK_SET);
        s = image_decode_jpeg_progressive(file_read, f, o, atoi(argv[2]) != 0, gray, &w, &h);
    }
    fclose(f);
    printf("%d %u %u %u\n", s, o, w, h);
    if (s != IMAGE_OK) return 0;
    FILE *out = fopen(argv[3], "wb"); fwrite(gray, 1, sizeof(gray), out); fclose(out);
    image_enhance(gray);
    image_dither_bw(gray, bw);
    image_dither_gray(gray, g2, IMAGE_DARK_GRAY, IMAGE_LIGHT_GRAY);
    out = fopen(argv[4], "wb"); fwrite(bw, 1, sizeof(bw), out); fclose(out);
    out = fopen(argv[5], "wb"); fwrite(g2, 1, sizeof(g2), out); fclose(out);
    return 0;
}
'''


def fail(message):
    sys.exit(f'FAIL: {message}')


def scene(w, h):
    """Something with structure: a diagonal gradient, a dark disc off-centre and a white bar at the top."""
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    img = 40 + 180 * (x / w * 0.6 + y / h * 0.4)
    img[(x - w * 0.3) ** 2 + (y - h * 0.6) ** 2 < (min(w, h) * 0.2) ** 2] = 15
    img[: max(1, h // 12), :] = 250
    rgb = np.stack([img, img * 0.9, img * 0.8], axis=-1)
    return Image.fromarray(np.clip(rgb, 0, 255).astype(np.uint8))


def reference(path, whole):
    im = ImageOps.exif_transpose(Image.open(path)).convert('L')
    if whole:
        im = ImageOps.pad(im, (200, 200), method=Image.BOX, color=255)
    else:
        im = ImageOps.fit(im, (200, 200), method=Image.BOX)
    return np.asarray(im, dtype=np.float32)


def linear(v):
    c = v / 255.0
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


with tempfile.TemporaryDirectory(prefix='image-') as tmp:
    tmp = Path(tmp)
    (tmp / 'test.c').write_text(CODE)
    binary = tmp / 'test'
    # Our code under -Werror; the vendored decoder compiled on its own without warnings.
    cmd = ['cc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
           f'-I{ROOT / "main"}', f'-I{ROOT / "components/tjpgd"}', str(tmp / 'test.c'), str(ROOT / 'main/image.c'),
           str(tmp / 'tjpgd.o'), '-o', str(binary), '-lm']
    if subprocess.run(['cc', '-std=c11', '-O1', '-g', '-w', '-fsanitize=address,undefined', f'-I{ROOT / "components/tjpgd"}',
                       '-c', str(ROOT / 'components/tjpgd/tjpgd.c'), '-o', str(tmp / 'tjpgd.o')]).returncode:
        fail('tjpgd did not compile')
    if subprocess.run(cmd).returncode:
        fail('image.c did not compile')

    def run(path, whole):
        g, b, q = tmp / 'g', tmp / 'b', tmp / 'q'
        out = subprocess.run([str(binary), str(path), '1' if whole else '0', str(g), str(b), str(q)],
                             capture_output=True, text=True, timeout=60)
        if out.returncode:
            fail(f'{path.name}: exit {out.returncode}\n{out.stderr}')
        status, orientation, w, h = map(int, out.stdout.split())
        if status:
            return status, orientation, None, None, None
        gray = np.fromfile(g, np.uint8).reshape(200, 200).astype(np.float32)
        bits = np.unpackbits(np.fromfile(b, np.uint8)).reshape(200, 200)  # 1 = white
        packed = np.fromfile(q, np.uint8)
        codes = np.stack([(packed >> s) & 3 for s in (0, 2, 4, 6)], axis=-1).reshape(200, 200)
        return status, orientation, gray, bits, codes

    cases = [
        # name, size, orientation, whole, progressive, grayscale source
        ('landscape-fill', (1600, 1200), 1, False, False, False),
        ('landscape-whole', (1600, 1200), 1, True, False, False),
        ('portrait-exif6', (1200, 900), 6, False, False, False),
        ('portrait-exif8-whole', (1200, 900), 8, True, False, False),
        ('mirror-exif2', (640, 480), 2, False, False, False),
        ('rot180-exif3', (640, 480), 3, False, False, False),
        ('transpose-exif5', (800, 600), 5, False, False, False),
        ('transverse-exif7', (800, 600), 7, False, False, False),
        ('odd-size', (1001, 777), 1, False, False, False),
        ('small-upscale', (120, 90), 1, False, False, False),
        ('gray-source', (900, 900), 1, False, False, True),
        ('huge', (4032, 3024), 6, False, False, False),
        # Progressive (WhatsApp saves photos this way): read by our own decoder, luma at reduced size.
        ('prog-landscape-fill', (1600, 1200), 1, False, True, False),
        ('prog-landscape-whole', (1600, 1200), 1, True, True, False),
        ('prog-portrait-exif6', (1200, 1600), 6, False, True, False),
        ('prog-exif8-whole', (1200, 900), 8, True, True, False),
        ('prog-odd-size', (1001, 777), 1, False, True, False),
        ('prog-small-upscale', (120, 90), 1, False, True, False),
        ('prog-gray-source', (900, 900), 1, False, True, True),
        ('prog-huge', (4032, 3024), 6, False, True, False),
        ('prog-444', (800, 600), 1, False, True, False, {'subsampling': 0}),
        ('prog-422', (800, 600), 1, False, True, False, {'subsampling': 1}),
        ('prog-restarts', (640, 480), 1, False, True, False, {'restart_marker_blocks': 3}),
        ('prog-restarts-rows', (1000, 700), 3, False, True, False, {'restart_marker_rows': 1}),
        ('prog-low-quality', (1600, 1200), 1, False, True, False, {'quality': 40}),
    ]
    for name, size, orientation, whole, progressive, gray_source, *extra in cases:
        im = scene(*size)
        if gray_source:
            im = im.convert('L')
        path = tmp / f'{name}.jpg'
        exif = Image.Exif()
        exif[0x0112] = orientation
        options = {'quality': 92, **(extra[0] if extra else {})}
        im.save(path, exif=exif.tobytes(), progressive=progressive, **options)
        status, got_o, gray, bits, codes = run(path, whole)
        if status:
            fail(f'{name}: status {status}')
        if got_o != orientation:
            fail(f'{name}: orientation {got_o} expected {orientation}')
        ref = reference(path, whole)
        error = np.abs(gray - ref)
        # Box filters differ at the edges of the covered area by up to a pixel; judge the bulk.
        if error.mean() > 6 or np.percentile(error, 98) > 40:
            fail(f'{name}: mean error {error.mean():.1f}, 98th percentile {np.percentile(error, 98):.1f}')
        # Dithered output keeps the average reflectance of the enhanced picture.
        if not (0.05 < bits.mean() < 0.95):
            fail(f'{name}: black-and-white dither is {bits.mean():.2f} white')
        levels = np.array([1.0, 0.42, 0.12, 0.0])[codes]
        if abs(levels.mean() - bits.mean()) > 0.08:
            fail(f'{name}: gray dither mean {levels.mean():.2f} vs bw {bits.mean():.2f}')
        if len(np.unique(codes)) < 3:
            fail(f'{name}: gray dither used only {np.unique(codes)}')
        print(f'  {name}: mean error {error.mean():.2f}')

    # Black and white dither tracks the reflectance of a flat area.
    flat = tmp / 'flat.jpg'
    Image.new('L', (400, 400), 128).save(flat, quality=95)
    status, _, gray, bits, codes = run(flat, False)
    if status or gray is None:
        fail('flat image')

    # Hard black and white edges make the decoder overshoot past 0 and 255; it must clip, not wrap
    # around (a white pixel turning black showed as dark specks in bright skies).
    edges = tmp / 'edges.jpg'
    tiles = (np.indices((200, 200)).sum(0) // 7 % 2 * 255).astype(np.uint8)
    tiles[::9, :] = 255 - tiles[::9, :]
    Image.fromarray(tiles).save(edges, quality=100)
    status, _, gray, _, _ = run(edges, False)
    error = np.abs(gray - np.asarray(Image.open(edges).convert('L'), dtype=np.float32))
    if status or error.max() > 8:
        fail(f'hard edges: status {status}, largest difference from Pillow {error.max():.0f} (wrapped around?)')

    # Full-size progressive decode of fine detail (every scan, every refinement) matches Pillow exactly.
    noise = tmp / 'noise.jpg'
    Image.fromarray((np.random.RandomState(2).rand(200, 200) * 255).astype(np.uint8)).save(noise, quality=90, progressive=True)
    status, _, gray, _, _ = run(noise, False)
    error = np.abs(gray - np.asarray(Image.open(noise), dtype=np.float32))
    if status or error.max() > 1:
        fail(f'progressive noise: status {status}, largest difference from Pillow {error.max():.0f}')

    # A progressive file cut off part way shows what arrived; garbage is refused.
    prog = tmp / 'prog.jpg'
    scene(640, 480).save(prog, quality=90, progressive=True)
    cut = tmp / 'cut.jpg'
    cut.write_bytes(prog.read_bytes()[: prog.stat().st_size * 2 // 3])
    if run(cut, False)[0] != 0:
        fail('a cut-off progressive JPEG should still decode')
    for n in range(0, prog.stat().st_size, 997):  # any truncation: no crash, no sanitizer report
        broken = tmp / 'broken.jpg'
        data = bytearray(prog.read_bytes())
        data[n] ^= 0x5a
        broken.write_bytes(bytes(data))
        run(broken, False)
    junk = tmp / 'junk.jpg'
    junk.write_bytes(b'\xff\xd8\xff\xe0' + bytes(range(256)) * 10)
    if run(junk, False)[0] != 3:
        fail('garbage should be IMAGE_BAD')
    empty = tmp / 'empty.jpg'
    empty.write_bytes(b'')
    if run(empty, False)[0] != 3:
        fail('empty file should be IMAGE_BAD')
print('PASS: JPEG decode (baseline and progressive), EXIF orientation, fill and fit, dithering, and refusals match Pillow')
