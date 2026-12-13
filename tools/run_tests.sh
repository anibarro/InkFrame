#!/bin/sh
# Host tests: needs cc, python3 with numpy and Pillow, and ffmpeg for the converter's end-to-end checks.
set -e
cd "$(dirname "$0")"
python3 test_image.py
python3 test_png.py
python3 test_video_format.py
python3 test_video_convert.py
python3 test_video_pipeline.py
python3 test_quickshare.py
python3 ../components/esp32-ws154/tools/check_safety.py --scan ../main
