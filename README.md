# InkFrame

A photo frame and video player for the **Waveshare ESP32-S3-Touch-ePaper-1.54 V2**. It shows photos from the SD card and goes into deep sleep while a photo is on screen, so it lasts a long time on battery. It also plays videos with sound. You control it with the board's two buttons and its touch screen.

It is built on the [esp32-ws154](https://github.com/kuslota/esp32-ws154) display, audio and power components. The video player and converter come from [InkBoy](https://github.com/kuslota/InkBoy).

> [!WARNING]
> Videos drive the panel up to 30 times a second with the driver's fast waveforms, as InkBoy does for games. That wears an e-paper panel faster than normal use. Photos use the panel's own stock refresh.

## Download

Ready-made builds are on the [Releases](https://github.com/anibarro/InkFrame/releases) page, made automatically by GitHub for each release:

- `inkframe-firmware.bin`: the whole firmware in one file. Write it at address 0 with `python -m esptool --chip esp32s3 write_flash 0x0 inkframe-firmware.bin`, or without installing anything use [esptool-js](https://espressif.github.io/esptool-js/) (add the file at 0x0 and press Program).
- InkFrame Studio for Windows, macOS (Apple Silicon and Intel) and Linux. The apps are not signed, so Windows SmartScreen and macOS ask you to confirm the first time you open one.

Every push to `main` also builds the firmware on GitHub, and the `.bin` is kept as an artifact of that run.

## Build and flash

To build it yourself you need ESP-IDF 5.5 or newer (built and tested against 6.1).

```sh
git clone --recursive https://github.com/anibarro/InkFrame.git
cd InkFrame
idf.py set-target esp32s3
idf.py -p COM4 flash monitor
```

If you cloned without `--recursive`, run `git submodule update --init` first.

## The SD card

Use a FAT32 card with an **MBR** partition table and two folders. The board can't read cards that use a GPT partition table, even when they are FAT32 (the log then says `failed to mount card (13)`), and Windows sometimes formats cards that way. To check, open Disk Management and look at the card's disk **Properties > Volumes > Partition style**. To make a card MBR + FAT32 (this erases it), run PowerShell as administrator, find its number with `Get-Disk` (the USB disk with the card's size), and with N as that number:

```
Clear-Disk N -RemoveData -RemoveOEM -Confirm:$false
Set-Disk N -PartitionStyle MBR
New-Partition -DiskNumber N -UseMaximumSize -MbrType FAT32 -AssignDriveLetter | Format-Volume -FileSystem FAT32 -NewFileSystemLabel INKFRAME
```

Windows only offers FAT32 for cards up to 32 GB; bigger cards need a third-party FAT32 formatter.

The folders:

| Folder | What goes in it |
| --- | --- |
| `/photos` | JPEG and PNG files (`.jpg`, `.jpeg`, `.png`), shown in name order. A 200×200 PNG made only of black, dark gray, light gray and white (0, 85, 170, 255) is shown pixel for pixel, in four grays or black and white as its shades need; InkFrame Studio saves one beside each JPEG, and when `name.png` and `name.jpg` are both there only the PNG is shown |
| `/videos` | `.ibv` files made by `tools/video_convert.py` (see [docs/video.md](docs/video.md)) |

The board decodes JPEGs itself, baseline and progressive (WhatsApp saves its photos progressive), at any size and the right way up (it reads the EXIF orientation). Other formats like HEIC need converting first. The prep script does that, and it also makes photos open faster:

```sh
python3 tools/photo_prep.py ~/Pictures/holiday /path/to/sdcard/photos
```

For a preview of how each photo and video will look on the panel, with cropping and tone controls, use the desktop converter in [tools/studio](tools/studio/README.md). In four grays it can also dither or, with **No dither: solid colors only**, keep to flat shades.

## Using it

### Photo frame

A photo stays on screen with the board in deep sleep. Pressing a button wakes it:

| Action | Buttons | Touch |
| --- | --- | --- |
| Next photo | BOOT | Tap the right half, or swipe left |
| Previous photo | PWR | Tap the left half, or swipe right |
| Open the menu | Both buttons together, or hold PWR | Long press |

Pressing BOOT or PWR while the board is asleep also steps to the next or previous photo. After the **SLEEP** time with no input (20 seconds by default), the board goes back to sleep and the photo stays on screen. Pressing both buttons to wake it opens the menu.

With **SLIDES** turned on (photo frame page), the board wakes up by itself at that interval, shows the next photo, and goes straight back to sleep.

### Menus

Every screen has the same layout: a title bar, a list of big rows (about four at a time), and a button bar at the bottom. BOOT moves down and PWR selects. Holding BOOT moves up, and pressing both buttons goes back. On the touch screen, tap a row to pick it, swipe up or down to change page, and swipe right or long-press to go back. When a list has more than one page, the bottom bar also has up and down arrow buttons next to **< BACK**.

<img src="docs/screenshots/home.png" width="240" alt="Home menu"> <img src="docs/screenshots/photo-frame.png" width="240" alt="Photo frame page"> <img src="docs/screenshots/frame-photos.png" width="240" alt="Choosing the photos in the frame">

The **Home** menu has these items:

- **PHOTO FRAME**: opens the photo frame page (see below).
- **PHOTOS**: pick one photo from a list to show it. The first row, **RECEIVE**, takes photos from a phone (see below).
- **VIDEOS**: pick a video to play.
- **SETTINGS**: see the table below.
- **TURN OFF**: the dashed button at the bottom. On battery it cuts the power completely, so nothing is drawn and the board uses no current; hold PWR for about 2 seconds to turn it on again. On USB power the board cannot cut itself off, so it sleeps with no slideshow until you press a button. The clock may lose its time while the board is off.

The title bar of the Home menu shows the battery charge and the time. On USB without a battery the charge shown is the charger's, not a battery's.

If you leave the Home menu idle, the board turns back into a photo frame and goes to sleep.

### Receiving photos from a phone

**PHOTOS > RECEIVE** makes the board a Quick Share target for Android phones, with or without a Wi-Fi network.

While the RECEIVE screen is open the board shows up as **InkFrame** in the phone's **Share > Quick Share** sheet. Pick it, check that the 4-digit PIN on the board matches the phone's, and the photos are saved into `/photos` (a name that is already taken gets ` (2)` added). JPEG and PNG files are kept; other files in the same share are skipped, and a share with none is refused. Leaving the screen (BACK, any button, a long touch, or five idle minutes) turns the radios off again; the photos list then opens on the last photo received.

- **No network needed.** The board advertises itself over Bluetooth LE, the phone sets the transfer up over Bluetooth, and then the board opens a Wi-Fi hotspot of its own (a fresh name and password each time) and hands its details to the phone, which joins it by itself and sends the photos over Wi-Fi. Nothing to join by hand on either side; the hotspot closes when the phone is done. If the phone cannot join it, the photos come over Bluetooth, slowly.
- **Home Wi-Fi, optional.** With a `wifi.txt` at the root of the SD card the board also joins that network, and phones on it find the board there too:

```
ssid=Your network
password=Its password
```

(Two plain lines, the network name and then the password, work too.) The ESP32-S3 only does 2.4 GHz Wi-Fi.

**Windows PCs** can send only over the home Wi-Fi: Quick Share for Windows can't send over Bluetooth LE, and with no shared network it falls back to classic Bluetooth, which the ESP32-S3 doesn't have. When a PC tries anyway, the board shows `PC: NEEDS THE SAME WI-FI`.

This is Google's Quick Share protocol, written for the board from [NearDrop's protocol notes](https://github.com/grishka/NearDrop/blob/master/PROTOCOL.md) and, for Bluetooth and the move to Wi-Fi, from [rquickshare's BLE receiver notes](https://github.com/martinalderson/rquickshare/blob/feat/ble-receiver-connect-back/docs/BLE_RECEIVER_DISCOVERY.md); nothing goes through Google's servers. It accepts any phone nearby while the screen is open, without asking.

The **photo frame page** has **SHOW PHOTOS** (shows the frame's photo and goes to sleep right away), **SLIDES** (how often the sleeping frame wakes up by itself to show the next photo: OFF, 1, 5, 15, 30 min, 1, 3, 12, 24 h), **PHOTOS** (how many photos are in the frame, for example 12/20) and **STATUS BAR**. With STATUS BAR on, a thin bar with the battery charge and the time is drawn along the top of each photo. Tapping PHOTOS opens a list where each photo has a switch, plus **ALL IN** and **ALL OUT**. Photos you take out are not shown by the frame, its slideshow or the next/previous taps; the PHOTOS list on the Home menu still shows all of them. The photos taken out are saved by name in `inkframe.txt` at the root of the SD card, so the choice stays with the card. New photos are in the frame by default.

<img src="docs/screenshots/set-time.png" width="240" alt="Set time screen">

### Video controls

| Action | Buttons | Touch |
| --- | --- | --- |
| Pause or resume | BOOT | Tap the middle |
| Ahead 10 s | PWR (hold to repeat) | Tap the right third |
| Back 10 s | Hold BOOT | Tap the left third |
| Ahead or back 60 s | | Swipe left or right |
| Stop | Both buttons | Long press |

### Settings

Settings has three pages: Picture, System and Tools.

<img src="docs/screenshots/settings-picture.png" width="240" alt="Settings, Picture page"> <img src="docs/screenshots/settings-system.png" width="240" alt="Settings, System page"> <img src="docs/screenshots/settings-tools.png" width="240" alt="Settings, Tools page">

Tap a setting to change it to the next value.

| Setting | Values | Notes |
| --- | --- | --- |
| PHOTO | B&W, GRAYS | GRAYS by default. B&W uses the panel's stock refresh and gives the cleanest picture. GRAYS uses the driver's grayscale mode and shows smoother tones. |
| FIT | FILL, WHOLE | FILL crops the photo to the square screen. WHOLE shows all of it, with white bars. |
| VIDEO | GRAYS, B&W | How 2-bit videos are shown: in four grays, or as a black and white dither pattern. |
| SOUND | OFF, 1 to 5 | Video sound level, 6 dB a step; 3 by default. The sound chip is powered only while a video with sound plays, whatever this is set to. |
| SLEEP | 10 to 120 s | How long the board waits with no input before it goes to sleep, on any screen. A playing video never times out; a paused one does. |
| TOUCH WAKE | switch | With this on, a touch wakes the board too. The touch chip stays powered during sleep, which uses more battery. |
| TIME | | Opens the Set Time screen for the board's clock chip (see below). |
| TOUCH TEST | | Shows where taps land, to check the touch orientation. Tap BACK to leave. |

The slideshow interval and the status bar are on the photo frame page. Settings are saved in flash.

**Set Time** shows the year, month, day, hour and minute as boxes with **−** and **+** buttons. Tap a box to pick it, then tap the buttons; swiping up or down changes it in bigger steps. With buttons, BOOT adds one, PWR moves to the next box and holding PWR saves. The clock is plain wall-clock time, with no time zones or daylight saving. The chip keeps the time only while a battery is connected, so with USB power alone it loses the time after power-off.

## Touch orientation

The touch panel reports coordinates in its own orientation. Open **SETTINGS > TOUCH TEST** and tap near each corner. If the cross does not appear under your finger, change the options in `idf.py menuconfig` under **InkFrame** (swap X/Y, mirror X, mirror Y) and flash again.

## Power

- While a photo is shown, the ESP32-S3 is in deep sleep, the panel supply and sound chip are off, and only the battery latch is held. The e-paper keeps the picture with no power.
- The sound chip is off from start-up and is powered only for the length of a video with sound.
- Wi-Fi and Bluetooth are enabled only while "receive" is active.
- **TURN OFF** releases the battery latch, so on battery the board is fully off (see above).
- The board wakes on BOOT (GPIO0), PWR (GPIO18), touch INT (GPIO21, only with TOUCH WAKE on), and the slideshow timer.
- The photo that was on screen is remembered in RTC memory across deep sleep.

## Development

```sh
tools/run_tests.sh
```

This runs the host tests: the photo pipeline is checked against Pillow, and the `.ibv` reader and the real video player code run with address and thread sanitizers. It also runs the driver's panel safety check. You need `cc`, Python 3 with numpy and Pillow, and ffmpeg.

`tools/test_quickshare.py` runs the Quick Share receiver against a simulated phone (handshake, PIN, encryption, files, rejection, a forged message, a cancelled transfer, and over a stand-in Bluetooth link: the weave socket, the move to the hotspot, staying on Bluetooth) and checks its mDNS packets and Bluetooth advertisement. It needs Python's `cryptography`, `dnspython` and `mmh3`, and mbedTLS 4 built for the PC: set `MBEDTLS_DIR` to its source and `MBEDTLS_BUILD` to its CMake build folder, otherwise it is skipped.

| Path | Purpose |
| --- | --- |
| `main/app.c` | Wake handling, photo frame loop, Home and Settings menus |
| `main/board.c` | Battery latch and power-off, rails, I2C, touch supply, sound chip power, deep sleep and wake sources |
| `main/clock.c`, `main/battery.c` | PCF85063 clock chip, and battery voltage and charge |
| `main/storage.c`, `main/settings.c` | SD card, the photo frame's excluded list, settings in flash |
| `main/image.c` | JPEG decode, EXIF orientation, scaling, tone and dithering (no ESP-IDF dependencies, so it is host-tested) |
| `main/photo.c` | Puts a photo from the card on the panel |
| `main/video_player.c`, `main/video_format.c` | `.ibv` streaming with sound, from InkBoy |
| `main/input.c`, `main/touch.c` | Buttons (click, hold, both) and FT6336 touch (tap, hold, swipe) |
| `main/screen.c`, `main/ui.c`, `main/draw.c` | Panel presenter, menus, 5×7 font |
| `main/receive.c`, `main/receive_screen.c` | PHOTOS > RECEIVE: Bluetooth, our hotspot, the home Wi-Fi from `wifi.txt` and mDNS, one Quick Share phone at a time, saving to `/photos` |
| `main/qs_ble.c` | Bluetooth LE (NimBLE): the Quick Share receiver advertisement and GATT socket |
| `main/qs_proto.c`, `main/qs_weave.c`, `main/qs_mdns.c`, `main/pb.c` | Quick Share receiver protocol (UKEY2, secure messages, payloads, the move to a hotspot), the Bluetooth weave socket and advertisement, its mDNS records, and a tiny protobuf reader/writer (no ESP-IDF dependencies, so host-tested) |
| `components/esp32-ws154` | Display driver, audio and power (submodule) |
| `components/tjpgd` | TJpgDec R0.03, with grayscale output clipped to 0..255 (it wrapped around at hard edges) |
| `tools/` | Video converter, photo prep, host tests, and the InkFrame Studio converter |
| `.github/workflows` | Builds the firmware, and builds Studio and publishes a release when a `studio-v*` tag is pushed |
