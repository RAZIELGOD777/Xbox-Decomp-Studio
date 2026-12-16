//! Names for a game's code from community projects. Recompilation projects for some games publish a
//! map of the executable: where its Direct3D, DirectSound, XInput, movie and game functions are. The
//! studio can fetch such a map for a game it knows one for (only after checking that it describes
//! the same executable: title ID and entry point), or read one you put in the symbols folder, and
//! then shows those names in the decompiled function list and Play's hot spots.
//!
//! Formats read: XboxXBE-Recomp's `config/game.toml` (`[symbols]` and `[data]` entries `name = 0xADDR`,
//! `[[hook]]` blocks `at = 0xADDR` / `call = "Name"`), and plain text lines `0xADDR name`.
//! Files live in ~/.local/share/xbox-studio/symbols/<title ID as 8 hex digits>.toml (or .txt).

use std::path::PathBuf;

/// A map we know of: which game and executable it is for, where it is, and its licence.
pub struct Known {
    pub title_id: u32,
    pub entry: u32,
    pub project: &'static str,
    pub repo: &'static str,
    pub path: &'static str,
    pub license: &'static str,
}

/// Maps published under the MIT licence for the retail executables these entry points belong to.
pub const KNOWN: &[Known] = &[
    Known { title_id: 0x45410083, entry: 0x25A3F, project: "BLACK XBE Recomp (TGP482)", repo: "TGP482/BLACK-XBERecomp",
            path: "config/game.toml", license: "MIT" },
    Known { title_id: 0x45410079, entry: 0x318A6D, project: "007 FRWL XBE Recomp (TGP482)", repo: "TGP482/007FRWL-XBERecomp",
            path: "config/game.toml", license: "MIT" },
];

/// Other projects for the same games, shown as links only (no licence, or one that doesn't allow
/// using their data here, or the map is for a different executable).
pub const LINKS: &[(u32, &str, &str)] = &[
    (0x4D530004, "halo-re/halo", "decompilation of a 2001 pre-release build (01.10.12.2276), no licence: reading only"),
    (0x4D530004, "OpenCommunityEdition/OpenCE", "Halo decompilation, AGPL-3.0"),
    (0x45410083, "RanggaCasper/Black-Android", "Android port (XboxXBE-Recomp), MIT"),
    (0x45410079, "M1LT0N3R2431/007-Project-Russia", "Android port (XboxXBE-Recomp), MIT"),
    (0x5345000A, "JuMatt/JetSetRadioFuture-Unleashed", "static recompilation, MIT with LGPL parts"),
    (0x4D53006E, "DivxPlays/redline-recompiled", "static recompilation, licence not stated"),
];

pub fn dir() -> PathBuf {
    dirs_next::data_dir().unwrap_or_else(|| PathBuf::from("/tmp")).join("xbox-studio").join("symbols")
}
fn file(title_id: u32) -> PathBuf { dir().join(format!("{title_id:08X}.toml")) }

pub fn known(title_id: u32, entry: u32) -> Option<&'static Known> {
    KNOWN.iter().find(|k| k.title_id == title_id && k.entry == entry)
}

/// The names for a game: (address, name), sorted by address. Empty when there is no map.
/// A map for the game wins over your own file, and both over the library names the studio found itself.
pub fn load(title_id: u32) -> Vec<(u32, String)> {
    let mut out: Vec<(u32, usize, String)> = Vec::new();
    for (rank, ext) in ["toml", "txt", "xdk.txt"].iter().enumerate() {
        if let Ok(t) = std::fs::read_to_string(dir().join(format!("{title_id:08X}.{ext}"))) {
            out.extend(parse(&t).into_iter().map(|(a, n)| (a, rank, n)));
        }
    }
    out.sort();
    out.dedup_by(|a, b| a.0 == b.0);
    out.into_iter().map(|(a, _, n)| (a, n)).collect()
}

/// Find the XDK library functions in the game's executable with the studio's signatures and keep them
/// (`<title ID>.xdk.txt`): (functions, data, names the signatures know, XDK build).
pub fn scan_xdk(game: &std::path::Path) -> Result<(usize, usize, usize, u16), String> {
    let xbe = crate::xbe::Xbe::parse(crate::xiso::read_game_xbe(game)?)?;
    let s = crate::xdksig::scan(&xbe)?;
    std::fs::create_dir_all(dir()).map_err(|e| e.to_string())?;
    std::fs::write(dir().join(format!("{:08X}.xdk.txt", xbe.info.title_id)), crate::xdksig::to_text(&s, &xbe.info.title))
        .map_err(|e| e.to_string())?;
    Ok((s.functions.len(), s.data.len(), s.wanted, s.build))
}

/// whether the studio already looked for library names in this game
pub fn has_xdk(title_id: u32) -> bool { dir().join(format!("{title_id:08X}.xdk.txt")).is_file() }

fn hex(s: &str) -> Option<u32> {
    let s = s.trim().trim_matches('"');
    u32::from_str_radix(s.strip_prefix("0x").or_else(|| s.strip_prefix("0X"))?, 16).ok()
}

pub fn parse(text: &str) -> Vec<(u32, String)> {
    let mut out = Vec::new();
    let (mut section, mut hook_at, mut hook_call) = (String::new(), None, None::<String>);
    for line in text.lines() {
        let line = line.split('#').next().unwrap_or("").trim();
        if line.is_empty() { continue; }
        if line.starts_with('[') {
            section = line.trim_matches(|c| c == '[' || c == ']').to_string();
            hook_at = None; hook_call = None;
            continue;
        }
        if let Some((k, v)) = line.split_once('=') {
            let (k, v) = (k.trim(), v.trim());
            match section.as_str() {
                "symbols" | "data" => if let Some(a) = hex(v) { if a != 0 { out.push((a, k.to_string())); } },
                "hook" => {
                    if k == "at" { hook_at = hex(v); }
                    if k == "call" { hook_call = Some(v.trim_matches('"').to_string()); }
                    if let (Some(a), Some(c)) = (hook_at, &hook_call) { out.push((a, format!("hook_{c}"))); hook_at = None; hook_call = None; }
                }
                _ => {}
            }
        } else if let Some((a, n)) = line.split_once(char::is_whitespace) {
            if let Some(a) = hex(a) { let n = n.trim(); if !n.is_empty() { out.push((a, n.to_string())); } }
        }
    }
    out
}

/// "Xbox Studio: names from <project> (<licence>), <repo>" for the game, if its map came from us.
pub fn source(title_id: u32) -> Option<String> {
    std::fs::read_to_string(dir().join(format!("{title_id:08X}.source"))).ok()
}

/// Download the known map for this executable and keep it (with where it came from).
pub fn fetch(title_id: u32, entry: u32) -> Result<usize, String> {
    let k = known(title_id, entry).ok_or("no known map for this executable")?;
    let url = format!("https://raw.githubusercontent.com/{}/HEAD/{}", k.repo, k.path);
    let out = std::process::Command::new("curl").args(["-sSfL", "--max-time", "30", &url]).output()
        .map_err(|e| format!("curl: {e}"))?;
    if !out.status.success() { return Err(format!("download failed: {}", String::from_utf8_lossy(&out.stderr).trim())); }
    let text = String::from_utf8_lossy(&out.stdout).to_string();
    // the map must say it is for this executable
    let field = |name: &str| text.lines().find_map(|l| {
        let l = l.split('#').next()?.trim();
        let (a, b) = l.split_once('=')?;
        (a.trim() == name).then(|| hex(b)).flatten()
    });
    if field("title") != Some(title_id) || field("entry") != Some(entry) {
        return Err("the map is for a different executable".into());
    }
    let names = parse(&text);
    std::fs::create_dir_all(dir()).map_err(|e| e.to_string())?;
    std::fs::write(file(title_id), &text).map_err(|e| e.to_string())?;
    std::fs::write(dir().join(format!("{title_id:08X}.source")),
                   format!("{} ({} licence), https://github.com/{}", k.project, k.license, k.repo)).map_err(|e| e.to_string())?;
    Ok(names.len())
}

/// The name at or before `addr` within `reach` bytes: "Name" or "Name+0x10".
pub fn name_near(names: &[(u32, String)], addr: u32, reach: u32) -> Option<String> {
    let i = names.partition_point(|n| n.0 <= addr);
    let (a, n) = names.get(i.checked_sub(1)?)?;
    (addr - a <= reach).then(|| if addr == *a { n.clone() } else { format!("{n}+0x{:X}", addr - a) })
}

/// "EA-131" (as projects store it) → 0x45410083
pub fn title_id_from_text(t: &str) -> Option<u32> {
    let (l, n) = t.split_once('-')?;
    let l = l.as_bytes();
    if l.len() != 2 { return u32::from_str_radix(t, 16).ok(); }
    Some((l[0] as u32) << 24 | (l[1] as u32) << 16 | n.parse::<u32>().ok()?)
}
