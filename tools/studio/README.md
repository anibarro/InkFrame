# InkFrame Studio

A desktop app that converts photos and videos for the InkFrame SD card and shows how each will look on the panel before you copy it.

- **Photos:** drag the picture to choose what the square screen shows, scroll to zoom, then set brightness, gamma and contrast. The preview runs the board's own steps (decoding, level stretch, sharpening, dithering), so it is the picture the board will draw. Choose whether your board is set to black and white or four grays (Settings › PHOTO). Photos are saved as 200×200 JPEGs in `/photos`, with an exact PNG of the panel's shades beside each one. **No dither: solid colors only** gives every pixel the nearest panel shade, with no mixed dots: cleaner, but gradients show as bands.
- **Videos:** pick a point in the video to preview six seconds of it, looped, as the panel will play it. Tone, dither and stability changes show at once. Choose the whole video or a part, the frame rate, four grays or black and white (with or without dither), and sound. Videos are saved as `.ibv` files in `/videos`. The output is the same as `tools/video_convert.py` with the same settings.
- **Card files:** open `.ibv` videos and `.ibi` photos, for example straight from the card, to play them as the board would: the picture follows the sound, and you can pause and skip with the buttons, the keyboard (space, left and right arrows) or by clicking the left, middle or right of the picture, like the board's touch controls. These are only played, not converted again.

Choose the SD card's top folder with **SD card**, then **Convert**. Files with the same name on the card are replaced.

The panel colours in the preview are an approximation: real e-paper paper is a light warm gray, its ink a dark gray, and video leaves faint ghosts the preview does not show. If your grays look different from the preview, measure them (see `docs/video.md`, "Measure your panel's grays") and set them under **Panel grays**.

## Build

You need [Rust](https://rustup.rs) 1.85 or newer, and [ffmpeg](https://ffmpeg.org) for videos (on Windows: `winget install Gyan.FFmpeg`).

```sh
cd tools/studio
cargo run --release
```

The program is then `target/release/inkframe-studio` (`.exe` on Windows). You can drop files or folders on it, or pass them as arguments.

It also works without the window:

```sh
inkframe-studio video movie.mp4 movie.ibv [fps] [bits]
inkframe-studio photo holiday.jpg holiday-card.jpg
inkframe-studio preview holiday-card.jpg preview.png [gray]
```

Tests: `cargo test`.
