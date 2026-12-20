//! Xbox Studio's window: a game library with the games' own title images, a game page (what is in the
//! XBE, one button to decompile and build), the code browser, the build report and settings.
use crate::builder::{self, BuildEvent, BuildReport, Lang};
use crate::config::{self, Settings};
use crate::ghidra;
use crate::kernel;
use crate::project::{self, Game, Project};
use crate::syntax;
use egui::{Align, Color32, CornerRadius, Frame, Layout, Margin, RichText, Stroke, Vec2};
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{channel, Receiver};
use std::sync::Arc;
use std::time::Instant;

// ---- palette: graphite and green ----------------------------------------------
const BG_ROOT: Color32 = Color32::from_rgb(0x0e,0x10,0x15);
const BG_SIDEBAR: Color32 = Color32::from_rgb(0x13,0x16,0x1d);
const BG_CARD: Color32 = Color32::from_rgb(0x19,0x1d,0x25);
const BG_CARD_HI: Color32 = Color32::from_rgb(0x22,0x28,0x33);
const BG_INPUT: Color32 = Color32::from_rgb(0x10,0x13,0x19);
const BG_CODE: Color32 = Color32::from_rgb(0x0c,0x0e,0x13);
const BORDER: Color32 = Color32::from_rgb(0x30,0x36,0x41);
const GREEN: Color32 = Color32::from_rgb(0x86,0xed,0x96);
const GREEN_DEEP: Color32 = Color32::from_rgb(0x20,0x3d,0x32);
const LIME: Color32 = Color32::from_rgb(0xb7,0xdf,0x89);
const TEXT: Color32 = Color32::from_rgb(0xf4,0xf6,0xfa);
const TEXT_DIM: Color32 = Color32::from_rgb(0xa2,0xad,0xbd);
const RED: Color32 = Color32::from_rgb(0xFF, 0x5A, 0x5A);
const AMBER: Color32 = Color32::from_rgb(0xFF, 0xB8, 0x30);

#[derive(Clone, Copy, PartialEq)]
enum Page { Library, Game, Files, Code, Strings, Hex, Build, Pipeline, Settings }

#[derive(Clone, Copy, PartialEq, Eq, Hash)]
enum CodeTab { C, Cpp, Rust, Asm, Edit }

/// one function converted from C (the Code page's C to C++ / C to Rust): its code, and the
/// compiler's complaint if it does not compile yet; or why it could not be converted
type Converted = Result<(String, Option<String>), String>;

fn nav_icon(p: &egui::Painter, c: egui::Pos2, page: Page, color: Color32) {
    let stroke = Stroke::new(1.60_f32,color);
    let at = |x,y| c + Vec2::new(x,y);
    let line = |pts:&[(f32,f32)]| {p.add(egui::Shape::line(pts.iter().map(|&(x,y)|at(x,y)).collect(),stroke));};
    let rect = |x,y,w,h| {p.rect_stroke(egui::Rect::from_min_size(at(x,y),Vec2::new(w,h)),1,stroke,egui::StrokeKind::Middle);};
    match page {
        Page::Library => for x in [-7.,1.] { for y in [-7.,1.] {rect(x,y,6.,6.);} },
        Page::Game => {p.circle_stroke(c,7.5,stroke); p.circle_stroke(c,2.,stroke);},
        Page::Files => line(&[(-8.,-6.),(-2.,-6.),(0.,-4.),(8.,-4.),(8.,6.),(-8.,6.),(-8.,-6.)]),
        Page::Hex => {p.circle_stroke(at(-2.,-2.),5.5,stroke);line(&[(2.,2.),(7.,7.)]);},
        Page::Code => {line(&[(-4.,-4.),(-8.,0.),(-4.,4.)]);line(&[(4.,-4.),(8.,0.),(4.,4.)]);line(&[(2.,-7.),(-2.,7.)]);},
        Page::Strings => for y in [-5.,0.,5.] {line(&[(-7.,y),(-6.,y)]);line(&[(-2.,y),(7.,y)]);},
        Page::Build => {line(&[(0.,-8.),(7.,-4.),(7.,4.),(0.,8.),(-7.,4.),(-7.,-4.),(0.,-8.)]);line(&[(-7.,-4.),(0.,0.),(7.,-4.)]);line(&[(0.,0.),(0.,8.)]);},
        Page::Pipeline => {rect(-8.,-7.,6.,6.);rect(2.,1.,6.,6.);line(&[(-5.,-1.),(-5.,4.),(2.,4.)]);},
        Page::Settings => for (x,y) in [(-3.,-5.),(3.,0.),(-2.,5.)] {line(&[(-8.,y),(x-2.,y)]);line(&[(x+2.,y),(8.,y)]);p.circle_stroke(at(x,y),1.8,stroke);},
    }
}

fn bold(t: impl Into<String>, size: f32) -> RichText {
    RichText::new(t.into()).size(size).family(egui::FontFamily::Name("bold".into()))
}
fn card() -> Frame {
    Frame::new().fill(BG_CARD).stroke(Stroke::new(1.00_f32, BORDER)).corner_radius(CornerRadius::same(13))
        .inner_margin(Margin::same(18))
        .shadow(egui::epaint::Shadow { offset: [0, 8], blur: 14, spread: 0, color: Color32::from_black_alpha(55) })
}
fn header(ui: &mut egui::Ui, title: &str, sub: &str) {
    ui.label(bold(title, 34.0).color(TEXT));
    if !sub.is_empty() {
        ui.add_space(6.0);
        ui.label(RichText::new(sub).size(14.5).color(TEXT_DIM));
    }
    ui.add_space(16.0);
}
fn big_button(t: &str, fill: Color32, enabled: bool) -> egui::Button<'static> {
    egui::Button::new(bold(t, 16.0).color(if enabled { Color32::BLACK } else { TEXT_DIM }))
        .fill(if enabled { fill } else { Color32::from_rgb(0x1A, 0x24, 0x1D) })
        .stroke(if enabled { Stroke::new(1.50_f32, fill.gamma_multiply(1.3)) } else { Stroke::NONE })
        .corner_radius(CornerRadius::same(10))
        .min_size(Vec2::new(170.0, 46.0))
}
fn ghost_button(t: &str) -> egui::Button<'static> {
    egui::Button::new(bold(t, 14.5).color(TEXT)).fill(BG_CARD_HI).stroke(Stroke::new(1.00_f32, BORDER))
        .corner_radius(CornerRadius::same(9)).min_size(Vec2::new(0.0, 40.0))
}
fn chip(ui: &mut egui::Ui, t: &str, col: Color32) {
    Frame::new().fill(col.gamma_multiply(0.14)).stroke(Stroke::new(1.00_f32, col.gamma_multiply(0.55)))
        .corner_radius(CornerRadius::same(12)).inner_margin(Margin::symmetric(10, 4))
        .show(ui, |ui| { ui.add(egui::Label::new(bold(t, 12.5).color(col)).extend()); });
}
fn stat(ui: &mut egui::Ui, label: &str, value: &str, col: Color32) {
    Frame::new().fill(BG_CARD).stroke(Stroke::new(1.00_f32, BORDER)).corner_radius(CornerRadius::same(16))
        .inner_margin(Margin::symmetric(18, 14)).show(ui, |ui| {
            ui.set_min_width(150.0);
            ui.label(bold(value, 30.0).color(col));
            ui.label(RichText::new(label).size(13.0).color(TEXT_DIM));
        });
}
fn fmt_size(n: u64) -> String {
    if n >= 1 << 30 { format!("{:.1} GB", n as f64 / (1u64 << 30) as f64) }
    else if n >= 1 << 20 { format!("{:.1} MB", n as f64 / (1u64 << 20) as f64) }
    else { format!("{} KB", n / 1024) }
}

/// the window icon: a green disc with a glow and a code chevron
pub fn icon() -> egui::IconData {
    let n = 128usize;
    let mut px = vec![0u8; n * n * 4];
    for y in 0..n {
        for x in 0..n {
            let (fx, fy) = (x as f32 - 63.5, y as f32 - 63.5);
            let d = (fx * fx + fy * fy).sqrt();
            let o = (y * n + x) * 4;
            let mut c = [0f32; 4];
            if d < 60.0 {
                let t = (fy + 60.0) / 120.0;
                c = [0.10 + 0.25 * (1.0 - t), 0.75 - 0.3 * t, 0.14, 1.0];
                if d > 54.0 { c = [0.55, 1.0, 0.45, 1.0]; }
                if d < 15.0 { c = [0.03, 0.06, 0.04, 1.0]; }
                if d < 15.0 && d > 11.0 { c = [0.55, 1.0, 0.45, 1.0]; }
                // a chevron ">" left of the hole
                let (cx, cy) = (fx + 30.0, fy.abs());
                if (cx - cy * 0.9).abs() < 4.5 && cx > -2.0 && cx < 18.0 && cy < 18.0 { c = [1.0, 1.0, 1.0, 1.0]; }
                if (fx - 22.0).abs() < 12.0 && (fy - 20.0).abs() < 3.5 { c = [1.0, 1.0, 1.0, 1.0]; }
            }
            let a = (60.5 - d).clamp(0.0, 1.0) * c[3];
            px[o..o + 4].copy_from_slice(&[(c[0] * 255.0) as u8, (c[1] * 255.0) as u8, (c[2] * 255.0) as u8, (a * 255.0) as u8]);
        }
    }
    egui::IconData { rgba: px, width: n as u32, height: n as u32 }
}

struct GameState { exported: bool, functions: usize, build: Option<BuildReport> }

pub struct App {
    s: Settings,
    page: Page,
    games: Vec<Game>,
    states: HashMap<PathBuf, GameState>,
    covers: HashMap<PathBuf, egui::TextureHandle>,
    scan_rx: Option<Receiver<Option<Game>>>,
    scanning: bool,
    search: String,
    library_filter: usize,
    sel: Option<usize>,
    // decompile / build jobs
    job_rx: Option<Receiver<ghidra::Event>>,
    job_game: Option<usize>,
    stage: String,
    frac: f32,
    log: Vec<String>,
    show_log: bool,
    cancel: Arc<AtomicBool>,
    then_build: bool,
    build_rx: Option<Receiver<BuildEvent>>,
    build_prog: (usize, usize),
    // project / code
    project: Option<Project>,
    func_filter: String,
    func_sel: Option<usize>,
    show_functions: bool,
    drafts: HashMap<PathBuf,crate::workbench::Draft>,
    tab: CodeTab,
    code: Option<(usize, CodeTab, egui::text::LayoutJob)>,
    fail_filter: String,
    error_for: Option<(String, String)>,
    t_start: Instant,
    shot_frames: u32,
    // files on the disc / in the folder
    files: Option<(PathBuf, Result<Vec<crate::xiso::GameFile>, String>)>,
    file_filter: String,
    file_sel: std::collections::BTreeSet<String>,
    extract_rx: Option<Receiver<(usize, usize, Option<Result<(usize, PathBuf), String>>)>>,
    extract_prog: (usize, usize),
    // strings & symbols
    strsym: Option<(PathBuf, Vec<project::StringItem>, Vec<project::Symbol>)>,
    str_filter: String,
    str_symbols: bool,
    // hex inspector
    hex: Option<(PathBuf, Vec<u8>)>,
    hex_section: Option<usize>,
    hex_goto: String,
    hex_scroll: Option<usize>,
    // notes
    notes: std::collections::BTreeMap<String, String>,
    note_draft: String,
    note_for: Option<String>,
    toast: Option<(String, Instant, bool)>,
    lang: Lang,
    // play on the native runtime
    play_rx: Option<Receiver<Result<crate::play::PlayReport, String>>>,
    play_for: Option<PathBuf>,
    play_report: Option<(PathBuf, Result<crate::play::PlayReport, String>)>,
    play_frame: Option<egui::TextureHandle>,
    /// the running game's picture: its file, texture and sequence number
    play_live: Option<(PathBuf, Option<egui::TextureHandle>, u32)>,
    /// the gamepad as the game window's keyboard holds it
    play_keys: Arc<std::sync::Mutex<crate::play::Pad>>,
    /// fetching a community map of names: for which title, and the result
    names_rx: Option<(u32, std::sync::mpsc::Receiver<Result<usize, String>>)>,
    /// the XDK library scan (xdksig.rs) running for a game
    xdk_rx: Option<std::sync::mpsc::Receiver<Result<(usize, usize, usize, u16), String>>>,
    /// working out the open project's source files
    sources_rx: Option<(PathBuf, std::sync::mpsc::Receiver<Result<crate::sources::Sources, String>>)>,
    /// functions converted to C++ or Rust, by project, function and language
    conv: HashMap<(PathBuf, String, CodeTab), Converted>,
    /// the conversion running now
    conv_rx: Option<((PathBuf, String, CodeTab), Receiver<Converted>)>,
    play_secs: u32,
    play_cancel: Arc<AtomicBool>,
}

impl App {
    pub fn new(cc: &eframe::CreationContext) -> App {
        theme(&cc.egui_ctx);
        let mut a = App {
            s: Settings::load(), page: Page::Library, games: Vec::new(), states: HashMap::new(), covers: HashMap::new(),
            scan_rx: None, scanning: false, search: String::new(), library_filter: 0, sel: None, job_rx: None, job_game: None,
            stage: String::new(), frac: 0.0, log: Vec::new(), show_log: false, cancel: Arc::new(AtomicBool::new(false)),
            then_build: true, build_rx: None, build_prog: (0, 0), project: None, func_filter: String::new(), func_sel: None,
            show_functions: false, drafts: HashMap::new(), tab: CodeTab::C, code: None, fail_filter: String::new(), error_for: None, t_start: Instant::now(), shot_frames: 0,
            files: None, file_filter: String::new(), file_sel: Default::default(), extract_rx: None, extract_prog: (0, 0),
            strsym: None, str_filter: String::new(), str_symbols: false,
            hex: None, hex_section: None, hex_goto: String::new(), hex_scroll: None,
            notes: Default::default(), note_draft: String::new(), note_for: None, toast: None, lang: Lang::C,
            play_rx: None, play_for: None, play_report: None, play_frame: None, play_live: None, play_keys: Default::default(), names_rx: None, xdk_rx: None, sources_rx: None, conv: HashMap::new(), conv_rx: None, play_secs: 0, play_cancel: Arc::new(AtomicBool::new(false)),
        };
        a.scan();
        a
    }

    fn busy(&self) -> bool { self.job_rx.is_some() || self.build_rx.is_some() }

    fn scan(&mut self) {
        if self.scanning { return; }
        self.games.clear();
        self.sel = None;
        let root = PathBuf::from(&self.s.games_dir);
        let (tx, rx) = channel();
        std::thread::spawn(move || {
            for p in project::find_games(&root) {
                if let Ok(g) = Game::load(&p) { if tx.send(Some(g)).is_err() { return; } }
            }
            let _ = tx.send(None);
        });
        self.scan_rx = Some(rx);
        self.scanning = true;
    }

    fn refresh_state(&mut self, i: usize) {
        let g = &self.games[i];
        let dir = g.project_dir(&self.s.projects_dir);
        let exported = Project::exported(&dir);
        let functions = if exported {
            std::fs::read_to_string(dir.join("export").join("functions.json")).ok()
                .map(|t| t.matches("\"name\"").count()).unwrap_or(0)
        } else { 0 };
        let build = BuildReport::load(&dir);
        self.states.insert(g.path.clone(), GameState { exported, functions, build });
    }

    fn poll(&mut self, ctx: &egui::Context) {
        if let Some(rx) = &self.scan_rx {
            let mut added = Vec::new();
            let mut done = false;
            while let Ok(m) = rx.try_recv() { match m { Some(g) => added.push(g), None => done = true } }
            for mut g in added {
                // the same game twice (folder and .iso): one tile, the folder first
                if let Some(j) = self.games.iter().position(|x| x.info.title_id == g.info.title_id && x.info.title == g.info.title) {
                    if g.source == project::Source::Folder && self.games[j].source != project::Source::Folder {
                        let old = std::mem::replace(&mut self.games[j], g);
                        self.games[j].also = old.also;
                        self.games[j].also.push(old.path.clone());
                        if let Some(t) = self.covers.remove(&old.path) { self.covers.insert(self.games[j].path.clone(), t); }
                        if let Some(s) = self.states.remove(&old.path) { self.states.insert(self.games[j].path.clone(), s); }
                    } else {
                        self.games[j].also.push(g.path.clone());
                    }
                    continue;
                }
                g.also.clear();
                if let Some((w, h, rgba)) = &g.image {
                    let img = egui::ColorImage::from_rgba_unmultiplied([*w, *h], rgba);
                    self.covers.insert(g.path.clone(), ctx.load_texture(g.path.to_string_lossy(), img, egui::TextureOptions::LINEAR));
                }
                self.games.push(g);
                let i = self.games.len() - 1;
                self.refresh_state(i);
            }
            if done { self.scan_rx = None; self.scanning = false; }
            ctx.request_repaint();
        }
        if let Some(rx) = &self.job_rx {
            let mut fin = None;
            while let Ok(ev) = rx.try_recv() {
                match ev {
                    ghidra::Event::Log(m) => { self.log.push(m); }
                    ghidra::Event::Stage(m, f) => { self.stage = m; self.frac = f; }
                    ghidra::Event::Done(r) => fin = Some(r),
                }
            }
            if self.log.len() > 4000 { let n = self.log.len() - 3000; self.log.drain(..n); }
            if let Some(r) = fin {
                self.job_rx = None;
                let gi = self.job_game.take();
                if let Some(i) = gi { self.refresh_state(i); }
                match r {
                    Ok(dir) => {
                        self.stage = "Decompiled".into();
                        self.open_project(&dir);
                        if self.then_build { self.start_build(); self.page = Page::Build; } else { self.page = Page::Code; }
                    }
                    Err(e) => { self.stage = format!("Failed: {}", e); self.log.push(format!("ERROR: {}", e)); self.show_log = true; }
                }
            }
            ctx.request_repaint_after(std::time::Duration::from_millis(100));
        }
        if let Some(rx) = &self.build_rx {
            let mut fin = None;
            while let Ok(ev) = rx.try_recv() {
                match ev {
                    BuildEvent::Log(m) => {
                        if !m.contains('\n') && m.len() < 120 { self.stage = m.clone(); }
                        self.log.push(m);
                    }
                    BuildEvent::Progress(a, b) => self.build_prog = (a, b),
                    BuildEvent::Finished(r) => fin = Some(r),
                }
            }
            if let Some(r) = fin {
                self.build_rx = None;
                match r {
                    Ok(rep) => {
                        self.stage = match self.lang {
                            Lang::RustC => format!("Rust: {} of {} functions translated", rep.ok, rep.total),
                            l => format!("Built as {}: {} of {} functions compile", l.name(), rep.ok, rep.total),
                        };
                        let m = self.stage.clone();
                        self.say(&m, false);
                    }
                    Err(e) => { self.stage = format!("Build failed: {}", e); self.show_log = true; }
                }
                if let Some(i) = self.sel { self.refresh_state(i); }
            }
            ctx.request_repaint_after(std::time::Duration::from_millis(100));
        }
    }

    fn start_decompile(&mut self, i: usize) {
        if self.busy() { return; }
        let g = self.games[i].clone();
        let dir = g.project_dir(&self.s.projects_dir);
        let s = self.s.clone();
        self.cancel = Arc::new(AtomicBool::new(false));
        let cancel = self.cancel.clone();
        let (tx, rx) = channel();
        self.job_rx = Some(rx);
        self.job_game = Some(i);
        self.stage = "Starting".into();
        self.frac = 0.0;
        self.log.push(format!("── Decompiling {} ──", g.info.title));
        std::thread::spawn(move || {
            let r = ghidra::decompile(&g.path, &dir, &s, &tx, cancel);
            let _ = tx.send(ghidra::Event::Done(r));
        });
    }

    fn start_build(&mut self) { self.start_build_lang(Lang::C) }

    /// build as C or C++; `rust` translates to Rust with c2rust (its C is checked first)
    fn start_build_lang(&mut self, lang: Lang) {
        if self.build_rx.is_some() { return; }
        let Some(p) = &self.project else { return };
        let dir = p.dir.clone();
        let (tx, rx) = channel();
        self.build_rx = Some(rx);
        self.build_prog = (0, 0);
        self.frac = 0.;
        self.lang = lang;
        self.stage = match lang { Lang::C => "Building the C".into(), Lang::Cpp => "Building as C++".into(), Lang::RustC => "Translating to Rust".into() };
        self.log.push(format!("── {} ──", self.stage));
        self.cancel = Arc::new(AtomicBool::new(false));
        let cancel = self.cancel.clone();
        std::thread::spawn(move || {
            let r = if lang == Lang::RustC {
                match crate::rust::to_rust(&dir, &tx, cancel) {
                    Ok(r) => {
                        let _ = tx.send(BuildEvent::Log(format!("Rust: {} of {} functions translated, {} .rs files in {}", r.translated, r.total, r.rs_files, r.dir.display())));
                        BuildReport::load_lang(&dir, Lang::RustC).ok_or("no report".to_string())
                    }
                    Err(e) => Err(e),
                }
            } else {
                builder::build_lang(&dir, lang, &tx, cancel)
            };
            let _ = tx.send(BuildEvent::Finished(r));
        });
    }

    fn open_project(&mut self, dir: &Path) {
        self.drafts.retain(|_, draft| draft.dirty() || draft.running());
        self.conv.retain(|(path,_,_),_| path != dir);
        let p = Project::load(dir);
        if !p.sources_known() && Project::exported(dir) {
            let (tx, rx) = channel();
            self.sources_rx = Some((dir.to_path_buf(), rx));
            let (d, fs, src) = (dir.to_path_buf(), p.functions.clone(), p.manifest.source.clone());
            std::thread::spawn(move || {
                let sections = crate::project::Game::load(Path::new(&src))
                    .map(|g| g.info.sections.iter().map(|s| (s.va, s.va + s.vsize)).collect::<Vec<_>>()).unwrap_or_default();
                let _ = tx.send(crate::sources::compute(&d, &fs, &sections));
            });
        }
        self.notes = p.notes();
        self.project = Some(p);
        self.note_for = None;
        self.strsym = None;
        self.func_sel = None;
        self.code = None;
        self.error_for = None;
    }

    fn select_game(&mut self, i: usize) {
        self.sel = Some(i);
        self.page = Page::Game;
        let dir = self.games[i].project_dir(&self.s.projects_dir);
        if Project::exported(&dir) {
            if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(true) { self.open_project(&dir); }
        } else if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(false) {
            self.project = None;
        }
    }

    fn open_function(&mut self, name: &str) {
        if let Some(p) = &self.project {
            if let Some(i) = p.functions.iter().position(|f| f.name == name) {
                self.func_sel = Some(i);
                self.code = None;
                self.page = Page::Code;
            }
        }
    }

    // ---- sidebar ----------------------------------------------------------------------------------------
    fn sidebar(&mut self, ctx: &egui::Context) {
        egui::SidePanel::left("side").exact_width(238.0).resizable(false)
            .frame(Frame::new().fill(BG_SIDEBAR).stroke(Stroke::new(1.00_f32, BORDER)).inner_margin(Margin::same(18)))
            .show(ctx, |ui| {
                let compact = ui.available_height() < 680.;
                let (brand, _) = ui.allocate_exact_size(Vec2::new(ui.available_width(), if compact {44.} else {64.}), egui::Sense::hover());
                let p = ui.painter();
                let c = brand.left_center() + Vec2::new(22.,0.);
                p.circle_filled(c, 20., GREEN);
                for sign in [-1.,1.] {
                    let points = [(-13.,-13.),(-4.,-10.),(12.,12.),(3.,6.)]
                        .map(|(x,y)| c + Vec2::new(x*sign,y));
                    p.add(egui::Shape::convex_polygon(points.to_vec(), BG_ROOT, Stroke::NONE));
                }
                p.text(c+Vec2::new(32.,-1.),egui::Align2::LEFT_CENTER,"Xbox Studio",egui::FontId::new(22.,egui::FontFamily::Name("bold".into())),TEXT);
                ui.add_space(8.);
                let have_game = self.sel.is_some();
                let have_proj = self.project.is_some();
                let items = [("Library", Page::Library, true), ("Game", Page::Game, have_game),
                             ("Disc Files", Page::Files, have_game), ("Hex Inspector", Page::Hex, have_game),
                             ("Code", Page::Code, have_proj), ("Strings & Symbols", Page::Strings, have_proj),
                             ("Build", Page::Build, have_proj), ("Ghidra Pipeline", Page::Pipeline, true),
                             ("Settings", Page::Settings, true)];
                // the bottom of the sidebar first, so the page list above can never run under it
                egui::TopBottomPanel::bottom("side_bottom").frame(Frame::new()).show_separator_line(false).show_inside(ui, |ui| {
                    ui.add_space(8.0);
                    if self.busy() {
                        ui.label(bold("WORKING", 11.0).color(GREEN));
                        ui.label(RichText::new(&self.stage).size(12.0).color(TEXT_DIM));
                        let frac = if self.build_rx.is_some() && self.build_prog.1 > 0 { self.build_prog.0 as f32 / self.build_prog.1 as f32 } else { self.frac };
                        ui.add(egui::ProgressBar::new(frac).desired_height(8.0).fill(GREEN).corner_radius(CornerRadius::same(4)));
                        ui.add_space(6.0);
                    }
                    ui.columns(2, |c| {
                        let w = c[0].available_width();
                        if c[0].add(ghost_button("Open").min_size(Vec2::new(w, 34.0))).on_hover_text("Open an existing Xbox Studio project folder").clicked() {
                            if let Some(d) = rfd::FileDialog::new().set_directory(&self.s.projects_dir).pick_folder() {
                                if Project::exported(&d) { self.open_project(&d); self.page = Page::Code; }
                                else { self.say("That folder is not a decompiled Xbox Studio project", true); }
                            }
                        }
                        let run = config::ghidra_run(&self.s.ghidra_dir);
                        if c[1].add_enabled(run.is_some(), ghost_button("Ghidra").min_size(Vec2::new(w, 34.0))).on_hover_text("Open the Ghidra window (with this game's project when there is one)").clicked() {
                            let mut cmd = crate::plat::cmd(run.unwrap());
                            if let Some(p) = &self.project { let gpr = p.dir.join("ghidra").join("game.gpr"); if gpr.is_file() { cmd.arg(gpr); } }
                            let _ = cmd.spawn();
                        }
                    });
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(format!("{} games", self.games.len())).size(12.0).color(TEXT_DIM));
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if ui.add(egui::Button::new(RichText::new(if self.show_log { "Hide log" } else { "Show log" }).size(12.5).color(TEXT_DIM))
                                .fill(Color32::TRANSPARENT)).clicked() { self.show_log = !self.show_log; }
                        });
                    });
                });
                egui::ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
                    if compact { ui.spacing_mut().item_spacing.y = 3.; }
                    for (index, (label, page, enabled)) in items.into_iter().enumerate() {
                        if let Some(group) = match index { 0=>Some("COLLECTION"), 1=>Some("WORKSPACE"), 7=>Some("TOOLS"), _=>None } {
                            if index > 0 { ui.add_space(if compact {5.} else {12.}); }
                            ui.horizontal(|ui| { ui.add_space(12.); ui.label(bold(group,10.5).color(TEXT_DIM)); });
                        }
                        let active = self.page == page;
                        let (r,response) = ui.allocate_exact_size(Vec2::new(ui.available_width(),if compact {31.} else {38.}), if enabled {egui::Sense::click()} else {egui::Sense::hover()});
                        let p = ui.painter();
                        if active || (enabled && response.hovered()) {
                            p.rect_filled(r,8,if active {GREEN_DEEP} else {BG_CARD_HI});
                        }
                        let color = if active {GREEN} else if enabled {TEXT} else {Color32::from_rgb(124,135,152)};
                        let c = r.left_center()+Vec2::new(21.,0.);
                        nav_icon(p,c,page,color);
                        p.text(c+Vec2::new(21.,0.),egui::Align2::LEFT_CENTER,label,egui::FontId::proportional(15.),color);
                        if enabled {
                            if response.on_hover_cursor(egui::CursorIcon::PointingHand).clicked() { self.page = page; }
                        } else {
                            response.on_hover_text(if index < 4 {"Select a game in Library"} else {"Open a decompiled project"});
                        }
                    }
                });
            });
    }

    // ---- library ----------------------------------------------------------------------------------------
    fn library(&mut self, ui: &mut egui::Ui) {
        ui.horizontal(|ui| {
            ui.label(bold("Game library",32.).color(TEXT));
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                if ui.add(ghost_button("⟳  Rescan")).clicked() { self.scan(); }
                ui.add(egui::TextEdit::singleline(&mut self.search).hint_text("Search games or title ID").desired_width(214.).margin(Margin::symmetric(12,10)));
            });
        });
        ui.add_space(10.);
        if self.games.is_empty() {
            card().show(ui, |ui| {
                ui.set_width(ui.available_width());
                if self.scanning { ui.horizontal(|ui| { ui.spinner(); ui.label(bold("Reading your games…", 18.0).color(TEXT)); }); }
                else {
                    ui.label(bold("No Xbox games found", 20.0).color(TEXT));
                    ui.label(RichText::new(format!("Put game folders (with default.xbe) or .iso images in {} or choose another folder in Settings.", self.s.games_dir)).color(TEXT_DIM));
                }
            });
            return;
        }
        let count = self.games.len();
        let exported = self.games.iter().filter(|g| self.states.get(&g.path).is_some_and(|s|s.exported)).count();
        let built = self.games.iter().filter(|g| self.states.get(&g.path).is_some_and(|s|s.build.is_some())).count();
        ui.horizontal(|ui| {
            ui.spacing_mut().item_spacing.x = 22.;
            for (index,(label,n)) in [("All games",count),("Decompiled",exported),("Build reports",built)].into_iter().enumerate() {
                let on = self.library_filter == index;
                let r = ui.add(egui::Label::new(bold(format!("{label}  {n}"),14.).color(if on {GREEN} else {TEXT_DIM})).sense(egui::Sense::click())).on_hover_cursor(egui::CursorIcon::PointingHand);
                if r.clicked() { self.library_filter = index; }
                if on || r.hovered() {
                    ui.painter().hline(r.rect.x_range(), r.rect.bottom()+8., Stroke::new(2.0_f32,GREEN));
                }
            }
            if ui.available_width()>250. {
                ui.with_layout(Layout::right_to_left(Align::Center),|ui| {
                    ui.add(egui::Label::new(RichText::new(&self.s.games_dir).size(13.).color(TEXT_DIM)).truncate()).on_hover_text(&self.s.games_dir);
                });
            }
        });
        ui.add_space(17.);
        let q = self.search.trim().to_lowercase();
        let shown: Vec<usize> = (0..count).filter(|&i| {
            let g = &self.games[i];
            let state = self.states.get(&g.path);
            let pass = match self.library_filter {
                1 => state.is_some_and(|s|s.exported),
                2 => state.is_some_and(|s|s.build.is_some()),
                _ => true,
            };
            pass && (q.is_empty() || g.info.title.to_lowercase().contains(&q) || g.info.title_id_text().to_lowercase().contains(&q))
        }).collect();
        if shown.is_empty() {
            ui.horizontal(|ui| {
                ui.label("No games match these filters.");
                if ui.add(ghost_button("Show all games")).clicked() {self.library_filter=0; self.search.clear();}
            });
        }
        egui::ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
            let width = ui.available_width()-10.;
            let gap = 18.;
            let cols = ((width+gap)/220.).floor().max(1.) as usize;
            let w = ((width+gap)/cols as f32-gap).floor();
            ui.spacing_mut().item_spacing = Vec2::splat(gap);
            for row in shown.chunks(cols) {
                ui.horizontal(|ui| {
                    for &i in row {
                        if self.game_card(ui,i,w) { self.select_game(i); }
                    }
                });
            }
        });
    }

    fn game_card(&mut self, ui: &mut egui::Ui, i: usize, w: f32) -> bool {
        let g = &self.games[i];
        let st = self.states.get(&g.path);
        let (rect, resp) = ui.allocate_exact_size(Vec2::new(w,w+91.),egui::Sense::click());
        let hover = resp.hovered() || resp.has_focus();
        let p = ui.painter_at(rect);
        p.rect_filled(rect,13,if hover {BG_CARD_HI} else {BG_CARD});
        let art = egui::Rect::from_min_size(rect.min, Vec2::splat(w));
        let corners = CornerRadius {nw:13,ne:13,sw:0,se:0};
        if let Some(t) = self.covers.get(&g.path) {
            egui::Image::new(egui::load::SizedTexture::new(t.id(), art.size())).corner_radius(corners).paint_at(ui, art);
        } else {
            p.rect_filled(art,corners,BG_INPUT);
            p.circle_stroke(art.center(),w*0.26,Stroke::new(2.0_f32,BORDER));
            p.circle_stroke(art.center(),w*0.07,Stroke::new(3.0_f32,GREEN));
        }
        let font = |size|egui::FontId::new(size,egui::FontFamily::Name("bold".into()));
        let src = p.layout_no_wrap(g.sources(),font(10.5),TEXT);
        let badge = egui::Rect::from_min_size(art.left_top()+Vec2::splat(11.),src.size()+Vec2::new(16.,8.));
        p.rect_filled(badge,6,Color32::from_black_alpha(185));
        p.galley(badge.min+Vec2::new(8.,4.),src,TEXT);
        let origin = art.left_bottom()+Vec2::new(14.,10.);
        let mut job = egui::text::LayoutJob::simple(g.info.title.clone(),font(15.),TEXT,w-28.);
        job.wrap.max_rows=2;
        job.wrap.break_anywhere=false;
        p.galley(origin,p.layout_job(job),TEXT);
        let (status,color) = match st {
            Some(s) if s.build.is_some() => {
                let b = s.build.as_ref().unwrap();
                (format!("{}% built",b.ok*100/b.total.max(1)),GREEN)
            },
            Some(s) if s.exported => (format!("{} functions",s.functions),LIME),
            _ => ("Game only".into(),TEXT_DIM),
        };
        let y = rect.bottom()-21.;
        p.text(egui::pos2(origin.x,y),egui::Align2::LEFT_CENTER,g.info.title_id_text(),egui::FontId::monospace(12.),TEXT_DIM);
        let label = p.text(egui::pos2(rect.right()-14.,y),egui::Align2::RIGHT_CENTER,status,egui::FontId::proportional(13.),color);
        p.circle_filled(label.left_center()-Vec2::new(9.,0.),3.,color);
        p.rect_stroke(rect,13,if hover {Stroke::new(2.0_f32,GREEN)} else {Stroke::new(1.0_f32,BORDER)},egui::StrokeKind::Inside);
        if self.job_game == Some(i) {
            p.hline(origin.x..=origin.x+(w-28.)*self.frac,rect.bottom()-5.,Stroke::new(3.0_f32,GREEN));
        }
        resp.on_hover_cursor(egui::CursorIcon::PointingHand).on_hover_text(format!("{} · XDK {}",g.info.title,g.info.xdk())).clicked()
    }

    // ---- game page --------------------------------------------------------------------------------------
    fn game_page(&mut self, ui: &mut egui::Ui) {
        let Some(i) = self.sel else { return };
        let g = self.games[i].clone();
        let x = &g.info;
        let dir = g.project_dir(&self.s.projects_dir);
        let exported = self.states.get(&g.path).map(|s| s.exported).unwrap_or(false);
        let mut sa = egui::ScrollArea::vertical().auto_shrink([false, false]);
        if let Some(y) = std::env::var("XBOXSTUDIO_SCROLL").ok().and_then(|s| s.parse::<f32>().ok()) { sa = sa.vertical_scroll_offset(y); }
        let page_w = ui.available_width();
        sa.show(ui, |ui| {
            ui.set_max_width(page_w - 14.0);
            // hero
            let hero = card().fill(BG_CARD).inner_margin(Margin::same(24));
            hero.show(ui, |ui| {
                ui.set_width(ui.available_width());

                ui.horizontal(|ui| {
                    let art = Vec2::splat((page_w*0.24).clamp(144.,220.));
                    if let Some(t) = self.covers.get(&g.path) {
                        ui.add(egui::Image::new(egui::load::SizedTexture::new(t.id(), art)).corner_radius(CornerRadius::same(16)));
                    } else {
                        let (r, _) = ui.allocate_exact_size(art, egui::Sense::hover());
                        ui.painter().rect_filled(r, CornerRadius::same(16), BG_INPUT);
                    }
                    ui.add_space(18.0);
                    ui.vertical(|ui| {
                        ui.label(bold(&x.title, if page_w < 820. {26.} else {32.}).color(TEXT));
                        ui.add_space(4.0);
                        ui.horizontal_wrapped(|ui| {
                            chip(ui, &x.title_id_text(), GREEN);
                            chip(ui, &format!("XDK {}", x.xdk()), LIME);
                            chip(ui, &x.region_text(), TEXT_DIM);
                            chip(ui, &x.kind.to_uppercase(), TEXT_DIM);
                            chip(ui, &g.sources(), TEXT_DIM);
                        });
                        ui.add_space(10.0);
                        ui.label(RichText::new(format!("{} of x86 code in {} sections  ·  {} kernel calls  ·  entry 0x{:08X}",
                            fmt_size(x.code_size()), x.sections.len(), x.kernel_imports.len(), x.entry)).size(14.0).color(TEXT_DIM));
                        ui.label(RichText::new(g.path.to_string_lossy()).size(12.0).color(TEXT_DIM.gamma_multiply(0.7)));
                        ui.add_space(16.0);
                        ui.horizontal(|ui| {
                            let playing = self.play_rx.is_some();
                            if ui.add_enabled(!playing, big_button("▶  Play", GREEN, !playing))
                                .on_hover_text("Run the game on Xbox Studio's own runtime (no emulator) and report how far it gets").clicked() {
                                self.start_play(i);
                            }
                            ui.add_enabled_ui(!playing, |ui| {
                                let duration = if self.play_secs == 0 { "Until stopped".to_owned() } else { format!("{} s", self.play_secs) };
                                egui::ComboBox::from_id_salt("play_secs").width(126.).selected_text(duration).show_ui(ui, |ui| {
                                    ui.selectable_value(&mut self.play_secs, 0, "Until stopped");
                                    for s in [10u32, 20, 60, 300] { ui.selectable_value(&mut self.play_secs, s, format!("{s} s")); }
                                });
                            });
                            ui.label(RichText::new("Native runtime").size(12.0).color(TEXT_DIM));
                        });
                    });
                });
                ui.add_space(4.);
                ui.separator();
                ui.add_space(8.0);
                ui.horizontal_wrapped(|ui| {
                    let busy = self.busy();
                    let ready = config::headless(&self.s.ghidra_dir).is_some();
                    let label = if exported { "Rebuild C" } else { "Decompile & Build C" };
                    let enabled = !busy && (exported || ready);
                    if ui.add_enabled(enabled, big_button(label, GREEN, enabled))
                        .on_hover_text("Build a 32-bit library from the exported functions. Play runs the original XBE.")
                        .clicked() {
                        if exported {
                            self.open_project(&dir);
                            self.start_build();
                            self.page = Page::Build;
                        } else {
                            self.then_build = true;
                            self.start_decompile(i);
                        }
                    }
                    if exported && ui.add(ghost_button("Browse code")).clicked() {
                        if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(true) { self.open_project(&dir); }
                        self.page = Page::Code;
                    }
                    if ui.add_enabled(!busy && ready, ghost_button(if exported { "Decompile again" } else { "Decompile only" }))
                        .on_hover_text("Run Ghidra and open the exported code. Previous exports are backed up in the project.")
                        .clicked() {
                        self.then_build = false;
                        self.start_decompile(i);
                    }
                    if dir.is_dir() && ui.add(ghost_button("Project folder")).clicked() {
                        crate::plat::open(&dir);
                    }
                    if dir.join("ghidra").join("game.gpr").is_file() {
                        if let Some(run) = config::ghidra_run(&self.s.ghidra_dir) {
                            if ui.add(ghost_button("Open in Ghidra")).clicked() {
                                let _ = crate::plat::cmd(run).arg(dir.join("ghidra").join("game.gpr")).spawn();
                            }
                        }
                    }
                });
                ui.horizontal_wrapped(|ui| {
                    if ui.add(ghost_button("Disc files")).clicked() { self.page = Page::Files; }
                    if ui.add(ghost_button("Hex")).clicked() { self.page = Page::Hex; }
                    if ui.add(ghost_button("Save XBE…")).clicked() { self.save_xbe(false); }
                    if ui.add(ghost_button("Save as PE…")).on_hover_text("The game.exe Ghidra gets: opens in any PE tool (IDA, x32dbg, Binary Ninja)").clicked() { self.save_xbe(true); }
                    if exported {
                        if ui.add_enabled(!self.busy(), ghost_button("Build C++")).on_hover_text("Build the code as a C++ project (export/cpp)").clicked() {
                            if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(true) { self.open_project(&dir); }
                            self.start_build_lang(Lang::Cpp);
                            self.page = Page::Build;
                        }
                        let rust_ok = crate::rust::c2rust().is_some();
                        if ui.add_enabled(!self.busy() && rust_ok, ghost_button("Build Rust")).on_hover_text(if rust_ok { "Translate the C to Rust with c2rust (export/rust)" } else { "c2rust is not installed" }).clicked() {
                            if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(true) { self.open_project(&dir); }
                            self.start_build_lang(Lang::RustC);
                            self.page = Page::Build;
                        }
                    }
                });
                if g.info.title_id == 0x45410079 &&
                    ui.checkbox(&mut self.s.bond_short_intro, "Shorten 007 opening films").changed() { self.s.save(); }
                if config::headless(&self.s.ghidra_dir).is_none() {
                    ui.label(RichText::new("Ghidra was not found: set its folder in Settings").color(AMBER));
                }
                if self.job_game == Some(i) || (self.build_rx.is_some() && self.project.as_ref().map(|p| p.dir == dir).unwrap_or(false)) {
                    ui.add_space(12.0);
                    let frac = if self.build_rx.is_some() && self.build_prog.1 > 0 { self.build_prog.0 as f32 / self.build_prog.1 as f32 } else { self.frac };
                    ui.add(egui::ProgressBar::new(frac).desired_width(520.0).desired_height(12.0).fill(GREEN).corner_radius(CornerRadius::same(6)));
                    ui.horizontal(|ui| {
                        ui.spinner();
                        ui.label(RichText::new(&self.stage).color(TEXT));
                        if self.busy() && ui.small_button("Cancel").clicked() { self.cancel.store(true, Ordering::Relaxed); }
                    });
                } else if !self.stage.is_empty() && self.project.as_ref().map(|p| p.dir == dir).unwrap_or(false) {
                    ui.add_space(8.0);
                    ui.label(RichText::new(&self.stage).color(if self.stage.starts_with("Fail") || self.stage.starts_with("Build failed") { RED } else { GREEN }));
                }
            });
            ui.add_space(16.0);
            self.play_card(ui, &g);
            self.names_card(ui, &g);
            if let Some(st) = self.states.get(&g.path) {
                if st.exported {
                    ui.horizontal(|ui| {
                        stat(ui, "functions decompiled", &st.functions.to_string(), GREEN);
                        if let Some(b) = &st.build {
                            stat(ui, "compile as C", &format!("{}%", b.ok * 100 / b.total.max(1)), LIME);
                            stat(ui, "functions that fail", &b.failed.len().to_string(), if b.failed.is_empty() { GREEN } else { AMBER });
                        }
                    });
                    ui.add_space(16.0);
                }
            }
            // three panels: sections, libraries, kernel calls
            ui.columns(3, |cols| {
                card().show(&mut cols[0], |ui| {
                    ui.set_min_height(380.0);
                    ui.label(bold("Sections", 19.0).color(TEXT));
                    ui.add_space(6.0);
                    egui::ScrollArea::vertical().id_salt("secs").max_height(340.0).show(ui, |ui| {
                        for s in &x.sections {
                            ui.horizontal(|ui| {
                                ui.label(RichText::new(&s.name).monospace().color(if s.executable() { GREEN } else { TEXT }));
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    ui.label(RichText::new(fmt_size(s.vsize as u64)).size(12.0).color(TEXT_DIM));
                                    ui.label(RichText::new(format!("{:08X}", s.va)).monospace().size(12.0).color(TEXT_DIM));
                                    let mut f = String::new();
                                    if s.executable() { f.push('X'); }
                                    if s.writable() { f.push('W'); }
                                    if !s.preload() { f.push('~'); }
                                    ui.label(bold(f, 11.0).color(LIME));
                                });
                            });
                        }
                    });
                });
                card().show(&mut cols[1], |ui| {
                    ui.set_min_height(380.0);
                    ui.label(bold("XDK libraries", 19.0).color(TEXT));
                    ui.add_space(6.0);
                    for l in &x.libraries {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new(&l.name).monospace().color(TEXT));
                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                ui.label(RichText::new(format!("{}.{}.{}", l.major, l.minor, l.build)).size(12.5).color(TEXT_DIM));
                            });
                        });
                    }
                });
                card().show(&mut cols[2], |ui| {
                    ui.set_min_height(380.0);
                    ui.label(bold("Kernel calls", 19.0).color(TEXT));
                    ui.label(RichText::new("xboxkrnl.exe functions the game imports").size(12.0).color(TEXT_DIM));
                    ui.add_space(6.0);
                    egui::ScrollArea::vertical().id_salt("kern").max_height(320.0).show(ui, |ui| {
                        for &o in &x.kernel_imports {
                            ui.horizontal(|ui| {
                                ui.label(RichText::new(format!("{:3}", o)).monospace().size(12.0).color(TEXT_DIM));
                                ui.label(RichText::new(kernel::name(o).unwrap_or("?")).monospace().color(GREEN));
                            });
                        }
                    });
                });
            });
        });
    }

    /// convert one function to C++ or Rust in the background (shown on its tab when done)
    fn convert(&mut self, dir: &Path, name: &str, to: CodeTab) {
        let key = (dir.to_path_buf(), name.to_string(), to);
        if self.conv_rx.is_some() || self.conv.contains_key(&key) { return; }
        let (tx, rx) = channel();
        let (d, n) = (dir.to_path_buf(), name.to_string());
        std::thread::spawn(move || {
            let r = if to == CodeTab::Rust {
                crate::rust::rust_one(&d, &n).map(|t| (t, None))
            } else {
                crate::builder::convert_one(&d, Lang::Cpp, &n).map(|o| (o.code, o.error))
            };
            let _ = tx.send(r);
        });
        self.conv_rx = Some((key, rx));
    }

    // ---- code browser -----------------------------------------------------------------------------------
    fn code_page(&mut self, ui: &mut egui::Ui) {
        if let Some((key, rx)) = &self.conv_rx {
            match rx.try_recv() {
                Ok(r) => { let key = key.clone(); self.conv.insert(key, r); self.conv_rx = None; self.code = None; }
                Err(std::sync::mpsc::TryRecvError::Disconnected) => {
                    let key = key.clone(); self.conv.insert(key, Err("The conversion stopped unexpectedly".into())); self.conv_rx = None; self.code = None;
                }
                Err(_) => ui.ctx().request_repaint_after(std::time::Duration::from_millis(150)),
            }
        }
        if let Some((d, rx)) = &self.sources_rx {
            if let Ok(r) = rx.try_recv() {
                let d = d.clone();
                self.sources_rx = None;
                if let (Ok(s), Some(p)) = (r, self.project.as_mut()) { if p.dir == d { p.sources = s; } }
            } else { ui.ctx().request_repaint_after(std::time::Duration::from_millis(200)); }
        }
        let Some(p) = &self.project else { return };
        let title = format!("{}  ·  {}", p.manifest.title, p.manifest.title_id);
        let editing = self.tab == CodeTab::Edit && self.func_sel.is_some();
        if editing {
            ui.horizontal(|ui| {
                if ui.add(ghost_button(if self.show_functions {"Hide functions"} else {"Functions"})).clicked() {
                    self.show_functions = !self.show_functions;
                }
                ui.label(RichText::new(&title).color(TEXT_DIM));
            });
            ui.add_space(8.);
        } else { header(ui,"Code",&title); }
        if !editing || self.show_functions {
        let q = self.func_filter.to_lowercase();
        let list: Vec<usize> = (0..p.functions.len()).filter(|&i| {
            q.is_empty() || p.functions[i].name.to_lowercase().contains(&q) || p.functions[i].address.to_lowercase().contains(&q)
                || p.source_of(&p.functions[i]).is_some_and(|s| s.0.to_lowercase().contains(&q))
        }).collect();
        let mut pick = None;
        egui::SidePanel::left("funcs").resizable(true).default_width(330.0).min_width(240.0)
            .frame(Frame::new().fill(BG_CARD).corner_radius(CornerRadius::same(16)).inner_margin(Margin::same(12)).stroke(Stroke::new(1.00_f32, BORDER)))
            .show_inside(ui, |ui| {
                ui.add(egui::TextEdit::singleline(&mut self.func_filter).hint_text("🔍  Function, address or source file").desired_width(f32::INFINITY).margin(Margin::symmetric(10, 8)));
                ui.label(RichText::new(format!("{} functions", list.len())).size(12.0).color(TEXT_DIM));
                ui.add_space(4.0);
                let fs = &self.project.as_ref().unwrap().functions;
                egui::ScrollArea::vertical().auto_shrink([false, false]).show_rows(ui, 26.0, list.len(), |ui, range| {
                    for &i in &list[range] {
                        let f = &fs[i];
                        let sel = self.func_sel == Some(i);
                        let txt = RichText::new(format!("{}  {}", &f.address, &f.name)).monospace().size(12.5)
                            .color(if sel { Color32::BLACK } else if f.decompiled { TEXT } else { TEXT_DIM });
                        let b = egui::Button::new(txt).fill(if sel { GREEN } else { Color32::TRANSPARENT })
                            .corner_radius(CornerRadius::same(8)).min_size(Vec2::new(ui.available_width(), 24.0));
                        if ui.add(b).clicked() { pick = Some(i); }
                    }
                });
            });
        if let Some(i) = pick { self.func_sel = Some(i); self.code = None; self.error_for = None; self.show_functions=false; }
        }
        let p = self.project.as_ref().unwrap();
        let Some(fi) = self.func_sel else {
            ui.centered_and_justified(|ui| { ui.label(bold("Pick a function on the left", 20.0).color(TEXT_DIM)); });
            return;
        };
        let f = p.functions[fi].clone();
        // details and your notes, on the right
        if self.note_for.as_deref() != Some(f.address.as_str()) {
            self.note_draft = self.notes.get(&f.address).cloned().unwrap_or_default();
            self.note_for = Some(f.address.clone());
        }
        let mut want: Option<CodeTab> = None;
        if self.tab != CodeTab::Edit && ui.available_width() > 760.0 { egui::SidePanel::right("details").resizable(true).default_width(270.0).min_width(220.0)
            .frame(Frame::new().fill(BG_CARD).corner_radius(CornerRadius::same(16)).inner_margin(Margin::same(14)).stroke(Stroke::new(1.00_f32, BORDER)))
            .show_inside(ui, |ui| {
                ui.label(bold("Function", 16.0).color(TEXT));
                ui.add_space(4.0);
                for (k, v) in [("Address", f.address.clone()), ("Size", format!("{} bytes", f.size)),
                               ("Callers", f.callers.to_string()), ("Calls", f.callees.to_string()),
                               ("Thunk", if f.is_thunk { "yes".into() } else { "no".into() })] {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(k).size(12.5).color(TEXT_DIM));
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| { ui.label(RichText::new(v).monospace().size(12.5).color(TEXT)); });
                    });
                }
                ui.add_space(4.0);
                ui.label(RichText::new(&f.signature).monospace().size(11.5).color(GREEN));
                ui.add_space(10.0);
                let w = ui.available_width();
                // Save what the tab shows: the C, the C++ or the Rust (the assembly saves as .c's neighbour, .asm)
                let (ext, text) = match self.tab {
                    CodeTab::C => ("c", Some(p.c_of(&f))),
                    CodeTab::Asm => ("asm", Some(p.asm_of(&f))),
                    t => ("", self.conv.get(&(p.dir.clone(), f.name.clone(), t)).and_then(|r| r.as_ref().ok()).map(|r| r.0.clone())),
                };
                let ext = if ext.is_empty() { if self.tab == CodeTab::Cpp { "cpp" } else { "rs" } } else { ext };
                if ui.add_enabled(text.is_some(), ghost_button(&format!("Save .{}…", ext)).min_size(Vec2::new(w, 34.0))).clicked() {
                    if let Some(to) = rfd::FileDialog::new().set_file_name(format!("{}.{}", f.name, ext)).save_file() {
                        let ok = std::fs::write(&to, text.unwrap_or_default()).is_ok();
                        self.toast = Some((if ok { format!("Saved {}", to.display()) } else { "Could not save".into() }, Instant::now(), !ok));
                    }
                }
                let rust_ok = crate::rust::c2rust().is_some();
                let free = self.conv_rx.is_none();
                if ui.add_enabled(free && f.decompiled, ghost_button("➡  C to C++").min_size(Vec2::new(w, 34.0)))
                    .on_hover_text("This function's C as C++ (extern \"C\", C++ keywords renamed), checked with g++").clicked() {
                    want = Some(CodeTab::Cpp);
                }
                if ui.add_enabled(free && f.decompiled && rust_ok, ghost_button("➡  C to Rust").min_size(Vec2::new(w, 34.0)))
                    .on_hover_text(if rust_ok { "This function's C, checked with clang, translated to Rust by c2rust" }
                                   else { "c2rust is not installed: cargo install --git https://github.com/immunant/c2rust c2rust" }).clicked() {
                    want = Some(CodeTab::Rust);
                }
                let all = p.dir.join("export").join("all_decompiled.c");
                if all.is_file() && ui.add(ghost_button("📄  Open all_decompiled.c").min_size(Vec2::new(w, 34.0))).clicked() {
                    crate::plat::open(&all);
                }
                ui.add_space(12.0);
                ui.label(bold("Your notes", 16.0).color(TEXT));
                ui.add(egui::TextEdit::multiline(&mut self.note_draft).desired_rows(8).desired_width(f32::INFINITY)
                    .hint_text("What does this function do? Rename ideas, findings …"));
                let changed = self.notes.get(&f.address).map(|s| s.as_str()).unwrap_or("") != self.note_draft;
                if ui.add_enabled(changed, big_button("Save note", GREEN, changed).min_size(Vec2::new(w, 38.0))).clicked() {
                    if self.note_draft.trim().is_empty() { self.notes.remove(&f.address); } else { self.notes.insert(f.address.clone(), self.note_draft.clone()); }
                    let ok = p.save_notes(&self.notes).is_ok();
                    self.toast = Some((if ok { format!("Note saved for {}", f.name) } else { "Could not save the note".into() }, Instant::now(), !ok));
                }
                ui.label(RichText::new(format!("{} notes in this project", self.notes.len())).size(11.5).color(TEXT_DIM));
            }); }
        if let Some(t) = want {
            let d = self.project.as_ref().unwrap().dir.clone();
            self.tab = t; self.code = None;
            self.convert(&d, &f.name, t);
        }
        let p = self.project.as_ref().unwrap();
        ui.add(egui::Label::new(bold(&f.name, 22.0).color(TEXT)).truncate());
        ui.label(RichText::new(format!("{}  ·  {} bytes  ·  {} callers  ·  {} calls", f.address, f.size, f.callers, f.callees)).color(TEXT_DIM));
        if let Some((file, direct)) = self.project.as_ref().and_then(|p| p.source_of(&f)) {
            ui.label(RichText::new(format!("from {}  ({})", file, if *direct { "its own assert names the file" } else { "between functions from that file" }))
                .color(if *direct { GREEN } else { LIME }));
        }
        ui.horizontal_wrapped(|ui| {
            {
                for (t, label, tip) in [(CodeTab::C, "C", "The function as Ghidra decompiled it"),
                                        (CodeTab::Edit, "Recompile", "Edit C and compare x86 instructions with the original function"),
                                        (CodeTab::Cpp, "C to C++", "Convert this function's C to C++ (checked with g++)"),
                                        (CodeTab::Rust, "C to Rust", "Translate this function's C to Rust with c2rust"),
                                        (CodeTab::Asm, "Assembly", "The function's machine code")] {
                    let on = self.tab == t;
                    let b = egui::Button::new(bold(label, 14.0).color(if on { Color32::BLACK } else { TEXT }))
                        .fill(if on { GREEN } else { BG_CARD_HI }).corner_radius(CornerRadius::same(16)).min_size(Vec2::new(80.0, 34.0));
                    if ui.add(b).on_hover_text(tip).clicked() { self.tab = t; self.code = None; }
                }
                if self.tab == CodeTab::Edit {return;}
                let text = match self.tab {
                    CodeTab::C => Some(p.c_of(&f)),
                    CodeTab::Asm => Some(p.asm_of(&f)),
                    t => self.conv.get(&(p.dir.clone(), f.name.clone(), t)).and_then(|r| r.as_ref().ok()).map(|r| r.0.clone()),
                };
                if ui.add_enabled(text.is_some(), ghost_button("📋  Copy")).clicked() {
                    ui.ctx().copy_text(text.clone().unwrap_or_default());
                }
                let ext = match self.tab { CodeTab::C => "c", CodeTab::Cpp => "cpp", CodeTab::Rust => "rs", CodeTab::Asm => "asm", CodeTab::Edit => "c" };
                if ui.add_enabled(text.is_some(), ghost_button("Save")).on_hover_text(format!("Save as {}.{}", f.name, ext)).clicked() {
                    if let Some(to) = rfd::FileDialog::new().set_file_name(format!("{}.{}", f.name, ext)).save_file() {
                        let ok = std::fs::write(&to, text.unwrap_or_default()).is_ok();
                        self.toast = Some((if ok { format!("Saved {}", to.display()) } else { "Could not save".into() }, Instant::now(), !ok));
                    }
                }
            }
        });
        if self.tab == CodeTab::Edit {
            let busy = self.busy() || self.conv_rx.is_some();
            let error = self.error_for.as_ref().filter(|(n,_)| *n==f.name).map(|(_,e)|e.as_str());
            if crate::workbench::panel(ui, p, &f, &mut self.drafts, busy, error) {
                self.conv.retain(|(dir,_,_),_| *dir != p.dir);
                self.code = None;
                self.error_for = None;
            }
            return;
        }
        if let Some((name, err)) = &self.error_for {
            if *name == f.name {
                Frame::new().fill(RED.gamma_multiply(0.1)).stroke(Stroke::new(1.00_f32, RED.gamma_multiply(0.5))).corner_radius(CornerRadius::same(12))
                    .inner_margin(Margin::same(12)).show(ui, |ui| {
                        ui.label(bold("Does not compile yet", 14.0).color(RED));
                        ui.label(RichText::new(err).monospace().size(12.0).color(TEXT));
                    });
            }
        }
        ui.add_space(8.0);
        if matches!(self.tab, CodeTab::Cpp | CodeTab::Rust) {
            let key = (p.dir.clone(), f.name.clone(), self.tab);
            let lang = if self.tab == CodeTab::Cpp { "C++" } else { "Rust" };
            let running = self.conv_rx.as_ref().map(|(k, _)| *k == key).unwrap_or(false);
            match self.conv.get(&key) {
                _ if running => {
                    ui.horizontal(|ui| {
                        ui.spinner();
                        ui.label(bold(format!("Converting {} to {} …", f.name, lang), 15.0).color(TEXT));
                    });
                    ui.label(RichText::new("The first conversion in a project prepares the whole game's header (one to a few minutes, by the game's size); after that it takes a moment.").color(TEXT_DIM));
                    return;
                }
                None => {
                    if !f.decompiled {
                        ui.label(RichText::new("This function was not decompiled, so there is no C to convert.").color(TEXT_DIM));
                    } else if self.tab == CodeTab::Rust && crate::rust::c2rust().is_none() {
                        ui.label(RichText::new("c2rust is not installed: cargo install --git https://github.com/immunant/c2rust c2rust").color(AMBER));
                    } else if self.conv_rx.is_some() {
                        ui.label(RichText::new("Another conversion is running; this one starts when it is done.").color(TEXT_DIM));
                        ui.ctx().request_repaint_after(std::time::Duration::from_millis(300));
                    } else {
                        let d = p.dir.clone();
                        self.convert(&d, &f.name, self.tab);
                        ui.ctx().request_repaint();
                    }
                    return;
                }
                Some(Err(e)) => {
                    let e = e.clone();
                    Frame::new().fill(RED.gamma_multiply(0.1)).stroke(Stroke::new(1.00_f32, RED.gamma_multiply(0.5))).corner_radius(CornerRadius::same(12))
                        .inner_margin(Margin::same(12)).show(ui, |ui| {
                            ui.label(bold(format!("Not converted to {}", lang), 14.0).color(RED));
                            egui::ScrollArea::vertical().max_height(320.0).show(ui, |ui| { ui.label(RichText::new(e).monospace().size(12.0).color(TEXT)); });
                        });
                    if ui.add(ghost_button("🔄  Try again")).clicked() { self.conv.remove(&key); }
                    return;
                }
                Some(Ok((_, Some(err)))) => {
                    let first: String = err.lines().filter(|l| l.contains("error")).take(4).collect::<Vec<_>>().join("\n");
                    Frame::new().fill(AMBER.gamma_multiply(0.1)).stroke(Stroke::new(1.00_f32, AMBER.gamma_multiply(0.5))).corner_radius(CornerRadius::same(12))
                        .inner_margin(Margin::same(10)).show(ui, |ui| {
                            ui.label(bold("g++ does not compile this yet", 13.0).color(AMBER));
                            ui.label(RichText::new(first).monospace().size(11.5).color(TEXT));
                        });
                    ui.add_space(6.0);
                }
                Some(Ok(_)) => {
                    ui.label(RichText::new(if self.tab == CodeTab::Cpp { "✔ compiles with g++" } else { "✔ translated by c2rust (the Build page's Rust tab checks the whole crate with cargo)" }).size(12.5).color(GREEN));
                    ui.add_space(4.0);
                }
            }
        }
        if self.code.as_ref().map(|c| c.0 != fi || c.1 != self.tab).unwrap_or(true) {
            let job = match self.tab {
                CodeTab::C => syntax::highlight_c_code(&p.c_of(&f)),
                CodeTab::Asm => syntax::highlight_asm(&p.asm_of(&f)),
                t => {
                    let code = self.conv.get(&(p.dir.clone(), f.name.clone(), t)).and_then(|r| r.as_ref().ok()).map(|r| r.0.clone()).unwrap_or_default();
                    if t == CodeTab::Rust { syntax::highlight_rust(&code) } else { syntax::highlight_cpp(&code) }
                }
            };
            self.code = Some((fi, self.tab, job));
        }
        Frame::new().fill(BG_CODE).stroke(Stroke::new(1.00_f32, BORDER)).corner_radius(CornerRadius::same(14)).inner_margin(Margin::same(14))
            .show(ui, |ui| {
                egui::ScrollArea::both().auto_shrink([false, false]).show(ui, |ui| {
                    if let Some((_, _, job)) = &self.code { ui.label(job.clone()); }
                });
            });
    }

    // ---- build ------------------------------------------------------------------------------------------
    fn build_page(&mut self, ui: &mut egui::Ui) {
        let Some(p) = &self.project else { return };
        let dir = p.dir.clone();
        let title = p.manifest.title.clone();
        header(ui, "Build", &format!("{}: compile every decompiled function as 32-bit C or C++, or translate it to Rust", title));
        // one tab per language, each with its own report
        ui.horizontal(|ui| {
            for (l, label) in [(Lang::C, "C"), (Lang::Cpp, "C++"), (Lang::RustC, "Rust")] {
                let on = self.lang == l;
                let have = BuildReport::load_lang(&dir, l).is_some();
                let b = egui::Button::new(bold(format!("{}{}", label, if have { "  ✔" } else { "" }), 15.0).color(if on { Color32::BLACK } else { TEXT }))
                    .fill(if on { GREEN } else { BG_CARD_HI }).corner_radius(CornerRadius::same(13)).min_size(Vec2::new(120.0, 38.0));
                if ui.add(b).clicked() && self.build_rx.is_none() { self.lang = l; }
            }
        });
        ui.add_space(10.0);
        let lang = self.lang;
        let rep = BuildReport::load_lang(&dir, lang);
        let rust_ok = crate::rust::c2rust().is_some();
        ui.horizontal(|ui| {
            let running = self.build_rx.is_some();
            let label = match (lang, rep.is_some()) {
                (Lang::RustC, false) => "⚙  Translate to Rust", (Lang::RustC, true) => "⚙  Translate again",
                (Lang::Cpp, false) => "Build as C++", (Lang::Cpp, true) => "Build C++ again",
                (_, false) => "Build C", (_, true) => "Rebuild C",
            };
            let can = !self.busy() && (lang != Lang::RustC || rust_ok);
            if ui.add_enabled(can, big_button(label, GREEN, !running)).clicked() {
                self.start_build_lang(lang);
            }
            let folder = match lang { Lang::C => dir.join("build"), Lang::Cpp => dir.join("export").join("cpp"), Lang::RustC => dir.join("export").join("rust") };
            if folder.is_dir() && ui.add(ghost_button("📂  Open project folder")).clicked() {
                crate::plat::open(&folder);
            }
            if lang == Lang::RustC && !rust_ok {
                ui.label(RichText::new("c2rust is not installed: cargo install --git https://github.com/immunant/c2rust c2rust").color(AMBER));
            }
            if running && ui.add(ghost_button("Cancel")).clicked() { self.cancel.store(true, Ordering::Relaxed); }
            if running {
                let (a, b) = self.build_prog;
                ui.vertical(|ui| {
                    ui.add(egui::ProgressBar::new(if b > 0 { a as f32 / b as f32 } else { 0.0 }).desired_width(380.0).fill(GREEN).corner_radius(CornerRadius::same(6)));
                    let progress = if b == 0 { self.stage.clone() } else { format!("{} of {} functions", a, b) };
                    ui.label(RichText::new(progress).color(TEXT_DIM));
                });
            }
        });
        ui.add_space(14.0);
        if lang != Lang::RustC {
            ui.label(RichText::new("Build creates libgame.a from the functions that compile. Play uses the original XBE.").color(TEXT_DIM));
        }
        let Some(r) = rep else {
            ui.label(RichText::new(match lang {
                Lang::C => "Not built yet.",
                Lang::Cpp => "Not built as C++ yet. Builds export/cpp: one .cpp per function, game.h with extern \"C\", CMakeLists.txt.",
                Lang::RustC => "Not translated yet. The C is checked with clang, then c2rust writes a Cargo project to export/rust.",
            }).color(TEXT_DIM));
            return;
        };
        if lang == Lang::RustC {
            let rr = dir.join("export").join("rust");
            ui.label(RichText::new(if rr.join("Cargo.toml").is_file() { format!("Cargo project: {}   (see TRANSLATION_REPORT.txt)", rr.display()) }
                else { "c2rust has not produced a Cargo project yet: see logs/c2rust.log".into() }).color(if rr.join("Cargo.toml").is_file() { GREEN } else { AMBER }));
            ui.add_space(6.0);
        }
        ui.horizontal(|ui| {
            stat(ui, if lang == Lang::RustC { "now Rust" } else { "compile" }, &format!("{}%", r.ok * 100 / r.total.max(1)), GREEN);
            if lang != Lang::RustC { stat(ui, "reused", &r.reused.to_string(), GREEN); }
            stat(ui, "functions OK", &r.ok.to_string(), LIME);
            stat(ui, "fail", &r.failed.len().to_string(), if r.failed.is_empty() { GREEN } else { AMBER });
            stat(ui, "not decompiled", &r.not_decompiled.to_string(), TEXT_DIM);
            stat(ui, "seconds", &format!("{:.0}", r.seconds), TEXT_DIM);
        });
        ui.add_space(14.0);
        card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal(|ui| {
                ui.label(bold("Functions that do not compile yet", 19.0).color(TEXT));
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    ui.add(egui::TextEdit::singleline(&mut self.fail_filter).hint_text("🔍  Filter").desired_width(220.0));
                });
            });
            ui.label(RichText::new(format!("Library: {}", r.library)).size(12.0).color(TEXT_DIM));
            ui.add_space(6.0);
            let q = self.fail_filter.to_lowercase();
            let fails: Vec<_> = r.failed.iter().filter(|f| q.is_empty() || f.name.to_lowercase().contains(&q) || f.error.to_lowercase().contains(&q)).collect();
            let mut open = None;
            egui::ScrollArea::vertical().auto_shrink([false, false]).show_rows(ui, 30.0, fails.len(), |ui, range| {
                for f in &fails[range] {
                    ui.horizontal(|ui| {
                        if ui.add(egui::Button::new(RichText::new(&f.name).monospace().color(GREEN)).fill(Color32::TRANSPARENT)).clicked() {
                            open = Some((f.c_file.clone(), f.error.clone()));
                        }
                        let first = f.error.lines().next().unwrap_or("").to_string();
                        ui.label(RichText::new(first).size(12.5).color(TEXT_DIM));
                    });
                }
            });
            if let Some((file, e)) = open {
                if let Some((i,f)) = self.project.as_ref().and_then(|p|p.functions.iter().enumerate().find(|(_,f)|f.c_file == file)) {
                    self.func_sel = Some(i);
                    self.code = None;
                    self.show_functions=false;
                    self.tab = if lang == Lang::C {CodeTab::Edit} else {CodeTab::C};
                    self.page = Page::Code;
                    self.error_for = Some((f.name.clone(), e));
                }
            }
        });
    }

    // ---- settings ---------------------------------------------------------------------------------------
    fn settings_page(&mut self, ui: &mut egui::Ui) {
        header(ui, "Settings", "Where Ghidra, your games and the projects are");
        egui::ScrollArea::vertical().show(ui, |ui| {
        card().show(ui, |ui| {
            ui.set_width(ui.available_width().min(820.0));
            let mut changed = false;
            let mut row = |ui: &mut egui::Ui, label: &str, hint: &str, v: &mut String, pick_dir: bool| {
                ui.label(bold(label, 15.0).color(TEXT));
                ui.horizontal(|ui| {
                    changed |= ui.add(egui::TextEdit::singleline(v).desired_width(600.0).margin(Margin::symmetric(10, 8))).changed();
                    if pick_dir && ui.add(ghost_button("Choose…")).clicked() {
                        if let Some(d) = rfd::FileDialog::new().pick_folder() { *v = d.to_string_lossy().into_owned(); changed = true; }
                    }
                });
                ui.label(RichText::new(hint).size(12.0).color(TEXT_DIM));
                ui.add_space(12.0);
            };
            let ok = config::headless(&self.s.ghidra_dir).is_some();
            row(ui, "Ghidra folder", if ok { "✔ Ghidra found" } else { "✖ no support/analyzeHeadless here" }, &mut self.s.ghidra_dir, true);
            row(ui, "Games folder", "Folders with default.xbe and .iso images, searched two levels deep", &mut self.s.games_dir, true);
            row(ui, "Projects folder", "Each game gets a folder here: game.exe, the Ghidra project, export/ (C, assembly) and build/", &mut self.s.projects_dir, true);
            ui.horizontal(|ui| {
                ui.label(bold("Seconds per function", 15.0).color(TEXT));
                changed |= ui.add(egui::DragValue::new(&mut self.s.timeout_sec).range(5..=600)).changed();
                ui.add_space(20.0);
                ui.label(bold("Ghidra memory", 15.0).color(TEXT));
                changed |= ui.add(egui::TextEdit::singleline(&mut self.s.java_max_memory).desired_width(60.0)).changed();
            });
            ui.add_space(12.0);
            ui.horizontal(|ui| {
                ui.label(bold("Play volume", 15.0).color(TEXT));
                changed |= ui.add(egui::Slider::new(&mut self.s.play_volume, 0..=100).suffix(" %")).changed();
                ui.label(RichText::new("Sound while a game plays (0: silent)").size(12.0).color(TEXT_DIM));
            });
            ui.add_space(8.0);
            ui.horizontal(|ui| {
                changed |= ui.checkbox(&mut self.s.skip_intros, bold("Skip intro films", 15.0).color(TEXT)).changed();
                ui.label(RichText::new("Logo and intro films end by themselves (Black). A or Start ends any film in Black.").size(12.0).color(TEXT_DIM));
            });
            ui.add_space(12.0);
            ui.horizontal(|ui| {
                if ui.add(ghost_button("Find Ghidra")).clicked() {
                    if let Some(g) = config::detect_ghidra() { self.s.ghidra_dir = g; changed = true; }
                }
                if ui.add(ghost_button("⟳  Rescan games")).clicked() { self.scan(); }
            });
            if changed { self.s.save(); }
        });
        ui.add_space(12.);
        card().show(ui, |ui| {
            ui.set_width(ui.available_width().min(820.));
            ui.label(bold("Decompilation tools",18.).color(TEXT));
            ui.label(RichText::new("Use Code → Recompile to test a single function after the first C build.").color(TEXT_DIM));
            for (tool, task, link) in [
                ("clang-format", "Format a C draft", "https://clang.llvm.org/docs/ClangFormat.html"),
                ("llvm-objdump", "Compare rebuilt x86 with Ghidra assembly", "https://llvm.org/docs/CommandGuide/llvm-objdump.html"),
                ("llvm-ar", "Create a static library • falls back to ar", "https://llvm.org/docs/CommandGuide/llvm-ar.html"),
            ] {
                let found = std::env::var_os("PATH").is_some_and(|paths| std::env::split_paths(&paths).any(|p|p.join(tool).is_file()));
                ui.horizontal_wrapped(|ui| {
                    chip(ui, if found {"Found"} else {"Missing"}, if found {GREEN} else {AMBER});
                    ui.hyperlink_to(tool,link);
                    ui.label(RichText::new(task).color(TEXT_DIM));
                });
            }
            ui.separator();
            ui.label(bold("Community projects",15.).color(TEXT));
            for (name,desc,url) in [
                ("XboxXBERecomp","Original Xbox static recompilation for Windows","https://github.com/TGP482/XboxXBERecomp"),
                ("007 FRWL","From Russia With Love PC port and symbol map","https://github.com/TGP482/007FRWL-XBERecomp"),
                ("objdiff","Compare object files in decompilation projects","https://github.com/encounter/objdiff"),
                ("reccmp","Compare 32-bit x86 builds from older MSVC compilers","https://github.com/isledecomp/reccmp"),
            ] {
                ui.horizontal_wrapped(|ui| { ui.hyperlink_to(name,url); ui.label(RichText::new(desc).color(TEXT_DIM)); });
            }
        });
        });
    }

    fn log_panel(&mut self, ctx: &egui::Context) {
        if !self.show_log { return; }
        egui::TopBottomPanel::bottom("log").resizable(true).default_height(200.0)
            .frame(Frame::new().fill(BG_CODE).stroke(Stroke::new(1.00_f32, BORDER)).inner_margin(Margin::same(12)))
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.label(bold("Log", 14.0).color(TEXT));
                    if ui.small_button("Clear").clicked() { self.log.clear(); }
                });
                egui::ScrollArea::vertical().stick_to_bottom(true).auto_shrink([false, false]).show_rows(ui, 16.0, self.log.len(), |ui, range| {
                    for l in &self.log[range] {
                        let col = if l.contains("ERROR") || l.contains("Exception") { RED } else if l.contains("XBOX_STUDIO") { GREEN } else { TEXT_DIM };
                        ui.label(RichText::new(l).monospace().size(11.5).color(col));
                    }
                });
            });
    }

    /// XBOXSTUDIO_SHOT=<file.ppm> [XBOXSTUDIO_PAGE=game|code|build|settings, XBOXSTUDIO_GAME=<title part>,
    /// XBOXSTUDIO_FUNC=<name>, XBOXSTUDIO_PLAY=<seconds>]: save a screenshot once the games are read, then close
    fn self_shot(&mut self, ctx: &egui::Context) {
        let Ok(out) = std::env::var("XBOXSTUDIO_SHOT") else { return };
        ctx.request_repaint();
        // XBOXSTUDIO_ZOOM=0.75: smaller interface, to see the wide layout in a small window
        if let Some(z) = std::env::var("XBOXSTUDIO_ZOOM").ok().and_then(|v| v.parse::<f32>().ok()) { ctx.set_zoom_factor(z); }
        if self.scanning || self.shot_frames == 0 && self.t_start.elapsed().as_millis() < 300 { return; }
        self.shot_frames += 1;
        if self.shot_frames == 2 {
            if let Ok(t) = std::env::var("XBOXSTUDIO_GAME") {
                if let Some(i) = self.games.iter().position(|g| g.info.title.to_lowercase().contains(&t.to_lowercase())) { self.select_game(i); }
            }
            match std::env::var("XBOXSTUDIO_PAGE").as_deref() {
                Ok("code") => self.page = Page::Code,
                Ok("build") => self.page = Page::Build,
                Ok("settings") => self.page = Page::Settings,
                Ok("game") => self.page = Page::Game,
                Ok("files") => self.page = Page::Files,
                Ok("hex") => self.page = Page::Hex,
                Ok("strings") => self.page = Page::Strings,
                Ok("pipeline") => self.page = Page::Pipeline,
                _ => {}
            }
            if let Ok(f) = std::env::var("XBOXSTUDIO_FUNC") { self.open_function(&f); }
            // XBOXSTUDIO_TAB=cpp|rust|asm: the code tab to show (C++ and Rust convert the function first)
            match std::env::var("XBOXSTUDIO_TAB").as_deref() {
                Ok("cpp") => { self.tab = CodeTab::Cpp; self.code = None; }
                Ok("rust") => { self.tab = CodeTab::Rust; self.code = None; }
                Ok("edit" | "compare") => {self.tab=CodeTab::Edit; self.code=None;}
                Ok("asm") => { self.tab = CodeTab::Asm; self.code = None; }
                _ => {}
            }
            // XBOXSTUDIO_PLAY=<seconds>: press Play, and take the picture once the run is over
            if let (Ok(s), Some(i)) = (std::env::var("XBOXSTUDIO_PLAY"), self.sel) {
                self.play_secs = s.parse().unwrap_or(10);
                self.start_play(i);
            }
        }
        // XBOXSTUDIO_SHOT_LIVE=<n>: take it while the game runs, once its picture has changed n times
        let live_ready = std::env::var("XBOXSTUDIO_SHOT_LIVE").ok().and_then(|v| v.parse::<u32>().ok())
            .is_some_and(|n| self.play_live.as_ref().is_some_and(|l| l.2 / 2 >= n));
        if self.shot_frames == 39 && (self.conv_rx.is_some() || self.drafts.values().any(|d|d.running())) { self.shot_frames = 38; }
        if self.shot_frames == 39 && !live_ready && (self.play_rx.is_some() || self.play_report.is_none() && std::env::var("XBOXSTUDIO_PLAY").is_ok()) {
            self.shot_frames = 38;
        }
        if self.shot_frames == 40 { ctx.send_viewport_cmd(egui::ViewportCommand::Screenshot(Default::default())); }
        let shots: Vec<Arc<egui::ColorImage>> = ctx.input(|i| i.raw.events.iter().filter_map(|e| if let egui::Event::Screenshot { image, .. } = e { Some(image.clone()) } else { None }).collect());
        if let Some(img) = shots.first() {
            let mut b = format!("P6\n{} {}\n255\n", img.size[0], img.size[1]).into_bytes();
            for p in &img.pixels { b.extend_from_slice(&[p.r(), p.g(), p.b()]); }
            let _ = std::fs::write(&out, b);
            ctx.send_viewport_cmd(egui::ViewportCommand::Close);
        }
    }
}

fn theme(ctx: &egui::Context) {
    let mut fonts = egui::FontDefinitions::default();
    let boldf = ["/usr/share/fonts/noto/NotoSans-Bold.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
                 "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", crate::plat::WIN_BOLD]
        .iter().find_map(|p| std::fs::read(p).ok());
    let mut fam: Vec<String> = Vec::new();
    if let Some(d) = boldf {
        fonts.font_data.insert("bold".into(), Arc::new(egui::FontData::from_owned(d)));
        fam.push("bold".into());
    }
    fam.extend(fonts.families.get(&egui::FontFamily::Proportional).cloned().unwrap_or_default());
    fonts.families.insert(egui::FontFamily::Name("bold".into()), fam);
    ctx.set_fonts(fonts);
    let mut v = egui::Visuals::dark();
    v.panel_fill = BG_ROOT;
    v.window_fill = BG_CARD;
    v.extreme_bg_color = BG_INPUT;
    v.faint_bg_color = BG_SIDEBAR;
    v.widgets.noninteractive.bg_fill = BG_CARD;
    v.widgets.noninteractive.bg_stroke = Stroke::new(1.00_f32, BORDER);
    v.widgets.noninteractive.fg_stroke = Stroke::new(1.00_f32, TEXT);
    v.widgets.inactive.bg_fill = BG_CARD_HI;
    v.widgets.inactive.weak_bg_fill = BG_CARD_HI;
    v.widgets.inactive.bg_stroke = Stroke::new(1.00_f32, BORDER);
    v.widgets.inactive.fg_stroke = Stroke::new(1.00_f32, TEXT);
    v.widgets.hovered.bg_fill = Color32::from_rgb(0x1B, 0x2E, 0x20);
    v.widgets.hovered.weak_bg_fill = Color32::from_rgb(0x1B, 0x2E, 0x20);
    v.widgets.hovered.bg_stroke = Stroke::new(1.00_f32, GREEN);
    v.widgets.active.bg_fill = Color32::from_rgb(0x14, 0x3A, 0x1A);
    v.widgets.active.bg_stroke = Stroke::new(1.50_f32, GREEN);
    v.selection.bg_fill = Color32::from_rgb(0x1E, 0x5A, 0x26);
    v.selection.stroke = Stroke::new(1.00_f32, GREEN);
    for w in [&mut v.widgets.inactive, &mut v.widgets.hovered, &mut v.widgets.active, &mut v.widgets.noninteractive] {
        w.corner_radius = CornerRadius::same(10);
    }
    v.window_corner_radius = CornerRadius::same(16);
    ctx.set_theme(egui::Theme::Dark); // not the system's light mode: the design is dark only
    ctx.set_visuals(v);
    ctx.style_mut(|st| {
        use egui::{FontId, TextStyle};
        st.text_styles.insert(TextStyle::Body, FontId::proportional(15.0));
        st.text_styles.insert(TextStyle::Button, FontId::proportional(15.0));
        st.text_styles.insert(TextStyle::Small, FontId::proportional(12.0));
        st.text_styles.insert(TextStyle::Monospace, FontId::monospace(13.5));
        st.spacing.item_spacing = Vec2::new(10.0, 8.0);
        st.spacing.button_padding = Vec2::new(14.0, 7.0);
        st.spacing.interact_size.y = 30.0;
    });
}

impl eframe::App for App {
    fn update(&mut self, ctx: &egui::Context, _f: &mut eframe::Frame) {
        // Fit compact desktops once, preserving subsequent manual zoom changes.
        if ctx.cumulative_pass_nr() == 0 && ctx.screen_rect().height() < 630. && ctx.zoom_factor() == 1. {
            ctx.set_zoom_factor(0.88);
        }
        self.poll(ctx);
        self.poll_extra(ctx);
        self.game_window(ctx);
        // XBOXSTUDIO_COPYTEST=<text>: put text on the clipboard once (for testing copy on this desktop)
        if let Ok(t) = std::env::var("XBOXSTUDIO_COPYTEST") {
            if self.shot_frames == 0 && self.t_start.elapsed().as_secs_f32() > 1.5 && self.toast.is_none() {
                ctx.copy_text(t.clone());
                self.toast = Some(("copied".into(), Instant::now(), false));
            }
            ctx.request_repaint();
        }
        self.self_shot(ctx);
        self.toast_ui(ctx);
        let dropped: Vec<PathBuf> = ctx.input(|i| i.raw.dropped_files.iter().filter_map(|f| f.path.clone()).collect());
        if let Some(p) = dropped.into_iter().next() {
            if let Ok(g) = Game::load(&p) {
                if let Some((w, h, rgba)) = &g.image {
                    let img = egui::ColorImage::from_rgba_unmultiplied([*w, *h], rgba);
                    self.covers.insert(g.path.clone(), ctx.load_texture(g.path.to_string_lossy(), img, egui::TextureOptions::LINEAR));
                }
                let i = match self.games.iter().position(|x| x.path == g.path) { Some(i) => i, None => { self.games.push(g); self.games.len() - 1 } };
                self.refresh_state(i);
                self.select_game(i);
            }
        }
        self.sidebar(ctx);
        self.log_panel(ctx);
        egui::CentralPanel::default().frame(Frame::new().fill(BG_ROOT).inner_margin(Margin::same(28))).show(ctx, |ui| {
            match self.page {
                Page::Library => self.library(ui),
                Page::Game => self.game_page(ui),
                Page::Code => self.code_page(ui),
                Page::Files => self.files_page(ui),
                Page::Strings => self.strings_page(ui),
                Page::Hex => self.hex_page(ui),
                Page::Pipeline => self.pipeline_page(ui),
                Page::Build => self.build_page(ui),
                Page::Settings => self.settings_page(ui),
            }
        });
    }
}

// ---- the extra pages: disc files, strings & symbols, hex inspector, Ghidra pipeline -----------------------
impl App {
    /// Names from community projects for this executable (symbols.rs): fetch them, see where from
    fn names_card(&mut self, ui: &mut egui::Ui, g: &Game) {
        let (t, e) = (g.info.title_id, g.info.entry);
        if let Some((id, rx)) = &self.names_rx {
            if let Ok(r) = rx.try_recv() {
                let id = *id;
                self.names_rx = None;
                match r {
                    Ok(n) => {
                        self.say(&format!("{n} names for {} from {}", g.info.title, crate::symbols::source(id).unwrap_or_default()), false);
                        if let Some(dir) = self.project.as_ref().map(|p| p.dir.clone()) { self.open_project(&dir); }
                    }
                    Err(err) => self.say(&format!("Names: {err}"), true),
                }
            }
        }
        if let Some(rx) = &self.xdk_rx {
            if let Ok(r) = rx.try_recv() {
                self.xdk_rx = None;
                match r {
                    Ok((f, d, w, b)) => {
                        self.say(&format!("XDK {b} libraries: found {f} functions and {d} data of {w} names in {}", g.info.title), false);
                        if let Some(dir) = self.project.as_ref().map(|p| p.dir.clone()) { self.open_project(&dir); }
                    }
                    Err(err) => self.say(&format!("Library names: {err}"), true),
                }
            }
        }
        let known = crate::symbols::known(t, e);
        let links: Vec<_> = crate::symbols::LINKS.iter().filter(|l| l.0 == t).collect();
        let have = crate::symbols::load(t).len();
        let xdk_build = g.info.libraries.iter().map(|l| l.build).find(|b| crate::xdksig::builds().contains(b));
        if known.is_none() && links.is_empty() && have == 0 && xdk_build.is_none() { return; }
        card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.label(bold("Names from community projects", 17.0).color(TEXT));
            if let Some(b) = xdk_build {
                let done = crate::symbols::has_xdk(t);
                ui.label(RichText::new(format!("XDK {b}: the studio can find this game's Direct3D, DirectSound, XAPI, XInput and other \
                    library functions by their signatures (from TGP482's XboxXBE-Recomp, MIT).{}",
                    if done { " Done for this game." } else { "" })).color(TEXT_DIM));
                ui.horizontal(|ui| {
                    let busy = self.xdk_rx.is_some();
                    if ui.add_enabled(!busy, ghost_button(if done { "Find library names again" } else { "Find library names" })).clicked() {
                        let (tx, rx) = channel();
                        self.xdk_rx = Some(rx);
                        let path = g.path.clone();
                        std::thread::spawn(move || { let _ = tx.send(crate::symbols::scan_xdk(&path)); });
                    }
                    if busy { ui.spinner(); ui.label(RichText::new("scanning the executable…").color(TEXT_DIM)); }
                });
                ui.add_space(6.0);
            }
            if have > 0 {
                ui.label(RichText::new(format!("{have} names for this executable, from {}. They name functions in the decompiled code \
                    and Play's hot spots.", crate::symbols::source(t).unwrap_or_else(|| if crate::symbols::dir().join(format!("{t:08X}.txt")).is_file() {
                        "your file in the symbols folder".into() } else { "the studio's library scan".into() }))).color(TEXT_DIM));
            } else if let Some(k) = known {
                ui.label(RichText::new(format!("{} publishes a map of this exact executable ({} licence): where its Direct3D, sound, \
                    controller, movie and game functions are.", k.project, k.license)).color(TEXT_DIM));
            }
            ui.horizontal(|ui| {
                if known.is_some() {
                    let busy = self.names_rx.is_some();
                    if ui.add_enabled(!busy, ghost_button(if have > 0 { "Fetch names again" } else { "Get names" })).clicked() {
                        let (tx, rx) = channel();
                        self.names_rx = Some((t, rx));
                        std::thread::spawn(move || { let _ = tx.send(crate::symbols::fetch(t, e)); });
                    }
                    if busy { ui.spinner(); }
                }
                if ui.add(ghost_button("Symbols folder")).clicked() {
                    let _ = std::fs::create_dir_all(crate::symbols::dir());
                    crate::plat::open(crate::symbols::dir());
                }
            });
            for (_, repo, what) in links {
                ui.horizontal(|ui| {
                    ui.hyperlink_to(RichText::new(*repo).color(GREEN), format!("https://github.com/{repo}"));
                    ui.label(RichText::new(*what).color(TEXT_DIM));
                });
            }
        });
        ui.add_space(16.0);
    }

    fn say(&mut self, m: &str, err: bool) {
        self.log.push(m.to_string());
        self.toast = Some((m.to_string(), Instant::now(), err));
    }

    fn toast_ui(&mut self, ctx: &egui::Context) {
        let Some((m, t, err)) = &self.toast else { return };
        if t.elapsed().as_secs_f32() > 4.0 { self.toast = None; return; }
        let (m, err) = (m.clone(), *err);
        egui::Area::new("toast".into()).anchor(egui::Align2::CENTER_BOTTOM, [0.0, -28.0]).show(ctx, |ui| {
            Frame::new().fill(if err { Color32::from_rgb(0x3A, 0x14, 0x14) } else { Color32::from_rgb(0x12, 0x32, 0x18) })
                .stroke(Stroke::new(1.50_f32, if err { RED } else { GREEN })).corner_radius(CornerRadius::same(9))
                .inner_margin(Margin::symmetric(20, 12)).show(ui, |ui| { ui.label(bold(m, 15.0).color(TEXT)); });
        });
        ctx.request_repaint_after(std::time::Duration::from_millis(200));
    }

    fn game(&self) -> Option<Game> { self.sel.map(|i| self.games[i].clone()) }

    /// save the game's default.xbe, or the PE file Ghidra gets, where the user picks
    fn save_xbe(&mut self, as_pe: bool) {
        let Some(g) = self.game() else { return };
        let name = format!("{}.{}", project::sanitize(&g.info.title), if as_pe { "exe" } else { "xbe" });
        let Some(to) = rfd::FileDialog::new().set_file_name(&name).save_file() else { return };
        let r = crate::xiso::read_game_xbe(&g.path).and_then(|b| if as_pe { crate::xbe::Xbe::parse(b).and_then(|x| x.to_pe()) } else { Ok(b) })
            .and_then(|b| std::fs::write(&to, b).map_err(|e| e.to_string()));
        match r { Ok(()) => self.say(&format!("Saved {}", to.display()), false), Err(e) => self.say(&e, true) }
    }

    fn start_extract(&mut self, files: Vec<String>, dest: PathBuf) {
        let Some(g) = self.game() else { return };
        if files.is_empty() || self.extract_rx.is_some() { return; }
        let (tx, rx) = channel();
        self.extract_rx = Some(rx);
        self.extract_prog = (0, files.len());
        self.cancel = Arc::new(AtomicBool::new(false));
        let cancel = self.cancel.clone();
        std::thread::spawn(move || {
            let t2 = tx.clone();
            let r = crate::xiso::extract(&g.path, &files, &dest, &cancel, |a, b| { let _ = t2.send((a, b, None)); });
            let _ = tx.send((0, 0, Some(r.map(|n| (n, dest)))));
        });
    }

    fn start_play(&mut self, i: usize) {
        if self.play_rx.is_some() { return; }
        let g = self.games[i].clone();
        let xbe = match crate::xiso::read_game_xbe(&g.path) { Ok(x) => x, Err(e) => { self.say(&format!("Play: {e}"), true); return; } };
        let dir = g.project_dir(&self.s.projects_dir);
        let project = Project::exported(&dir).then_some(dir);
        let secs = self.play_secs;
        let volume = self.s.play_volume;
        let (tx, rx) = channel();
        self.play_rx = Some(rx);
        self.play_for = Some(g.path.clone());
        self.play_report = None;
        let live = crate::play::live_path(g.info.title_id);
        let _ = std::fs::remove_file(&live);
        self.play_live = Some((live, None, 0));
        self.play_cancel = Arc::new(AtomicBool::new(false));
        let cancel = self.play_cancel.clone();
        *self.play_keys.lock().unwrap() = [0; 18];
        let keys = self.play_keys.clone();
        let limit = if secs == 0 { "until stopped".into() } else { format!("{secs} s") };
        self.log.push(format!("── Play {} ({limit}) ──", g.info.title));
        std::thread::spawn(move || {
            let r = crate::play::play(&g.path, &xbe, g.info.title_id, secs, project.as_deref(), volume, cancel, keys, |_| {});
            let _ = tx.send(r);
        });
    }

    /// While a game runs, its picture in a window of its own; closing the window stops the game.
    fn game_window(&mut self, ctx: &egui::Context) {
        let Some((_, Some(tex), _)) = &self.play_live else { return };
        if self.play_rx.is_none() { return; }
        let tex = tex.clone();
        let title = self.play_for.as_ref().and_then(|p| self.games.iter().find(|g| &g.path == p))
            .map(|g| g.info.title.clone()).unwrap_or_else(|| "Xbox".into());
        let cancel = self.play_cancel.clone();
        let keys = self.play_keys.clone();
        ctx.show_viewport_immediate(
            egui::ViewportId::from_hash_of("xbox-game"),
            egui::ViewportBuilder::default().with_title(format!("{title} — Xbox Studio")).with_inner_size([960.0, 720.0]),
            |ctx, _| {
                egui::CentralPanel::default().frame(Frame::new().fill(egui::Color32::BLACK)).show(ctx, |ui| {
                    let avail = ui.available_size();
                    let size = tex.size_vec2();
                    let k = (avail.x / size.x).min(avail.y / size.y);
                    ui.centered_and_justified(|ui| { ui.add(egui::Image::new(&tex).fit_to_exact_size(size * k)); });
                });
                if ctx.input(|i| i.viewport().close_requested()) { cancel.store(true, Ordering::Relaxed); }
                *keys.lock().unwrap() = ctx.input(|i| if i.focused { keyboard_pad(i) } else { [0; 18] });
                if std::env::var("XBOXSTUDIO_GAME_INFO").is_ok() && ctx.cumulative_pass_nr() % 100 == 50 {
                    eprintln!("game window: {:?} showing {:?}", ctx.screen_rect(), tex.size());
                }
            });
    }

    /// the result of Play: how far the game got on the native runtime
    fn play_card(&mut self, ui: &mut egui::Ui, g: &Game) {
        let running = self.play_rx.is_some() && self.play_for.as_ref() == Some(&g.path);
        let Some((path, r)) = &self.play_report else {
            if running {
                card().show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        ui.spinner();
                        ui.label(bold(format!("Running {} on the native runtime…", g.info.title), 17.0).color(TEXT));
                        if ui.small_button("Stop").clicked() { self.play_cancel.store(true, Ordering::Relaxed); }
                    });
                    let end = if self.play_secs == 0 { "Close the game window or click Stop to finish.".into() } else { format!("Timed test · {} seconds", self.play_secs) };
                    ui.label(RichText::new(end).color(TEXT_DIM));
                    ui.label(RichText::new("In the game window    Enter = Start    Space = A    X = B    Arrows = D-pad    WASD = left stick").color(TEXT_DIM));
                    if let Some((_, Some(t), _)) = &self.play_live {
                        ui.add_space(8.0);
                        let w = ui.available_width().min(960.0);
                        let size = t.size_vec2();
                        ui.add(egui::Image::new(t).fit_to_exact_size(egui::vec2(w, w * size.y / size.x)).corner_radius(CornerRadius::same(10)));
                    }
                });
                ui.add_space(16.0);
            }
            return;
        };
        if path != &g.path { return; }
        let r = r.clone();
        card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            match &r {
                Err(e) => {
                    ui.label(bold("Play failed", 19.0).color(RED));
                    ui.label(RichText::new(e).color(TEXT));
                }
                Ok(r) => {
                    let col = match r.status.as_str() { "running" => GREEN, "exited" => AMBER, _ => RED };
                    ui.horizontal(|ui| {
                        ui.label(bold("▶  Native run", 19.0).color(TEXT));
                        chip(ui, &r.status.to_uppercase(), col);
                        ui.label(RichText::new(r.headline()).size(15.0).color(col));
                    });
                    if r.status != "running" { ui.label(RichText::new(&r.detail).color(TEXT_DIM)); }
                    ui.add_space(8.0);
                    ui.horizontal_wrapped(|ui| {
                        stat(ui, "kernel functions used", &r.kernel_calls.len().to_string(), GREEN);
                        stat(ui, "files opened", &r.files.iter().filter(|f| f.found).count().to_string(), LIME);
                        stat(ui, "threads", &r.threads.to_string(), TEXT);
                        stat(ui, "GPU commands", &fmt_size(r.hardware.gpu_command_bytes), if r.hardware.gpu_command_bytes > 0 { GREEN } else { TEXT_DIM });
                        stat(ui, "frames finished", &r.hardware.frames.to_string(), if r.hardware.frames > 0 { GREEN } else { TEXT_DIM });
                        let m = r.missing();
                        stat(ui, "kernel calls still to write", &m.len().to_string(), if m.is_empty() { GREEN } else { AMBER });
                    });
                    ui.add_space(8.0);
                    if let Some(t) = &self.play_frame {
                        ui.horizontal(|ui| {
                            let s = t.size_vec2();
                            let w = 320.0f32.min(ui.available_width());
                            ui.add(egui::Image::new(t).fit_to_exact_size(egui::vec2(w, w * s.y / s.x.max(1.0))).corner_radius(6.0));
                            ui.vertical(|ui| {
                                ui.label(bold("Last frame", 14.0).color(TEXT));
                                ui.label(RichText::new(format!("{}×{} · {} frames · {} screen clears · {} vblanks", s.x as u32, s.y as u32,
                                    r.hardware.frames, r.hardware.clears, r.hardware.vblanks)).size(12.0).color(TEXT_DIM));
                                ui.label(RichText::new("The GPU stand-in runs the game's command lists, fences and screen clears; it does not draw \
                                    triangles yet, so the picture is the cleared screen.").size(12.0).color(TEXT_DIM));
                            });
                        });
                        ui.add_space(8.0);
                    }
                    ui.columns(2, |cols| {
                        cols[0].label(bold("Where the code spends its time", 14.0).color(TEXT));
                        for h in r.hot.iter().take(6) {
                            cols[0].add(egui::Label::new(RichText::new(format!("{}  {:5.1}%  {}", h.eip, h.share * 100.0, h.function)).monospace().size(12.0).color(TEXT_DIM)).truncate());
                        }
                        let m = r.missing();
                        if !m.is_empty() {
                            cols[0].add(egui::Label::new(RichText::new(format!("Not written yet: {}", m.join(", "))).size(12.0).color(AMBER)).wrap());
                        }
                        cols[1].label(bold("Last things it did", 14.0).color(TEXT));
                        for l in r.tail.iter().rev().take(8).rev() {
                            cols[1].add(egui::Label::new(RichText::new(l).monospace().size(11.0).color(TEXT_DIM)).truncate()).on_hover_text(l);
                        }
                    });
                    ui.horizontal(|ui| {
                        if ui.add(ghost_button("📜  Full log")).clicked() { crate::plat::open(&r.log); }
                        if ui.add(ghost_button("📂  Saves")).on_hover_text("The game's hard disk (E:, T:, U:, Z:) on this PC").clicked() {
                            if let Some(d) = r.log.parent().and_then(|p| p.parent()).and_then(|p| p.parent()) {
                                crate::plat::open(d.join("saves").join(format!("{:08X}", g.info.title_id)));
                            }
                        }
                    });
                }
            }
        });
        ui.add_space(16.0);
    }

    fn poll_extra(&mut self, ctx: &egui::Context) {
        if self.play_rx.is_some() {
            if let Some((path, tex, seq)) = &mut self.play_live {
                if let Some((s, w, h, rgb)) = crate::play::read_live(path, *seq) {
                    let img = egui::ColorImage::from_rgb([w, h], &rgb);
                    match tex {
                        Some(t) => t.set(img, egui::TextureOptions::LINEAR),
                        None => *tex = Some(ctx.load_texture("play-live", img, egui::TextureOptions::LINEAR)),
                    }
                    *seq = s;
                }
            }
            ctx.request_repaint_after(std::time::Duration::from_millis(33));
        }
        if let Some(rx) = &self.play_rx {
            if let Ok(r) = rx.try_recv() {
                let p = self.play_for.clone().unwrap_or_default();
                match &r {
                    Ok(r) => { let m = r.headline(); self.log.push(format!("Play: {m}")); self.say(&m, r.status == "crashed"); }
                    Err(e) => { self.log.push(format!("Play failed: {e}")); self.say("Play failed", true); }
                }
                self.play_frame = match &r {
                    Ok(crate::play::PlayReport { frame: Some((w, h, rgb)), .. }) => {
                        let img = egui::ColorImage::from_rgb([*w, *h], rgb);
                        Some(ctx.load_texture("play-frame", img, egui::TextureOptions::LINEAR))
                    }
                    _ => None,
                };
                self.play_report = Some((p, r));
                self.play_rx = None;
            }
            ctx.request_repaint_after(std::time::Duration::from_millis(200));
        }
        if let Some(rx) = &self.extract_rx {
            let mut fin = None;
            while let Ok((a, b, r)) = rx.try_recv() { if let Some(r) = r { fin = Some(r) } else { self.extract_prog = (a, b) } }
            if let Some(r) = fin {
                self.extract_rx = None;
                match r {
                    Ok((n, d)) => self.say(&format!("Extracted {} files to {}", n, d.display()), false),
                    Err(e) => self.say(&format!("Extract failed: {}", e), true),
                }
            }
            ctx.request_repaint_after(std::time::Duration::from_millis(100));
        }
    }

    // ---- disc files -----------------------------------------------------------------------------------
    fn files_page(&mut self, ui: &mut egui::Ui) {
        let Some(g) = self.game() else { return };
        if self.files.as_ref().map(|f| f.0 != g.path).unwrap_or(true) {
            self.files = Some((g.path.clone(), crate::xiso::game_files(&g.path)));
            self.file_sel.clear();
        }
        header(ui, "Disc files", &format!("{}  ·  {}", g.info.title, g.path.display()));
        let files = match &self.files.as_ref().unwrap().1 { Ok(f) => f.clone(), Err(e) => { ui.label(RichText::new(e).color(RED)); return; } };
        let total: u64 = files.iter().map(|f| f.size).sum();
        let dest = g.project_dir(&self.s.projects_dir).join("disc");
        ui.horizontal(|ui| {
            stat(ui, "files", &files.len().to_string(), GREEN);
            stat(ui, "in all", &fmt_size(total), LIME);
            stat(ui, "selected", &self.file_sel.len().to_string(), TEXT_DIM);
        });
        ui.add_space(10.0);
        {
            {
                ui.horizontal_wrapped(|ui| {
                    let busy = self.extract_rx.is_some();
                    if ui.add_enabled(!busy, big_button("📦  Extract all", GREEN, !busy)).clicked() {
                        self.start_extract(files.iter().map(|f| f.path.clone()).collect(), dest.clone());
                    }
                    if ui.add_enabled(!busy && !self.file_sel.is_empty(), ghost_button("Extract selected")).clicked() {
                        self.start_extract(self.file_sel.iter().cloned().collect(), dest.clone());
                    }
                    if ui.add_enabled(!busy && !self.file_sel.is_empty(), ghost_button("Extract to…")).clicked() {
                        if let Some(d) = rfd::FileDialog::new().pick_folder() { self.start_extract(self.file_sel.iter().cloned().collect(), d); }
                    }
                    if dest.is_dir() && ui.add(ghost_button("📂  Open")).clicked() { crate::plat::open(&dest); }
                });
                if self.extract_rx.is_some() {
                    let (a, b) = self.extract_prog;
                    ui.horizontal(|ui| {
                        ui.add(egui::ProgressBar::new(a as f32 / b.max(1) as f32).desired_width(360.0).fill(GREEN).text(format!("{} / {}", a, b)));
                        if ui.small_button("Cancel").clicked() { self.cancel.store(true, Ordering::Relaxed); }
                    });
                } else {
                    ui.label(RichText::new(format!("Extracts into {}", dest.display())).size(12.0).color(TEXT_DIM));
                }
            }
        }
        ui.add_space(12.0);
        card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal(|ui| {
                ui.add(egui::TextEdit::singleline(&mut self.file_filter).hint_text("🔍  Filter files (e.g. .xmv, media/)").desired_width(320.0));
                let q = self.file_filter.to_lowercase();
                if ui.add(ghost_button("Select shown")).clicked() {
                    for f in files.iter().filter(|f| q.is_empty() || f.path.to_lowercase().contains(&q)) { self.file_sel.insert(f.path.clone()); }
                }
                if ui.add(ghost_button("Clear")).clicked() { self.file_sel.clear(); }
            });
            ui.add_space(6.0);
            let q = self.file_filter.to_lowercase();
            let shown: Vec<&crate::xiso::GameFile> = files.iter().filter(|f| q.is_empty() || f.path.to_lowercase().contains(&q)).collect();
            egui::ScrollArea::vertical().auto_shrink([false, false]).show_rows(ui, 24.0, shown.len(), |ui, range| {
                for f in &shown[range] {
                    ui.horizontal(|ui| {
                        let mut on = self.file_sel.contains(&f.path);
                        if ui.checkbox(&mut on, "").changed() { if on { self.file_sel.insert(f.path.clone()); } else { self.file_sel.remove(&f.path); } }
                        let ext = f.path.rsplit('.').next().unwrap_or("").to_lowercase();
                        let col = match ext.as_str() { "xbe" => GREEN, "xmv" | "wmv" | "bik" => AMBER, "wma" | "xwb" | "wav" | "xma" => LIME, _ => TEXT };
                        ui.label(RichText::new(&f.path).monospace().size(12.5).color(col));
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| { ui.label(RichText::new(fmt_size(f.size)).size(12.0).color(TEXT_DIM)); });
                    });
                }
            });
        });
    }

    // ---- strings & symbols ----------------------------------------------------------------------------
    fn strings_page(&mut self, ui: &mut egui::Ui) {
        let Some(p) = &self.project else { return };
        if self.strsym.as_ref().map(|s| s.0 != p.dir).unwrap_or(true) { self.strsym = Some((p.dir.clone(), p.strings(), p.symbols())); }
        header(ui, "Strings & Symbols", &p.manifest.title.clone());
        let (_, strings, symbols) = self.strsym.as_ref().unwrap();
        let (strings, symbols) = (strings.clone(), symbols.clone());
        ui.horizontal(|ui| {
            for (on, label, n) in [(false, "Strings", strings.len()), (true, "Symbols", symbols.len())] {
                let a = self.str_symbols == on;
                let b = egui::Button::new(bold(format!("{}  {}", label, n), 14.0).color(if a { Color32::BLACK } else { TEXT }))
                    .fill(if a { GREEN } else { BG_CARD_HI }).corner_radius(CornerRadius::same(16)).min_size(Vec2::new(130.0, 36.0));
                if ui.add(b).clicked() { self.str_symbols = on; }
            }
            ui.add_space(12.0);
            ui.add(egui::TextEdit::singleline(&mut self.str_filter).hint_text("🔍  Search").desired_width(320.0).margin(Margin::symmetric(10, 8)));
            if ui.add(ghost_button("📋  Copy shown")).clicked() {
                let q = self.str_filter.to_lowercase();
                let t: Vec<String> = if self.str_symbols {
                    symbols.iter().filter(|s| q.is_empty() || s.name.to_lowercase().contains(&q)).map(|s| format!("{}\t{}\t{}", s.address, s.name, s.kind)).collect()
                } else {
                    strings.iter().filter(|s| q.is_empty() || s.value.to_lowercase().contains(&q)).map(|s| format!("{}\t{}", s.address, s.value)).collect()
                };
                ui.ctx().copy_text(t.join("\n"));
            }
        });
        ui.add_space(10.0);
        let q = self.str_filter.to_lowercase();
        let mut open = None;
        card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            if self.str_symbols {
                let rows: Vec<&project::Symbol> = symbols.iter().filter(|s| q.is_empty() || s.name.to_lowercase().contains(&q) || s.address.to_lowercase().contains(&q)).collect();
                egui::ScrollArea::vertical().auto_shrink([false, false]).show_rows(ui, 24.0, rows.len(), |ui, range| {
                    for s in &rows[range] {
                        ui.horizontal(|ui| {
                            ui.add_sized([180.0, 20.0], egui::Label::new(RichText::new(&s.address).monospace().size(12.0).color(TEXT_DIM)));
                            let col = if s.source == "IMPORTED" { LIME } else if s.kind == "Function" { GREEN } else { TEXT };
                            if ui.add(egui::Label::new(RichText::new(&s.name).monospace().color(col)).sense(egui::Sense::click())).on_hover_text("Open in Code").clicked() { open = Some(s.name.clone()); }
                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                ui.label(RichText::new(&s.source).size(11.5).color(TEXT_DIM));
                                ui.label(RichText::new(&s.kind).size(11.5).color(TEXT_DIM));
                            });
                        });
                    }
                });
            } else {
                let rows: Vec<&project::StringItem> = strings.iter().filter(|s| q.is_empty() || s.value.to_lowercase().contains(&q) || s.address.contains(&q)).collect();
                egui::ScrollArea::vertical().auto_shrink([false, false]).show_rows(ui, 24.0, rows.len(), |ui, range| {
                    for s in &rows[range] {
                        ui.horizontal(|ui| {
                            ui.add_sized([110.0, 20.0], egui::Label::new(RichText::new(&s.address).monospace().size(12.0).color(TEXT_DIM)));
                            ui.add_sized([40.0, 20.0], egui::Label::new(RichText::new(s.length.to_string()).size(11.5).color(TEXT_DIM)));
                            ui.label(RichText::new(&s.value).monospace().color(TEXT));
                        });
                    }
                });
            }
        });
        if let Some(n) = open { self.open_function(&n); }
    }

    // ---- hex inspector --------------------------------------------------------------------------------
    fn hex_page(&mut self, ui: &mut egui::Ui) {
        let Some(g) = self.game() else { return };
        if self.hex.as_ref().map(|h| h.0 != g.path).unwrap_or(true) {
            match crate::xiso::read_game_xbe(&g.path) {
                Ok(b) => self.hex = Some((g.path.clone(), b)),
                Err(e) => { ui.label(RichText::new(e).color(RED)); return; }
            }
            self.hex_section = None;
            self.hex_scroll = Some(0);
        }
        let data = &self.hex.as_ref().unwrap().1;
        let len = data.len();
        header(ui, "Hex Inspector", &format!("default.xbe of {}  ·  {}", g.info.title, fmt_size(len as u64)));
        let secs = g.info.sections.clone();
        let mut jump: Option<usize> = None;
        ui.horizontal_wrapped(|ui| {
            let b = |ui: &mut egui::Ui, label: &str, on: bool| ui.add(egui::Button::new(bold(label, 12.5).color(if on { Color32::BLACK } else { TEXT }))
                .fill(if on { GREEN } else { BG_CARD_HI }).corner_radius(CornerRadius::same(12)));
            if b(ui, "XBE header", self.hex_section.is_none()).clicked() { self.hex_section = None; jump = Some(0); }
            for (i, s) in secs.iter().enumerate() {
                if b(ui, &s.name, self.hex_section == Some(i)).on_hover_text(format!("file 0x{:X}, {} bytes, at 0x{:08X} in memory", s.raw, s.rsize, s.va)).clicked() {
                    self.hex_section = Some(i);
                    jump = Some(s.raw as usize);
                }
            }
        });
        ui.add_space(6.0);
        ui.horizontal(|ui| {
            ui.label(RichText::new("Go to").color(TEXT_DIM));
            let r = ui.add(egui::TextEdit::singleline(&mut self.hex_goto).hint_text("file offset or 0x address").desired_width(200.0));
            if (r.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter))) || ui.add(ghost_button("Go")).clicked() {
                let t = self.hex_goto.trim().trim_start_matches("0x").trim_start_matches("0X");
                if let Ok(v) = u64::from_str_radix(t, 16) {
                    // an address in the game's memory goes through its section; otherwise a file offset
                    let off = secs.iter().find(|s| v >= s.va as u64 && v < s.va as u64 + s.vsize as u64)
                        .map(|s| s.raw as u64 + (v - s.va as u64)).unwrap_or(v);
                    jump = Some(off as usize);
                }
            }
        });
        if let Some(j) = jump { self.hex_scroll = Some(j.min(len.saturating_sub(1)) / 16); }
        ui.add_space(8.0);
        let rows = (len + 15) / 16;
        let row_h = 18.0;
        let sec_of = |off: usize| secs.iter().find(|s| off >= s.raw as usize && off < (s.raw + s.rsize) as usize);
        Frame::new().fill(BG_CODE).stroke(Stroke::new(1.00_f32, BORDER)).corner_radius(CornerRadius::same(14)).inner_margin(Margin::same(14)).show(ui, |ui| {
            let mut sa = egui::ScrollArea::vertical().auto_shrink([false, false]);
            if let Some(r) = self.hex_scroll.take() { sa = sa.vertical_scroll_offset(r as f32 * (row_h + ui.spacing().item_spacing.y)); }
            sa.show_rows(ui, row_h, rows, |ui, range| {
                for r in range {
                    let off = r * 16;
                    let end = (off + 16).min(len);
                    let bytes = &data[off..end];
                    let mut hex = String::with_capacity(52);
                    for (k, b) in bytes.iter().enumerate() { hex.push_str(&format!("{:02X}{}", b, if k == 7 { "  " } else { " " })); }
                    let ascii: String = bytes.iter().map(|&b| if (0x20..0x7f).contains(&b) { b as char } else { '·' }).collect();
                    let (va, col) = match sec_of(off) {
                        Some(s) => (format!("{:08X}", s.va as usize + off - s.raw as usize), if s.executable() { GREEN } else { LIME }),
                        None => ("        ".into(), TEXT_DIM),
                    };
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(format!("{:08X}", off)).monospace().size(12.5).color(TEXT_DIM));
                        ui.label(RichText::new(va).monospace().size(12.5).color(col));
                        ui.label(RichText::new(format!("{:<50}", hex)).monospace().size(12.5).color(TEXT));
                        ui.label(RichText::new(ascii).monospace().size(12.5).color(TEXT_DIM));
                    });
                }
            });
        });
    }

    // ---- Ghidra pipeline ------------------------------------------------------------------------------
    fn pipeline_page(&mut self, ui: &mut egui::Ui) {
        header(ui, "Ghidra Pipeline", "What runs when you press Decompile & Build, and everything it says");
        let steps = [
            ("1", "XBE → PE", "default.xbe becomes game.exe with an xboxkrnl.exe import table, so kernel calls get names"),
            ("2", "Ghidra analysis", "Ghidra headless imports game.exe and analyses the x86 code"),
            ("3", "Decompile & export", "every function to C and assembly, plus strings, symbols, globals and types"),
            ("4", "Build", "compile each function as 32-bit C (or C++, or translate to Rust) and report what builds"),
        ];
        let st = self.stage.to_lowercase();
        let active = if self.build_rx.is_some() { 3 } else if self.job_rx.is_none() { 99 }
            else if st.contains("export") || st.contains("decompil") || self.frac > 0.45 { 2 }
            else if st.contains("ghidra") || st.contains("analys") || self.frac > 0.1 { 1 } else { 0 };
        ui.horizontal(|ui| {
            for (i, (n, t, d)) in steps.iter().enumerate() {
                let on = i == active;
                let done = active != 99 && i < active;
                Frame::new().fill(if on { Color32::from_rgb(0x12, 0x2E, 0x17) } else { BG_CARD })
                    .stroke(Stroke::new(if on { 2.0_f32 } else { 1.0_f32 }, if on { GREEN } else { BORDER }))
                    .corner_radius(CornerRadius::same(16)).inner_margin(Margin::same(14)).show(ui, |ui| {
                        ui.set_width(250.0);
                        ui.set_min_height(110.0);
                        ui.horizontal(|ui| {
                            ui.label(bold(if done { "✔".to_string() } else { n.to_string() }, 22.0).color(if on || done { GREEN } else { TEXT_DIM }));
                            ui.label(bold(*t, 16.0).color(TEXT));
                            if on { ui.spinner(); }
                        });
                        ui.label(RichText::new(*d).size(12.5).color(TEXT_DIM));
                    });
            }
        });
        ui.add_space(10.0);
        ui.horizontal(|ui| {
            if self.busy() {
                let frac = if self.build_rx.is_some() && self.build_prog.1 > 0 { self.build_prog.0 as f32 / self.build_prog.1 as f32 } else { self.frac };
                ui.add(egui::ProgressBar::new(frac).desired_width(420.0).fill(GREEN).text(self.stage.clone()));
                if self.job_rx.is_some() && ui.add(ghost_button("Cancel run")).clicked() { self.cancel.store(true, Ordering::Relaxed); }
            } else {
                ui.label(RichText::new(if self.stage.is_empty() { "Nothing running." } else { &self.stage }).color(TEXT_DIM));
            }
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                if ui.add(ghost_button("Clear")).clicked() { self.log.clear(); }
                if ui.add(ghost_button("📋  Copy log")).clicked() { ui.ctx().copy_text(self.log.join("\n")); }
                if let Some(p) = &self.project {
                    let l = p.dir.join("logs");
                    if l.is_dir() && ui.add(ghost_button("📂  Logs folder")).clicked() { crate::plat::open(l); }
                }
            });
        });
        ui.add_space(8.0);
        Frame::new().fill(BG_CODE).stroke(Stroke::new(1.00_f32, BORDER)).corner_radius(CornerRadius::same(14)).inner_margin(Margin::same(12)).show(ui, |ui| {
            egui::ScrollArea::vertical().stick_to_bottom(true).auto_shrink([false, false]).show_rows(ui, 16.0, self.log.len(), |ui, range| {
                for l in &self.log[range] {
                    let col = if l.contains("ERROR") || l.contains("Exception") || l.contains("failed") { RED } else if l.contains("XBOX_STUDIO") || l.starts_with("──") { GREEN } else { TEXT_DIM };
                    ui.label(RichText::new(l).monospace().size(11.5).color(col));
                }
            });
        });
    }
}

/// The keyboard as an Xbox controller (while the game window has focus): arrows d-pad, Enter start,
/// Backspace back, Z/Space A, X B, C X, V Y, Q/E left/right trigger, 1/2 white/black, WASD left
/// stick, IJKL right stick.
fn keyboard_pad(i: &egui::InputState) -> crate::play::Pad {
    use egui::Key;
    let k = |key: Key| i.key_down(key);
    let mut p = [0u8; 18];
    for (key, bit) in [(Key::ArrowUp, 1u8), (Key::ArrowDown, 2), (Key::ArrowLeft, 4), (Key::ArrowRight, 8), (Key::Enter, 16), (Key::Backspace, 32)] {
        if k(key) { p[0] |= bit; }
    }
    for (keys, byte) in [(&[Key::Z, Key::Space][..], 2), (&[Key::X], 3), (&[Key::C], 4), (&[Key::V], 5), (&[Key::Num2], 6), (&[Key::Num1], 7), (&[Key::Q], 8), (&[Key::E], 9)] {
        if keys.iter().any(|&key| k(key)) { p[byte] = 255; }
    }
    let axis = |neg: Key, pos: Key| (k(pos) as i16 - k(neg) as i16) * 32767;
    crate::play::pad_stick(&mut p, 0, axis(Key::A, Key::D), axis(Key::S, Key::W));
    crate::play::pad_stick(&mut p, 1, axis(Key::J, Key::L), axis(Key::K, Key::I));
    p
}
