//! Decompiling a game: default.xbe -> game.exe (PE) -> Ghidra headless analysis -> per-function C,
//! disassembly, strings, symbols, globals and types in <project>/export.
use crate::config::{headless, Settings};
use crate::project::Manifest;
use crate::xbe::Xbe;
use crate::xiso;
use regex::Regex;
use std::fs;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::Sender;
use std::sync::Arc;

const EXPORT_SCRIPT: &str = include_str!("../ghidra_scripts/ExportXboxDecomp.java");

pub enum Event {
    Log(String),
    Stage(String, f32),
    Done(Result<PathBuf, String>),
}

pub fn decompile(game: &Path, project: &Path, s: &Settings, tx: &Sender<Event>, cancel: Arc<AtomicBool>) -> Result<PathBuf, String> {
    let log = |m: String| { let _ = tx.send(Event::Log(m)); };
    let stage = |m: &str, f: f32| { let _ = tx.send(Event::Stage(m.to_string(), f)); };
    let hl = headless(&s.ghidra_dir).ok_or("Ghidra not found: set its folder in Settings")?;
    stage("Reading the game", 0.02);
    let xbe = Xbe::parse(xiso::read_game_xbe(game)?)?;
    let x = &xbe.info;
    log(format!("{} ({}), {} sections, {} kernel imports, XDK {}", x.title, x.title_id_text(), x.sections.len(), x.kernel_imports.len(), x.xdk()));
    for d in ["", "export", "scripts", "ghidra"] { fs::create_dir_all(project.join(d)).map_err(|e| e.to_string())?; }
    fs::write(project.join("game.xbe"), &xbe.data).map_err(|e| e.to_string())?;
    stage("Converting default.xbe to a PE file for Ghidra", 0.05);
    let pe = xbe.to_pe()?;
    fs::write(project.join("game.exe"), &pe).map_err(|e| e.to_string())?;
    log(format!("game.exe: {} KB, base 0x{:X}, entry 0x{:X}", pe.len() / 1024, x.base, x.entry));
    let m = Manifest {
        title: x.title.clone(),
        title_id: x.title_id_text(),
        source: game.to_string_lossy().into_owned(),
        created: std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0),
    };
    fs::write(project.join("project.json"), serde_json::to_string_pretty(&m).unwrap()).map_err(|e| e.to_string())?;
    fs::write(project.join("xbe.json"), serde_json::to_string_pretty(x).unwrap()).map_err(|e| e.to_string())?;
    fs::write(project.join("scripts").join("ExportXboxDecomp.java"), EXPORT_SCRIPT).map_err(|e| e.to_string())?;
    let export = project.join("export");
    let _ = fs::remove_dir_all(export.join("decompiled"));
    let _ = fs::remove_dir_all(export.join("disasm"));
    let _ = fs::remove_file(export.join("functions.json"));

    stage("Ghidra: importing and analysing (several minutes for a big game)", 0.08);
    let mut cmd = Command::new(&hl);
    cmd.arg(project.join("ghidra")).arg("game")
        .arg("-import").arg(project.join("game.exe")).arg("-overwrite")
        .arg("-scriptPath").arg(project.join("scripts"))
        .arg("-postScript").arg("ExportXboxDecomp.java")
        .arg(&export).arg("1000000").arg(s.timeout_sec.to_string()).arg("true")
        .stdout(Stdio::piped()).stderr(Stdio::piped());
    if !s.java_max_memory.is_empty() { cmd.env("MAXMEM", &s.java_max_memory); }
    let mut child = cmd.spawn().map_err(|e| format!("could not start Ghidra: {}", e))?;
    let err = child.stderr.take().map(|e| {
        let tx = tx.clone();
        std::thread::spawn(move || {
            for l in BufReader::new(e).lines().map_while(Result::ok) {
                if !l.trim().is_empty() { let _ = tx.send(Event::Log(l)); }
            }
        })
    });
    let prog = Regex::new(r"\[XBOX_STUDIO_PROGRESS\]\s+(\d+)/(\d+)\s*(.*)").unwrap();
    let st = Regex::new(r"\[XBOX_STUDIO_STAGE\]\s+(.*)").unwrap();
    let analysing = Regex::new(r"INFO\s+(\S.*?) (?:\(|completed|-)").unwrap();
    let mut done_line = String::new();
    if let Some(out) = child.stdout.take() {
        for l in BufReader::new(out).lines().map_while(Result::ok) {
            if cancel.load(Ordering::Relaxed) { let _ = child.kill(); return Err("cancelled".into()); }
            if let Some(c) = prog.captures(&l) {
                let (a, b): (f32, f32) = (c[1].parse().unwrap_or(0.0), c[2].parse().unwrap_or(1.0));
                if (a as u32) % 25 == 0 || a == b { stage(&format!("Decompiling {} of {}: {}", a, b, &c[3]), 0.45 + 0.53 * a / b.max(1.0)); }
                continue;
            }
            if let Some(c) = st.captures(&l) { stage(&c[1], 0.42); }
            else if l.contains("Analyzing...") || l.contains("ANALYZING") { stage("Ghidra: analysing the code", 0.15); }
            else if analysing.is_match(&l) && l.contains("Analyzer") { stage("Ghidra: analysing the code", 0.2); }
            if l.contains("[XBOX_STUDIO_DONE]") { done_line = l.clone(); }
            if !l.trim().is_empty() { log(l); }
        }
    }
    let status = child.wait().map_err(|e| e.to_string())?;
    if let Some(h) = err { let _ = h.join(); }
    if !export.join("functions.json").is_file() {
        return Err(format!("Ghidra finished ({}) without an export: see the log", status));
    }
    stage("Done", 1.0);
    if !done_line.is_empty() { log(done_line); }
    Ok(project.to_path_buf())
}
