//! Photos: the crop and tone chosen here, then the board's own steps (decode, auto levels and
//! sharpening, error diffusion), so the preview is the picture the board will show.

use crate::panel::{srgb_to_linear, Panel, PANEL};
use std::path::Path;

const PIXELS: usize = PANEL * PANEL;
/// Working copies are kept at most this size: plenty for a 200 pixel crop, quick to recompute.
const WORK_MAX: u32 = 2400;

pub struct Photo {
    pub gray: Vec<u8>, // upright, 0 black .. 255 white
    pub width: usize,
    pub height: usize,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Fit {
    Fill,
    Whole,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct PhotoSettings {
    pub fit: Fit,
    pub zoom: f32,
    pub offset: [f32; 2], // window centre offset from the picture centre, in picture pixels
    pub white_bars: bool,
    pub brightness: f32,
    pub contrast: f32,
    pub gamma: f32,
}

impl Default for PhotoSettings {
    fn default() -> Self {
        PhotoSettings { fit: Fit::Fill, zoom: 1.0, offset: [0.0; 2], white_bars: true, brightness: 0.0, contrast: 0.0, gamma: 1.1 }
    }
}

pub fn load(path: &Path) -> Result<Photo, String> {
    use image::ImageDecoder;
    let reader = image::ImageReader::open(path).map_err(|e| e.to_string())?.with_guessed_format().map_err(|e| e.to_string())?;
    let mut decoder = reader.into_decoder().map_err(|e| e.to_string())?;
    let orientation = decoder.orientation().unwrap_or(image::metadata::Orientation::NoTransforms);
    let mut img = image::DynamicImage::from_decoder(decoder).map_err(|e| e.to_string())?;
    img.apply_orientation(orientation);
    if img.width().max(img.height()) > WORK_MAX {
        img = img.resize(WORK_MAX, WORK_MAX, image::imageops::FilterType::Triangle);
    }
    // Transparent parts show white, as on paper.
    let rgba = img.to_rgba8();
    let gray = rgba
        .pixels()
        .map(|p| {
            let [r, g, b, a] = p.0.map(|c| c as f32);
            let y = 0.299 * r + 0.587 * g + 0.114 * b;
            (y * a / 255.0 + 255.0 * (1.0 - a / 255.0)).round() as u8
        })
        .collect();
    Ok(Photo { gray, width: rgba.width() as usize, height: rgba.height() as usize })
}

impl Photo {
    pub fn rotate(&mut self) {
        let (w, h) = (self.width, self.height);
        let mut out = vec![0; w * h];
        for y in 0..h {
            for x in 0..w {
                out[x * h + (h - 1 - y)] = self.gray[y * w + x]; // a quarter turn clockwise
            }
        }
        self.gray = out;
        (self.width, self.height) = (h, w);
    }

    /// The part of the picture the panel shows: (left, top, size), in picture pixels. It can reach
    /// past the edges, which become bars.
    pub fn window(&self, s: &PhotoSettings) -> (f32, f32, f32) {
        let (w, h) = (self.width as f32, self.height as f32);
        let base = if s.fit == Fit::Fill { w.min(h) } else { w.max(h) };
        let size = base / s.zoom.max(1.0);
        (w / 2.0 + s.offset[0] - size / 2.0, h / 2.0 + s.offset[1] - size / 2.0, size)
    }

    /// Keeps the window over the picture: inside it when it is smaller, around it when larger.
    pub fn clamp(&self, s: &mut PhotoSettings) {
        let (_, _, size) = self.window(s);
        for (i, len) in [self.width as f32, self.height as f32].into_iter().enumerate() {
            let room = (len - size).abs() / 2.0;
            s.offset[i] = s.offset[i].clamp(-room, room);
        }
    }

    /// The 200x200 picture to save: the window, box filtered, with the tone settings applied.
    pub fn compose(&self, s: &PhotoSettings) -> Vec<u8> {
        let (left, top, size) = self.window(s);
        let step = size / PANEL as f32;
        let bar = if s.white_bars { 255 } else { 0 };
        let tone = tone_table(s);
        let mut out = vec![bar; PIXELS];
        for y in 0..PANEL {
            let v0 = top + y as f32 * step;
            let (a0, a1) = span(v0, v0 + step, self.height);
            if a0 >= a1 {
                continue;
            }
            for x in 0..PANEL {
                let u0 = left + x as f32 * step;
                let (b0, b1) = span(u0, u0 + step, self.width);
                if b0 >= b1 {
                    continue;
                }
                let mut sum = 0u32;
                for v in a0..a1 {
                    let row = &self.gray[v * self.width..];
                    sum += row[b0..b1].iter().map(|&p| p as u32).sum::<u32>();
                }
                let n = ((a1 - a0) * (b1 - b0)) as u32;
                out[y * PANEL + x] = tone[((sum + n / 2) / n) as usize];
            }
        }
        out
    }
}

/// Source pixels a panel pixel covers; nearest one when it is smaller than a pixel.
fn span(from: f32, to: f32, len: usize) -> (usize, usize) {
    if to <= 0.0 || from >= len as f32 {
        return (0, 0);
    }
    let a = from.max(0.0).floor() as usize;
    let b = (to.ceil() as usize).min(len).max(a + 1);
    (a, b)
}

fn tone_table(s: &PhotoSettings) -> [u8; 256] {
    std::array::from_fn(|i| {
        let mut v = (i as f32 / 255.0 + s.brightness).clamp(0.0, 1.0);
        v = v.powf(1.0 / s.gamma);
        if s.contrast > 0.0 {
            let k = s.contrast * 4.0;
            let sig = |x: f32| 1.0 / (1.0 + (-k * (x - 0.5)).exp());
            v = (sig(v) - sig(0.0)) / (sig(1.0) - sig(0.0));
        } else if s.contrast < 0.0 {
            v = 0.5 + (v - 0.5) * (1.0 + s.contrast);
        }
        (v.clamp(0.0, 1.0) * 255.0).round() as u8
    })
}

/// A grayscale baseline JPEG, which the board decodes itself.
pub fn encode_jpeg(gray: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    image::codecs::jpeg::JpegEncoder::new_with_quality(&mut out, 95)
        .encode(gray, PANEL as u32, PANEL as u32, image::ExtendedColorType::L8)
        .expect("encoding to memory");
    out
}

/// The picture the board shows for this JPEG: one reflectance (0 black .. 1 white) per pixel.
pub fn board_view(jpeg: &[u8], gray_mode: bool, solid: bool, panel: &Panel) -> Vec<f32> {
    let mut g = image::load_from_memory(jpeg).map(|i| i.to_luma8().into_raw()).unwrap_or_else(|_| vec![255; PIXELS]);
    g.resize(PIXELS, 255);
    enhance(&mut g);
    if gray_mode {
        let levels = [1.0, panel.light, panel.dark, 0.0]; // the board's codes: 0 white .. 3 black
        diffuse(&g, &levels, !solid).into_iter().map(|c| levels[c as usize]).collect()
    } else {
        diffuse(&g, &[0.0, 1.0], !solid).into_iter().map(|c| c as f32).collect()
    }
}

/// The board's image_enhance: stretch the levels (0.5 % may clip at each end), then sharpen.
pub fn enhance(g: &mut [u8]) {
    let mut histogram = [0usize; 256];
    for &v in g.iter() {
        histogram[v as usize] += 1;
    }
    let cut = PIXELS / 200;
    let (mut lo, mut hi, mut acc) = (0usize, 255usize, 0usize);
    while lo < 255 {
        acc += histogram[lo];
        if acc > cut {
            break;
        }
        lo += 1;
    }
    acc = 0;
    while hi > 0 {
        acc += histogram[hi];
        if acc > cut {
            break;
        }
        hi -= 1;
    }
    for v in g.iter_mut() {
        let mut m = *v as i32;
        if hi > lo + 24 {
            m = (m - lo as i32) * 255 / (hi - lo) as i32;
        }
        *v = m.clamp(0, 255) as u8;
    }
    let copy = g.to_vec();
    for y in 1..PANEL - 1 {
        for x in 1..PANEL - 1 {
            let mut sum = 0i32;
            for dy in 0..3 {
                for dx in 0..3 {
                    sum += copy[(y + dy - 1) * PANEL + x + dx - 1] as i32;
                }
            }
            let v = copy[y * PANEL + x] as i32;
            g[y * PANEL + x] = (v + (v * 9 - sum) * 6 / 90).clamp(0, 255) as u8;
        }
    }
}

/// The board's serpentine Floyd-Steinberg in linear reflectance; returns an index into `levels`.
/// Without `spread` there is no diffusion: every pixel takes the nearest level, so only solid colors remain.
pub fn diffuse(gray: &[u8], levels: &[f32], spread: bool) -> Vec<u8> {
    let linear: Vec<f32> = (0..256).map(|v| srgb_to_linear(v as f32 / 255.0)).collect();
    let mut rows = [[0f32; PANEL + 2]; 2];
    let mut codes = vec![0u8; PIXELS];
    for y in 0..PANEL {
        let (c, n) = (y & 1, 1 - (y & 1));
        rows[n] = [0.0; PANEL + 2];
        let right = y & 1 == 0;
        for i in 0..PANEL {
            let x = if right { i } else { PANEL - 1 - i };
            let v = (linear[gray[y * PANEL + x] as usize] + rows[c][x + 1]).clamp(-0.5, 1.5);
            let mut best = 0;
            for k in 1..levels.len() {
                if (v - levels[k]).abs() < (v - levels[best]).abs() {
                    best = k;
                }
            }
            codes[y * PANEL + x] = best as u8;
            if !spread {
                continue;
            }
            let e = v - levels[best];
            let (ahead, behind) = if right { (x + 2, x) } else { (x, x + 2) };
            rows[c][ahead] += e * 7.0 / 16.0;
            rows[n][behind] += e * 3.0 / 16.0;
            rows[n][x + 1] += e * 5.0 / 16.0;
            rows[n][ahead] += e * 1.0 / 16.0;
        }
    }
    codes
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn diffusion_keeps_the_average() {
        let flat = vec![128u8; PIXELS];
        let want = srgb_to_linear(128.0 / 255.0);
        let bw = diffuse(&flat, &[0.0, 1.0], true);
        let mean = bw.iter().map(|&c| c as f32).sum::<f32>() / PIXELS as f32;
        assert!((mean - want).abs() < 0.01, "{mean} vs {want}");
        let levels = [1.0, 0.42, 0.12, 0.0];
        let mean = diffuse(&flat, &levels, true).iter().map(|&c| levels[c as usize]).sum::<f32>() / PIXELS as f32;
        assert!((mean - want).abs() < 0.01, "{mean} vs {want}");
    }

    #[test]
    fn without_spreading_every_pixel_takes_the_nearest_shade() {
        let gradient: Vec<u8> = (0..PIXELS).map(|i| (i % PANEL * 255 / (PANEL - 1)) as u8).collect();
        let levels = [1.0, 0.42, 0.12, 0.0];
        let solid = diffuse(&gradient, &levels, false);
        // The same column gives the same shade in every row: no pattern, only bands.
        for row in solid.chunks(PANEL) {
            assert_eq!(row, &solid[..PANEL]);
        }
        assert!(solid.iter().all(|&c| c < 4));
        assert!(solid[..PANEL].windows(2).all(|w| w[0] >= w[1]), "darker toward the right, never back");
    }

    #[test]
    fn enhance_stretches_a_flat_range() {
        let mut g: Vec<u8> = (0..PIXELS).map(|i| 100 + (i % PANEL) as u8 / 4).collect();
        enhance(&mut g);
        assert!(*g.iter().min().unwrap() < 5 && *g.iter().max().unwrap() > 250);
    }

    #[test]
    fn crop_and_bars() {
        let wide = Photo { gray: (0..600 * 300).map(|i| ((i % 600) * 255 / 599) as u8).collect(), width: 600, height: 300 };
        let mut s = PhotoSettings { gamma: 1.0, ..Default::default() };
        let fill = wide.compose(&s);
        assert!((55..75).contains(&fill[0]) && (180..200).contains(&fill[199]), "{} {}", fill[0], fill[199]); // the middle half of the ramp
        s.fit = Fit::Whole;
        let whole = wide.compose(&s);
        assert!(whole[100 * PANEL] < 5 && whole[100 * PANEL + 199] > 250 && whole[10 * PANEL + 100] == 255 && whole[190 * PANEL + 100] == 255);
        s.offset = [1000.0, 0.0];
        wide.clamp(&mut s);
        assert_eq!(s.offset, [0.0, 0.0]);
        let mut tall = Photo { gray: vec![0; 2 * 3], width: 2, height: 3 };
        tall.gray[1] = 255; // top right
        tall.rotate();
        assert_eq!((tall.width, tall.height, tall.gray[3 + 2]), (3, 2, 255)); // bottom right
    }
}

/// Dark and light gray candidates (reflectance) the calibration photo compares against black and
/// white dot mixes; the same rows as `video_convert.py --calibrate`.
pub const CALIBRATION_DARK: [f32; 5] = [0.05, 0.09, 0.13, 0.18, 0.24];
pub const CALIBRATION_LIGHT: [f32; 5] = [0.30, 0.37, 0.45, 0.53, 0.62];

const DIGITS: [&str; 10] = [
    "111101101101111", "010110010010111", "111001111100111", "111001111001111", "101101111001001",
    "111100111001111", "111100111101111", "111001001001001", "111101111101111", "111101111001111",
];

/// The gray value whose reflectance the board's dither treats as exactly that panel gray, so a flat
/// patch of it becomes that one shade.
fn gray_for(reflectance: f32) -> u8 {
    (0..=255u8).min_by(|&a, &b| {
        let d = |v: u8| (srgb_to_linear(v as f32 / 255.0) - reflectance).abs();
        d(a).total_cmp(&d(b))
    }).unwrap()
}

/// What each pixel of the calibration photo should end up as on the panel: 0 white, 1 light gray,
/// 2 dark gray, 3 black (the board's codes), or 255 where it does not matter (edges the board's
/// sharpening touches, and the digits).
pub struct Calibration {
    pub gray: Vec<u8>,
    pub expect: Vec<u8>,
    /// The whole plan in the panel's own shades, for the exact PNG.
    pub shades: Vec<u8>,
}

/// A 200x200 photo for measuring the panel's grays. Ten numbered rows, twice: on a white background
/// (left) and on a black one (right), because a gray looks different beside black than beside white.
/// Each row has a flat panel gray (rows 1-5 dark gray, 6-10 light gray) next to a black and white
/// dot mix of known reflectance. The row whose two parts look alike gives the gray's value. Along the
/// bottom: black, dark gray, light gray and white, for measuring from a photo of the screen.
pub fn calibration(panel: &Panel) -> Calibration {
    let mut gray = vec![255u8; PIXELS];
    let mut expect = vec![255u8; PIXELS];
    let mut shades = vec![255u8; PIXELS];
    let bayer = [[0, 32, 8, 40, 2, 34, 10, 42], [48, 16, 56, 24, 50, 18, 58, 26], [12, 44, 4, 36, 14, 46, 6, 38], [60, 28, 52, 20, 62, 30, 54, 22],
                 [3, 35, 11, 43, 1, 33, 9, 41], [51, 19, 59, 27, 49, 17, 57, 25], [15, 47, 7, 39, 13, 45, 5, 37], [63, 31, 55, 23, 61, 29, 53, 21]];
    let mut put = |x: usize, y: usize, code: u8, inner: bool, gray: &mut Vec<u8>| {
        let value = match code {
            0 => 255,
            1 => gray_for(panel.light),
            2 => gray_for(panel.dark),
            _ => 0,
        };
        gray[y * PANEL + x] = value;
        expect[y * PANEL + x] = if inner { code } else { 255 };
        shades[y * PANEL + x] = (3 - code) * 85;
    };
    const ROW: usize = 18;
    for half in 0..2 {
        let (x0, ground) = (half * 100, if half == 0 { 0u8 } else { 3u8 });
        for y in 0..180 {
            for x in x0..x0 + 100 {
                put(x, y, ground, false, &mut gray);
            }
        }
        for row in 0..10 {
            let (y0, dark) = (row * ROW + 1, row < 5);
            let fraction = if dark { CALIBRATION_DARK[row] } else { CALIBRATION_LIGHT[row - 5] };
            let shade = if dark { 2 } else { 1 };
            for y in y0..y0 + ROW - 2 {
                let inner_y = y > y0 && y < y0 + ROW - 3;
                for x in x0 + 14..x0 + 54 {
                    put(x, y, shade, inner_y && x > x0 + 14 && x < x0 + 53, &mut gray);
                }
                for x in x0 + 56..x0 + 98 {
                    let on = fraction * 64.0 > bayer[y % 8][x % 8] as f32 + 0.5;
                    put(x, y, if on { 0 } else { 3 }, inner_y && x > x0 + 56 && x < x0 + 97, &mut gray);
                }
            }
            // The row number, in the colour opposite the background.
            let ink = if half == 0 { 3 } else { 0 };
            for (k, d) in (row + 1).to_string().bytes().enumerate() {
                for (i, c) in DIGITS[(d - b'0') as usize].bytes().enumerate() {
                    if c == b'1' {
                        put(x0 + 2 + k * 5 + i % 3, y0 + 5 + i / 3, ink, false, &mut gray);
                    }
                }
            }
        }
    }
    // The four shades, side by side.
    for y in 182..200 {
        for x in 0..PANEL {
            let code = 3 - (x / 50) as u8;
            let inner = y > 183 && y < 198 && x % 50 > 2 && x % 50 < 47;
            put(x, y, code, inner, &mut gray);
        }
    }
    Calibration { gray, expect, shades }
}

/// The calibration photo as the JPEG to put in /photos; quality 100, so the dot mixes survive.
pub fn calibration_jpeg(panel: &Panel) -> Vec<u8> {
    let mut out = Vec::new();
    image::codecs::jpeg::JpegEncoder::new_with_quality(&mut out, 100)
        .encode(&calibration(panel).gray, PANEL as u32, PANEL as u32, image::ExtendedColorType::L8)
        .expect("encoding to memory");
    out
}

/// The calibration photo as an exact PNG: the board shows its four shades as they are.
pub fn calibration_png(panel: &Panel) -> Vec<u8> {
    encode_exact_png(&calibration(panel).shades)
}

/// What the board shows for a JPEG, in the panel's own shades as an exact PNG stores them: 0 black,
/// 85 dark gray, 170 light gray, 255 white (black and white only, when not in four-gray mode).
pub fn board_shades(jpeg: &[u8], gray_mode: bool, solid: bool, panel: &Panel) -> Vec<u8> {
    let mut g = image::load_from_memory(jpeg).map(|i| i.to_luma8().into_raw()).unwrap_or_else(|_| vec![255; PIXELS]);
    g.resize(PIXELS, 255);
    enhance(&mut g);
    if gray_mode {
        diffuse(&g, &[1.0, panel.light, panel.dark, 0.0], !solid).into_iter().map(|c| (3 - c) * 85).collect()
    } else {
        diffuse(&g, &[0.0, 1.0], !solid).into_iter().map(|c| c * 255).collect()
    }
}

/// A 200x200 gray PNG of the panel's shades: 1 bit a pixel when it is only black and white, else 2.
/// The board recognises it and shows it pixel for pixel, in the mode its shades need.
pub fn encode_exact_png(shades: &[u8]) -> Vec<u8> {
    let bw = shades.iter().all(|&v| v == 0 || v == 255);
    let depth = if bw { 1 } else { 2 };
    let per_byte = 8 / depth;
    let mut data = Vec::with_capacity(PIXELS / per_byte);
    for row in shades.chunks(PANEL) {
        for group in row.chunks(per_byte) {
            let mut byte = 0u8;
            for (i, &v) in group.iter().enumerate() {
                let level = (v as usize + 42) / 85; // 0 black .. 3 white
                let sample = if bw { (level >= 2) as u8 } else { level as u8 };
                byte |= sample << (8 - depth * (i + 1));
            }
            data.push(byte);
        }
    }
    let mut out = Vec::new();
    let mut encoder = png::Encoder::new(&mut out, PANEL as u32, PANEL as u32);
    encoder.set_color(png::ColorType::Grayscale);
    encoder.set_depth(if bw { png::BitDepth::One } else { png::BitDepth::Two });
    encoder.set_compression(png::Compression::High);
    let mut writer = encoder.write_header().expect("writing to memory");
    writer.write_image_data(&data).expect("writing to memory");
    writer.finish().expect("writing to memory");
    out
}

/// The board's codes for a JPEG: 0 white .. 3 black, as board_view picks them in four-gray mode.
pub fn board_codes(jpeg: &[u8], panel: &Panel) -> Vec<u8> {
    let mut g = image::load_from_memory(jpeg).map(|i| i.to_luma8().into_raw()).unwrap_or_else(|_| vec![255; PIXELS]);
    g.resize(PIXELS, 255);
    enhance(&mut g);
    diffuse(&g, &[1.0, panel.light, panel.dark, 0.0], true)
}

#[cfg(test)]
mod calibration_tests {
    use super::*;

    /// The board stretches, sharpens and dithers every photo: the patches must come through as
    /// exactly the intended shades, and the mixes as exactly the intended black and white dots.
    #[test]
    fn calibration_survives_the_board() {
        let panel = Panel::default();
        let c = calibration(&panel);
        let codes = board_codes(&calibration_jpeg(&panel), &panel);
        let (mut checked, mut wrong) = (0, 0);
        for i in 0..PIXELS {
            if c.expect[i] != 255 {
                checked += 1;
                if codes[i] != c.expect[i] {
                    wrong += 1;
                }
            }
        }
        assert!(checked > 20_000, "{checked}");
        assert!(wrong * 1000 <= checked, "{wrong} of {checked} pixels changed");
    }

    /// The exact PNG decodes back to the same shades, at the smallest bit depth that holds them.
    #[test]
    fn exact_png_round_trips() {
        let panel = Panel::default();
        let c = calibration(&panel);
        let png = calibration_png(&panel);
        let back = image::load_from_memory(&png).unwrap().to_luma8().into_raw();
        assert_eq!(back, c.shades);
        assert_eq!(png[24], 2, "bit depth");
        let bw: Vec<u8> = (0..PIXELS).map(|i| if (i / 7) % 2 == 0 { 0 } else { 255 }).collect();
        let png = encode_exact_png(&bw);
        assert_eq!(png[24], 1, "bit depth");
        assert_eq!(image::load_from_memory(&png).unwrap().to_luma8().into_raw(), bw);
    }
}
