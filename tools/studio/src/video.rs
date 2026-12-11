//! Videos: the same pipeline as tools/video_convert.py. ffmpeg decodes, scales and denoises; the
//! frames are then tone mapped and dithered onto the panel's levels here, and written as .ibv.

use crate::panel::{pack, Panel, Writer, AUDIO_RATE, GRAY_MAX_HEIGHT, PANEL};
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};

const MOTION: f32 = 0.08; // reflectance change that counts as real motion, not noise

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Dither {
    Bayer4,
    Bayer8,
    /// No pattern at all: every pixel takes the nearest panel level.
    None,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct VideoSettings {
    pub bits: u8,
    pub fill: bool,
    pub fps: u32,
    pub start: f64,
    pub length: Option<f64>,
    pub auto_levels: f32,
    pub max_gain: f32,
    pub brightness: f32,
    pub gamma: f32,
    pub contrast: f32,
    pub sharpen: f32,
    pub denoise: f32,
    pub stability: f32,
    pub dither: Dither,
    pub sound: bool,
    pub normalize: bool,
    pub volume: f32,
}

impl Default for VideoSettings {
    fn default() -> Self {
        VideoSettings {
            bits: 2,
            fill: false,
            fps: 30,
            start: 0.0,
            length: None,
            auto_levels: 0.85,
            max_gain: 3.0,
            brightness: 0.0,
            gamma: 1.15,
            contrast: 0.35,
            sharpen: 0.4,
            denoise: 3.0,
            stability: 0.12,
            dither: Dither::Bayer4,
            sound: true,
            normalize: true,
            volume: 1.0,
        }
    }
}

// Fixed in the Python converter too.
const CLIP_DARK: f32 = 1.0;
const CLIP_BRIGHT: f32 = 1.0;
const LEVEL_SMOOTHING: f32 = 0.6;
const SCENE_CUT: f32 = 0.18;
const SHARPEN_RADIUS: usize = 1;
const HIGHPASS: u32 = 120;

/// ffmpeg and ffprobe: on the PATH, or where winget puts them (a shell opened before the install
/// does not have them on its PATH yet).
pub fn tool(name: &str) -> Option<PathBuf> {
    let exe = format!("{name}{}", std::env::consts::EXE_SUFFIX);
    let mut dirs: Vec<PathBuf> = std::env::var_os("PATH").map(|p| std::env::split_paths(&p).collect()).unwrap_or_default();
    if let Some(local) = std::env::var_os("LOCALAPPDATA") {
        let winget = PathBuf::from(local).join("Microsoft").join("WinGet");
        dirs.push(winget.join("Links"));
        if let Ok(packages) = std::fs::read_dir(winget.join("Packages")) {
            for p in packages.flatten().filter(|p| p.file_name().to_string_lossy().contains("FFmpeg")) {
                if let Ok(inner) = std::fs::read_dir(p.path()) {
                    dirs.extend(inner.flatten().map(|d| d.path().join("bin")));
                }
            }
        }
    }
    dirs.into_iter().map(|d| d.join(&exe)).find(|p| p.is_file())
}

fn command(name: &str) -> Result<Command, String> {
    let path = tool(name).ok_or_else(|| format!("{name} not found. Install it with: winget install Gyan.FFmpeg"))?;
    #[allow(unused_mut)]
    let mut c = Command::new(path);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        c.creation_flags(0x0800_0000); // no console window
    }
    Ok(c)
}

#[derive(Clone, Debug)]
pub struct Source {
    pub width: f64,
    pub height: f64,
    pub audio: bool,
    pub duration: f64,
}

pub fn probe(path: &Path) -> Result<Source, String> {
    let out = command("ffprobe")?
        .args(["-v", "error", "-show_streams", "-show_format", "-of", "json"])
        .arg(path)
        .stdin(Stdio::null())
        .output()
        .map_err(|e| e.to_string())?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
    }
    let info: serde_json::Value = serde_json::from_slice(&out.stdout).map_err(|e| e.to_string())?;
    let streams = info["streams"].as_array().cloned().unwrap_or_default();
    let video = streams.iter().find(|s| s["codec_type"] == "video").ok_or("no video in this file")?;
    let audio = streams.iter().any(|s| s["codec_type"] == "audio");
    let (mut num, mut den) = (1.0, 1.0);
    if let Some((a, b)) = video["sample_aspect_ratio"].as_str().and_then(|s| s.split_once(':')) {
        if let (Ok(a), Ok(b)) = (a.parse::<f64>(), b.parse::<f64>()) {
            if a > 0.0 && b > 0.0 {
                (num, den) = (a, b);
            }
        }
    }
    let mut width = video["width"].as_f64().unwrap_or(0.0) * num / den;
    let mut height = video["height"].as_f64().unwrap_or(0.0);
    let rotation = video["side_data_list"]
        .as_array()
        .and_then(|l| l.iter().find_map(|s| s["rotation"].as_i64().or_else(|| s["rotation"].as_str()?.parse().ok())))
        .unwrap_or(0);
    if rotation.abs() % 180 == 90 {
        (width, height) = (height, width);
    }
    if width <= 0.0 || height <= 0.0 {
        return Err("the video has no picture size".into());
    }
    let duration = info["format"]["duration"].as_str().and_then(|d| d.parse().ok()).unwrap_or(0.0);
    Ok(Source { width, height, audio, duration })
}

/// Frame height (always PANEL wide), the ffmpeg scale filter, and the columns of real picture
/// (pillar-box bars do not count toward auto levels and stay black).
pub fn geometry(src: &Source, s: &VideoSettings) -> (usize, String, Option<Vec<bool>>) {
    let max_h = if s.bits == 2 { GRAY_MAX_HEIGHT } else { PANEL };
    if s.fill {
        let f = format!("scale={PANEL}:{max_h}:force_original_aspect_ratio=increase:flags=lanczos,crop={PANEL}:{max_h},setsar=1");
        return (max_h, f, None);
    }
    let scale = (PANEL as f64 / src.width).min(max_h as f64 / src.height);
    let even = |v: f64, max: usize| ((v.round() as usize).clamp(2, max)) / 2 * 2;
    let (w, h) = (even(src.width * scale, PANEL), even(src.height * scale, max_h));
    let f = format!("scale={w}:{h}:flags=lanczos,setsar=1,pad={PANEL}:{h}:({PANEL}-iw)/2:0:black");
    // As the Python converter: the active width before rounding to even.
    let active_w = (src.width * scale).round() as usize;
    let active = (active_w < PANEL).then(|| {
        let x0 = (PANEL - active_w) / 2;
        (0..PANEL).map(|x| x >= x0 && x < x0 + active_w).collect()
    });
    (h, f, active)
}

fn cut_args(start: f64, length: Option<f64>) -> Vec<String> {
    let mut a = Vec::new();
    if start > 0.0 {
        a.extend(["-ss".into(), format!("{start}")]);
    }
    if let Some(l) = length {
        a.extend(["-t".into(), format!("{l}")]);
    }
    a
}

/// Scaled, denoised gray frames (0..1) from ffmpeg.
pub struct Frames {
    child: Child,
    pub height: usize,
}

impl Frames {
    pub fn open(path: &Path, src: &Source, s: &VideoSettings, start: f64, length: Option<f64>) -> Result<(Self, Option<Vec<bool>>), String> {
        let (height, scale, active) = geometry(src, s);
        let mut filters = vec![format!("fps={}", s.fps), scale];
        if s.denoise > 0.0 {
            let d = s.denoise;
            filters.push(format!("hqdn3d={d}:{}:{}:{}", d * 0.75, d * 1.5, d * 1.5));
        }
        filters.push("format=gray16le".into());
        let child = command("ffmpeg")?
            .args(["-v", "error"])
            .args(cut_args(start, length))
            .arg("-i")
            .arg(path)
            .args(["-an", "-sn", "-vf", &filters.join(","), "-f", "rawvideo", "-"])
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
            .map_err(|e| e.to_string())?;
        Ok((Frames { child, height }, active))
    }

    pub fn next(&mut self) -> Option<Vec<f32>> {
        let mut raw = vec![0u8; PANEL * self.height * 2];
        self.child.stdout.as_mut()?.read_exact(&mut raw).ok()?;
        Some(raw.chunks_exact(2).map(|b| u16::from_le_bytes([b[0], b[1]]) as f32 / 65535.0).collect())
    }
}

impl Drop for Frames {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

struct Sound {
    child: Child,
}

impl Sound {
    fn open(path: &Path, s: &VideoSettings) -> Result<Self, String> {
        let mut af = format!("highpass=f={HIGHPASS}");
        if s.normalize {
            af += ",dynaudnorm=f=250:g=15:p=0.9";
        }
        if s.volume != 1.0 {
            af += &format!(",volume={}", s.volume);
        }
        let child = command("ffmpeg")?
            .args(["-v", "error"])
            .args(cut_args(s.start, s.length))
            .arg("-i")
            .arg(path)
            .args(["-vn", "-sn", "-ac", "1", "-ar", &AUDIO_RATE.to_string(), "-af", &af, "-f", "s16le", "-"])
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
            .map_err(|e| e.to_string())?;
        Ok(Sound { child })
    }

    /// Exactly `count` samples; silence once the sound has ended.
    fn take(&mut self, count: usize) -> Vec<i16> {
        let mut raw = vec![0u8; count * 2];
        let mut got = 0;
        if let Some(out) = self.child.stdout.as_mut() {
            while got < raw.len() {
                match out.read(&mut raw[got..]) {
                    Ok(0) | Err(_) => break,
                    Ok(n) => got += n,
                }
            }
        }
        raw.chunks_exact(2).map(|b| i16::from_le_bytes([b[0], b[1]])).collect()
    }
}

impl Drop for Sound {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

/// numpy.percentile with linear interpolation.
fn percentile(sorted: &[f32], q: f32) -> f32 {
    let at = q / 100.0 * (sorted.len() - 1) as f32;
    let (i, f) = (at.floor() as usize, at.fract());
    let j = (i + 1).min(sorted.len() - 1);
    sorted[i] + (sorted[j] - sorted[i]) * f
}

/// Auto levels smoothed over time and reset on cuts, then gamma, contrast and sharpening.
pub struct ToneMapper {
    s: VideoSettings,
    levels: Option<(f32, f32)>,
    previous_small: Option<Vec<f32>>,
    alpha: f32,
}

impl ToneMapper {
    pub fn new(s: &VideoSettings) -> Self {
        let alpha = 1.0 - (-1.0 / (LEVEL_SMOOTHING * s.fps as f32).max(1e-3)).exp();
        ToneMapper { s: *s, levels: None, previous_small: None, alpha }
    }

    fn levels(&mut self, img: &[f32], height: usize, active: Option<&[bool]>) -> (f32, f32) {
        let s = &self.s;
        if s.auto_levels == 0.0 {
            return (0.0, 1.0);
        }
        let mut region: Vec<f32> = match active {
            Some(a) => img.iter().enumerate().filter(|(i, _)| a[i % PANEL]).map(|(_, &v)| v).collect(),
            None => img.to_vec(),
        };
        region.sort_by(f32::total_cmp);
        let (mut lo, mut hi) = (percentile(&region, CLIP_DARK), percentile(&region, 100.0 - CLIP_BRIGHT));
        // A gain cap keeps dark, low-contrast scenes from turning sensor noise into dither noise.
        let min_span = 1.0 / s.max_gain;
        if hi - lo < min_span {
            let mid = (lo + hi) / 2.0;
            (lo, hi) = ((mid - min_span / 2.0).max(0.0), (mid + min_span / 2.0).min(1.0));
            if hi - lo < min_span {
                (lo, hi) = if lo == 0.0 { (0.0, min_span) } else { (1.0 - min_span, 1.0) };
            }
        }
        let small: Vec<f32> = (0..height).step_by(8).flat_map(|y| (0..PANEL).step_by(8).map(move |x| img[y * PANEL + x])).collect();
        let cut = self.previous_small.as_ref().is_some_and(|p| {
            p.iter().zip(&small).map(|(a, b)| (a - b).abs()).sum::<f32>() / small.len() as f32 > SCENE_CUT
        });
        self.previous_small = Some(small);
        let (l, h) = match self.levels {
            Some((l, h)) if !cut => (l + self.alpha * (lo - l), h + self.alpha * (hi - h)),
            _ => (lo, hi),
        };
        self.levels = Some((l, h));
        // Blend toward the full range so auto levels never fully override the source grading.
        let k = s.auto_levels;
        (k * l, 1.0 - k * (1.0 - h))
    }

    pub fn apply(&mut self, img: &[f32], height: usize, active: Option<&[bool]>) -> Vec<f32> {
        let (lo, hi) = self.levels(img, height, active);
        let s = self.s;
        let k = s.contrast * 4.0;
        let sig = |x: f32| 1.0 / (1.0 + (-k * (x - 0.5)).exp());
        let (s0, s1) = (sig(0.0), sig(1.0));
        let mut v: Vec<f32> = img
            .iter()
            .map(|&x| {
                let mut v = ((x - lo) / (hi - lo).max(1e-4) + s.brightness).clamp(0.0, 1.0);
                v = v.powf(1.0 / s.gamma);
                if s.contrast > 0.0 {
                    v = (sig(v) - s0) / (s1 - s0);
                } else if s.contrast < 0.0 {
                    v = 0.5 + (v - 0.5) * (1.0 + s.contrast);
                }
                v
            })
            .collect();
        if s.sharpen != 0.0 {
            let blur = box_blur(&v, height, SHARPEN_RADIUS);
            for (p, b) in v.iter_mut().zip(blur) {
                *p += s.sharpen * (*p - b);
            }
        }
        v.iter_mut().for_each(|p| *p = p.clamp(0.0, 1.0));
        v
    }
}

/// A separable box blur done twice (close to Gaussian), edges clamped.
fn box_blur(img: &[f32], height: usize, r: usize) -> Vec<f32> {
    let mut out = img.to_vec();
    let n = (2 * r + 1) as f32;
    for _ in 0..2 {
        let src = out.clone();
        for y in 0..height {
            for x in 0..PANEL {
                let sum: f32 = (0..=2 * r).map(|i| src[y * PANEL + (x + i).saturating_sub(r).min(PANEL - 1)]).sum();
                out[y * PANEL + x] = sum / n;
            }
        }
        let src = out.clone();
        for y in 0..height {
            for x in 0..PANEL {
                let sum: f32 = (0..=2 * r).map(|i| src[(y + i).saturating_sub(r).min(height - 1) * PANEL + x]).sum();
                out[y * PANEL + x] = sum / n;
            }
        }
    }
    out
}

fn bayer(n: usize) -> Vec<f32> {
    let mut m = vec![0f32];
    let mut size = 1;
    while size < n {
        let mut next = vec![0f32; 4 * size * size];
        for y in 0..size {
            for x in 0..size {
                let v = 4.0 * m[y * size + x];
                next[y * 2 * size + x] = v;
                next[y * 2 * size + x + size] = v + 2.0;
                next[(y + size) * 2 * size + x] = v + 3.0;
                next[(y + size) * 2 * size + x + size] = v + 1.0;
            }
        }
        m = next;
        size *= 2;
    }
    m
}

/// Ordered dither onto the panel's levels in linear reflectance, with hysteresis over time: a pixel
/// near a threshold keeps its old dot unless the picture really changed there.
pub struct Quantizer {
    levels: Vec<f32>,
    thr: Vec<f32>,
    stability: f32,
    previous: Option<(Vec<u8>, Vec<f32>)>,
    gamma: f32,
}

impl Quantizer {
    pub fn new(s: &VideoSettings, panel: &Panel, height: usize) -> Self {
        let levels = if s.bits == 1 { vec![0.0, 1.0] } else { vec![0.0, panel.dark, panel.light, 1.0] };
        let thr = if s.dither == Dither::None {
            vec![0.5; height * PANEL]
        } else {
            let n = if s.dither == Dither::Bayer4 { 4 } else { 8 };
            let base = bayer(n);
            (0..height * PANEL).map(|i| (base[(i / PANEL % n) * n + i % PANEL % n] + 0.5) / (n * n) as f32).collect()
        };
        Quantizer { levels, thr, stability: s.stability, previous: None, gamma: panel.gamma }
    }

    /// Level index per pixel: 0 = black .. white.
    pub fn apply(&mut self, v: &[f32]) -> Vec<u8> {
        let lv = &self.levels;
        let mut out = vec![0u8; v.len()];
        let mut lin_all = vec![0f32; v.len()];
        for (i, &p) in v.iter().enumerate() {
            let lin = p.powf(self.gamma);
            lin_all[i] = lin;
            let k = (lv.iter().filter(|&&l| l <= lin).count() as isize - 1).clamp(0, lv.len() as isize - 2) as usize;
            let t = (lin - lv[k]) / (lv[k + 1] - lv[k]).max(1e-6);
            let mut thr = self.thr[i];
            if let Some((prev, prev_lin)) = &self.previous {
                if self.stability != 0.0 && (lin - prev_lin[i]).abs() < MOTION {
                    if prev[i] as usize == k + 1 {
                        thr -= self.stability;
                    } else if prev[i] as usize == k {
                        thr += self.stability;
                    }
                }
            }
            out[i] = (k + (t > thr) as usize) as u8;
        }
        self.previous = Some((out.clone(), lin_all));
        out
    }
}

/// One frame through the whole picture pipeline.
pub struct Pipeline {
    tone: ToneMapper,
    quant: Quantizer,
    height: usize,
    active: Option<Vec<bool>>,
}

impl Pipeline {
    pub fn new(s: &VideoSettings, panel: &Panel, height: usize, active: Option<Vec<bool>>) -> Self {
        Pipeline { tone: ToneMapper::new(s), quant: Quantizer::new(s, panel, height), height, active }
    }

    pub fn frame(&mut self, img: &[f32]) -> Vec<u8> {
        let v = self.tone.apply(img, self.height, self.active.as_deref());
        let mut q = self.quant.apply(&v);
        if let Some(a) = &self.active {
            for (i, p) in q.iter_mut().enumerate() {
                if !a[i % PANEL] {
                    *p = 0; // bars stay black and never drive
                }
            }
        }
        q
    }
}

/// What the board shows for a frame: reflectance per panel pixel, the frame centred, black around
/// it. `dither_grays`: the board's Settings > VIDEO shows a 2-bit file as a black and white pattern.
pub fn board_view(levels: &[u8], height: usize, bits: u8, panel: &Panel, dither_grays: bool) -> Vec<f32> {
    const BAYER: [[u8; 4]; 4] = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]];
    const THRESHOLDS: [u8; 4] = [0, 5, 11, 16];
    let top = (PANEL - height) / 2;
    let mut out = vec![0f32; PANEL * PANEL];
    for y in 0..height {
        for x in 0..PANEL {
            let l = levels[y * PANEL + x];
            out[(y + top) * PANEL + x] = if bits == 1 {
                l as f32
            } else if dither_grays {
                (BAYER[y & 3][x & 3] >= THRESHOLDS[3 - l as usize]) as u8 as f32
            } else {
                [0.0, panel.dark, panel.light, 1.0][l as usize]
            };
        }
    }
    out
}

/// A few seconds through the pipeline, for the preview: the scaled source and the panel levels.
pub struct Clip {
    pub height: usize,
    pub source: Vec<Vec<f32>>,
    pub active: Option<Vec<bool>>,
}

pub fn clip(path: &Path, src: &Source, s: &VideoSettings, at: f64, seconds: f64, cancel: &AtomicBool) -> Result<Clip, String> {
    let (mut frames, active) = Frames::open(path, src, s, at, Some(seconds))?;
    let mut source = Vec::new();
    while let Some(f) = frames.next() {
        if cancel.load(Ordering::Relaxed) {
            return Err("cancelled".into());
        }
        source.push(f);
    }
    if source.is_empty() {
        return Err("no frames at that time".into());
    }
    Ok(Clip { height: frames.height, source, active })
}

pub struct Converted {
    pub frames: u32,
    pub bytes: u64,
    pub churn: f32,
    pub audio: bool,
}

/// Converts the whole file (or the chosen part). `progress` gets seconds done.
pub fn convert(
    input: &Path,
    output: &Path,
    src: &Source,
    s: &VideoSettings,
    panel: &Panel,
    title: &str,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(f64),
) -> Result<Converted, String> {
    let (mut frames, active) = Frames::open(input, src, s, s.start, s.length)?;
    let audio = src.audio && s.sound;
    let mut sound = if audio { Some(Sound::open(input, s)?) } else { None };
    let height = frames.height;
    let mut pipe = Pipeline::new(s, panel, height, active);
    // Written beside the target first, so a cancelled or failed run leaves no broken file.
    let partial = output.with_extension("ibv.part");
    let mut out = Writer::create(&partial, s.bits, height, s.fps, audio, title).map_err(|e| e.to_string())?;
    let mut previous: Option<Vec<u8>> = None;
    let mut changed = 0u64;
    let result = (|| {
        while let Some(img) = frames.next() {
            if cancel.load(Ordering::Relaxed) {
                return Err("cancelled".to_string());
            }
            let q = pipe.frame(&img);
            if let Some(p) = &previous {
                changed += p.iter().zip(&q).filter(|(a, b)| a != b).count() as u64;
            }
            let samples = match sound.as_mut() {
                Some(snd) => snd.take(out.samples_for(out.frames)),
                None => Vec::new(),
            };
            out.add(&pack(&q, s.bits), &samples).map_err(|e| e.to_string())?;
            previous = Some(q);
            if out.bytes() > 0x7fff_ffff {
                return Err("over 2 GiB, which the board cannot play: convert a part, a lower frame rate, or black and white".into());
            }
            if out.frames % s.fps == 0 {
                progress(out.frames as f64 / s.fps as f64);
            }
        }
        if out.frames == 0 {
            return Err("no frames decoded".into());
        }
        Ok(())
    })();
    let frames_done = out.frames;
    let bytes = out.bytes();
    let finished = result.and_then(|_| out.finish().map_err(|e| e.to_string()));
    if let Err(e) = finished {
        let _ = std::fs::remove_file(&partial);
        return Err(e);
    }
    std::fs::rename(&partial, output).map_err(|e| e.to_string())?;
    let churn = changed as f32 / (frames_done.max(2) - 1) as f32 / (PANEL * height) as f32 * 100.0;
    Ok(Converted { frames: frames_done, bytes, churn, audio })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bayer_matches_numpy() {
        assert_eq!(bayer(4), [0., 8., 2., 10., 12., 4., 14., 6., 3., 11., 1., 9., 15., 7., 13., 5.]);
    }

    #[test]
    fn quantizer_mixes_by_reflectance() {
        let s = VideoSettings { stability: 0.0, ..Default::default() };
        let panel = Panel::default();
        let mut q = Quantizer::new(&s, &panel, 8);
        // Halfway in reflectance between the two grays: half the dots each.
        let lin = (0.12f32 + 0.42) / 2.0;
        let v = vec![lin.powf(1.0 / 2.2); 8 * PANEL];
        let out = q.apply(&v);
        let n1 = out.iter().filter(|&&l| l == 1).count();
        let n2 = out.iter().filter(|&&l| l == 2).count();
        assert_eq!(n1 + n2, out.len());
        assert!((n1 as i32 - n2 as i32).abs() <= (out.len() / 16) as i32, "{n1} {n2}");
    }

    #[test]
    fn no_dither_picks_the_nearest_level() {
        let s = VideoSettings { stability: 0.0, dither: Dither::None, ..Default::default() };
        let panel = Panel::default();
        let mut q = Quantizer::new(&s, &panel, 8);
        // Just under and over the middle of the two grays, in reflectance: all one gray, then all the other.
        let mid = (panel.dark + panel.light) / 2.0;
        let under = vec![(mid - 0.02).powf(1.0 / panel.gamma); 8 * PANEL];
        let over = vec![(mid + 0.02).powf(1.0 / panel.gamma); 8 * PANEL];
        assert!(q.apply(&under).iter().all(|&l| l == 1));
        assert!(q.apply(&over).iter().all(|&l| l == 2));
    }

    #[test]
    fn bars_and_geometry() {
        let s = VideoSettings::default();
        let wide = Source { width: 854.0, height: 480.0, audio: true, duration: 1.0 };
        let (h, f, active) = geometry(&wide, &s);
        assert_eq!((h, f.as_str()), (112, "scale=200:112:flags=lanczos,setsar=1,pad=200:112:(200-iw)/2:0:black"));
        assert!(active.is_none());
        let tall = Source { width: 480.0, height: 854.0, audio: false, duration: 1.0 };
        let (h, _, active) = geometry(&tall, &s);
        let a = active.unwrap();
        assert_eq!((h, a.iter().filter(|&&x| x).count()), (180, 101));
    }

    #[test]
    fn board_dither_of_grays() {
        let panel = Panel::default();
        let white = board_view(&[3; PANEL * 2], 2, 2, &panel, true);
        let black = board_view(&[0; PANEL * 2], 2, 2, &panel, true);
        assert!(white[99 * PANEL..101 * PANEL].iter().all(|&v| v == 1.0));
        assert!(black.iter().all(|&v| v == 0.0));
    }
}
