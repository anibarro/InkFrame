"""Compile and run a C test against the real sources and the driver module's host fakes."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE_FAKES = ROOT / 'components/esp32-ws154/tests/host_fakes'
MODULE = ROOT / 'components/esp32-ws154/components'
INCLUDES = [ROOT / 'main', MODULE / 'ssd1681_fast/include', MODULE / 'epd_fast', MODULE / 'epd_fast/include',
            MODULE / 'game_audio/include', MODULE / 'ws154_pins/include', MODULE / 'ws154_power/include',
            ROOT / 'components/tjpgd', MODULE_FAKES]
LIBRARY_FAKES = ['host_heap.c', 'host_log.c']


def module_path(name):
    return next(d / name for d in (ROOT / 'main', MODULE / 'epd_fast') if (d / name).exists())


def run(test_source, modules=(), optimize='-O1', scenarios=((),)):
    """Build test_source with the named main/ or epd_fast/ sources, then run it once per scenario."""
    with tempfile.TemporaryDirectory(prefix='host-test-') as directory:
        work = Path(directory)
        (work / 'test.c').write_text(test_source)
        sources = [work / 'test.c', *(module_path(m) for m in modules), *(MODULE_FAKES / f for f in LIBRARY_FAKES)]
        compile_ = subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', optimize,
                                   *[f'-I{p}' for p in INCLUDES], *map(str, sources), '-o', str(work / 'test'), '-lm'])
        if compile_.returncode:
            sys.exit('host test failed to compile')
        for arguments in scenarios:
            result = subprocess.run([str(work / 'test'), *arguments], timeout=120,
                                    env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
            if result.returncode:
                sys.exit(f'host test {" ".join(arguments) or "run"} failed ({result.returncode})')
