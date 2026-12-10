# Third-party notices

InkFrame's own code is MIT-licensed (see `LICENSE`).

| Component | Location | License | Notes |
| --- | --- | --- | --- |
| esp32-ws154 (display driver, audio, power) | `components/esp32-ws154` (git submodule) | MIT, with Apache-2.0 esp_codec_dev and Waveshare waveform tables inside | See that repository's `THIRD_PARTY_NOTICES.md`. |
| TJpgDec R0.03 | `components/tjpgd/tjpgd.c`, `tjpgd.h` | ChaN's free license (kept in the file header) | Taken from Espressif's `esp_jpeg` copy (idf-extra-components). `tjpgdcnf.h` is InkFrame's own configuration. |
| Video player, `.ibv` format and converter | `main/video_player.c`, `main/video_format.*`, `tools/video_convert.py`, `tools/test_video_*.py` | MIT | Adapted from InkBoy (https://github.com/kuslota/InkBoy). |
