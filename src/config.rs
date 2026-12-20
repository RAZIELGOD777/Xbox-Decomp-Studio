//! Settings (~/.config/xbox-studio/settings.json) and where things are found.
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct Settings {
    pub ghidra_dir: String,
    /// where your Xbox games are: folders with default.xbe and/or .iso images (searched two levels deep)
    pub games_dir: String,
    pub projects_dir: String,
    /// Ghidra: seconds per function before the decompiler gives up on it
    pub timeout_sec: u32,
    pub java_max_memory: String,
    /// Play: sound volume in percent (0 = silent)
    pub play_volume: u32,
    /// Play: end intro films by themselves (games with a patch for it, e.g. Black)
    pub skip_intros: bool,
    pub bond_short_intro: bool,
}

impl Default for Settings {
    fn default() -> Self {
        let home = dirs_next::home_dir().unwrap_or_else(|| PathBuf::from("."));
        let games = ["/mnt/6TB/xbox"].iter().map(PathBuf::from).find(|p| p.is_dir())
            .unwrap_or_else(|| home.join("Games").join("Xbox"));
        Settings {
            ghidra_dir: detect_ghidra().unwrap_or_default(),
            games_dir: games.to_string_lossy().into_owned(),
            projects_dir: home.join("XboxProjects").to_string_lossy().into_owned(),
            timeout_sec: 30,
            java_max_memory: "4G".into(),
            play_volume: 80,
            skip_intros: false,
            bond_short_intro: true,
        }
    }
}

pub fn config_path() -> PathBuf {
    dirs_next::config_dir().unwrap_or_else(|| PathBuf::from(".")).join("xbox-studio").join("settings.json")
}

impl Settings {
    pub fn load() -> Settings {
        let mut s: Settings = fs::read_to_string(config_path()).ok()
            .and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default();
        if headless(&s.ghidra_dir).is_none() {
            if let Some(g) = detect_ghidra() { s.ghidra_dir = g; }
        }
        s
    }
    pub fn save(&self) {
        let p = config_path();
        let _ = fs::create_dir_all(p.parent().unwrap());
        let _ = fs::write(p, serde_json::to_string_pretty(self).unwrap_or_default());
    }
}

/// Ghidra installs in the usual places (the newest name first)
pub fn detect_ghidra() -> Option<String> {
    let home = dirs_next::home_dir().unwrap_or_default();
    let mut c: Vec<PathBuf> = vec![PathBuf::from("/opt/ghidra"), PathBuf::from("/usr/share/ghidra")];
    for root in [PathBuf::from("/opt"), home.clone(), home.join("Applications"), home.join("tools")] {
        if let Ok(rd) = fs::read_dir(&root) {
            let mut v: Vec<PathBuf> = rd.flatten().map(|e| e.path())
                .filter(|p| p.file_name().map(|n| n.to_string_lossy().to_lowercase().starts_with("ghidra")).unwrap_or(false)).collect();
            v.sort();
            v.reverse();
            c.extend(v);
        }
    }
    c.extend(crate::plat::ghidra_dirs());
    c.into_iter().find(|p| headless(&p.to_string_lossy()).is_some()).map(|p| p.to_string_lossy().into_owned())
}

pub fn headless(ghidra_dir: &str) -> Option<PathBuf> {
    if ghidra_dir.is_empty() { return None; }
    let p = Path::new(ghidra_dir).join("support").join(crate::plat::HEADLESS);
    p.is_file().then_some(p)
}
pub fn ghidra_run(ghidra_dir: &str) -> Option<PathBuf> {
    let p = Path::new(ghidra_dir).join(crate::plat::GHIDRA_RUN);
    p.is_file().then_some(p)
}
