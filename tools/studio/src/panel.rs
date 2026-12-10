//! The panel and the files the board reads: sizes, the .ibv container, and how a picture on the
//! panel looks on a PC screen.

pub const PANEL: usize = 200;
pub const AUDIO_RATE: u32 = 31_250; // the board's audio clock, from its 40 MHz crystal
pub const MAX_FPS: u32 = 30; // the display driver takes a new image every 33.3 ms
pub const GRAY_MAX_HEIGHT: usize = 180; // the pinned grayscale planner keeps at most 200x180 of 2-bit source
pub const HEADER_BYTES: usize = 512;
const SECTOR: usize = 512;

/// Reflectance of the panel's two grays between black (0) and white (1), and how lightness maps to
/// reflectance. The defaults are the board firmware's; measure your panel with
/// `python tools/video_convert.py --calibrate`.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Panel {
    pub dark: f32,
    pub light: f32,
    pub gamma: f32,
}

impl Default for Panel {
    fn default() -> Self {
        Panel { dark: 0.12, light: 0.42, gamma: 2.2 }
    }
}

pub fn srgb_to_linear(c: f32) -> f32 {
    if c <= 0.04045 { c / 12.92 } else { ((c + 0.055) / 1.055).powf(2.4) }
}

pub fn linear_to_srgb(c: f32) -> f32 {
    let c = c.clamp(0.0, 1.0);
    if c <= 0.003_130_8 { c * 12.92 } else { 1.055 * c.powf(1.0 / 2.4) - 0.055 }
}

/// What the panel looks like under room light: the "white" is a light warm gray and the "black" a
/// dark gray. Shades in between mix the two in linear light, by their reflectance.
pub struct Look {
    paper: [f32; 3],
    ink: [f32; 3],
}

impl Look {
    pub fn panel() -> Self {
        let lin = |rgb: [u8; 3]| rgb.map(|c| srgb_to_linear(c as f32 / 255.0));
        Look { paper: lin([214, 211, 200]), ink: lin([36, 36, 40]) }
    }

    pub fn rgb(&self, reflectance: f32) -> [u8; 3] {
        let r = reflectance.clamp(0.0, 1.0);
        std::array::from_fn(|i| (linear_to_srgb(self.ink[i] + (self.paper[i] - self.ink[i]) * r) * 255.0).round() as u8)
    }
}

/// Packs a frame of level indices (0 = black .. white) the way the board reads it.
pub fn pack(levels: &[u8], bits: u8) -> Vec<u8> {
    if bits == 1 {
        // Panel rows: MSB leftmost, 1 = white.
        levels.chunks(8).map(|c| c.iter().enumerate().fold(0u8, |b, (i, &l)| b | (((l != 0) as u8) << (7 - i)))).collect()
    } else {
        // Four pixels a byte, leftmost in the low bits; 0 = white .. 3 = black.
        levels.chunks(4).map(|c| c.iter().enumerate().fold(0u8, |b, (i, &l)| b | ((3 - l) << (2 * i)))).collect()
    }
}

/// Writes an .ibv file: a 512-byte header, then one sector-aligned chunk per frame holding the
/// frame and that frame's share of the sound.
pub struct Writer {
    file: std::io::BufWriter<std::fs::File>,
    bits: u8,
    height: usize,
    fps: u32,
    audio: bool,
    pub frame_bytes: usize,
    pub audio_max: usize,
    audio_offset: usize,
    pub chunk_bytes: usize,
    title: Vec<u8>,
    pub frames: u32,
}

impl Writer {
    pub fn create(path: &std::path::Path, bits: u8, height: usize, fps: u32, audio: bool, title: &str) -> std::io::Result<Self> {
        use std::io::Write;
        let mut file = std::io::BufWriter::with_capacity(1 << 20, std::fs::File::create(path)?);
        file.write_all(&[0; HEADER_BYTES])?;
        let frame_bytes = PANEL * height * bits as usize / 8;
        let audio_max = if audio { (AUDIO_RATE as usize).div_ceil(fps as usize) + 1 } else { 0 };
        // Samples start 4-byte aligned in the chunk, so the board can use them in place.
        let audio_offset = 4 + frame_bytes.div_ceil(4) * 4;
        let chunk_bytes = (audio_offset + 2 * audio_max).div_ceil(SECTOR) * SECTOR;
        let mut title = title.as_bytes().to_vec();
        title.truncate(31);
        while !title.is_empty() && std::str::from_utf8(&title).is_err() {
            title.pop(); // do not cut a character in half
        }
        Ok(Writer { file, bits, height, fps, audio, frame_bytes, audio_max, audio_offset, chunk_bytes, title, frames: 0 })
    }

    /// Audio samples that belong to frame n, so the running total never drifts from the clock.
    pub fn samples_for(&self, n: u32) -> usize {
        let at = |n: u32| (n as f64 * AUDIO_RATE as f64 / self.fps as f64).round() as usize;
        at(n + 1) - at(n)
    }

    pub fn add(&mut self, frame: &[u8], samples: &[i16]) -> std::io::Result<()> {
        use std::io::Write;
        assert!(frame.len() == self.frame_bytes && samples.len() <= self.audio_max);
        let mut chunk = vec![0u8; self.chunk_bytes];
        chunk[..2].copy_from_slice(&(samples.len() as u16).to_le_bytes());
        chunk[4..4 + frame.len()].copy_from_slice(frame);
        for (i, s) in samples.iter().enumerate() {
            chunk[self.audio_offset + 2 * i..][..2].copy_from_slice(&s.to_le_bytes());
        }
        self.file.write_all(&chunk)?;
        self.frames += 1;
        Ok(())
    }

    pub fn finish(mut self) -> std::io::Result<()> {
        use std::io::{Seek, Write};
        let mut h = Vec::with_capacity(HEADER_BYTES);
        h.extend_from_slice(b"IBV1");
        h.extend_from_slice(&(HEADER_BYTES as u16).to_le_bytes());
        h.extend_from_slice(&[self.bits, 0]);
        for v in [PANEL as u16, self.height as u16, self.fps as u16, 1] {
            h.extend_from_slice(&v.to_le_bytes());
        }
        for v in [self.frames, if self.audio { AUDIO_RATE } else { 0 }, self.chunk_bytes as u32] {
            h.extend_from_slice(&v.to_le_bytes());
        }
        h.extend_from_slice(&(self.audio_max as u16).to_le_bytes());
        h.extend_from_slice(&(if self.audio { self.audio_offset as u16 } else { 0 }).to_le_bytes());
        let mut title = [0u8; 32];
        title[..self.title.len()].copy_from_slice(&self.title);
        h.extend_from_slice(&title);
        h.resize(HEADER_BYTES, 0);
        self.file.flush()?;
        self.file.seek(std::io::SeekFrom::Start(0))?;
        self.file.write_all(&h)?;
        self.file.flush()?;
        self.file.get_ref().sync_all()
    }

    pub fn bytes(&self) -> u64 {
        HEADER_BYTES as u64 + self.frames as u64 * self.chunk_bytes as u64
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn packing_matches_the_board() {
        assert_eq!(pack(&[1, 0, 0, 0, 0, 0, 0, 1], 1), [0x81]);
        // Black, dark gray, light gray, white: shades 3, 2, 1, 0 from the low bits up.
        assert_eq!(pack(&[0, 1, 2, 3], 2), [0b00_01_10_11]);
    }

    #[test]
    fn header_and_chunks() {
        let path = std::env::temp_dir().join("inkframe-studio-test.ibv");
        let mut w = Writer::create(&path, 2, 112, 30, true, "clip").unwrap();
        assert_eq!((w.frame_bytes, w.audio_max, w.chunk_bytes), (5600, 1043, 8192));
        let total: usize = (0..30).map(|n| w.samples_for(n)).sum();
        assert_eq!(total, AUDIO_RATE as usize);
        for n in 0..3 {
            let count = w.samples_for(n);
            w.add(&vec![n as u8; 5600], &vec![7; count]).unwrap();
        }
        w.finish().unwrap();
        let d = std::fs::read(&path).unwrap();
        std::fs::remove_file(&path).ok();
        assert_eq!(d.len(), 512 + 3 * 8192);
        assert_eq!(&d[..4], b"IBV1");
        assert_eq!(u32::from_le_bytes(d[16..20].try_into().unwrap()), 3);
        assert_eq!(&d[32..36], b"clip");
        assert_eq!(d[512 + 4], 0);
        assert_eq!(u16::from_le_bytes(d[512..514].try_into().unwrap()), 1042);
    }
}
