//! Play: run a game on Xbox Studio's own native runtime (runtime/*.c, built into the studio).
//! The runtime loads the XBE into this PC's memory and runs its x86 code directly, with our own
//! kernel underneath; no emulator. It stops after a time limit and writes a report of how far the
//! game got: kernel calls, files, where the code spends its time, what it sent the graphics chip.

use serde::Deserialize;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

const SOURCES: &[(&str, &str)] = &[
    ("main.c", include_str!("../runtime/main.c")),
    ("kernel.c", include_str!("../runtime/kernel.c")),
    ("disc.c", include_str!("../runtime/disc.c")),
    ("gpu.c", include_str!("../runtime/gpu.c")),
    ("crypto.c", include_str!("../runtime/crypto.c")),
    ("apu.c", include_str!("../runtime/apu.c")),
    ("nv2a.c", include_str!("../runtime/nv2a.c")),
    ("usb.c", include_str!("../runtime/usb.c")),
    ("patches.c", include_str!("../runtime/patches.c")),
    ("xbox.h", include_str!("../runtime/xbox.h")),
    ("kernel_table.h", include_str!("../runtime/kernel_table.h")),
];

/// how the runtime is compiled: 32-bit like the Xbox; our code below 0xC0000000 is the game's;
/// the game calls in with a 4-byte aligned stack, so our functions realign it
const CFLAGS: &[&str] = &["-m32", "-O2", "-g", "-std=gnu17", "-w", "-pthread", "-no-pie", "-mstackrealign",
                          "-Wl,-Ttext-segment=0xC0000000"];

#[derive(Deserialize, Clone, Debug, Default)]
pub struct Call { pub name: String, pub count: u64, pub implemented: bool }
#[derive(Deserialize, Clone, Debug, Default)]
pub struct FileHit { pub path: String, pub found: bool, pub opens: u32 }
#[derive(Deserialize, Clone, Debug, Default)]
pub struct Hot { pub eip: String, pub share: f64, #[serde(default)] pub function: String }
#[derive(Deserialize, Clone, Debug, Default)]
pub struct Hardware {
    #[serde(default)] pub gpu_words_written: u64,
    #[serde(default)] pub apu_words_written: u64,
    #[serde(default)] pub port_writes: u64,
    #[serde(default)] pub gpu_command_bytes: u64,
    #[serde(default)] pub frames: u64,
    #[serde(default)] pub vblanks: u64,
    #[serde(default)] pub clears: u64,
}
#[derive(Deserialize, Clone, Debug, Default)]
pub struct PlayReport {
    #[serde(default)] pub title: String,
    pub status: String,
    pub detail: String,
    pub seconds: f64,
    pub threads: u32,
    #[serde(default)] pub kernel_calls_total: u64,
    #[serde(default)] pub kernel_calls: Vec<Call>,
    #[serde(default)] pub files: Vec<FileHit>,
    #[serde(default)] pub hot: Vec<Hot>,
    #[serde(default)] pub hardware: Hardware,
    #[serde(skip)] pub log: PathBuf,
    #[serde(skip)] pub tail: Vec<String>,
    /// the last frame the GPU finished: (width, height, RGB bytes)
    #[serde(skip)] pub frame: Option<(usize, usize, Vec<u8>)>,
}

/// reads a binary PPM (P6, 255) as written by the runtime's --frame
pub fn read_ppm(path: &Path) -> Option<(usize, usize, Vec<u8>)> {
    let b = std::fs::read(path).ok()?;
    let mut fields = Vec::new();
    let mut i = 0;
    while fields.len() < 4 && i < b.len() {
        while i < b.len() && b[i].is_ascii_whitespace() { i += 1; }
        let s = i;
        while i < b.len() && !b[i].is_ascii_whitespace() { i += 1; }
        fields.push(String::from_utf8_lossy(&b[s..i]).to_string());
    }
    if fields.len() < 4 || fields[0] != "P6" || fields[3] != "255" { return None; }
    let (w, h): (usize, usize) = (fields[1].parse().ok()?, fields[2].parse().ok()?);
    let data = b.get(i + 1..i + 1 + w * h * 3)?.to_vec();
    Some((w, h, data))
}

impl PlayReport {
    /// one line for the card's headline
    pub fn headline(&self) -> String {
        match self.status.as_str() {
            "running" => format!("Still running after {:.0} s", self.seconds),
            "exited" => format!("Stopped after {:.1} s: {}", self.seconds, self.detail),
            "crashed" => format!("Crashed after {:.1} s", self.seconds),
            s => format!("{s}: {}", self.detail),
        }
    }
    pub fn missing(&self) -> Vec<&str> {
        self.kernel_calls.iter().filter(|c| !c.implemented).map(|c| c.name.as_str()).collect()
    }
}

fn data_dir() -> PathBuf {
    dirs_next::data_dir().unwrap_or_else(|| PathBuf::from("/tmp")).join("xbox-studio")
}

fn fnv(parts: &[(&str, &str)]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    for (n, s) in parts {
        for b in n.bytes().chain(s.bytes()) { h ^= b as u64; h = h.wrapping_mul(0x100000001b3); }
    }
    h
}

/// the runtime program, built from the sources inside the studio the first time (and after updates)
pub fn runtime_binary(log: &mut dyn FnMut(String)) -> Result<PathBuf, String> {
    if cfg!(windows) {
        return Err("Play works only in the Linux version of the studio for now: the runtime uses Linux's own system calls. Decompiling works on Windows too.".into());
    }
    let dir = data_dir().join("runtime").join(format!("{:016x}", fnv(SOURCES) ^ fnv(&[("flags", &CFLAGS.join(" "))])));
    let bin = dir.join("xbox-runtime");
    if bin.exists() { return Ok(bin); }
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    for (n, s) in SOURCES { std::fs::write(dir.join(n), s).map_err(|e| e.to_string())?; }
    log("Building the Xbox runtime (once)…".into());
    let out = crate::plat::cmd("gcc")
        .current_dir(&dir)
        .args(CFLAGS)
        .args(["main.c", "kernel.c", "disc.c", "gpu.c", "crypto.c", "apu.c", "nv2a.c", "usb.c", "patches.c", "-lm", "-o", "xbox-runtime.new"])
        .output()
        .map_err(|e| format!("could not run gcc: {e}"))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr);
        let hint = if err.contains("cannot find") || err.contains("bits/") || err.contains("crt1") || err.contains("-lgcc") {
            "\n\nThe runtime is a 32-bit program, like the Xbox's own code: install 32-bit gcc support \
             (Arch: lib32-glibc lib32-gcc-libs; Debian/Ubuntu: gcc-multilib; Fedora: glibc-devel.i686 libgcc.i686)."
        } else { "" };
        return Err(format!("building the runtime failed:\n{}{hint}", err.lines().take(12).collect::<Vec<_>>().join("\n")));
    }
    std::fs::rename(dir.join("xbox-runtime.new"), &bin).map_err(|e| e.to_string())?;
    Ok(bin)
}

/// hot code addresses → the decompiled function they are in (from the project's functions.json)
fn name_hot(hot: &mut [Hot], project: Option<&Path>, title_id: u32) {
    // a community map's names first (library and game functions), then the decompiled project's
    let names = crate::symbols::load(title_id);
    for h in hot.iter_mut() {
        let Ok(e) = u32::from_str_radix(h.eip.trim_start_matches("0x"), 16) else { continue };
        if let Some(n) = crate::symbols::name_near(&names, e, 0x800) { h.function = n; }
    }
    let Some(p) = project else { return };
    let Ok(text) = std::fs::read_to_string(p.join("export").join("functions.json")) else { return };
    let Ok(v) = serde_json::from_str::<serde_json::Value>(&text) else { return };
    let list = v.as_array().cloned().or_else(|| v.get("functions").and_then(|f| f.as_array().cloned())).unwrap_or_default();
    let mut fs: Vec<(u64, u64, String)> = list.iter().filter_map(|f| {
        let a = f.get("address").or_else(|| f.get("entry"))?;
        let a = match a { serde_json::Value::String(s) => u64::from_str_radix(s.trim_start_matches("0x"), 16).ok()?, x => x.as_u64()? };
        Some((a, f.get("size").and_then(|s| s.as_u64()).unwrap_or(0), f.get("name")?.as_str()?.to_string()))
    }).collect();
    fs.sort();
    for h in hot.iter_mut() {
        let Ok(e) = u64::from_str_radix(h.eip.trim_start_matches("0x"), 16) else { continue };
        let i = fs.partition_point(|f| f.0 <= e);
        if i > 0 {
            let (a, s, n) = &fs[i - 1];
            if (s == &0 || e < a + s) && (h.function.is_empty() || !n.starts_with("FUN_")) { h.function = format!("{n}+0x{:X}", e - a); }
        }
    }
}

/// Run `game` (folder, .iso or .xbe) for `seconds`. `xbe` is the game's default.xbe; `title_id` names
/// its save folder; `project` (if decompiled) names the hot spots.
/// Where a running game's picture appears (see `read_live`).
pub fn live_path(title_id: u32) -> PathBuf {
    data_dir().join("play").join(format!("{title_id:08X}")).join("live.bin")
}

/// The running game's latest picture, if it changed since `last` (its sequence number): the runtime
/// writes "XRLV", a sequence number (odd while it writes), width, height, then RGB.
pub fn read_live(path: &Path, last: u32) -> Option<(u32, usize, usize, Vec<u8>)> {
    use std::io::{Read, Seek, SeekFrom};
    let mut f = std::fs::File::open(path).ok()?;
    let mut hd = [0u8; 16];
    f.read_exact(&mut hd).ok()?;
    let word = |i: usize| u32::from_le_bytes(hd[i..i + 4].try_into().unwrap());
    let (seq, w, h) = (word(4), word(8) as usize, word(12) as usize);
    if &hd[..4] != b"XRLV" || seq == last || seq & 1 == 1 || w == 0 || h == 0 || w > 1920 || h > 1080 { return None; }
    let mut rgb = vec![0u8; w * h * 3];
    f.read_exact(&mut rgb).ok()?;
    f.seek(SeekFrom::Start(4)).ok()?;
    let mut again = [0u8; 4];
    f.read_exact(&mut again).ok()?;
    (u32::from_le_bytes(again) == seq).then_some((seq, w, h, rgb))   // not rewritten meanwhile
}

/// The gamepad as the game sees it: the 18 bytes of an Xbox controller's report after its header.
/// Byte 0: d-pad up 1, down 2, left 4, right 8, start 16, back 32, left stick click 64, right 128;
/// bytes 2-9: A B X Y black white left-trigger right-trigger (0-255); 10-17: left stick x y, right
/// stick x y (signed 16-bit little-endian, up positive).
pub type Pad = [u8; 18];
pub fn pad_stick(p: &mut Pad, i: usize, x: i16, y: i16) {
    p[10 + 4 * i..12 + 4 * i].copy_from_slice(&x.to_le_bytes());
    p[12 + 4 * i..14 + 4 * i].copy_from_slice(&y.to_le_bytes());
}

/// The first Linux joystick (/dev/input/js*), read without blocking; laid out the way Linux's
/// driver presents Xbox-style pads (buttons A B X Y LB RB back start guide LS RS; axes LX LY LT RX RY
/// RT, d-pad as axes 6-7).
struct Joystick { f: Option<std::fs::File>, buttons: [bool; 16], axes: [i16; 8], tried: std::time::Instant }
impl Joystick {
    fn new() -> Self { Joystick { f: None, buttons: [false; 16], axes: [0; 8], tried: std::time::Instant::now() - Duration::from_secs(10) } }
    fn poll(&mut self) -> Option<Pad> {
        use std::io::Read;
        if self.f.is_none() && self.tried.elapsed() > Duration::from_secs(2) {
            self.tried = std::time::Instant::now();
            self.f = (0..4).find_map(|i| open_joystick(i));
            self.axes = [0; 8];
            self.axes[2] = -32767; self.axes[5] = -32767;   // triggers rest at -32767 until they move
        }
        let f = self.f.as_mut()?;
        let mut ev = [0u8; 8];
        loop {
            match f.read(&mut ev) {
                Ok(8) => {
                    let v = i16::from_le_bytes([ev[4], ev[5]]);
                    let n = ev[7] as usize;
                    match ev[6] & 0x7F { 1 if n < 16 => self.buttons[n] = v != 0, 2 if n < 8 => self.axes[n] = v, _ => {} }
                }
                Ok(_) => break,
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => break,
                Err(_) => { self.f = None; return None; }   // unplugged
            }
        }
        let (b, a) = (&self.buttons, &self.axes);
        let mut p = [0u8; 18];
        let dead = |v: i16| if (v as i32).abs() < 7000 { 0 } else { v };
        if a[7] < -16000 { p[0] |= 1 } if a[7] > 16000 { p[0] |= 2 } if a[6] < -16000 { p[0] |= 4 } if a[6] > 16000 { p[0] |= 8 }
        if b[7] { p[0] |= 16 } if b[6] { p[0] |= 32 } if b[9] { p[0] |= 64 } if b[10] { p[0] |= 128 }
        for (i, k) in [0usize, 1, 2, 3, 5, 4].iter().enumerate() { if b[*k] { p[2 + i] = 255; } }   // A B X Y, black = RB, white = LB
        p[8] = ((a[2] as i32 + 32768) >> 8) as u8;
        p[9] = ((a[5] as i32 + 32768) >> 8) as u8;
        pad_stick(&mut p, 0, dead(a[0]), dead(a[1]).saturating_neg());
        pad_stick(&mut p, 1, dead(a[3]), dead(a[4]).saturating_neg());
        Some(p)
    }
}

#[cfg(unix)]
fn open_joystick(i: usize) -> Option<std::fs::File> {
    use std::os::unix::fs::OpenOptionsExt;
    std::fs::OpenOptions::new().read(true).custom_flags(0o4000 /* O_NONBLOCK */).open(format!("/dev/input/js{i}")).ok()
}
#[cfg(not(unix))]
fn open_joystick(_: usize) -> Option<std::fs::File> { None }

/// Where the studio puts the gamepad for the runtime: "XRIN", a sequence number, then the Pad.
pub fn input_path(title_id: u32) -> PathBuf {
    data_dir().join("play").join(format!("{title_id:08X}")).join("input.bin")
}

/// Keep the input file up to date from `keys` (the game window's keyboard) and a joystick, until `stop`.
fn feed_input(path: PathBuf, keys: Arc<std::sync::Mutex<Pad>>, stop: Arc<AtomicBool>) {
    let Ok(f) = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(&path) else { return };
    let mut hd = [0u8; 32];
    hd[..4].copy_from_slice(b"XRIN");
    let _ = crate::plat::write_all_at(&f, &hd, 0);
    let mut js = Joystick::new();
    let (mut last, mut seq) = ([0u8; 18], 0u32);
    while !stop.load(Ordering::Relaxed) {
        let mut p = *keys.lock().unwrap();
        if let Some(j) = js.poll() {
            p[0] |= j[0];
            for i in 2..10 { p[i] = p[i].max(j[i]); }
            for i in (10..18).step_by(2) { if p[i] == 0 && p[i + 1] == 0 { p[i] = j[i]; p[i + 1] = j[i + 1]; } }
        }
        if p != last {
            seq += 1;
            let _ = crate::plat::write_all_at(&f, &p, 8);
            let _ = crate::plat::write_all_at(&f, &seq.to_le_bytes(), 4);
            last = p;
        }
        std::thread::sleep(Duration::from_millis(4));
    }
}

/// `volume`: sound volume in percent (0: silent). `keys`: the gamepad as the keyboard holds it.
pub fn play(game: &Path, xbe: &[u8], title_id: u32, seconds: u32, project: Option<&Path>, volume: u32,
            cancel: Arc<AtomicBool>, keys: Arc<std::sync::Mutex<Pad>>, mut log: impl FnMut(String)) -> Result<PlayReport, String> {
    let bin = runtime_binary(&mut log)?;
    let run = data_dir().join("play").join(format!("{title_id:08X}"));
    std::fs::create_dir_all(&run).map_err(|e| e.to_string())?;
    let xbe_path = run.join("default.xbe");
    std::fs::write(&xbe_path, xbe).map_err(|e| e.to_string())?;
    let saves = data_dir().join("saves").join(format!("{title_id:08X}"));
    std::fs::create_dir_all(&saves).map_err(|e| e.to_string())?;
    let report = run.join("report.json");
    let logf = run.join("run.log");
    let framef = run.join("frame.ppm");
    let livef = live_path(title_id);
    let _ = std::fs::remove_file(&livef);
    let inputf = input_path(title_id);
    let feeding = Arc::new(AtomicBool::new(false));
    let feeder = { let (p, k, s) = (inputf.clone(), keys, feeding.clone()); std::thread::spawn(move || feed_input(p, k, s)) };
    for _ in 0..50 { if inputf.exists() { break; } std::thread::sleep(Duration::from_millis(2)); }
    let _ = std::fs::remove_file(&report);
    let _ = std::fs::remove_file(&framef);
    log(if seconds == 0 { "Playing until stopped…".into() } else { format!("Playing on the native runtime for {seconds} s…") });
    let mut child = crate::plat::cmd(&bin)
        .arg("--studio-session").stdin(Stdio::piped())
        .arg("--xbe").arg(&xbe_path)
        .arg("--game").arg(game)
        .arg("--seconds").arg(seconds.to_string())
        .arg("--report").arg(&report)
        .arg("--log").arg(&logf)
        .arg("--saves").arg(&saves)
        .arg("--frame").arg(&framef)
        .arg("--live").arg(&livef)
        .arg("--input").arg(&inputf)
        .env("XR_VOLUME", format!("{:.2}", volume.min(100) as f32 / 100.0))
        .env("XR_AUDIO", if volume == 0 { "0" } else { "1" })
        .env("XR_SKIP_INTROS", std::env::var("XR_SKIP_INTROS").unwrap_or_else(|_| {
            let settings = crate::config::Settings::load();
            let skip = if title_id == 0x45410079 { settings.bond_short_intro } else { settings.skip_intros };
            if skip { "1".into() } else { "0".into() }
        }))
        .stdout(Stdio::null()).stderr(Stdio::null())
        .spawn().map_err(|e| {
            feeding.store(true, Ordering::Relaxed);
            format!("could not start the runtime: {e}")
        })?;
    // Closing stdin asks the watchdog to finish the report. Allow a short grace period.
    let mut deadline = (seconds != 0).then(|| std::time::Instant::now() + Duration::from_secs(seconds as u64 + 20));
    loop {
        if let Ok(Some(_)) = child.try_wait() { break; }
        if cancel.load(Ordering::Relaxed) && child.stdin.is_some() {
            drop(child.stdin.take());
            deadline = Some(std::time::Instant::now() + Duration::from_secs(3));
        }
        if deadline.is_some_and(|d| std::time::Instant::now() > d) {
            let _ = child.kill();
            let _ = child.wait();
            break;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    feeding.store(true, Ordering::Relaxed);
    let _ = feeder.join();
    let text = std::fs::read_to_string(&report)
        .map_err(|_| format!("the runtime stopped without a report (log: {})", logf.display()))?;
    let mut r: PlayReport = serde_json::from_str(&text).map_err(|e| format!("report: {e}"))?;
    name_hot(&mut r.hot, project, title_id);
    r.log = logf.clone();
    r.frame = read_ppm(&framef);
    let all = std::fs::read_to_string(&logf).unwrap_or_default();
    r.tail = all.lines().filter(|l| !l.contains("(first call)")).rev().take(14).map(|s| s.to_string()).collect::<Vec<_>>();
    r.tail.reverse();
    Ok(r)
}
