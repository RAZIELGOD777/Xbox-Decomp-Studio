//! The game library (games found in the games folder) and projects (~/XboxProjects/<game>).
use crate::xbe::{Xbe, XbeInfo};
use crate::xiso;
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Source { Folder, Iso, Xbe }
impl Source {
    pub fn label(self) -> &'static str {
        match self { Source::Folder => "FOLDER", Source::Iso => "ISO", Source::Xbe => "XBE" }
    }
}

#[derive(Clone)]
pub struct Game {
    pub path: PathBuf,
    pub source: Source,
    pub info: XbeInfo,
    pub image: Option<(usize, usize, Vec<u8>)>,
    pub bytes: u64,
    /// the same game found again (its .iso next to the folder): same title and title ID
    pub also: Vec<PathBuf>,
}

impl Game {
    pub fn load(path: &Path) -> Result<Game, String> {
        let source = if path.is_dir() { Source::Folder }
            else if path.extension().map(|e| e.eq_ignore_ascii_case("xbe")).unwrap_or(false) { Source::Xbe }
            else { Source::Iso };
        let xbe = Xbe::parse(xiso::read_game_xbe(path)?)?;
        let image = xbe.title_image();
        let bytes = fs::metadata(path).map(|m| if m.is_dir() { 0 } else { m.len() }).unwrap_or(0);
        Ok(Game { path: path.to_path_buf(), source, info: xbe.info, image, bytes, also: Vec::new() })
    }
    /// where the game was found: FOLDER, ISO, or both
    pub fn sources(&self) -> String {
        let mut v = vec![self.source.label()];
        for p in &self.also {
            let l = if p.is_dir() { "FOLDER" } else if p.extension().map(|e| e.eq_ignore_ascii_case("xbe")).unwrap_or(false) { "XBE" } else { "ISO" };
            if !v.contains(&l) { v.push(l); }
        }
        v.join(" + ")
    }
    /// the project folder of this game: its title and title ID
    pub fn project_dir(&self, projects: &str) -> PathBuf {
        Path::new(projects).join(format!("{}_{}", sanitize(&self.info.title), self.info.title_id_text()))
    }
}

pub fn sanitize(s: &str) -> String {
    let t: String = s.chars().map(|c| if c.is_ascii_alphanumeric() { c } else { '_' }).collect();
    let t = t.split('_').filter(|p| !p.is_empty()).collect::<Vec<_>>().join("_");
    if t.is_empty() { "game".into() } else { t }
}

/// every game under the games folder: folders with default.xbe, .iso images, loose .xbe files
pub fn find_games(root: &Path) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut todo = vec![(root.to_path_buf(), 0)];
    while let Some((dir, depth)) = todo.pop() {
        let Ok(rd) = fs::read_dir(&dir) else { continue };
        for e in rd.flatten() {
            let p = e.path();
            if p.is_dir() {
                if ["default.xbe", "DEFAULT.XBE", "Default.xbe"].iter().any(|n| p.join(n).is_file()) { out.push(p); }
                else if depth < 2 { todo.push((p, depth + 1)); }
            } else if let Some(ext) = p.extension().and_then(|x| x.to_str()) {
                if ext.eq_ignore_ascii_case("iso") || (ext.eq_ignore_ascii_case("xbe") && depth > 0) { out.push(p); }
            }
        }
    }
    out.sort();
    out
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct Function {
    pub name: String,
    pub address: String,
    #[serde(default)]
    pub size: u64,
    #[serde(default)]
    pub signature: String,
    #[serde(default)]
    pub is_thunk: bool,
    #[serde(default)]
    pub is_external: bool,
    #[serde(default)]
    pub callers: u32,
    #[serde(default)]
    pub callees: u32,
    #[serde(default)]
    pub decompiled: bool,
    #[serde(default)]
    pub c_file: String,
    #[serde(default)]
    pub asm_file: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct Manifest {
    pub title: String,
    pub title_id: String,
    pub source: String,
    pub created: u64,
}

pub struct Project {
    pub dir: PathBuf,
    pub manifest: Manifest,
    pub functions: Vec<Function>,
}

impl Project {
    pub fn exported(dir: &Path) -> bool { dir.join("export").join("functions.json").is_file() }
    pub fn load(dir: &Path) -> Project {
        let manifest = fs::read_to_string(dir.join("project.json")).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default();
        let mut functions: Vec<Function> = fs::read_to_string(dir.join("export").join("functions.json")).ok()
            .and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default();
        functions.retain(|f| !f.is_external);
        Project { dir: dir.to_path_buf(), manifest, functions }
    }
    pub fn c_of(&self, f: &Function) -> String {
        if f.c_file.is_empty() { return format!("/* {} at {} was not decompiled */", f.name, f.address); }
        fs::read_to_string(self.dir.join("export").join("decompiled").join(&f.c_file))
            .unwrap_or_else(|_| format!("/* {} not found */", f.c_file))
    }
    pub fn asm_of(&self, f: &Function) -> String {
        if f.asm_file.is_empty() { return format!("; no disassembly for {}", f.name); }
        fs::read_to_string(self.dir.join("export").join("disasm").join(&f.asm_file))
            .unwrap_or_else(|_| format!("; {} not found", f.asm_file))
    }
}

#[derive(Debug, Clone, Deserialize, Default)]
pub struct StringItem { #[serde(default)] pub address: String, #[serde(default)] pub length: u32, #[serde(default)] pub value: String }

#[derive(Debug, Clone, Deserialize, Default)]
pub struct Symbol {
    #[serde(default)] pub name: String,
    #[serde(default)] pub address: String,
    #[serde(default, rename = "type")] pub kind: String,
    #[serde(default)] pub source: String,
}

impl Project {
    pub fn strings(&self) -> Vec<StringItem> {
        fs::read_to_string(self.dir.join("export").join("strings.json")).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default()
    }
    pub fn symbols(&self) -> Vec<Symbol> {
        fs::read_to_string(self.dir.join("export").join("symbols.json")).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default()
    }
    /// your notes per function, by address (notes.json in the project)
    pub fn notes(&self) -> std::collections::BTreeMap<String, String> {
        fs::read_to_string(self.dir.join("notes.json")).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default()
    }
    pub fn save_notes(&self, n: &std::collections::BTreeMap<String, String>) -> Result<(), String> {
        fs::write(self.dir.join("notes.json"), serde_json::to_string_pretty(n).unwrap()).map_err(|e| e.to_string())
    }
}
