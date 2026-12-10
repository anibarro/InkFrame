# Measuring the panel's grays

The panel's two grays are not halfway between black and white, and they differ from panel to panel. Photos and videos look best when the converter and the board know how light yours really are. `00-calibration.png` measures them.

1. Copy `00-calibration.png` to the card's `/photos` folder (or use **Panel grays › Put the calibration photo on the card** in InkFrame Studio).
2. Show it on the board. It is made of the panel's own four shades, so the board shows it pixel for pixel in four grays, whatever **Settings › PHOTOS** says.
3. Look at it from arm's length, in daylight or even room light. Each numbered row has a flat gray on the left and a pattern of black and white dots on the right. Rows 1 to 5 test the dark gray, rows 6 to 10 the light gray.
4. For the dark gray, find the row among 1 to 5 where both parts look the same brightness. Do the same for the light gray in rows 6 to 10. The left half shows the rows on white, the right half on black; use the left half if they differ.

| Row | 1 | 2 | 3 | 4 | 5 | | 6 | 7 | 8 | 9 | 10 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Value | 0.05 | 0.09 | 0.13 | 0.18 | 0.24 | | 0.30 | 0.37 | 0.45 | 0.53 | 0.62 |

Set the two values under **Panel grays** in InkFrame Studio, and as `--gray-levels D,L` for `tools/video_convert.py`. If no row matches, pick the closest two and use a value between them.

You can also photograph the screen straight on, without flash and without reflections. The strip along the bottom is black, dark gray, light gray and white, so the grays can be measured from the picture as well.

Both files are made by `inkframe-studio calibration 00-calibration.jpg`. `00-calibration.jpg` is the same picture for a board without PNG support; it has to go through the board's level stretch, sharpening and dithering, which leave all but 13 of its 24,304 measured pixels as planned. If both are on the card, the board shows only the PNG.
