# InkFrame

A photo frame and video player for the **Waveshare ESP32-S3-Touch-ePaper-1.54 V2**. It shows photos from the SD card and goes into deep sleep while a photo is on screen, so it lasts a long time on battery. It also plays videos with sound. You control it with the board's two buttons and its touch screen.

It is built on the [esp32-ws154](https://github.com/kuslota/esp32-ws154) display, audio and power components. The video player and converter come from [InkBoy](https://github.com/kuslota/InkBoy).

> [!WARNING]
> Videos drive the panel up to 30 times a second with the driver's fast waveforms, as InkBoy does for games. That wears an e-paper panel faster than normal use. Photos use the panel's own stock refresh.

## Build and flash

You need ESP-IDF 5.5 or newer (built and tested against 6.1).

```sh
git clone --recursive https://github.com/anibarro/InkFrame.git
cd InkFrame
idf.py set-target esp32s3
idf.py -p COM4 flash monitor
```

If you cloned without `--recursive`, run `git submodule update --init` first.

## The SD card

Use a FAT32 card with two folders:

| Folder | What goes in it |
| --- | --- |
| `/photos` | JPEG and PNG files (`.jpg`, `.jpeg`, `.png`), shown in name order. A 200×200 PNG made only of black, dark gray, light gray and white (0, 85, 170, 255) is shown pixel for pixel, in four grays or black and white as its shades need; InkFrame Studio saves one beside each JPEG, and when `name.png` and `name.jpg` are both there only the PNG is shown |
| `/videos` | `.ibv` files made by `tools/video_convert.py` (see [docs/video.md](docs/video.md)) |

The board decodes baseline JPEGs itself, at any size and the right way up (it reads the EXIF orientation). Progressive JPEGs, and formats like PNG or HEIC, need converting first. The prep script does that, and it also makes photos open faster:

```sh
python3 tools/photo_prep.py ~/Pictures/holiday /path/to/sdcard/photos
```

For a preview of how each photo and video will look on the panel, with cropping and tone controls, use the desktop converter in [tools/studio](tools/studio/README.md).

## Using it

### Photo frame

A photo stays on screen with the board in deep sleep. Pressing a button wakes it:

| Action | Buttons | Touch |
| --- | --- | --- |
| Next photo | BOOT | Tap the right half, or swipe left |
| Previous photo | PWR | Tap the left half, or swipe right |
| Open the menu | Both buttons together, or hold PWR | Long press |

Pressing BOOT or PWR while the board is asleep also steps to the next or previous photo. After the **AWAKE** time with no input (20 seconds by default), the board goes back to sleep and the photo stays on screen.

With **SLIDESHOW** turned on, the board wakes up by itself at that interval, shows the next photo, and goes straight back to sleep.

### Menus

BOOT moves down and PWR selects. Holding BOOT moves up, and pressing both buttons goes back. On the touch screen, tap an item to select it, swipe up or down to change page, and long-press or tap the title to go back.

The **Home** menu has these items:

- **PHOTO FRAME**: goes back to the photo that was last shown.
- **PHOTOS**: pick a photo from a list.
- **VIDEOS**: pick a video to play.
- **SETTINGS**: see the table below.
- **TURN OFF**: shows "OFF" and sleeps with no slideshow until you press a button.

If you leave the Home menu idle, the board turns back into a photo frame and goes to sleep.

### Video controls

| Action | Buttons | Touch |
| --- | --- | --- |
| Pause or resume | BOOT | Tap the middle |
| Ahead 10 s | PWR (hold to repeat) | Tap the right third |
| Back 10 s | Hold BOOT | Tap the left third |
| Ahead or back 60 s | | Swipe left or right |
| Stop | Both buttons | Long press |

### Settings

| Setting | Values | Notes |
| --- | --- | --- |
| SLIDESHOW | OFF, 1, 5, 15, 30 min, 1, 3, 12, 24 h | How often the board wakes up by itself to show the next photo. |
| PHOTOS | BLACK+WHITE, 4 GRAYS | Black and white uses the panel's stock refresh and gives the cleanest picture. 4 GRAYS uses the driver's grayscale mode and shows smoother tones. |
| FIT | FILL SCREEN, WHOLE PHOTO | FILL SCREEN crops the photo to the square screen. WHOLE PHOTO shows all of it, with white bars. |
| AWAKE | 10 to 120 s | How long the board stays awake after the last input. |
| TOUCH WAKE | OFF, ON | With this on, a touch wakes the board too. The touch chip stays powered during sleep, which uses more battery. |
| VIDEO | 4 GRAYS, DITHERED | How 2-bit videos are shown. |
| SOUND | OFF, 1 to 5 | Video sound level, 6 dB a step; 3 by default. OFF leaves the sound chip powered down. |
| TOUCH TEST | | Shows where taps land, to check the touch orientation. |

Settings are saved in flash.

## Touch orientation

The touch panel reports coordinates in its own orientation. Open **SETTINGS > TOUCH TEST** and tap near each corner. If the cross does not appear under your finger, change the options in `idf.py menuconfig` under **InkFrame** (swap X/Y, mirror X, mirror Y) and flash again.

## Power

- While a photo is shown, the ESP32-S3 is in deep sleep, the panel supply and codec are off, and only the battery latch is held. The e-paper keeps the picture with no power.
- The board wakes on BOOT (GPIO0), PWR (GPIO18), touch INT (GPIO21, only with TOUCH WAKE on), and the slideshow timer.
- The photo that was on screen is remembered in RTC memory across deep sleep.

## Development

```sh
tools/run_tests.sh
```

This runs the host tests: the photo pipeline is checked against Pillow, and the `.ibv` reader and the real video player code run with address and thread sanitizers. It also runs the driver's panel safety check. You need `cc`, Python 3 with numpy and Pillow, and ffmpeg.

| Path | Purpose |
| --- | --- |
| `main/app.c` | Wake handling, photo frame loop, Home and Settings menus |
| `main/board.c` | Battery latch, rails, I2C, touch supply, deep sleep and wake sources |
| `main/image.c` | JPEG decode, EXIF orientation, scaling, tone and dithering (no ESP-IDF dependencies, so it is host-tested) |
| `main/photo.c` | Puts a photo from the card on the panel |
| `main/video_player.c`, `main/video_format.c` | `.ibv` streaming with sound, from InkBoy |
| `main/input.c`, `main/touch.c` | Buttons (click, hold, both) and FT6336 touch (tap, hold, swipe) |
| `main/screen.c`, `main/ui.c`, `main/draw.c` | Panel presenter, menus, 5×7 font |
| `components/esp32-ws154` | Display driver, audio and power (submodule) |
| `components/tjpgd` | TJpgDec R0.03, with grayscale output clipped to 0..255 (it wrapped around at hard edges) |
| `tools/` | Video converter, photo prep, host tests |
