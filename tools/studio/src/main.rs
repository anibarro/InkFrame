//! InkFrame Studio: converts photos and videos for the InkFrame SD card, with a preview of how
//! each will look on the board's e-paper panel.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod panel;
mod photo;
mod player;
mod video;

use eframe::egui::{self, Color32, ColorImage, Pos2, Rect, Sense, Stroke, TextureHandle, TextureOptions, Vec2};
use panel::{Look, Panel, PANEL};
use photo::{Fit, Photo, PhotoSettings};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use video::{Source, VideoSettings};

const PHOTO_TYPES: &[&str] = &["jpg", "jpeg", "png", "bmp", "gif", "tif", "tiff", "webp"];
const VIDEO_TYPES: &[&str] = &["mp4", "mov", "m4v", "mkv", "avi", "webm", "mpg", "mpeg", "wmv", "flv", "3gp", "ts", "mts", "m2ts"];
const CARD_TYPES: &[&str] = &["ibv", "ibi"];
const CLIP_SECONDS: f64 = 6.0;

fn main() -> eframe::Result {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().is_some_and(|a| ["video", "photo", "preview", "calibration"].contains(&a.as_str())) {
        std::process::exit(match cli(&args) {
            Ok(()) => 0,
            Err(e) => {
                eprintln!("{e}");
                1
            }
        });
    }
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("InkFrame Studio")
            .with_inner_size([1280.0, 840.0])
            .with_min_inner_size([900.0, 600.0])
            .with_drag_and_drop(true),
        ..Default::default()
    };
    eframe::run_native("InkFrame Studio", options, Box::new(move |cc| {
        let mut app = App::new(&cc.egui_ctx);
        // Files or folders given on the command line, or dropped on the program's icon.
        for a in args.into_iter().map(PathBuf::from) {
            if a.is_dir() { app.add_folder(&a) } else { app.add(a) }
        }
        Ok(Box::new(app))
    }))
}

/// Scripted use with default settings, and for checking the output against the Python tools:
///   inkframe-studio video IN OUT.ibv [fps] [bits]
///   inkframe-studio photo IN OUT.jpg [gray]   (and OUT.png, exactly as the preview, four grays with gray)
///   inkframe-studio preview IN.jpg OUT.png [gray]   (what the board shows for a card photo)
///   inkframe-studio calibration OUT.jpg   (the gray calibration photo, and OUT.png exactly)
fn cli(args: &[String]) -> Result<(), String> {
    match args {
        [kind, input, output, rest @ ..] if kind == "video" => {
            let mut s = VideoSettings::default();
            if let Some(f) = rest.first() {
                s.fps = f.parse().map_err(|_| "fps must be a number")?;
            }
            if let Some(b) = rest.get(1) {
                s.bits = b.parse().map_err(|_| "bits must be 1 or 2")?;
                s.dither = if s.bits == 1 { video::Dither::Bayer8 } else { video::Dither::Bayer4 };
            }
            let input = Path::new(input);
            let src = video::probe(input)?;
            let r = video::convert(input, Path::new(output), &src, &s, &Panel::default(), &title_of(input), &AtomicBool::new(false), &mut |_| {})?;
            eprintln!("{} frames, {:.1} MB, pixels changing per frame {:.1}%", r.frames, r.bytes as f64 / 1e6, r.churn);
            Ok(())
        }
        [kind, input, output, rest @ ..] if kind == "photo" => {
            let p = photo::load(Path::new(input))?;
            let jpeg = photo::encode_jpeg(&p.compose(&PhotoSettings::default()));
            let png = photo::encode_exact_png(&photo::board_shades(&jpeg, rest.contains(&"gray".to_string()), rest.contains(&"solid".to_string()), &Panel::default()));
            std::fs::write(output, jpeg).and_then(|_| std::fs::write(Path::new(output).with_extension("png"), png)).map_err(|e| e.to_string())
        }
        [kind, input, output, rest @ ..] if kind == "preview" => {
            let jpeg = std::fs::read(input).map_err(|e| e.to_string())?;
            let view = photo::board_view(&jpeg, rest.contains(&"gray".to_string()), rest.contains(&"solid".to_string()), &Panel::default());
            let look = Look::panel();
            let rgb: Vec<u8> = view.iter().flat_map(|&r| look.rgb(r)).collect();
            let img = image::RgbImage::from_raw(PANEL as u32, PANEL as u32, rgb).unwrap();
            image::imageops::resize(&img, 600, 600, image::imageops::FilterType::Nearest).save(output).map_err(|e| e.to_string())
        }
        [kind, output] if kind == "calibration" => {
            std::fs::write(Path::new(output).with_extension("png"), photo::calibration_png(&Panel::default())).map_err(|e| e.to_string())?;
            let panel = Panel::default();
            let jpeg = photo::calibration_jpeg(&panel);
            let c = photo::calibration(&panel);
            let codes = photo::board_codes(&jpeg, &panel);
            let checked = c.expect.iter().filter(|&&e| e != 255).count();
            let wrong = c.expect.iter().zip(&codes).filter(|(&e, &k)| e != 255 && e != k).count();
            eprintln!("{wrong} of {checked} measured pixels differ from the plan after the board's processing");
            std::fs::write(output, jpeg).map_err(|e| e.to_string())
        }
        _ => Err("usage: inkframe-studio [video IN OUT.ibv [fps] [bits] | photo IN OUT.jpg [gray] [solid] | preview IN.jpg OUT.png [gray] [solid] | calibration OUT.jpg | FILES...]".into()),
    }
}

fn title_of(path: &Path) -> String {
    path.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_default()
}

/// A name the user typed, made safe as a file name on the card (FAT32).
fn clean_title(typed: &str) -> String {
    let s: String = typed.chars().map(|c| if c.is_control() || r#"\/:*?"<>|"#.contains(c) { '_' } else { c }).collect();
    s.trim().trim_end_matches(['.', ' ']).chars().take(200).collect()
}

fn extension(path: &Path) -> String {
    path.extension().map(|e| e.to_string_lossy().to_lowercase()).unwrap_or_default()
}

/// The card folder an item is converted into, or None for a file already on the card.
fn card_dir(kind: &Kind) -> Option<&'static str> {
    match kind {
        Kind::Photo(..) => Some("photos"),
        Kind::Video(..) => Some("videos"),
        Kind::Card(..) => None,
    }
}

/// Whether another item going into the same card folder already has this name (FAT32 ignores case).
fn title_taken(items: &[(u64, &'static str, String)], id: u64, dir: &str, title: &str) -> bool {
    let title = title.to_lowercase();
    items.iter().any(|(other, d, t)| *other != id && *d == dir && *t == title)
}

enum Kind {
    Photo(Photo, PhotoSettings),
    Video(Source, VideoSettings),
    /// A file already converted for the card: only played here.
    Card(player::Header),
}

#[derive(Clone)]
enum Status {
    Ready,
    Waiting,
    Working(f32),
    Done(String),
    Failed(String),
}

struct Item {
    id: u64,
    path: PathBuf,
    name: String,
    /// The file name on the card, without its extension; the user can rename it.
    title: String,
    kind: Kind,
    status: Status,
}

#[derive(Clone, Copy, PartialEq)]
struct ClipKey {
    item: u64,
    fill: bool,
    bits: u8,
    fps: u32,
    denoise: f32,
    at: f64,
}

#[derive(Default)]
struct Shared {
    clip: Option<(ClipKey, Result<video::Clip, String>)>,
    status: Vec<(u64, Status)>,
    running: bool,
}

struct Job {
    id: u64,
    target: PathBuf,
    work: Work,
}

enum Work {
    Photo { jpeg: Vec<u8>, png: Vec<u8> },
    Video { input: PathBuf, source: Source, settings: VideoSettings, title: String },
}

struct App {
    items: Vec<Item>,
    selected: Option<usize>,
    /// The item being renamed in the list, and the text typed so far.
    renaming: Option<(u64, String)>,
    next_id: u64,
    output: Option<PathBuf>,
    panel: Panel,
    board_photo_gray: bool,
    photo_solid: bool,
    board_video_dither: bool,
    look: Look,
    shared: Arc<Mutex<Shared>>,
    cancel: Arc<AtomicBool>,
    clip_cancel: Arc<AtomicBool>,
    panel_tex: TextureHandle,
    source_tex: TextureHandle,
    source_for: Option<u64>,
    photo_key: Option<(u64, PhotoSettings, Panel, bool, bool)>,
    // Video preview: the scaled source frames, and what the board shows for them.
    clip: Option<(ClipKey, video::Clip)>,
    clip_wanted: Option<ClipKey>,
    clip_error: Option<String>,
    clip_view: Vec<Vec<f32>>,
    view_key: Option<(ClipKey, VideoSettings, Panel, bool)>,
    preview_at: f64,
    playing: bool,
    play_from: Instant,
    shown_frame: Option<usize>,
    message: String,
    player: Option<(u64, player::Player)>,
    audio: Option<rodio::OutputStream>,
    audio_tried: bool,
    volume: f32,
    card_shown: Option<(u64, u32, Panel, bool)>,
}

impl App {
    fn new(ctx: &egui::Context) -> Self {
        let blank = || ColorImage::from_rgb([PANEL, PANEL], &[0; PANEL * PANEL * 3]);
        App {
            items: Vec::new(),
            selected: None,
            renaming: None,
            next_id: 1,
            output: None,
            panel: Panel::default(),
            board_photo_gray: false,
            photo_solid: false,
            board_video_dither: false,
            look: Look::panel(),
            shared: Arc::default(),
            cancel: Arc::default(),
            clip_cancel: Arc::default(),
            panel_tex: ctx.load_texture("panel", blank(), TextureOptions::NEAREST),
            source_tex: ctx.load_texture("source", blank(), TextureOptions::LINEAR),
            source_for: None,
            photo_key: None,
            clip: None,
            clip_wanted: None,
            clip_error: None,
            clip_view: Vec::new(),
            view_key: None,
            preview_at: 0.0,
            playing: true,
            play_from: Instant::now(),
            shown_frame: None,
            player: None,
            audio: None,
            audio_tried: false,
            volume: 1.0,
            card_shown: None,
            message: if video::tool("ffmpeg").is_some() {
                "Add photos and videos: drag them here, or use the buttons above.".into()
            } else {
                "ffmpeg was not found, so videos cannot be converted. Install it with: winget install Gyan.FFmpeg".into()
            },
        }
    }

    fn add(&mut self, path: PathBuf) {
        if self.items.iter().any(|i| i.path == path) {
            return;
        }
        let ext = extension(&path);
        let name = path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        let kind = if PHOTO_TYPES.contains(&ext.as_str()) {
            photo::load(&path).map(|p| {
                // Reuse the settings of the photo added last, so a batch is tuned once.
                let s = self.items.iter().rev().find_map(|i| match &i.kind {
                    Kind::Photo(_, s) => Some(PhotoSettings { zoom: 1.0, offset: [0.0; 2], ..*s }),
                    _ => None,
                });
                Kind::Photo(p, s.unwrap_or_default())
            })
        } else if VIDEO_TYPES.contains(&ext.as_str()) {
            video::probe(&path).map(|src| Kind::Video(src, VideoSettings::default()))
        } else if CARD_TYPES.contains(&ext.as_str()) {
            player::open(&path).map(Kind::Card)
        } else {
            return;
        };
        match kind {
            Ok(kind) => {
                // Give it a name no other item has in its card folder, like "beach-2".
                let names = self.card_names();
                let stem = title_of(&path);
                let mut title = stem.clone();
                if let Some(dir) = card_dir(&kind) {
                    let mut n = 2;
                    while title_taken(&names, 0, dir, &title) {
                        title = format!("{stem}-{n}");
                        n += 1;
                    }
                }
                self.items.push(Item { id: self.next_id, path, name, title, kind, status: Status::Ready });
                self.next_id += 1;
                if self.selected.is_none() {
                    self.selected = Some(self.items.len() - 1);
                }
            }
            Err(e) => self.message = format!("{name}: {e}"),
        }
    }

    /// Each convertible item's id, card folder and lower-case name.
    fn card_names(&self) -> Vec<(u64, &'static str, String)> {
        self.items.iter().filter_map(|i| card_dir(&i.kind).map(|d| (i.id, d, i.title.to_lowercase()))).collect()
    }

    fn add_folder(&mut self, dir: &Path) {
        let mut files: Vec<PathBuf> = std::fs::read_dir(dir).map(|d| d.flatten().map(|e| e.path()).collect()).unwrap_or_default();
        files.sort();
        for f in files.into_iter().filter(|f| f.is_file()) {
            self.add(f);
        }
    }

    fn running(&self) -> bool {
        self.shared.lock().unwrap().running
    }

    /// Takes in what the worker threads finished.
    fn collect(&mut self) {
        let mut shared = self.shared.lock().unwrap();
        for (id, status) in shared.status.drain(..) {
            if let Some(item) = self.items.iter_mut().find(|i| i.id == id) {
                item.status = status;
            }
        }
        if let Some((key, result)) = shared.clip.take() {
            if Some(key) == self.clip_wanted {
                match result {
                    Ok(clip) => {
                        self.clip = Some((key, clip));
                        self.clip_error = None;
                        self.view_key = None;
                        self.play_from = Instant::now();
                    }
                    Err(e) => self.clip_error = Some(e),
                }
            }
        }
    }

    fn request_clip(&mut self, ctx: &egui::Context, key: ClipKey, path: PathBuf, src: Source, s: VideoSettings) {
        if self.clip_wanted == Some(key) {
            return;
        }
        self.clip_cancel.store(true, Ordering::Relaxed);
        let cancel = Arc::new(AtomicBool::new(false));
        self.clip_cancel = cancel.clone();
        self.clip_wanted = Some(key);
        self.clip_error = None;
        let shared = self.shared.clone();
        let ctx = ctx.clone();
        std::thread::spawn(move || {
            let result = video::clip(&path, &src, &s, key.at, CLIP_SECONDS, &cancel);
            if !cancel.load(Ordering::Relaxed) {
                shared.lock().unwrap().clip = Some((key, result));
                ctx.request_repaint();
            }
        });
    }

    fn show_panel(&mut self, reflectance: &[f32]) {
        let rgb: Vec<u8> = reflectance.iter().flat_map(|&r| self.look.rgb(r)).collect();
        self.panel_tex.set(ColorImage::from_rgb([PANEL, PANEL], &rgb), TextureOptions::NEAREST);
    }

    fn start(&mut self, ctx: &egui::Context) {
        let Some(root) = self.output.clone() else {
            self.message = "Choose the SD card first.".into();
            return;
        };
        let mut jobs = Vec::new();
        let mut used: Vec<PathBuf> = Vec::new();
        for item in &mut self.items {
            let (dir, ext) = match item.kind {
                Kind::Photo(..) => ("photos", "jpg"),
                Kind::Video(..) => ("videos", "ibv"),
                Kind::Card(..) => continue,
            };
            let stem = item.title.clone();
            let mut target = root.join(dir).join(format!("{stem}.{ext}"));
            let mut n = 2;
            while used.iter().any(|u| u.to_string_lossy().eq_ignore_ascii_case(&target.to_string_lossy())) {
                target = root.join(dir).join(format!("{stem}-{n}.{ext}"));
                n += 1;
            }
            used.push(target.clone());
            let work = match &item.kind {
                Kind::Photo(p, s) => {
                    let jpeg = photo::encode_jpeg(&p.compose(s));
                    let png = photo::encode_exact_png(&photo::board_shades(&jpeg, self.board_photo_gray, self.photo_solid, &self.panel));
                    Work::Photo { jpeg, png }
                }
                Kind::Video(src, s) => Work::Video { input: item.path.clone(), source: src.clone(), settings: *s, title: stem },
                Kind::Card(..) => unreachable!(),
            };
            item.status = Status::Waiting;
            jobs.push(Job { id: item.id, target, work });
        }
        if jobs.is_empty() {
            return;
        }
        self.cancel = Arc::new(AtomicBool::new(false));
        let cancel = self.cancel.clone();
        let shared = self.shared.clone();
        shared.lock().unwrap().running = true;
        let panel = self.panel;
        let ctx = ctx.clone();
        std::thread::spawn(move || {
            let report = |id: u64, s: Status| {
                shared.lock().unwrap().status.push((id, s));
                ctx.request_repaint();
            };
            for job in jobs {
                if cancel.load(Ordering::Relaxed) {
                    report(job.id, Status::Ready);
                    continue;
                }
                report(job.id, Status::Working(0.0));
                let result = std::fs::create_dir_all(job.target.parent().unwrap()).map_err(|e| e.to_string()).and_then(|_| match &job.work {
                    Work::Photo { jpeg, png } => std::fs::write(&job.target, jpeg).map_err(|e| e.to_string()).and_then(|_| {
                        // The exact PNG beside it, if the card has room; the board then shows the PNG.
                        let twin = job.target.with_extension("png");
                        let room = free_bytes(&job.target).is_none_or(|free| free > png.len() as u64 + (1 << 20));
                        if !room {
                            return Ok(format!("{} KB, no room for the exact PNG", jpeg.len().div_ceil(1024)));
                        }
                        std::fs::write(&twin, png).map_err(|e| e.to_string())?;
                        Ok(format!("{} KB + exact PNG {} KB", jpeg.len().div_ceil(1024), png.len().div_ceil(1024)))
                    }),
                    Work::Video { input, source, settings, title } => {
                        let total = settings.length.unwrap_or((source.duration - settings.start).max(1.0));
                        let mut last = Instant::now();
                        video::convert(input, &job.target, source, settings, &panel, title, &cancel, &mut |done| {
                            if last.elapsed().as_millis() > 200 {
                                last = Instant::now();
                                report(job.id, Status::Working((done / total).min(1.0) as f32));
                            }
                        })
                        .map(|r| {
                            format!("{:.0} s, {:.1} MB{}", r.frames as f64 / settings.fps as f64, r.bytes as f64 / 1e6, if r.audio { ", sound" } else { "" })
                        })
                    }
                });
                report(job.id, match result {
                    Ok(done) => Status::Done(format!("{} → {}", done, job.target.display())),
                    Err(e) => Status::Failed(e),
                });
            }
            shared.lock().unwrap().running = false;
            ctx.request_repaint();
        });
    }
}

impl eframe::App for App {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.collect();
        let dropped: Vec<PathBuf> = ctx.input(|i| i.raw.dropped_files.iter().filter_map(|f| f.path.clone()).collect());
        for p in dropped {
            if p.is_dir() { self.add_folder(&p) } else { self.add(p) }
        }
        let running = self.running();
        let convertible = self.items.iter().filter(|i| !matches!(i.kind, Kind::Card(..))).count();

        egui::TopBottomPanel::top("top").show(ctx, |ui| {
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                if ui.add_enabled(!running, egui::Button::new("Add files…")).clicked() {
                    let all: Vec<&str> = PHOTO_TYPES.iter().chain(VIDEO_TYPES).chain(CARD_TYPES).copied().collect();
                    if let Some(files) = rfd::FileDialog::new().add_filter("Photos and videos", &all).pick_files() {
                        files.into_iter().for_each(|f| self.add(f));
                    }
                }
                if ui.add_enabled(!running, egui::Button::new("Add a folder…")).clicked() {
                    if let Some(dir) = rfd::FileDialog::new().pick_folder() {
                        self.add_folder(&dir);
                    }
                }
                ui.separator();
                ui.label("SD card:");
                let label = self.output.as_ref().map(|p| p.display().to_string()).unwrap_or_else(|| "not chosen".into());
                if ui.add_enabled(!running, egui::Button::new(label)).on_hover_text("The card's top folder: photos go into /photos and videos into /videos").clicked() {
                    if let Some(mut dir) = rfd::FileDialog::new().set_title("Choose the SD card").pick_folder() {
                        let name = dir.file_name().map(|n| n.to_string_lossy().to_lowercase()).unwrap_or_default();
                        if name == "photos" || name == "videos" {
                            dir.pop();
                        }
                        self.output = Some(dir);
                    }
                }
                ui.separator();
                if running {
                    if ui.button("Stop").clicked() {
                        self.cancel.store(true, Ordering::Relaxed);
                    }
                } else if ui.add_enabled(convertible > 0 && self.output.is_some(), egui::Button::new(egui::RichText::new(format!("Convert {convertible} to the card")).strong())).clicked() {
                    self.start(ctx);
                }
            });
            ui.add_space(4.0);
        });

        egui::TopBottomPanel::bottom("message").show(ctx, |ui| {
            ui.label(egui::RichText::new(&self.message).weak());
        });

        egui::SidePanel::left("files").default_width(230.0).show(ctx, |ui| {
            ui.heading("Files");
            egui::ScrollArea::vertical().show(ui, |ui| {
                let mut remove = None;
                let names = self.card_names();
                let mut rename_note = None;
                for (i, item) in self.items.iter_mut().enumerate() {
                    let convertible = !matches!(item.kind, Kind::Card(..));
                    ui.horizontal(|ui| {
                        let icon = match item.kind {
                            Kind::Photo(..) => "🖼",
                            Kind::Video(..) => "🎞",
                            Kind::Card(..) => "▶",
                        };
                        match &mut self.renaming {
                            Some((id, text)) if *id == item.id => {
                                ui.label(icon);
                                let wanted = clean_title(text);
                                let dir = card_dir(&item.kind).unwrap_or("");
                                let taken = !wanted.is_empty() && title_taken(&names, item.id, dir, &wanted);
                                let mut field = egui::TextEdit::singleline(text).desired_width(150.0).hint_text(title_of(&item.path));
                                if taken {
                                    field = field.text_color(Color32::from_rgb(230, 110, 100));
                                }
                                let mut out = field.show(ui);
                                let edit = out.response.clone();
                                if !edit.has_focus() && !edit.lost_focus() {
                                    // Just opened: focus it with the whole name selected, so typing replaces it.
                                    edit.request_focus();
                                    let all = egui::text::CCursorRange::two(egui::text::CCursor::new(0), egui::text::CCursor::new(text.chars().count()));
                                    out.state.cursor.set_char_range(Some(all));
                                    out.state.store(ui.ctx(), edit.id);
                                }
                                if taken {
                                    rename_note = Some(format!("Another file in /{dir} is already called \"{wanted}\". Choose another name, or press Esc."));
                                }
                                if edit.lost_focus() {
                                    // Enter or a click elsewhere keeps the name; Esc keeps the old one.
                                    let escape = ui.input(|inp| inp.key_pressed(egui::Key::Escape));
                                    if escape || !taken {
                                        if !escape {
                                            // An empty name goes back to the file's own, unless another item has that.
                                            let own = title_of(&item.path);
                                            item.title = if !wanted.is_empty() {
                                                wanted
                                            } else if !title_taken(&names, item.id, dir, &own) {
                                                own
                                            } else {
                                                item.title.clone()
                                            };
                                        }
                                        self.renaming = None;
                                        rename_note = Some(String::new());
                                    }
                                    // A name in use keeps the box open (it takes the focus back next frame).
                                }
                            }
                            _ => {
                                let ext = match item.kind {
                                    Kind::Photo(..) => ".jpg",
                                    Kind::Video(..) => ".ibv",
                                    Kind::Card(..) => "",
                                };
                                let label = if convertible && item.title != title_of(&item.path) {
                                    format!("{icon} {}{ext}", item.title)
                                } else {
                                    format!("{icon} {}", item.name)
                                };
                                let was_selected = self.selected == Some(i);
                                let mut resp = ui.selectable_label(was_selected, label);
                                if convertible {
                                    resp = resp.on_hover_text(if item.title != title_of(&item.path) {
                                        format!("From {}. Click again to rename it.", item.name)
                                    } else {
                                        "Click again to rename it on the card.".into()
                                    });
                                }
                                if resp.clicked() {
                                    if was_selected && convertible && !running {
                                        self.renaming = Some((item.id, item.title.clone()));
                                    }
                                    self.selected = Some(i);
                                }
                            }
                        }
                        if !running && ui.small_button("🗑").on_hover_text("Remove from the list").clicked() {
                            remove = Some(i);
                        }
                    });
                    match &item.status {
                        Status::Ready => {}
                        Status::Waiting => {
                            ui.label(egui::RichText::new("waiting").small().weak());
                        }
                        Status::Working(f) => {
                            ui.add(egui::ProgressBar::new(*f).desired_height(8.0));
                        }
                        Status::Done(t) => {
                            ui.label(egui::RichText::new(format!("✔ {t}")).small().color(Color32::from_rgb(110, 190, 110)));
                        }
                        Status::Failed(t) => {
                            ui.label(egui::RichText::new(format!("✖ {t}")).small().color(Color32::from_rgb(230, 110, 100)));
                        }
                    }
                }
                match rename_note {
                    Some(n) if n.is_empty() => {
                        if self.message.starts_with("Another file in /") {
                            self.message.clear();
                        }
                    }
                    Some(n) => self.message = n,
                    None => {}
                }
                if let Some(i) = remove {
                    let gone = self.items.remove(i);
                    if self.renaming.as_ref().is_some_and(|(id, _)| *id == gone.id) {
                        self.renaming = None;
                    }
                    self.selected = match self.selected {
                        Some(s) if s > i => Some(s - 1),
                        Some(s) if s == i => (!self.items.is_empty()).then(|| i.min(self.items.len() - 1)),
                        s => s,
                    };
                }
            });
        });

        let mut changed = false;
        egui::SidePanel::right("settings").default_width(290.0).show(ctx, |ui| {
            egui::ScrollArea::vertical().show(ui, |ui| {
                changed |= self.settings_ui(ui);
            });
        });

        egui::CentralPanel::default().show(ctx, |ui| self.preview_ui(ctx, ui));
        let _ = changed;
    }
}

fn slider(ui: &mut egui::Ui, value: &mut f32, range: std::ops::RangeInclusive<f32>, text: &str, help: &str) -> bool {
    ui.add(egui::Slider::new(value, range).text(text)).on_hover_text(help).changed()
}

impl App {
    fn settings_ui(&mut self, ui: &mut egui::Ui) -> bool {
        let mut changed = false;
        let Some(i) = self.selected else {
            ui.label("Select a file to adjust it.");
            return false;
        };
        let copy_to_all;
        match &mut self.items[i].kind {
            Kind::Photo(p, s) => {
                ui.heading("Photo");
                ui.horizontal(|ui| {
                    changed |= ui.radio_value(&mut s.fit, Fit::Fill, "Fill the screen").changed();
                    changed |= ui.radio_value(&mut s.fit, Fit::Whole, "Whole photo").changed();
                });
                if s.fit == Fit::Whole {
                    changed |= ui.checkbox(&mut s.white_bars, "White bars (black when off)").changed();
                }
                changed |= slider(ui, &mut s.zoom, 1.0..=8.0, "Zoom", "Or scroll over the preview. Drag it to move the picture.");
                ui.horizontal(|ui| {
                    if ui.button("Rotate ⟳").clicked() {
                        p.rotate();
                        s.offset = [0.0; 2];
                        self.source_for = None;
                        changed = true;
                    }
                    if ui.button("Centre").clicked() {
                        s.offset = [0.0; 2];
                        s.zoom = 1.0;
                        changed = true;
                    }
                });
                ui.separator();
                ui.label("Tone");
                changed |= slider(ui, &mut s.brightness, -0.5..=0.5, "Brightness", "Added before the board stretches the levels");
                changed |= slider(ui, &mut s.gamma, 0.5..=2.5, "Gamma", "Above 1 lifts shadows, which e-paper crushes");
                changed |= slider(ui, &mut s.contrast, -0.8..=1.5, "Contrast", "S-curve; negative flattens");
                if ui.button("Reset tone").clicked() {
                    let d = PhotoSettings::default();
                    (s.brightness, s.gamma, s.contrast) = (d.brightness, d.gamma, d.contrast);
                    changed = true;
                }
                p.clamp(s);
                ui.label(egui::RichText::new("The board then stretches the levels and sharpens every photo itself; the preview includes that.").small().weak());
                ui.separator();
                copy_to_all = ui.button("Use this tone and fit for all photos").clicked();
                ui.separator();
                ui.label("Board setting (Settings › PHOTO)");
                changed |= ui.radio_value(&mut self.board_photo_gray, false, "Black and white (board default)").changed();
                changed |= ui.radio_value(&mut self.board_photo_gray, true, "Four grays").changed();
                changed |= ui
                    .checkbox(&mut self.photo_solid, "No dither: solid colors only")
                    .on_hover_text("Every pixel takes the nearest panel shade, with no dots mixed in. Cleaner, but flatter, and gradients show as bands.")
                    .changed();
            }
            Kind::Video(src, s) => {
                ui.heading("Video");
                ui.label(egui::RichText::new(format!("{:.0}×{:.0}, {:.0} s{}", src.width, src.height, src.duration, if src.audio { ", sound" } else { "" })).small().weak());
                ui.horizontal(|ui| {
                    changed |= ui.radio_value(&mut s.fill, false, "Whole picture").changed();
                    changed |= ui.radio_value(&mut s.fill, true, "Fill (crop)").changed();
                });
                ui.horizontal(|ui| {
                    let before = s.bits;
                    ui.radio_value(&mut s.bits, 2, "Four grays");
                    ui.radio_value(&mut s.bits, 1, "Black and white");
                    if s.bits != before {
                        s.dither = if s.bits == 1 { video::Dither::Bayer8 } else { video::Dither::Bayer4 };
                        changed = true;
                    }
                });
                let mut solid = s.dither == video::Dither::None;
                if ui
                    .checkbox(&mut solid, "No dither: solid colors only")
                    .on_hover_text("Every pixel takes the nearest panel shade, with no dots mixed in. Cleaner and smaller, but gradients show as bands.")
                    .changed()
                {
                    s.dither = if solid { video::Dither::None } else if s.bits == 1 { video::Dither::Bayer8 } else { video::Dither::Bayer4 };
                    changed = true;
                }
                let mut fps = s.fps as f32;
                if slider(ui, &mut fps, 5.0..=30.0, "Frames a second", "Lower ghosts less and makes smaller files") {
                    s.fps = fps.round() as u32;
                    changed = true;
                }
                ui.separator();
                ui.label("Part to convert");
                let mut part = s.length.is_some();
                if ui.checkbox(&mut part, "Only a part").changed() {
                    s.length = part.then_some(30.0);
                }
                if let Some(len) = &mut s.length {
                    ui.horizontal(|ui| {
                        ui.label("from");
                        ui.add(egui::DragValue::new(&mut s.start).range(0.0..=src.duration).speed(0.5).suffix(" s"));
                        ui.label("for");
                        ui.add(egui::DragValue::new(len).range(1.0..=src.duration.max(1.0)).speed(0.5).suffix(" s"));
                    });
                    if ui.small_button("Start at the preview position").clicked() {
                        s.start = self.preview_at;
                    }
                } else {
                    s.start = 0.0;
                }
                ui.separator();
                ui.label("Tone");
                changed |= slider(ui, &mut s.auto_levels, 0.0..=1.0, "Auto levels", "How far each scene is stretched to full black and white");
                changed |= slider(ui, &mut s.max_gain, 1.0..=6.0, "Max stretch", "Keeps dark, noisy scenes from being blown up");
                changed |= slider(ui, &mut s.brightness, -0.5..=0.5, "Brightness", "Added after the levels");
                changed |= slider(ui, &mut s.gamma, 0.5..=2.5, "Gamma", "Above 1 lifts shadows; dark films like 1.3");
                changed |= slider(ui, &mut s.contrast, -0.8..=1.5, "Contrast", "S-curve; negative flattens");
                changed |= slider(ui, &mut s.sharpen, 0.0..=1.5, "Sharpen", "Lower for animation, higher for text");
                changed |= slider(ui, &mut s.denoise, 0.0..=10.0, "Denoise", "Film grain makes every dot flicker");
                changed |= slider(ui, &mut s.stability, 0.0..=0.5, "Stability", "How much a dot must change before it flips: less flicker and ghosting");
                if ui.button("Reset tone").clicked() {
                    let d = VideoSettings::default();
                    (s.auto_levels, s.max_gain, s.brightness, s.gamma, s.contrast, s.sharpen, s.denoise, s.stability) =
                        (d.auto_levels, d.max_gain, d.brightness, d.gamma, d.contrast, d.sharpen, d.denoise, d.stability);
                    changed = true;
                }
                ui.separator();
                ui.label("Sound");
                ui.add_enabled_ui(src.audio, |ui| {
                    ui.checkbox(&mut s.sound, "Include sound");
                    ui.checkbox(&mut s.normalize, "Even out loud and quiet parts");
                    ui.add(egui::Slider::new(&mut s.volume, 0.25..=3.0).text("Volume"));
                });
                ui.separator();
                copy_to_all = ui.button("Use these settings for all videos").clicked();
                ui.separator();
                ui.label("Board setting (Settings › VIDEO)");
                changed |= ui.radio_value(&mut self.board_video_dither, false, "4 grays (board default)").changed();
                changed |= ui.radio_value(&mut self.board_video_dither, true, "Dither").changed();
            }
            Kind::Card(h) => {
                ui.heading(if h.frames == 1 { "Card photo" } else { "Card video" });
                ui.label(egui::RichText::new("Already converted: played as the board shows it, not converted again.").small().weak());
                egui::Grid::new("card").num_columns(2).show(ui, |ui| {
                    let row = |ui: &mut egui::Ui, k: &str, v: String| {
                        ui.label(k);
                        ui.label(v);
                        ui.end_row();
                    };
                    if !h.title.is_empty() {
                        row(ui, "Title", h.title.clone());
                    }
                    row(ui, "Picture", format!("200×{}, {}", h.height, if h.bits == 2 { "four grays" } else { "black and white" }));
                    if h.frames > 1 {
                        row(ui, "Length", format!("{} at {} frames a second", clock(h.seconds()), h.fps));
                        row(ui, "Sound", if h.audio_rate > 0 { format!("{} Hz", h.audio_rate) } else { "none".into() });
                    }
                    row(ui, "Size", format!("{:.1} MB", h.file_bytes as f64 / 1e6));
                });
                if h.frames > 1 {
                    ui.separator();
                    if ui.add(egui::Slider::new(&mut self.volume, 0.0..=1.5).text("Volume")).changed() {
                        if let Some((_, p)) = &self.player {
                            p.set_volume(self.volume);
                        }
                    }
                    ui.separator();
                    ui.label("Board setting (Settings › VIDEO)");
                    changed |= ui.radio_value(&mut self.board_video_dither, false, "4 grays (board default)").changed();
                    changed |= ui.radio_value(&mut self.board_video_dither, true, "Dither").changed();
                }
                copy_to_all = false;
            }
        }
        ui.separator();
        ui.collapsing("Panel grays", |ui| {
            ui.label(egui::RichText::new("How light the panel's two grays are, between black 0 and white 1. Measure yours with video_convert.py --calibrate (docs/video.md). The board's photo code uses 0.12 and 0.42.").small().weak());
            if ui.add_enabled(self.output.is_some(), egui::Button::new("Put the calibration photo on the card")).on_hover_text("Saves /photos/00-calibration.png and .jpg; see calibration/README.md").clicked() {
                let dir = self.output.as_ref().unwrap().join("photos");
                let result = std::fs::create_dir_all(&dir)
                    .and_then(|_| std::fs::write(dir.join("00-calibration.jpg"), photo::calibration_jpeg(&Panel::default())))
                    .and_then(|_| std::fs::write(dir.join("00-calibration.png"), photo::calibration_png(&Panel::default())));
                self.message = match result {
                    Ok(()) => "Saved 00-calibration.png (and .jpg) in the card's /photos. The board shows the PNG in four grays by itself.".into(),
                    Err(e) => format!("Could not save the calibration photo: {e}"),
                };
            }
            changed |= slider(ui, &mut self.panel.dark, 0.02..=0.3, "Dark gray", "");
            changed |= slider(ui, &mut self.panel.light, 0.25..=0.7, "Light gray", "");
            if self.panel.light <= self.panel.dark + 0.05 {
                self.panel.light = self.panel.dark + 0.05;
            }
        });
        if copy_to_all {
            match &self.items[i].kind {
                Kind::Photo(_, s) => {
                    let s = *s;
                    for item in &mut self.items {
                        if let Kind::Photo(_, t) = &mut item.kind {
                            *t = PhotoSettings { zoom: t.zoom, offset: t.offset, ..s };
                        }
                    }
                }
                Kind::Video(_, s) => {
                    let s = *s;
                    for item in &mut self.items {
                        if let Kind::Video(_, t) = &mut item.kind {
                            *t = VideoSettings { start: t.start, length: t.length, ..s };
                        }
                    }
                }
                Kind::Card(..) => {}
            }
            self.message = "Settings copied.".into();
        }
        changed
    }

    fn preview_ui(&mut self, ctx: &egui::Context, ui: &mut egui::Ui) {
        let Some(i) = self.selected.filter(|&i| i < self.items.len()) else {
            ui.centered_and_justified(|ui| ui.label("Drag photos and videos here."));
            return;
        };
        let avail = ui.available_size();
        // The panel at a whole multiple of its pixels, so the dots stay crisp; the source beside it.
        let scale = ((avail.x - 240.0) / PANEL as f32).min((avail.y - 110.0) / PANEL as f32).floor().clamp(1.0, 4.0);
        let side = PANEL as f32 * scale;
        let other = (avail.x - side - 24.0).clamp(160.0, side);
        let id = self.items[i].id;
        if self.player.as_ref().is_some_and(|p| p.0 != id) {
            self.player = None; // stops its sound
        }
        if let Kind::Card(h) = &self.items[i].kind {
            let (h, path) = (h.clone(), self.items[i].path.clone());
            self.card_ui(ctx, ui, id, &path, h, side);
            return;
        }
        let pointer_down = ctx.input(|inp| inp.pointer.any_down());

        match &mut self.items[i].kind {
            Kind::Photo(p, s) => {
                if self.source_for != Some(id) {
                    self.source_tex.set(thumbnail(p, 640), TextureOptions::LINEAR);
                    self.source_for = Some(id);
                    self.photo_key = None;
                }
                let key = (id, *s, self.panel, self.board_photo_gray, self.photo_solid);
                if self.photo_key != Some(key) {
                    let jpeg = photo::encode_jpeg(&p.compose(s));
                    let view = photo::board_view(&jpeg, self.board_photo_gray, self.photo_solid, &self.panel);
                    self.photo_key = Some(key);
                    let rgb: Vec<u8> = view.iter().flat_map(|&r| self.look.rgb(r)).collect();
                    self.panel_tex.set(ColorImage::from_rgb([PANEL, PANEL], &rgb), TextureOptions::NEAREST);
                }
                ui.horizontal_top(|ui| {
                    ui.vertical(|ui| {
                        ui.label("Original (the box is what the panel shows)");
                        let (w, h) = (p.width as f32, p.height as f32);
                        let fit = other / w.max(h);
                        let (rect, _) = ui.allocate_exact_size(Vec2::new(w * fit, h * fit), Sense::hover());
                        ui.painter().image(self.source_tex.id(), rect, unit(), Color32::WHITE);
                        let (left, top, size) = p.window(s);
                        let r = Rect::from_min_size(rect.min + Vec2::new(left, top) * fit, Vec2::splat(size * fit));
                        ui.painter().rect_stroke(r, 0.0, Stroke::new(2.0, Color32::from_rgb(255, 200, 40)), egui::StrokeKind::Middle);
                    });
                    ui.add_space(16.0);
                    ui.vertical(|ui| {
                        ui.label("On the panel (drag to move, scroll to zoom)");
                        let (rect, response) = ui.allocate_exact_size(Vec2::splat(side), Sense::drag());
                        ui.painter().image(self.panel_tex.id(), rect, unit(), Color32::WHITE);
                        let (_, _, size) = p.window(s);
                        if response.dragged() {
                            let d = response.drag_delta() * size / side;
                            s.offset[0] -= d.x;
                            s.offset[1] -= d.y;
                        }
                        if response.hovered() {
                            let scroll = ui.input(|inp| inp.smooth_scroll_delta.y);
                            if scroll != 0.0 {
                                s.zoom = (s.zoom * (scroll * 0.003).exp()).clamp(1.0, 8.0);
                            }
                        }
                        p.clamp(s);
                    });
                });
                ui.add_space(8.0);
                ui.label(egui::RichText::new("Saved in /photos as a 200×200 JPEG, plus a PNG of exactly this preview (in the mode chosen above), which the board shows instead of the JPEG. The panel colours are approximate: paper is not white and ink is not black.").small().weak());
            }
            Kind::Video(src, s) => {
                let src = src.clone();
                let s = *s;
                self.preview_at = self.preview_at.min((src.duration - 1.0).max(0.0));
                let key = ClipKey { item: id, fill: s.fill, bits: s.bits, fps: s.fps, denoise: s.denoise, at: self.preview_at };
                if self.clip.as_ref().map(|c| c.0) != Some(key) && !pointer_down {
                    let path = self.items[i].path.clone();
                    self.request_clip(ctx, key, path, src.clone(), s);
                }
                // Tone and dither are quick: redo them on the frames already decoded.
                let fresh = self.clip.as_ref().filter(|c| c.0 == key).is_some();
                let vkey = self.clip.as_ref().map(|c| (c.0, s, self.panel, self.board_video_dither));
                if self.view_key != vkey && !pointer_down {
                    if let Some((_, clip)) = &self.clip {
                        let mut pipe = video::Pipeline::new(&s, &self.panel, clip.height, clip.active.clone());
                        self.clip_view = clip.source.iter().map(|f| video::board_view(&pipe.frame(f), clip.height, s.bits, &self.panel, self.board_video_dither)).collect();
                        self.view_key = vkey;
                        self.shown_frame = None;
                    }
                }
                let n = self.clip_view.len();
                let frame = if n == 0 {
                    None
                } else if self.playing {
                    Some((self.play_from.elapsed().as_secs_f64() * s.fps as f64) as usize % n)
                } else {
                    Some(self.shown_frame.unwrap_or(0).min(n - 1))
                };
                if let Some(f) = frame {
                    if self.shown_frame != Some(f) {
                        let view = self.clip_view[f].clone();
                        self.show_panel(&view);
                        if let Some((_, clip)) = &self.clip {
                            if let Some(img) = clip.source.get(f) {
                                self.source_tex.set(source_frame(img, clip.height), TextureOptions::LINEAR);
                                self.source_for = None;
                            }
                        }
                        self.shown_frame = Some(f);
                    }
                    if self.playing {
                        ctx.request_repaint_after(std::time::Duration::from_millis(1000 / s.fps as u64 / 2));
                    }
                }
                ui.horizontal_top(|ui| {
                    ui.vertical(|ui| {
                        ui.label("Source at panel size");
                        let (rect, _) = ui.allocate_exact_size(Vec2::splat(other), Sense::hover());
                        ui.painter().rect_filled(rect, 0.0, Color32::BLACK);
                        if n > 0 {
                            ui.painter().image(self.source_tex.id(), rect, unit(), Color32::WHITE);
                        }
                    });
                    ui.add_space(16.0);
                    ui.vertical(|ui| {
                        ui.label("On the panel");
                        let (rect, _) = ui.allocate_exact_size(Vec2::splat(side), Sense::hover());
                        ui.painter().image(self.panel_tex.id(), rect, unit(), Color32::WHITE);
                        if !fresh {
                            let text = self.clip_error.clone().unwrap_or_else(|| "decoding…".into());
                            ui.painter().text(rect.center(), egui::Align2::CENTER_CENTER, text, egui::FontId::proportional(16.0), Color32::from_rgb(255, 200, 40));
                        }
                    });
                });
                ui.add_space(8.0);
                ui.horizontal(|ui| {
                    if ui.button(if self.playing { "⏸" } else { "▶" }).clicked() {
                        self.playing = !self.playing;
                        self.play_from = Instant::now();
                    }
                    ui.label("Preview from");
                    let mut at = self.preview_at as f32;
                    let max = (src.duration - 1.0).max(0.0) as f32;
                    ui.spacing_mut().slider_width = (side + other - 160.0).max(120.0);
                    if ui.add(egui::Slider::new(&mut at, 0.0..=max).suffix(" s").step_by(0.5)).changed() {
                        self.preview_at = at as f64;
                    }
                });
                ui.label(egui::RichText::new(format!(
                    "{CLIP_SECONDS:.0} seconds at a time, looped, without sound. The board plays at up to {} frames a second; e-paper also leaves faint ghosts this preview does not show.",
                    panel::MAX_FPS
                )).small().weak());
            }
            Kind::Card(_) => {} // shown by card_ui
        }
    }
}

impl App {
    fn mixer(&mut self) -> Option<&rodio::mixer::Mixer> {
        if !self.audio_tried {
            self.audio_tried = true;
            match rodio::OutputStreamBuilder::open_default_stream() {
                Ok(mut stream) => {
                    stream.log_on_drop(false);
                    self.audio = Some(stream);
                }
                Err(e) => self.message = format!("No sound: {e}"),
            }
        }
        self.audio.as_ref().map(|a| a.mixer())
    }

    fn card_ui(&mut self, ctx: &egui::Context, ui: &mut egui::Ui, id: u64, path: &Path, h: player::Header, side: f32) {
        if self.player.is_none() {
            match player::Player::new(path, h.clone()) {
                Ok(p) => self.player = Some((id, p)),
                Err(e) => {
                    ui.label(e);
                    return;
                }
            }
            self.card_shown = None;
        }
        let video = h.frames > 1;
        let (mut toggle, mut seek) = (false, None::<i64>);
        let (at, playing) = {
            let p = &mut self.player.as_mut().unwrap().1;
            if p.ended() {
                p.pause();
            }
            (p.position(), p.playing())
        };
        let key = (id, at, self.panel, self.board_video_dither);
        if self.card_shown != Some(key) {
            let dither = video && self.board_video_dither;
            let panel = self.panel;
            let view = match self.player.as_mut().unwrap().1.frame(at) {
                Ok(levels) => Some(video::board_view(levels, h.height, h.bits, &panel, dither)),
                Err(e) => {
                    self.message = format!("Cannot read frame {at}: {e}");
                    None
                }
            };
            if let Some(v) = view {
                self.show_panel(&v);
            }
            self.card_shown = Some(key);
        }
        ui.label(if video { "On the panel" } else { "On the panel (as this firmware draws .ibi photos)" });
        let (rect, response) = ui.allocate_exact_size(Vec2::splat(side), Sense::click());
        ui.painter().image(self.panel_tex.id(), rect, unit(), Color32::WHITE);
        if video {
            // The board's own touch controls: thirds of the screen.
            if response.clicked() {
                if let Some(pos) = response.interact_pointer_pos() {
                    let third = ((pos.x - rect.left()) / rect.width() * 3.0) as i32;
                    match third {
                        0 => seek = Some(-10),
                        2 => seek = Some(10),
                        _ => toggle = true,
                    }
                }
            }
            ui.add_space(6.0);
            ui.horizontal(|ui| {
                if ui.button("⏪ 10 s").clicked() {
                    seek = Some(-10);
                }
                if ui.button(if playing { "⏸ Pause" } else { "▶ Play" }).clicked() {
                    toggle = true;
                }
                if ui.button("10 s ⏩").clicked() {
                    seek = Some(10);
                }
                let mut t = at as f32 / h.fps as f32;
                ui.spacing_mut().slider_width = (side - 120.0).max(120.0);
                let max = (h.frames - 1) as f32 / h.fps as f32;
                let r = ui.add(egui::Slider::new(&mut t, 0.0..=max).show_value(false));
                if r.changed() {
                    let k = (t * h.fps as f32).round() as u32;
                    let mixer = if self.player.as_ref().unwrap().1.playing() { self.mixer().cloned() } else { None };
                    self.player.as_mut().unwrap().1.seek(k, mixer.as_ref());
                }
                ui.label(format!("{} / {}", clock(at as f64 / h.fps as f64), clock(h.seconds())));
            });
            ui.label(egui::RichText::new("Tap the left, middle or right of the picture as on the board: back 10 s, pause, ahead 10 s. Space pauses too.").small().weak());
            if ui.input(|i| i.key_pressed(egui::Key::Space)) {
                toggle = true;
            }
            if ui.input(|i| i.key_pressed(egui::Key::ArrowLeft)) {
                seek = Some(-10);
            }
            if ui.input(|i| i.key_pressed(egui::Key::ArrowRight)) {
                seek = Some(10);
            }
        }
        if toggle || seek.is_some() {
            let mixer = self.mixer().cloned();
            let volume = self.volume;
            let p = &mut self.player.as_mut().unwrap().1;
            if let Some(d) = seek {
                let k = (at as i64 + d * h.fps as i64).clamp(0, h.frames as i64 - 1) as u32;
                p.seek(k, mixer.as_ref());
            } else if p.playing() {
                p.pause();
            } else {
                p.play(if at + 1 >= h.frames { 0 } else { at }, mixer.as_ref());
            }
            p.set_volume(volume);
        }
        if self.player.as_ref().is_some_and(|p| p.1.playing()) {
            ctx.request_repaint_after(std::time::Duration::from_millis(10));
        }
    }
}

fn clock(seconds: f64) -> String {
    let s = seconds.max(0.0) as u64;
    if s >= 3600 { format!("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60) } else { format!("{}:{:02}", s / 60, s % 60) }
}

fn unit() -> Rect {
    Rect::from_min_max(Pos2::ZERO, Pos2::new(1.0, 1.0))
}

fn thumbnail(p: &Photo, max: usize) -> ColorImage {
    let step = (p.width.max(p.height) as f32 / max as f32).max(1.0);
    let (w, h) = (((p.width as f32 / step) as usize).max(1), ((p.height as f32 / step) as usize).max(1));
    let mut rgb = Vec::with_capacity(w * h * 3);
    for y in 0..h {
        for x in 0..w {
            let v = p.gray[(y as f32 * step) as usize * p.width + (x as f32 * step) as usize];
            rgb.extend([v, v, v]);
        }
    }
    ColorImage::from_rgb([w, h], &rgb)
}

fn source_frame(img: &[f32], height: usize) -> ColorImage {
    let top = (PANEL - height) / 2;
    let mut rgb = vec![0u8; PANEL * PANEL * 3];
    for (i, &v) in img.iter().enumerate() {
        let g = (v * 255.0).round() as u8;
        rgb[((top + i / PANEL) * PANEL + i % PANEL) * 3..][..3].copy_from_slice(&[g, g, g]);
    }
    ColorImage::from_rgb([PANEL, PANEL], &rgb)
}

/// Free space on the card, where Windows can tell.
#[cfg(windows)]
fn free_bytes(path: &Path) -> Option<u64> {
    use std::os::windows::ffi::OsStrExt;
    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn GetDiskFreeSpaceExW(dir: *const u16, free: *mut u64, total: *mut u64, total_free: *mut u64) -> i32;
    }
    let dir = path.parent().unwrap_or(path);
    let wide: Vec<u16> = dir.as_os_str().encode_wide().chain(Some(0)).collect();
    let mut free = 0u64;
    (unsafe { GetDiskFreeSpaceExW(wide.as_ptr(), &mut free, std::ptr::null_mut(), std::ptr::null_mut()) } != 0).then_some(free)
}

#[cfg(not(windows))]
fn free_bytes(_: &Path) -> Option<u64> {
    None
}
