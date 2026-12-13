//! C to Rust: the decompiled C, fully prototyped and checked with clang (builder `Lang::RustC`), is
//! translated by c2rust (https://github.com/immunant/c2rust) into a Cargo project in export/rust.
//! Files c2rust cannot translate are found one by one and left out; TRANSLATION_REPORT.txt lists them.
use crate::builder::{self, BuildEvent, Lang};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex};

pub fn c2rust() -> Option<PathBuf> {
    let home = dirs_next::home_dir().unwrap_or_default().join(".cargo").join("bin").join("c2rust");
    if home.is_file() {
        return Some(home);
    }
    std::env::var_os("PATH").and_then(|p| std::env::split_paths(&p).map(|d| d.join("c2rust")).find(|p| p.is_file()))
}

pub struct RustReport {
    pub translated: usize,
    pub total: usize,
    pub rs_files: usize,
    pub dir: PathBuf,
}

fn commands(cc_dir: &Path, root: &Path, inc: &Path, files: &[PathBuf]) -> Result<PathBuf, String> {
    fs::create_dir_all(cc_dir).map_err(|e| e.to_string())?;
    let list: Vec<serde_json::Value> = files.iter().map(|f| {
        serde_json::json!({
            "directory": root,
            "file": f,
            "arguments": ["clang", "-m32", "-std=gnu2x", "-w", "-Wno-error=int-conversion",
                          "-Wno-error=incompatible-pointer-types", "-Wno-error=implicit-function-declaration",
                          "-Wno-error=return-type", "-I", inc, "-c", f]
        })
    }).collect();
    let p = cc_dir.join("compile_commands.json");
    fs::write(&p, serde_json::to_string_pretty(&list).unwrap()).map_err(|e| e.to_string())?;
    Ok(p)
}

fn transpile(tool: &Path, cc: &Path, out: &Path) -> std::process::Output {
    let _ = fs::remove_dir_all(out);
    Command::new(tool).arg("transpile").arg(cc).arg("--emit-build-files").arg("-o").arg(out)
        .output().unwrap_or_else(|e| std::process::Output { status: std::process::ExitStatus::default(), stdout: vec![], stderr: e.to_string().into_bytes() })
}

pub fn to_rust(project_dir: &Path, tx: &Sender<BuildEvent>, cancel: Arc<AtomicBool>) -> Result<RustReport, String> {
    let log = |m: String| { let _ = tx.send(BuildEvent::Log(m)); };
    let tool = c2rust().ok_or("c2rust is not installed (cargo install --git https://github.com/immunant/c2rust c2rust)")?;
    // 1. the C, with full prototypes, through clang: what does not compile cannot be translated
    let rep = builder::build_lang(project_dir, Lang::RustC, tx, cancel.clone())?;
    let root = project_dir.join(Lang::RustC.folder());
    let inc = root.join("include");
    let bad: std::collections::HashSet<String> = rep.failed.iter().map(|f| f.c_file.trim_end_matches(".c").to_string()).collect();
    let mut good: Vec<PathBuf> = fs::read_dir(root.join("src")).map_err(|e| e.to_string())?.flatten().map(|e| e.path())
        .filter(|p| p.extension().map(|e| e == "c").unwrap_or(false))
        .filter(|p| !bad.contains(p.file_stem().unwrap().to_string_lossy().as_ref()))
        .collect();
    good.sort();
    // the globals need storage in Rust too: one C file that defines them
    let total = rep.total;
    let out = project_dir.join("export").join("rust");
    log(format!("Translating {} of {} functions to Rust with c2rust ({} did not pass clang) …", good.len(), total, rep.failed.len()));
    let cc = commands(&root.join(".cc").join("all"), &root, &inc, &good)?;
    let mut r = transpile(&tool, &cc, &out);
    let mut left_out: Vec<(String, String)> = Vec::new();
    if !r.status.success() || !out.join("Cargo.toml").is_file() {
        // find the files c2rust cannot take, one at a time, in parallel
        log("c2rust stopped on a file it cannot translate; checking each file on its own …".into());
        let next = Arc::new(AtomicUsize::new(0));
        let done = Arc::new(AtomicUsize::new(0));
        let fails: Arc<Mutex<Vec<(String, String)>>> = Arc::new(Mutex::new(Vec::new()));
        let files = Arc::new(good.clone());
        let threads = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
        let mut hs = Vec::new();
        for _ in 0..threads {
            let (next, done, fails, files, cancel, tx) = (next.clone(), done.clone(), fails.clone(), files.clone(), cancel.clone(), tx.clone());
            let (tool, root, inc) = (tool.clone(), root.clone(), inc.clone());
            hs.push(std::thread::spawn(move || loop {
                if cancel.load(Ordering::Relaxed) { break; }
                let i = next.fetch_add(1, Ordering::Relaxed);
                if i >= files.len() { break; }
                let f = &files[i];
                let stem = f.file_stem().unwrap().to_string_lossy().into_owned();
                let dir = root.join(".cc").join(&stem);
                if let Ok(cc) = commands(&dir, &root, &inc, std::slice::from_ref(f)) {
                    let o = transpile(&tool, &cc, &dir.join("out"));
                    if !o.status.success() {
                        let e = String::from_utf8_lossy(&o.stderr);
                        let line = e.lines().find(|l| l.contains("panicked") || l.to_lowercase().contains("error")).unwrap_or("failed").trim().to_string();
                        fails.lock().unwrap().push((stem, line));
                    }
                }
                let _ = fs::remove_dir_all(&dir);
                let d = done.fetch_add(1, Ordering::Relaxed) + 1;
                if d % 25 == 0 || d == files.len() { let _ = tx.send(BuildEvent::Progress(d, files.len())); }
            }));
        }
        for h in hs { let _ = h.join(); }
        if cancel.load(Ordering::Relaxed) { return Err("Cancelled".into()); }
        left_out = std::mem::take(&mut *fails.lock().unwrap());
        let skip: std::collections::HashSet<&str> = left_out.iter().map(|(s, _)| s.as_str()).collect();
        good.retain(|p| !skip.contains(p.file_stem().unwrap().to_string_lossy().as_ref()));
        log(format!("{} more left out; translating the other {} …", left_out.len(), good.len()));
        let cc = commands(&root.join(".cc").join("all"), &root, &inc, &good)?;
        r = transpile(&tool, &cc, &out);
    }
    let _ = fs::create_dir_all(project_dir.join("logs"));
    let _ = fs::write(project_dir.join("logs").join("c2rust.log"),
                      format!("{}{}", String::from_utf8_lossy(&r.stdout), String::from_utf8_lossy(&r.stderr)));
    if !out.join("Cargo.toml").is_file() {
        let e = String::from_utf8_lossy(&r.stderr);
        return Err(format!("c2rust failed (logs/c2rust.log):\n{}", e.lines().rev().take(8).collect::<Vec<_>>().into_iter().rev().collect::<Vec<_>>().join("\n")));
    }
    let ct = out.join("Cargo.toml");
    if let Ok(t) = fs::read_to_string(&ct) {
        let _ = fs::write(&ct, t.replacen("name = \"rust\"", "name = \"game\"", 1));
    }
    let mut txt = format!("C to Rust (c2rust): {} of {} functions translated\n\nNot compiled by clang, so not translated:\n", good.len(), total);
    for f in &rep.failed { txt.push_str(&format!("  {}: {}\n", f.name, f.error)); }
    txt.push_str("\nRejected by c2rust:\n");
    for (s, e) in &left_out { txt.push_str(&format!("  {}: {}\n", s, e)); }
    let _ = fs::write(out.join("TRANSLATION_REPORT.txt"), txt);
    let rs_files = walk_count(&out, "rs");
    log(format!("Wrote {} ({} Rust files)", out.display(), rs_files));
    Ok(RustReport { translated: good.len(), total, rs_files, dir: out })
}

fn walk_count(d: &Path, ext: &str) -> usize {
    let mut n = 0;
    let mut todo = vec![d.to_path_buf()];
    while let Some(p) = todo.pop() {
        for e in fs::read_dir(&p).into_iter().flatten().flatten() {
            let q = e.path();
            if q.is_dir() { if q.file_name().map(|n| n != "target").unwrap_or(true) { todo.push(q); } }
            else if q.extension().map(|e| e == ext).unwrap_or(false) { n += 1; }
        }
    }
    n
}
