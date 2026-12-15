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
use regex::Regex;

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
            "arguments": ["clang", "-m32", "-std=gnu17", "-w", "-Wno-error=int-conversion",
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
    let bad: std::collections::HashSet<String> = rep.failed.iter().map(|f| format!("{}{}", Lang::RustC.file_prefix(), f.c_file.trim_end_matches(".c"))).collect();
    let mut good: Vec<PathBuf> = fs::read_dir(root.join("src")).map_err(|e| e.to_string())?.flatten().map(|e| e.path())
        .filter(|p| p.extension().map(|e| e == "c").unwrap_or(false))
        .filter(|p| !bad.contains(p.file_stem().unwrap().to_string_lossy().as_ref()))
        .collect();
    good.sort();
    let total = rep.total;
    let out = project_dir.join("export").join("rust");
    let parts = root.join(".parts");
    let _ = fs::remove_dir_all(&parts);
    let _ = fs::remove_dir_all(root.join(".cc"));
    let threads = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
    // c2rust works on one file at a time: groups of files are translated side by side, then merged
    let per = ((good.len() + threads * 2 - 1) / (threads * 2)).max(40);
    let groups: Vec<Vec<PathBuf>> = good.chunks(per).map(|c| c.to_vec()).collect();
    log(format!("Translating {} of {} functions to Rust with c2rust, {} groups side by side ({} did not pass clang) …",
                good.len(), total, groups.len(), rep.failed.len()));
    // each group: when c2rust stops on a file, the files before it are already written; the one it
    // was on ("Transpiling X.c" last) is left out, and the group carries on after it
    fs::create_dir_all(&parts).map_err(|e| e.to_string())?;
    let merged = out.join("src");
    let _ = fs::remove_dir_all(&out);
    fs::create_dir_all(&merged).map_err(|e| e.to_string())?;
    let run_group = |k: usize| -> (Vec<PathBuf>, Vec<(String, String)>) {
        let mut remaining = groups[k].clone();
        let (mut done, mut bad) = (Vec::new(), Vec::new());
        let mut run = 0;
        while !remaining.is_empty() && !cancel.load(Ordering::Relaxed) {
            let dir = parts.join(format!("{}_{}", k, run));
            let cc = match commands(&root.join(".cc").join(format!("{}_{}", k, run)), &root, &inc, &remaining) {
                Ok(c) => c,
                Err(e) => { for p in &remaining { bad.push((stem(p), e.clone())); } break; }
            };
            let o = transpile(&tool, &cc, &dir);
            // keep whatever was written
            let mut written = std::collections::HashSet::new();
            for e in fs::read_dir(dir.join("src")).into_iter().flatten().flatten() {
                let n = e.path().file_stem().unwrap().to_string_lossy().into_owned();
                if fs::rename(e.path(), merged.join(e.file_name())).is_ok() { written.insert(n); }
            }
            let _ = fs::remove_dir_all(&dir);
            let _ = fs::remove_dir_all(root.join(".cc").join(format!("{}_{}", k, run)));
            let (ok, rest): (Vec<PathBuf>, Vec<PathBuf>) = remaining.into_iter().partition(|p| written.contains(&stem(p)));
            done.extend(ok);
            if o.status.success() && o.status.code().is_some() {
                for p in &rest { bad.push((stem(p), "c2rust wrote nothing for it".into())); }
                break;
            }
            let err = String::from_utf8_lossy(&o.stderr).into_owned() + &String::from_utf8_lossy(&o.stdout);
            let last = err.lines().filter_map(|l| l.trim().strip_prefix("Transpiling ")).last().map(|n| n.trim_end_matches(".c").to_string());
            let why = err.lines().skip_while(|l| !l.contains("panicked")).nth(1)
                .or_else(|| err.lines().find(|l| l.to_lowercase().contains("error")))
                .unwrap_or("c2rust failed").trim().to_string();
            match last.and_then(|n| rest.iter().position(|p| stem(p) == n)) {
                Some(i) => {
                    bad.push((stem(&rest[i]), why));
                    remaining = rest.into_iter().enumerate().filter(|(j, _)| *j != i).map(|(_, p)| p).collect();
                }
                None => { for p in &rest { bad.push((stem(p), why.clone())); } break; }
            }
            run += 1;
        }
        (done, bad)
    };
    let n = groups.len();
    let results = parallel(n, threads, &cancel, tx, |k| run_group(k));
    if cancel.load(Ordering::Relaxed) { return Err("Cancelled".into()); }
    let mut final_groups: Vec<Vec<PathBuf>> = Vec::new();
    let mut left_out: Vec<(String, String)> = Vec::new();
    for r in results.into_iter().flatten() { final_groups.push(r.0); left_out.extend(r.1); }
    let _ = fs::remove_dir_all(&parts);
    let _ = fs::remove_dir_all(root.join(".cc"));
    // the Cargo project around the translated files
    let mut mods: Vec<String> = fs::read_dir(&merged).into_iter().flatten().flatten()
        .filter_map(|e| e.path().file_stem().map(|s| s.to_string_lossy().into_owned())).collect();
    if mods.is_empty() {
        return Err(format!("c2rust could not translate any of the files; first reason: {}", left_out.first().map(|l| l.1.as_str()).unwrap_or("?")));
    }
    // stable Rust: opaque types become empty structs; variadic definitions (nightly only) are left out
    let ext_ty = Regex::new(r"(?m)^\s*pub type ([A-Za-z_]\w*);\s*$").unwrap();
    mods.retain(|m| {
        let f = merged.join(format!("{}.rs", m));
        let Ok(t) = fs::read_to_string(&f) else { return false };
        if t.contains("args: ...") {
            let _ = fs::remove_file(&f);
            left_out.push((m.clone(), "defines a variadic function (needs nightly Rust)".into()));
            return false;
        }
        if ext_ty.is_match(&t) {
            let names: Vec<String> = ext_ty.captures_iter(&t).map(|c| c[1].to_string()).collect();
            let mut t2 = ext_ty.replace_all(&t, "").into_owned();
            let decl: String = names.iter().map(|n| format!("#[repr(C)]\npub struct {} {{ _opaque: [u8; 0] }}\n", n)).collect();
            t2 = format!("{}{}", decl, t2);
            let _ = fs::write(&f, t2);
        }
        true
    });
    mods.sort();
    fs::write(out.join("Cargo.toml"), CARGO_TOML).map_err(|e| e.to_string())?;
    let write_lib = |mods: &[String]| fs::write(out.join("lib.rs"), format!("{}\n\npub mod src {{\n{}\n}} // mod src\n", LIB_HEAD,
        mods.iter().map(|m| format!("pub mod {};", m)).collect::<Vec<_>>().join("\n")));
    write_lib(&mods).map_err(|e| e.to_string())?;
    // cargo check: files rustc rejects are set aside (listed in the report) until the crate compiles
    let mut compiles = false;
    if let Some(cargo) = cargo_bin() {
        let file_re = Regex::new(r"(?m)^src/(\w+)\.rs:\d+:\d+: error").unwrap();
        for round in 0..6 {
            if cancel.load(Ordering::Relaxed) { break; }
            log(format!("cargo check{} …", if round > 0 { " again" } else { "" }));
            let o = Command::new(&cargo).args(["check", "--offline", "--message-format=short"]).current_dir(&out)
                .env("RUSTFLAGS", "-A warnings").output();
            let Ok(o) = o else { break };
            let err = String::from_utf8_lossy(&o.stderr).into_owned();
            let _ = fs::write(project_dir.join("logs").join("cargo-check.log"), &err);
            if o.status.success() { compiles = true; break; }
            let bad: std::collections::BTreeSet<String> = file_re.captures_iter(&err).map(|c| c[1].to_string()).collect();
            if bad.is_empty() { log("cargo check failed outside the translated files: see logs/cargo-check.log".into()); break; }
            for b in &bad {
                let why = err.lines().find(|l| l.starts_with(&format!("src/{}.rs", b))).and_then(|l| l.splitn(2, "error").nth(1)).unwrap_or("").trim().to_string();
                left_out.push((b.clone(), format!("rustc: error{}", why)));
                let _ = fs::remove_file(merged.join(format!("{}.rs", b)));
            }
            mods.retain(|m| !bad.contains(m));
            write_lib(&mods).map_err(|e| e.to_string())?;
            log(format!("{} files had Rust errors and were set aside", bad.len()));
        }
    }
    log(if compiles { format!("The Rust crate compiles: {} functions", mods.len()) } else { "cargo was not run or the crate does not compile yet".into() });
    good = final_groups.into_iter().flatten().collect();
    good.retain(|p| mods.contains(&stem(p)));
    let mut txt = format!("C to Rust (c2rust): {} of {} functions translated\n\nNot compiled by clang, so not translated:\n", good.len(), total);
    for f in &rep.failed { txt.push_str(&format!("  {}: {}\n", f.name, f.error)); }
    txt.push_str("\nRejected by c2rust:\n");
    for (s, e) in &left_out { txt.push_str(&format!("  {}: {}\n", s, e)); }
    let _ = fs::write(out.join("TRANSLATION_REPORT.txt"), txt);
    // the Rust tab shows what really became Rust: the report counts translated, compiling functions
    if let Some(mut r) = builder::BuildReport::load_lang(project_dir, Lang::RustC) {
        r.ok = good.len();
        for (st, why) in &left_out {
            let name = st.splitn(3, '_').nth(2).unwrap_or(st).to_string();
            r.failed.push(builder::BuildFailure { name, c_file: format!("{}.c", st), error: why.clone() });
        }
        r.library = out.to_string_lossy().into_owned();
        let _ = fs::write(project_dir.join(Lang::RustC.folder()).join("report.json"), serde_json::to_string_pretty(&r).unwrap_or_default());
    }
    let rs_files = walk_count(&out, "rs");
    log(format!("Wrote {} ({} Rust files)", out.display(), rs_files));
    Ok(RustReport { translated: good.len(), total, rs_files, dir: out })
}

/// One function from C to Rust (the Code page's button): its C is made ready and checked by clang as
/// in a full translation, then c2rust translates that one file. Gives the Rust, or why it could not.
pub fn rust_one(project_dir: &Path, name: &str) -> Result<String, String> {
    let tool = c2rust().ok_or("c2rust is not installed: cargo install --git https://github.com/immunant/c2rust c2rust")?;
    let one = builder::convert_one(project_dir, Lang::RustC, name)?;
    if let Some(e) = &one.error {
        return Err(format!("clang does not compile this function's C yet, so c2rust cannot translate it:\n\n{}", e.trim()));
    }
    let root = project_dir.join(Lang::RustC.folder());
    let work = root.join("one");
    let cc = commands(&work.join(".cc"), &root, &root.join("include"), &[one.path.clone()])?;
    let out = work.join("rust");
    let o = transpile(&tool, &cc, &out);
    let rs = out.join("src").join(format!("{}.rs", stem(&one.path)));
    let text = fs::read_to_string(&rs).map_err(|_| {
        let err = String::from_utf8_lossy(&o.stderr);
        let why = err.lines().filter(|l| !l.trim().is_empty()).last().unwrap_or("c2rust wrote nothing for it").trim().to_string();
        format!("c2rust could not translate this function: {}", why)
    })?;
    // the game's other functions and globals it uses come first, as c2rust's extern "C" declarations
    Ok(text)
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

/// run job(0..n) on `threads` threads, results in order; progress goes to the Build page
fn parallel<R: Send>(n: usize, threads: usize, cancel: &AtomicBool, tx: &Sender<BuildEvent>, job: impl Fn(usize) -> R + Sync) -> Vec<Option<R>> {
    let next = AtomicUsize::new(0);
    let done = AtomicUsize::new(0);
    let out: Mutex<Vec<Option<R>>> = Mutex::new((0..n).map(|_| None).collect());
    std::thread::scope(|sc| {
        for _ in 0..threads.min(n.max(1)) {
            sc.spawn(|| loop {
                if cancel.load(Ordering::Relaxed) { break; }
                let i = next.fetch_add(1, Ordering::Relaxed);
                if i >= n { break; }
                let r = job(i);
                out.lock().unwrap()[i] = Some(r);
                let d = done.fetch_add(1, Ordering::Relaxed) + 1;
                let _ = tx.send(BuildEvent::Progress(d, n));
            });
        }
    });
    out.into_inner().unwrap()
}

fn cargo_bin() -> Option<PathBuf> {
    let home = dirs_next::home_dir().unwrap_or_default().join(".cargo").join("bin").join("cargo");
    if home.is_file() { return Some(home); }
    std::env::var_os("PATH").and_then(|p| std::env::split_paths(&p).map(|d| d.join("cargo")).find(|p| p.is_file()))
}

fn stem(p: &Path) -> String { p.file_stem().unwrap().to_string_lossy().into_owned() }

/// lib.rs head (stable Rust)
const LIB_HEAD: &str = "#![allow(dead_code, mutable_transmutes, non_camel_case_types, non_snake_case, non_upper_case_globals)]
#![allow(unused_assignments, unused_mut, unused_variables, unused_parens, clippy::all)]
extern crate libc;";

const CARGO_TOML: &str = "[package]
name = \"game\"
version = \"0.0.0\"
publish = false
edition = \"2021\"
autobins = false

[lib]
name = \"game\"
path = \"lib.rs\"
crate-type = [\"staticlib\", \"rlib\"]

[dependencies]
libc = \"0.2\"
";
