//! Xbox game discs (XDVDFS, "XISO" images): find and read files without extracting the whole disc.
//!
//! The volume descriptor is at sector 32 of the game partition: "MICROSOFT*XBOX*MEDIA", root directory
//! sector (u32), root directory size (u32). The partition starts at 0 in trimmed images and at
//! 0x18300000 / 0xFD90000 / 0x2080000 in full XGD1 / XGD2 / XGD3 dumps. A directory is a binary tree of
//! entries: left (u16), right (u16) offsets in 4-byte units, start sector (u32), size (u32),
//! attributes (u8, 0x10 = directory), name length (u8), name.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;

const SECTOR: u64 = 2048;
const MAGIC: &[u8] = b"MICROSOFT*XBOX*MEDIA";
const PARTITIONS: [u64; 4] = [0, 0x1830_0000, 0x0FD9_0000, 0x0208_0000];

#[derive(Debug, Clone)]
pub struct Entry {
    pub name: String,
    pub sector: u32,
    pub size: u32,
    pub dir: bool,
}

pub struct Xiso {
    f: File,
    base: u64,
    root_sector: u32,
    root_size: u32,
}

impl Xiso {
    pub fn open(path: &Path) -> Result<Xiso, String> {
        let mut f = File::open(path).map_err(|e| format!("{}: {}", path.display(), e))?;
        for base in PARTITIONS {
            let mut h = [0u8; 28];
            if f.seek(SeekFrom::Start(base + 32 * SECTOR)).is_err() || f.read_exact(&mut h).is_err() {
                continue;
            }
            if &h[..20] == MAGIC {
                let root_sector = u32::from_le_bytes(h[20..24].try_into().unwrap());
                let root_size = u32::from_le_bytes(h[24..28].try_into().unwrap());
                return Ok(Xiso { f, base, root_sector, root_size });
            }
        }
        Err("not an Xbox disc image (no XDVDFS volume)".into())
    }

    fn read_at(&mut self, sector: u32, size: usize) -> Result<Vec<u8>, String> {
        let mut b = vec![0u8; size];
        self.f.seek(SeekFrom::Start(self.base + sector as u64 * SECTOR)).map_err(|e| e.to_string())?;
        self.f.read_exact(&mut b).map_err(|e| e.to_string())?;
        Ok(b)
    }

    /// the entries of a directory (in name order)
    pub fn list(&mut self, sector: u32, size: u32) -> Result<Vec<Entry>, String> {
        if size == 0 { return Ok(Vec::new()); }
        let t = self.read_at(sector, size as usize)?;
        let mut out = Vec::new();
        let mut stack = vec![0usize];
        let mut seen = 0;
        while let Some(o) = stack.pop() {
            seen += 1;
            if o + 14 > t.len() || seen > 100_000 { continue; }
            let left = u16::from_le_bytes([t[o], t[o + 1]]);
            let right = u16::from_le_bytes([t[o + 2], t[o + 3]]);
            if left == 0xFFFF && right == 0xFFFF { continue; }
            let n = t[o + 13] as usize;
            if o + 14 + n > t.len() { continue; }
            out.push(Entry {
                sector: u32::from_le_bytes(t[o + 4..o + 8].try_into().unwrap()),
                size: u32::from_le_bytes(t[o + 8..o + 12].try_into().unwrap()),
                dir: t[o + 12] & 0x10 != 0,
                name: String::from_utf8_lossy(&t[o + 14..o + 14 + n]).to_string(),
            });
            if left != 0 && left != 0xFFFF { stack.push(left as usize * 4); }
            if right != 0 && right != 0xFFFF { stack.push(right as usize * 4); }
        }
        out.sort_by(|a, b| a.name.to_lowercase().cmp(&b.name.to_lowercase()));
        Ok(out)
    }

    pub fn root(&mut self) -> Result<Vec<Entry>, String> {
        let (s, z) = (self.root_sector, self.root_size);
        self.list(s, z)
    }

    /// a file by its path on the disc ("default.xbe", "media/x.xbx"), any case
    pub fn find(&mut self, path: &str) -> Result<Entry, String> {
        let mut entries = self.root()?;
        let parts: Vec<&str> = path.split(['/', '\\']).filter(|p| !p.is_empty()).collect();
        for (i, p) in parts.iter().enumerate() {
            let e = entries.iter().find(|e| e.name.eq_ignore_ascii_case(p)).cloned()
                .ok_or_else(|| format!("{} is not on the disc", path))?;
            if i + 1 == parts.len() { return Ok(e); }
            if !e.dir { return Err(format!("{} is not a folder", p)); }
            entries = self.list(e.sector, e.size)?;
        }
        Err("empty path".into())
    }

    pub fn read(&mut self, e: &Entry) -> Result<Vec<u8>, String> {
        self.read_at(e.sector, e.size as usize)
    }

    /// every file on the disc with its path, for "extract all"
    pub fn walk(&mut self) -> Result<Vec<(String, Entry)>, String> {
        let mut out = Vec::new();
        let mut todo = vec![(String::new(), self.root_sector, self.root_size)];
        while let Some((prefix, s, z)) = todo.pop() {
            for e in self.list(s, z)? {
                let p = if prefix.is_empty() { e.name.clone() } else { format!("{}/{}", prefix, e.name) };
                if e.dir { todo.push((p, e.sector, e.size)); } else { out.push((p, e)); }
            }
        }
        Ok(out)
    }
}

/// default.xbe of a game: a folder holding it, the .xbe itself, or a disc image
pub fn read_game_xbe(game: &Path) -> Result<Vec<u8>, String> {
    if game.is_dir() {
        for name in ["default.xbe", "DEFAULT.XBE", "Default.xbe"] {
            if let Ok(d) = std::fs::read(game.join(name)) { return Ok(d); }
        }
        return Err(format!("no default.xbe in {}", game.display()));
    }
    let ext = game.extension().and_then(|e| e.to_str()).unwrap_or("").to_ascii_lowercase();
    if ext == "xbe" { return std::fs::read(game).map_err(|e| e.to_string()); }
    let mut x = Xiso::open(game)?;
    let e = x.find("default.xbe")?;
    x.read(&e)
}

/// One file of a game (on its disc image or in its folder).
#[derive(Clone)]
pub struct GameFile { pub path: String, pub size: u64 }

/// every file of a game: walked from the disc image, or from the game's folder
pub fn game_files(game: &Path) -> Result<Vec<GameFile>, String> {
    let mut out = Vec::new();
    if game.is_dir() {
        let mut todo = vec![game.to_path_buf()];
        while let Some(d) = todo.pop() {
            for e in std::fs::read_dir(&d).map_err(|e| e.to_string())?.flatten() {
                let p = e.path();
                if p.is_dir() { todo.push(p); continue; }
                let rel = p.strip_prefix(game).unwrap_or(&p).to_string_lossy().replace('\\', "/");
                out.push(GameFile { path: rel, size: e.metadata().map(|m| m.len()).unwrap_or(0) });
            }
        }
    } else if game.extension().map(|e| e.eq_ignore_ascii_case("xbe")).unwrap_or(false) {
        let size = std::fs::metadata(game).map(|m| m.len()).unwrap_or(0);
        out.push(GameFile { path: game.file_name().unwrap().to_string_lossy().into_owned(), size });
    } else {
        let mut x = Xiso::open(game)?;
        for (p, e) in x.walk()? { out.push(GameFile { path: p, size: e.size as u64 }); }
    }
    out.sort_by(|a, b| a.path.to_lowercase().cmp(&b.path.to_lowercase()));
    Ok(out)
}

/// copy files of a game to `dest` (keeping their folders); `progress(done, total)` after each
pub fn extract(game: &Path, files: &[String], dest: &Path, cancel: &std::sync::atomic::AtomicBool,
               mut progress: impl FnMut(usize, usize)) -> Result<usize, String> {
    let mut iso = if game.is_dir() || game.extension().map(|e| e.eq_ignore_ascii_case("xbe")).unwrap_or(false) { None } else { Some(Xiso::open(game)?) };
    let mut n = 0;
    for (i, rel) in files.iter().enumerate() {
        if cancel.load(std::sync::atomic::Ordering::Relaxed) { break; }
        let out = dest.join(rel);
        if let Some(p) = out.parent() { std::fs::create_dir_all(p).map_err(|e| e.to_string())?; }
        let data = match &mut iso {
            Some(x) => { let e = x.find(rel)?; x.read(&e)? }
            None if game.is_dir() => std::fs::read(game.join(rel)).map_err(|e| e.to_string())?,
            None => std::fs::read(game).map_err(|e| e.to_string())?,
        };
        std::fs::write(&out, data).map_err(|e| format!("{}: {}", out.display(), e))?;
        n += 1;
        progress(i + 1, files.len());
    }
    Ok(n)
}
