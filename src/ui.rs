//! Xbox Studio's window: a game library with the games' own title images, a game page (what is in the
//! XBE, one button to decompile and build), the code browser, the build report and settings.
use crate::builder::{self, BuildEvent, BuildReport};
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

// ---- palette: deep green-black with Xbox-style neon green ----------------------------------------------
const BG_ROOT: Color32 = Color32::from_rgb(0x07, 0x0B, 0x08);
const BG_SIDEBAR: Color32 = Color32::from_rgb(0x0B, 0x11, 0x0D);
const BG_CARD: Color32 = Color32::from_rgb(0x11, 0x19, 0x13);
const BG_CARD_HI: Color32 = Color32::from_rgb(0x16, 0x22, 0x19);
const BG_INPUT: Color32 = Color32::from_rgb(0x0A, 0x10, 0x0C);
const BG_CODE: Color32 = Color32::from_rgb(0x08, 0x0D, 0x0A);
const BORDER: Color32 = Color32::from_rgb(0x1F, 0x2D, 0x22);
const GREEN: Color32 = Color32::from_rgb(0x3D, 0xDC, 0x4A);
const GREEN_DEEP: Color32 = Color32::from_rgb(0x10, 0x7C, 0x10);
const LIME: Color32 = Color32::from_rgb(0xB4, 0xF0, 0x3C);
const TEXT: Color32 = Color32::from_rgb(0xEC, 0xF6, 0xEE);
const TEXT_DIM: Color32 = Color32::from_rgb(0x95, 0xAD, 0x9A);
const RED: Color32 = Color32::from_rgb(0xFF, 0x5A, 0x5A);
const AMBER: Color32 = Color32::from_rgb(0xFF, 0xB8, 0x30);

#[derive(Clone, Copy, PartialEq)]
enum Page { Library, Game, Code, Build, Settings }

#[derive(Clone, Copy, PartialEq)]
enum CodeTab { C, Asm }

fn bold(t: impl Into<String>, size: f32) -> RichText {
    RichText::new(t.into()).size(size).family(egui::FontFamily::Name("bold".into()))
}
fn card() -> Frame {
    Frame::new().fill(BG_CARD).stroke(Stroke::new(1.0, BORDER)).corner_radius(CornerRadius::same(18))
        .inner_margin(Margin::same(18))
        .shadow(egui::epaint::Shadow { offset: [0, 8], blur: 26, spread: 0, color: Color32::from_black_alpha(140) })
}
fn gradient(p: &egui::Painter, r: egui::Rect, a: Color32, b: Color32) {
    use egui::epaint::{Mesh, Vertex, WHITE_UV};
    let mut m = Mesh::default();
    for (pos, c) in [(r.left_top(), a), (r.right_top(), b), (r.right_bottom(), b), (r.left_bottom(), a)] {
        m.vertices.push(Vertex { pos, uv: WHITE_UV, color: c });
    }
    m.indices.extend_from_slice(&[0, 1, 2, 0, 2, 3]);
    p.add(egui::Shape::mesh(m));
}
/// a soft glow: stacked translucent circles
fn glow(p: &egui::Painter, c: egui::Pos2, r: f32, col: Color32) {
    for i in 0..14 {
        let k = 1.0 - i as f32 / 14.0;
        p.circle_filled(c, r * (0.25 + 0.75 * k), col.gamma_multiply(0.018 * (1.0 + i as f32 * 0.25)));
    }
}
fn header(ui: &mut egui::Ui, title: &str, sub: &str) {
    ui.label(bold(title, 34.0).color(TEXT));
    let (r, _) = ui.allocate_exact_size(Vec2::new(ui.available_width().min(380.0), 4.0), egui::Sense::hover());
    gradient(ui.painter(), r, GREEN, LIME.gamma_multiply(0.2));
    if !sub.is_empty() {
        ui.add_space(6.0);
        ui.label(RichText::new(sub).size(14.5).color(TEXT_DIM));
    }
    ui.add_space(16.0);
}
fn big_button(t: &str, fill: Color32, enabled: bool) -> egui::Button<'static> {
    egui::Button::new(bold(t, 16.0).color(if enabled { Color32::BLACK } else { TEXT_DIM }))
        .fill(if enabled { fill } else { Color32::from_rgb(0x1A, 0x24, 0x1D) })
        .stroke(if enabled { Stroke::new(1.5, fill.gamma_multiply(1.3)) } else { Stroke::NONE })
        .corner_radius(CornerRadius::same(24))
        .min_size(Vec2::new(170.0, 46.0))
}
fn ghost_button(t: &str) -> egui::Button<'static> {
    egui::Button::new(bold(t, 14.5).color(TEXT)).fill(BG_CARD_HI).stroke(Stroke::new(1.0, BORDER))
        .corner_radius(CornerRadius::same(20)).min_size(Vec2::new(0.0, 40.0))
}
fn chip(ui: &mut egui::Ui, t: &str, col: Color32) {
    Frame::new().fill(col.gamma_multiply(0.14)).stroke(Stroke::new(1.0, col.gamma_multiply(0.55)))
        .corner_radius(CornerRadius::same(12)).inner_margin(Margin::symmetric(10, 4))
        .show(ui, |ui| { ui.label(bold(t, 12.5).color(col)); });
}
fn stat(ui: &mut egui::Ui, label: &str, value: &str, col: Color32) {
    Frame::new().fill(BG_CARD).stroke(Stroke::new(1.0, BORDER)).corner_radius(CornerRadius::same(16))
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
    tab: CodeTab,
    code: Option<(usize, CodeTab, egui::text::LayoutJob)>,
    fail_filter: String,
    error_for: Option<(String, String)>,
    t_start: Instant,
    shot_frames: u32,
}

impl App {
    pub fn new(cc: &eframe::CreationContext) -> App {
        theme(&cc.egui_ctx);
        let mut a = App {
            s: Settings::load(), page: Page::Library, games: Vec::new(), states: HashMap::new(), covers: HashMap::new(),
            scan_rx: None, scanning: false, search: String::new(), sel: None, job_rx: None, job_game: None,
            stage: String::new(), frac: 0.0, log: Vec::new(), show_log: false, cancel: Arc::new(AtomicBool::new(false)),
            then_build: true, build_rx: None, build_prog: (0, 0), project: None, func_filter: String::new(), func_sel: None,
            tab: CodeTab::C, code: None, fail_filter: String::new(), error_for: None, t_start: Instant::now(), shot_frames: 0,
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
                        if self.then_build { self.start_build(); }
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
                    BuildEvent::Log(m) => self.log.push(m),
                    BuildEvent::Progress(a, b) => self.build_prog = (a, b),
                    BuildEvent::Finished(r) => fin = Some(r),
                }
            }
            if let Some(r) = fin {
                self.build_rx = None;
                match r {
                    Ok(rep) => self.stage = format!("Built: {} of {} functions compile", rep.ok, rep.total),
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

    fn start_build(&mut self) {
        if self.build_rx.is_some() { return; }
        let Some(p) = &self.project else { return };
        let dir = p.dir.clone();
        let (tx, rx) = channel();
        self.build_rx = Some(rx);
        self.build_prog = (0, 0);
        self.stage = "Building the C".into();
        let cancel = Arc::new(AtomicBool::new(false));
        std::thread::spawn(move || {
            let r = builder::build(&dir, &tx, cancel);
            let _ = tx.send(BuildEvent::Finished(r));
        });
    }

    fn open_project(&mut self, dir: &Path) {
        self.project = Some(Project::load(dir));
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
            .frame(Frame::new().fill(BG_SIDEBAR).stroke(Stroke::new(1.0, BORDER)).inner_margin(Margin::same(18)))
            .show(ctx, |ui| {
                ui.add_space(6.0);
                ui.horizontal(|ui| {
                    let (r, _) = ui.allocate_exact_size(Vec2::splat(52.0), egui::Sense::hover());
                    let p = ui.painter();
                    glow(p, r.center(), 46.0, GREEN);
                    p.circle_filled(r.center(), 24.0, GREEN_DEEP);
                    p.circle_filled(r.center() - Vec2::new(4.0, 5.0), 17.0, GREEN.gamma_multiply(0.9));
                    p.circle_stroke(r.center(), 24.0, Stroke::new(2.0, LIME));
                    p.circle_filled(r.center(), 6.5, BG_SIDEBAR);
                    p.circle_stroke(r.center(), 6.5, Stroke::new(1.5, LIME));
                    ui.add_space(4.0);
                    ui.vertical(|ui| {
                        ui.add_space(2.0);
                        ui.label(bold("XBOX", 27.0).color(TEXT));
                        ui.label(bold("DECOMP STUDIO", 11.5).color(GREEN));
                    });
                });
                ui.add_space(14.0);
                let (gr, _) = ui.allocate_exact_size(Vec2::new(ui.available_width(), 3.0), egui::Sense::hover());
                gradient(ui.painter(), gr, GREEN, Color32::TRANSPARENT);
                ui.add_space(18.0);
                let have_game = self.sel.is_some();
                let have_proj = self.project.is_some();
                let items = [("🎮   Library", Page::Library, true), ("🔍   Game", Page::Game, have_game),
                             ("📄   Code", Page::Code, have_proj), ("🔨   Build", Page::Build, have_proj),
                             ("⚙   Settings", Page::Settings, true)];
                for (label, page, enabled) in items {
                    let active = self.page == page;
                    let txt = if active { bold(label, 16.0).color(Color32::WHITE) } else { RichText::new(label).size(16.0).color(if enabled { TEXT_DIM } else { TEXT_DIM.gamma_multiply(0.4) }) };
                    let b = egui::Button::new(txt).fill(if active { Color32::from_rgb(0x12, 0x2A, 0x17) } else { Color32::TRANSPARENT })
                        .stroke(if active { Stroke::new(1.0, GREEN.gamma_multiply(0.5)) } else { Stroke::NONE })
                        .corner_radius(CornerRadius::same(14)).min_size(Vec2::new(ui.available_width(), 44.0));
                    let r = ui.add_enabled(enabled, b);
                    if active {
                        let rr = egui::Rect::from_min_size(r.rect.left_top() + Vec2::new(-18.0, 8.0), Vec2::new(4.0, r.rect.height() - 16.0));
                        ui.painter().rect_filled(rr, CornerRadius::same(2), GREEN);
                    }
                    if r.clicked() { self.page = page; }
                    ui.add_space(3.0);
                }
                // what is running, always visible
                ui.with_layout(Layout::bottom_up(Align::Min), |ui| {
                    ui.add_space(4.0);
                    if ui.add(egui::Button::new(RichText::new(if self.show_log { "Hide log" } else { "Show log" }).size(13.0).color(TEXT_DIM))
                        .fill(Color32::TRANSPARENT)).clicked() { self.show_log = !self.show_log; }
                    if self.busy() {
                        ui.add_space(6.0);
                        let frac = if self.build_rx.is_some() && self.build_prog.1 > 0 { self.build_prog.0 as f32 / self.build_prog.1 as f32 } else { self.frac };
                        ui.add(egui::ProgressBar::new(frac).desired_height(8.0).fill(GREEN).corner_radius(CornerRadius::same(4)));
                        ui.label(RichText::new(&self.stage).size(12.0).color(TEXT_DIM));
                        ui.label(bold("WORKING", 11.0).color(GREEN));
                    }
                    ui.add_space(4.0);
                    ui.label(RichText::new(format!("{} games", self.games.len())).size(12.0).color(TEXT_DIM));
                });
            });
    }

    // ---- library ----------------------------------------------------------------------------------------
    fn library(&mut self, ui: &mut egui::Ui) {
        ui.horizontal(|ui| {
            ui.vertical(|ui| header(ui, "Your Xbox games", &format!("From {}  ·  pick a game to see inside it and decompile it", self.s.games_dir)));
            ui.with_layout(Layout::right_to_left(Align::Min), |ui| {
                if ui.add(ghost_button("⟳  Rescan")).clicked() { self.scan(); }
                ui.add(egui::TextEdit::singleline(&mut self.search).hint_text("🔍  Search games").desired_width(240.0).margin(Margin::symmetric(12, 10)));
            });
        });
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
        let q = self.search.to_lowercase();
        let shown: Vec<usize> = (0..self.games.len()).filter(|&i| {
            let g = &self.games[i];
            q.is_empty() || g.info.title.to_lowercase().contains(&q) || g.info.title_id_text().to_lowercase().contains(&q)
        }).collect();
        egui::ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
            let w = 214.0;
            let cols = ((ui.available_width() + 18.0) / (w + 18.0)).floor().max(1.0) as usize;
            for row in shown.chunks(cols) {
                ui.horizontal(|ui| {
                    for &i in row {
                        if self.game_card(ui, i, w) { self.select_game(i); }
                        ui.add_space(4.0);
                    }
                });
                ui.add_space(14.0);
            }
        });
    }

    fn game_card(&mut self, ui: &mut egui::Ui, i: usize, w: f32) -> bool {
        let g = &self.games[i];
        let st = self.states.get(&g.path);
        let (rect, resp) = ui.allocate_exact_size(Vec2::new(w, 318.0), egui::Sense::click());
        let hover = resp.hovered();
        let p = ui.painter_at(rect.expand(30.0));
        if hover { glow(&p, rect.center(), w * 0.8, GREEN); }
        p.rect(rect, CornerRadius::same(18), if hover { BG_CARD_HI } else { BG_CARD },
               Stroke::new(if hover { 2.0 } else { 1.0 }, if hover { GREEN } else { BORDER }), egui::StrokeKind::Inside);
        let art = egui::Rect::from_min_size(rect.left_top() + Vec2::new(14.0, 14.0), Vec2::splat(w - 28.0));
        if let Some(t) = self.covers.get(&g.path) {
            egui::Image::new(egui::load::SizedTexture::new(t.id(), art.size())).corner_radius(CornerRadius::same(12)).paint_at(ui, art);
        } else {
            p.rect_filled(art, CornerRadius::same(12), BG_INPUT);
            p.text(art.center(), egui::Align2::CENTER_CENTER, "🎮", egui::FontId::proportional(48.0), TEXT_DIM);
        }
        // badge on the art: where the game is from
        let src = g.sources();
        let badge = egui::Rect::from_min_size(art.left_top() + Vec2::new(8.0, 8.0), Vec2::new(16.0 + 7.6 * src.len() as f32, 22.0));
        p.rect_filled(badge, CornerRadius::same(11), Color32::from_black_alpha(190));
        p.text(badge.center(), egui::Align2::CENTER_CENTER, src, egui::FontId::new(11.0, egui::FontFamily::Name("bold".into())), LIME);
        let mut y = art.bottom() + 12.0;
        let title = if g.info.title.chars().count() > 22 { format!("{}…", g.info.title.chars().take(21).collect::<String>()) } else { g.info.title.clone() };
        p.text(egui::pos2(rect.left() + 16.0, y), egui::Align2::LEFT_TOP, title, egui::FontId::new(16.5, egui::FontFamily::Name("bold".into())), TEXT);
        y += 24.0;
        p.text(egui::pos2(rect.left() + 16.0, y), egui::Align2::LEFT_TOP, format!("{}  ·  XDK {}", g.info.title_id_text(), g.info.xdk()),
               egui::FontId::proportional(12.5), TEXT_DIM);
        y += 22.0;
        let (txt, col) = match st {
            Some(s) if s.build.is_some() => {
                let b = s.build.as_ref().unwrap();
                (format!("✔ BUILT  {}%", b.ok * 100 / b.total.max(1)), GREEN)
            }
            Some(s) if s.exported => (format!("✔ {} FUNCTIONS", s.functions), LIME),
            _ => ("NOT DECOMPILED".to_string(), TEXT_DIM),
        };
        let pill = egui::Rect::from_min_size(egui::pos2(rect.left() + 14.0, y), Vec2::new(w - 28.0, 24.0));
        p.rect(pill, CornerRadius::same(12), col.gamma_multiply(0.12), Stroke::new(1.0, col.gamma_multiply(0.5)), egui::StrokeKind::Inside);
        p.text(pill.center(), egui::Align2::CENTER_CENTER, txt, egui::FontId::new(11.5, egui::FontFamily::Name("bold".into())), col);
        if self.job_game == Some(i) {
            let bar = egui::Rect::from_min_size(egui::pos2(rect.left() + 14.0, rect.bottom() - 8.0), Vec2::new((w - 28.0) * self.frac, 3.0));
            p.rect_filled(bar, CornerRadius::same(2), GREEN);
        }
        resp.on_hover_cursor(egui::CursorIcon::PointingHand).clicked()
    }

    // ---- game page --------------------------------------------------------------------------------------
    fn game_page(&mut self, ui: &mut egui::Ui) {
        let Some(i) = self.sel else { return };
        let g = self.games[i].clone();
        let x = &g.info;
        let dir = g.project_dir(&self.s.projects_dir);
        let exported = self.states.get(&g.path).map(|s| s.exported).unwrap_or(false);
        egui::ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
            // hero
            let hero = card().fill(BG_CARD).inner_margin(Margin::same(24));
            hero.show(ui, |ui| {
                ui.set_width(ui.available_width());
                let r = ui.max_rect();
                glow(ui.painter(), r.left_top() + Vec2::new(130.0, 120.0), 260.0, GREEN);
                ui.horizontal(|ui| {
                    let art = Vec2::splat(220.0);
                    if let Some(t) = self.covers.get(&g.path) {
                        ui.add(egui::Image::new(egui::load::SizedTexture::new(t.id(), art)).corner_radius(CornerRadius::same(16)));
                    } else {
                        let (r, _) = ui.allocate_exact_size(art, egui::Sense::hover());
                        ui.painter().rect_filled(r, CornerRadius::same(16), BG_INPUT);
                    }
                    ui.add_space(18.0);
                    ui.vertical(|ui| {
                        ui.label(bold(&x.title, 36.0).color(TEXT));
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
                            let busy = self.busy();
                            let label = if exported { "⚡  Decompile again" } else { "⚡  Decompile & Build" };
                            if ui.add_enabled(!busy && config::headless(&self.s.ghidra_dir).is_some(), big_button(label, GREEN, !busy)).clicked() {
                                self.then_build = true;
                                self.start_decompile(i);
                            }
                            if exported {
                                if ui.add(ghost_button("📄  Browse the code")).clicked() {
                                    if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(true) { self.open_project(&dir); }
                                    self.page = Page::Code;
                                }
                                if ui.add_enabled(!busy, ghost_button("🔨  Build")).clicked() {
                                    if self.project.as_ref().map(|p| p.dir != dir).unwrap_or(true) { self.open_project(&dir); }
                                    self.start_build();
                                    self.page = Page::Build;
                                }
                            }
                            if dir.is_dir() && ui.add(ghost_button("📂  Folder")).clicked() {
                                let _ = std::process::Command::new("xdg-open").arg(&dir).spawn();
                            }
                            if dir.join("ghidra").join("game.gpr").is_file() {
                                if let Some(run) = config::ghidra_run(&self.s.ghidra_dir) {
                                    if ui.add(ghost_button("Open in Ghidra")).clicked() {
                                        let _ = std::process::Command::new(run).arg(dir.join("ghidra").join("game.gpr")).spawn();
                                    }
                                }
                            }
                        });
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
                                if self.job_rx.is_some() && ui.small_button("Cancel").clicked() { self.cancel.store(true, Ordering::Relaxed); }
                            });
                        } else if !self.stage.is_empty() && self.project.as_ref().map(|p| p.dir == dir).unwrap_or(false) {
                            ui.add_space(8.0);
                            ui.label(RichText::new(&self.stage).color(if self.stage.starts_with("Fail") || self.stage.starts_with("Build failed") { RED } else { GREEN }));
                        }
                    });
                });
            });
            ui.add_space(16.0);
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

    // ---- code browser -----------------------------------------------------------------------------------
    fn code_page(&mut self, ui: &mut egui::Ui) {
        let Some(p) = &self.project else { return };
        let title = format!("{}  ·  {}", p.manifest.title, p.manifest.title_id);
        let q = self.func_filter.to_lowercase();
        let list: Vec<usize> = (0..p.functions.len()).filter(|&i| {
            q.is_empty() || p.functions[i].name.to_lowercase().contains(&q) || p.functions[i].address.to_lowercase().contains(&q)
        }).collect();
        header(ui, "Code", &title);
        let mut pick = None;
        egui::SidePanel::left("funcs").resizable(true).default_width(330.0).min_width(240.0)
            .frame(Frame::new().fill(BG_CARD).corner_radius(CornerRadius::same(16)).inner_margin(Margin::same(12)).stroke(Stroke::new(1.0, BORDER)))
            .show_inside(ui, |ui| {
                ui.add(egui::TextEdit::singleline(&mut self.func_filter).hint_text("🔍  Function or address").desired_width(f32::INFINITY).margin(Margin::symmetric(10, 8)));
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
        if let Some(i) = pick { self.func_sel = Some(i); self.code = None; self.error_for = None; }
        let p = self.project.as_ref().unwrap();
        let Some(fi) = self.func_sel else {
            ui.centered_and_justified(|ui| { ui.label(bold("Pick a function on the left", 20.0).color(TEXT_DIM)); });
            return;
        };
        let f = p.functions[fi].clone();
        ui.horizontal(|ui| {
            ui.add_space(12.0);
            ui.vertical(|ui| {
                ui.label(bold(&f.name, 24.0).color(TEXT));
                ui.label(RichText::new(format!("{}  ·  {} bytes  ·  {} callers  ·  {} calls", f.address, f.size, f.callers, f.callees)).color(TEXT_DIM));
            });
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                for (t, label) in [(CodeTab::Asm, "Assembly"), (CodeTab::C, "C")] {
                    let on = self.tab == t;
                    let b = egui::Button::new(bold(label, 14.0).color(if on { Color32::BLACK } else { TEXT }))
                        .fill(if on { GREEN } else { BG_CARD_HI }).corner_radius(CornerRadius::same(16)).min_size(Vec2::new(96.0, 34.0));
                    if ui.add(b).clicked() { self.tab = t; self.code = None; }
                }
                if ui.add(ghost_button("📋  Copy")).clicked() {
                    let text = if self.tab == CodeTab::C { p.c_of(&f) } else { p.asm_of(&f) };
                    ui.ctx().copy_text(text);
                }
            });
        });
        if let Some((name, err)) = &self.error_for {
            if *name == f.name {
                Frame::new().fill(RED.gamma_multiply(0.1)).stroke(Stroke::new(1.0, RED.gamma_multiply(0.5))).corner_radius(CornerRadius::same(12))
                    .inner_margin(Margin::same(12)).show(ui, |ui| {
                        ui.label(bold("Does not compile yet", 14.0).color(RED));
                        ui.label(RichText::new(err).monospace().size(12.0).color(TEXT));
                    });
            }
        }
        ui.add_space(8.0);
        if self.code.as_ref().map(|c| c.0 != fi || c.1 != self.tab).unwrap_or(true) {
            let job = if self.tab == CodeTab::C { syntax::highlight_c_code(&p.c_of(&f)) } else { syntax::highlight_asm(&p.asm_of(&f)) };
            self.code = Some((fi, self.tab, job));
        }
        Frame::new().fill(BG_CODE).stroke(Stroke::new(1.0, BORDER)).corner_radius(CornerRadius::same(14)).inner_margin(Margin::same(14))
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
        header(ui, "Build", &format!("{}: compile every decompiled function as 32-bit C, to see how much already builds", title));
        let rep = BuildReport::load(&dir);
        ui.horizontal(|ui| {
            let running = self.build_rx.is_some();
            if ui.add_enabled(!self.busy(), big_button(if rep.is_some() { "🔨  Build again" } else { "🔨  Build" }, GREEN, !running)).clicked() {
                self.start_build();
            }
            if running {
                let (a, b) = self.build_prog;
                ui.vertical(|ui| {
                    ui.add(egui::ProgressBar::new(if b > 0 { a as f32 / b as f32 } else { 0.0 }).desired_width(380.0).fill(GREEN).corner_radius(CornerRadius::same(6)));
                    ui.label(RichText::new(format!("{} of {} functions", a, b)).color(TEXT_DIM));
                });
            }
        });
        ui.add_space(14.0);
        let Some(r) = rep else {
            ui.label(RichText::new("Not built yet.").color(TEXT_DIM));
            return;
        };
        ui.horizontal(|ui| {
            stat(ui, "compile", &format!("{}%", r.ok * 100 / r.total.max(1)), GREEN);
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
                            open = Some((f.name.clone(), f.error.clone()));
                        }
                        let first = f.error.lines().next().unwrap_or("").to_string();
                        ui.label(RichText::new(first).size(12.5).color(TEXT_DIM));
                    });
                }
            });
            if let Some((n, e)) = open { self.open_function(&n); self.error_for = Some((n, e)); }
        });
    }

    // ---- settings ---------------------------------------------------------------------------------------
    fn settings_page(&mut self, ui: &mut egui::Ui) {
        header(ui, "Settings", "Where Ghidra, your games and the projects are");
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
                if ui.add(ghost_button("Find Ghidra")).clicked() {
                    if let Some(g) = config::detect_ghidra() { self.s.ghidra_dir = g; changed = true; }
                }
                if ui.add(ghost_button("⟳  Rescan games")).clicked() { self.scan(); }
            });
            if changed { self.s.save(); }
        });
    }

    fn log_panel(&mut self, ctx: &egui::Context) {
        if !self.show_log { return; }
        egui::TopBottomPanel::bottom("log").resizable(true).default_height(200.0)
            .frame(Frame::new().fill(BG_CODE).stroke(Stroke::new(1.0, BORDER)).inner_margin(Margin::same(12)))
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
    /// XBOXSTUDIO_FUNC=<name>]: save a screenshot once the games are read, then close
    fn self_shot(&mut self, ctx: &egui::Context) {
        let Ok(out) = std::env::var("XBOXSTUDIO_SHOT") else { return };
        ctx.request_repaint();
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
                _ => {}
            }
            if let Ok(f) = std::env::var("XBOXSTUDIO_FUNC") { self.open_function(&f); }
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
                 "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"]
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
    v.widgets.noninteractive.bg_stroke = Stroke::new(1.0, BORDER);
    v.widgets.noninteractive.fg_stroke = Stroke::new(1.0, TEXT);
    v.widgets.inactive.bg_fill = BG_CARD_HI;
    v.widgets.inactive.weak_bg_fill = BG_CARD_HI;
    v.widgets.inactive.bg_stroke = Stroke::new(1.0, BORDER);
    v.widgets.inactive.fg_stroke = Stroke::new(1.0, TEXT);
    v.widgets.hovered.bg_fill = Color32::from_rgb(0x1B, 0x2E, 0x20);
    v.widgets.hovered.weak_bg_fill = Color32::from_rgb(0x1B, 0x2E, 0x20);
    v.widgets.hovered.bg_stroke = Stroke::new(1.0, GREEN);
    v.widgets.active.bg_fill = Color32::from_rgb(0x14, 0x3A, 0x1A);
    v.widgets.active.bg_stroke = Stroke::new(1.5, GREEN);
    v.selection.bg_fill = Color32::from_rgb(0x1E, 0x5A, 0x26);
    v.selection.stroke = Stroke::new(1.0, GREEN);
    for w in [&mut v.widgets.inactive, &mut v.widgets.hovered, &mut v.widgets.active, &mut v.widgets.noninteractive] {
        w.corner_radius = CornerRadius::same(10);
    }
    v.window_corner_radius = CornerRadius::same(16);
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
        self.poll(ctx);
        self.self_shot(ctx);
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
            let r = ui.max_rect();
            glow(ui.painter(), r.right_top() + Vec2::new(-80.0, 40.0), 420.0, GREEN);
            glow(ui.painter(), r.left_bottom() + Vec2::new(120.0, -20.0), 300.0, LIME);
            match self.page {
                Page::Library => self.library(ui),
                Page::Game => self.game_page(ui),
                Page::Code => self.code_page(ui),
                Page::Build => self.build_page(ui),
                Page::Settings => self.settings_page(ui),
            }
        });
    }
}
