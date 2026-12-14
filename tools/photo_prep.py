#!/usr/bin/env python3
"""Prepare photos for the card: any format Pillow reads (PNG, progressive JPEG, HEIC with
pillow-heif, ...) becomes an upright, baseline JPEG small enough to decode quickly on the board.

    python3 tools/photo_prep.py ~/Pictures/holiday /path/to/sdcard/photos

The board reads JPEGs (baseline and progressive) and PNGs itself, so this is optional: use it for files it refuses, or to
make photos open faster. Pass --square to crop to the panel shape here instead of on the board.
"""
import argparse
import sys
from pathlib import Path

try:
    from PIL import Image, ImageOps
except ImportError:
    sys.exit('Needs Pillow: pip install pillow')
try:
    import pillow_heif  # type: ignore
    pillow_heif.register_heif_opener()
except ImportError:
    pass

EXTENSIONS = {'.jpg', '.jpeg', '.png', '.bmp', '.gif', '.tif', '.tiff', '.webp', '.heic', '.heif'}


def convert(source, target, size, square):
    with Image.open(source) as im:
        im = ImageOps.exif_transpose(im).convert('L')
        if square:
            im = ImageOps.fit(im, (size, size), method=Image.LANCZOS)
        else:
            im.thumbnail((size, size), Image.LANCZOS)
        # No EXIF written: the picture is already upright.
        im.save(target, 'JPEG', quality=92, progressive=False, optimize=True)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('source', type=Path, help='a photo or a folder of photos')
    p.add_argument('target', type=Path, help='output folder, e.g. the card\'s /photos')
    p.add_argument('--size', type=int, default=800, help='longest side in pixels (default 800)')
    p.add_argument('--square', action='store_true', help='crop to a square of --size')
    a = p.parse_args()
    files = [a.source] if a.source.is_file() else sorted(f for f in a.source.rglob('*') if f.suffix.lower() in EXTENSIONS)
    a.target.mkdir(parents=True, exist_ok=True)
    done = 0
    for f in files:
        out = a.target / (f.stem + '.jpg')
        try:
            convert(f, out, a.size, a.square)
            done += 1
            print(f'{f.name} -> {out.name}')
        except Exception as error:  # keep going past one bad file
            print(f'skipped {f.name}: {error}', file=sys.stderr)
    print(f'{done} of {len(files)} photos written to {a.target}')


if __name__ == '__main__':
    main()
