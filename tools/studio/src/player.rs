//! Plays the files on the card: .ibv videos (with their sound) and .ibi photos, which are the same
//! container with a single frame.

use crate::panel::{HEADER_BYTES, PANEL};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

#[derive(Clone, Debug)]
pub struct Header {
    pub bits: u8,
    pub height: usize,
    pub fps: u32,
    pub frames: u32,
    pub audio_rate: u32,
    pub chunk_bytes: usize,
    pub audio_max: usize,
    pub audio_offset: usize,
    pub frame_bytes: usize,
    pub title: String,
    pub file_bytes: u64,
}

impl Header {
    pub fn seconds(&self) -> f64 {
        self.frames as f64 / self.fps.max(1) as f64
    }
}

/// Reads and checks the header the way the board does, so a file that opens here plays there.
pub fn open(path: &Path) -> Result<Header, String> {
    let mut f = File::open(path).map_err(|e| e.to_string())?;
    let file_bytes = f.metadata().map_err(|e| e.to_string())?.len();
    let mut d = [0u8; 64];
    f.read_exact(&mut d).map_err(|_| "too short to be an .ibv or .ibi file")?;
    let u16_at = |i: usize| u16::from_le_bytes([d[i], d[i + 1]]) as usize;
    let u32_at = |i: usize| u32::from_le_bytes(d[i..i + 4].try_into().unwrap());
    if &d[..4] != b"IBV1" {
        return Err("not an .ibv or .ibi file".into());
    }
    let title_bytes = &d[32..64];
    let h = Header {
        bits: d[6],
        height: u16_at(10),
        fps: u16_at(12) as u32,
        frames: u32_at(16),
        audio_rate: u32_at(20),
        chunk_bytes: u32_at(24) as usize,
        audio_max: u16_at(28),
        audio_offset: u16_at(30),
        frame_bytes: PANEL * u16_at(10) * d[6] as usize / 8,
        title: String::from_utf8_lossy(&title_bytes[..title_bytes.iter().position(|&b| b == 0).unwrap_or(32)]).into_owned(),
        file_bytes,
    };
    let ok = u16_at(4) == HEADER_BYTES
        && (h.bits == 1 || h.bits == 2)
        && u16_at(8) == PANEL
        && (1..=PANEL).contains(&h.height)
        && h.height % 2 == 0
        && (1..=30).contains(&h.fps)
        && h.frames > 0
        && 4 + h.frame_bytes <= h.chunk_bytes
        && (h.audio_rate == 0 || h.audio_offset >= 4 + h.frame_bytes && h.audio_offset + 2 * h.audio_max <= h.chunk_bytes)
        && HEADER_BYTES as u64 + h.frames as u64 * h.chunk_bytes as u64 <= file_bytes;
    if !ok {
        return Err("damaged or unsupported .ibv header".into());
    }
    Ok(h)
}

fn read_chunk(f: &mut File, h: &Header, k: u32) -> std::io::Result<Vec<u8>> {
    let mut chunk = vec![0u8; h.chunk_bytes];
    f.seek(SeekFrom::Start(HEADER_BYTES as u64 + k as u64 * h.chunk_bytes as u64))?;
    f.read_exact(&mut chunk)?;
    Ok(chunk)
}

/// Frame k as level indices (0 = black .. white), PANEL wide.
pub fn frame(f: &mut File, h: &Header, k: u32) -> std::io::Result<Vec<u8>> {
    let chunk = read_chunk(f, h, k)?;
    let data = &chunk[4..4 + h.frame_bytes];
    Ok(if h.bits == 1 {
        (0..PANEL * h.height).map(|i| data[i / 8] >> (7 - i % 8) & 1).collect()
    } else {
        (0..PANEL * h.height).map(|i| 3 - (data[i / 4] >> (i % 4 * 2) & 3)).collect()
    })
}

/// The sound from chunk `from` on, for rodio; counts the samples it has handed out.
struct Sound {
    file: File,
    h: Header,
    chunk: u32,
    buf: Vec<i16>,
    at: usize,
    played: Arc<AtomicU64>,
}

impl Iterator for Sound {
    type Item = f32;
    fn next(&mut self) -> Option<f32> {
        while self.at >= self.buf.len() {
            if self.chunk >= self.h.frames {
                return None;
            }
            let chunk = read_chunk(&mut self.file, &self.h, self.chunk).ok()?;
            let count = (u16::from_le_bytes([chunk[0], chunk[1]]) as usize).min(self.h.audio_max);
            self.buf = chunk[self.h.audio_offset..][..2 * count].chunks_exact(2).map(|b| i16::from_le_bytes([b[0], b[1]])).collect();
            self.at = 0;
            self.chunk += 1;
        }
        self.played.fetch_add(1, Ordering::Relaxed);
        self.at += 1;
        Some(self.buf[self.at - 1] as f32 / 32768.0)
    }
}

impl rodio::Source for Sound {
    fn current_span_len(&self) -> Option<usize> {
        None
    }
    fn channels(&self) -> rodio::ChannelCount {
        1
    }
    fn sample_rate(&self) -> rodio::SampleRate {
        self.h.audio_rate
    }
    fn total_duration(&self) -> Option<Duration> {
        None
    }
}

/// A card file being played. The sound, when there is some, is the clock the picture follows.
pub struct Player {
    pub path: std::path::PathBuf,
    pub h: Header,
    file: File,
    from: u32,
    started: Instant,
    paused: Option<u32>,
    played: Arc<AtomicU64>,
    sink: Option<rodio::Sink>,
    shown: Option<(u32, Vec<u8>)>,
}

impl Player {
    pub fn new(path: &Path, h: Header) -> Result<Self, String> {
        let file = File::open(path).map_err(|e| e.to_string())?;
        Ok(Player { path: path.to_path_buf(), h, file, from: 0, started: Instant::now(), paused: Some(0), played: Arc::default(), sink: None, shown: None })
    }

    pub fn position(&self) -> u32 {
        if let Some(p) = self.paused {
            return p;
        }
        let n = if self.sink.is_some() {
            self.played.load(Ordering::Relaxed) as f64 * self.h.fps as f64 / self.h.audio_rate as f64
        } else {
            self.started.elapsed().as_secs_f64() * self.h.fps as f64
        };
        (self.from as u64 + n as u64).min(self.h.frames as u64 - 1) as u32
    }

    pub fn playing(&self) -> bool {
        self.paused.is_none()
    }

    pub fn ended(&self) -> bool {
        self.playing() && self.position() + 1 >= self.h.frames
    }

    /// Plays from frame k, with sound when `mixer` is given and the file has some.
    pub fn play(&mut self, k: u32, mixer: Option<&rodio::mixer::Mixer>) {
        self.stop_sound();
        self.from = k.min(self.h.frames - 1);
        self.started = Instant::now();
        self.paused = None;
        self.played = Arc::default();
        if let (Some(mixer), true) = (mixer, self.h.audio_rate > 0) {
            if let Ok(file) = File::open(&self.path) {
                let sink = rodio::Sink::connect_new(mixer);
                sink.append(Sound { file, h: self.h.clone(), chunk: self.from, buf: Vec::new(), at: 0, played: self.played.clone() });
                self.sink = Some(sink);
            }
        }
    }

    pub fn pause(&mut self) {
        let p = self.position();
        self.stop_sound();
        self.paused = Some(p);
    }

    pub fn seek(&mut self, k: u32, mixer: Option<&rodio::mixer::Mixer>) {
        if self.playing() {
            self.play(k, mixer);
        } else {
            self.paused = Some(k.min(self.h.frames - 1));
        }
    }

    pub fn set_volume(&self, v: f32) {
        if let Some(s) = &self.sink {
            s.set_volume(v);
        }
    }

    fn stop_sound(&mut self) {
        if let Some(s) = self.sink.take() {
            s.stop();
        }
    }

    /// Level indices of frame k; the last one read is kept.
    pub fn frame(&mut self, k: u32) -> Result<&[u8], String> {
        if self.shown.as_ref().map(|s| s.0) != Some(k) {
            let levels = frame(&mut self.file, &self.h, k).map_err(|e| e.to_string())?;
            self.shown = Some((k, levels));
        }
        Ok(&self.shown.as_ref().unwrap().1)
    }
}

impl Drop for Player {
    fn drop(&mut self) {
        self.stop_sound();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::panel::{pack, Writer};

    #[test]
    fn reads_back_what_the_writer_wrote() {
        let path = std::env::temp_dir().join("inkframe-player-test.ibv");
        let mut w = Writer::create(&path, 2, 4, 10, true, "t").unwrap();
        for k in 0..3u8 {
            let levels: Vec<u8> = (0..PANEL * 4).map(|i| ((i + k as usize) % 4) as u8).collect();
            let n = w.samples_for(k as u32);
            w.add(&pack(&levels, 2), &vec![k as i16 * 100; n]).unwrap();
        }
        w.finish().unwrap();
        let h = open(&path).unwrap();
        assert_eq!((h.bits, h.height, h.fps, h.frames, h.title.as_str()), (2, 4, 10, 3, "t"));
        let mut f = File::open(&path).unwrap();
        let levels = frame(&mut f, &h, 2).unwrap();
        assert_eq!(&levels[..4], &[2, 3, 0, 1]);
        let played = Arc::new(AtomicU64::new(0));
        let sound: Vec<f32> = Sound { file: File::open(&path).unwrap(), h: h.clone(), chunk: 1, buf: vec![], at: 0, played: played.clone() }.collect();
        assert_eq!(sound.len(), 6250);
        assert_eq!(played.load(Ordering::Relaxed), 6250);
        assert!((sound[6249] - 200.0 / 32768.0).abs() < 1e-6);
        // Through rodio as the app plays it (a mixer at 48 kHz, no sound device), and the clock moves.
        let (mixer, mut out) = rodio::mixer::mixer(2, 48_000);
        let mut p = Player::new(&path, h.clone()).unwrap();
        p.play(1, Some(&mixer));
        let pulled: Vec<f32> = (&mut out).take(48_000 * 2 / 10 * 3).collect();
        assert!(pulled.iter().any(|&v| v > 0.005), "the sound reaches the mixer");
        assert!(p.position() >= 2, "the picture follows the sound");
        p.pause();
        assert!(!p.playing());
        drop(p);
        std::fs::write(&path, b"IBV1 nope").unwrap();
        assert!(open(&path).is_err());
        std::fs::remove_file(&path).ok();
    }
}
