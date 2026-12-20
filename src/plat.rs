//! What differs between Linux and Windows: file reads at an offset, program names, opening folders, real paths.
#![allow(dead_code)]
use std::{
    ffi::OsStr,
    fs::File,
    io,
    path::{Path, PathBuf},
    process::Command,
};

pub const HEADLESS: &str = if cfg!(windows) { "analyzeHeadless.bat" } else { "analyzeHeadless" };
pub const GHIDRA_RUN: &str = if cfg!(windows) { "ghidraRun.bat" } else { "ghidraRun" };
/// Windows' Python installer makes no python3.exe
pub const PYTHON: &str = if cfg!(windows) { "python" } else { "python3" };

/// A program to run. On Windows it gets no console window of its own
pub fn cmd(program: impl AsRef<OsStr>) -> Command {
    #[allow(unused_mut)]
    let mut c = Command::new(program);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        c.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    c
}

/// Shows a file or folder in the desktop's own program
pub fn open(path: impl AsRef<Path>) {
    #[cfg(windows)]
    let _ = {
        // Explorer only understands backslashes
        let p = path.as_ref().to_string_lossy().replace('/', "\\");
        Command::new("explorer").arg(p).spawn()
    };
    #[cfg(not(windows))]
    let _ = Command::new("xdg-open").arg(path.as_ref()).spawn();
}

/// The real path. Windows' own form of it (\\?\C:\…) is turned back into C:\…, which batch files and Java need
pub fn real(path: impl AsRef<Path>) -> io::Result<PathBuf> {
    let p = std::fs::canonicalize(path)?;
    #[cfg(windows)]
    if let Some(s) = p.to_str() {
        if let Some(r) = s.strip_prefix(r"\\?\UNC\") {
            return Ok(PathBuf::from(format!(r"\\{r}")));
        }
        if let Some(r) = s.strip_prefix(r"\\?\") {
            return Ok(PathBuf::from(r));
        }
    }
    Ok(p)
}

pub fn read_exact_at(f: &File, buf: &mut [u8], off: u64) -> io::Result<()> {
    #[cfg(unix)]
    return std::os::unix::fs::FileExt::read_exact_at(f, buf, off);
    #[cfg(windows)]
    {
        let mut done = 0;
        while done < buf.len() {
            match std::os::windows::fs::FileExt::seek_read(f, &mut buf[done..], off + done as u64) {
                Ok(0) => return Err(io::ErrorKind::UnexpectedEof.into()),
                Ok(n) => done += n,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }
}

pub fn write_all_at(f: &File, buf: &[u8], off: u64) -> io::Result<()> {
    #[cfg(unix)]
    return std::os::unix::fs::FileExt::write_all_at(f, buf, off);
    #[cfg(windows)]
    {
        let mut done = 0;
        while done < buf.len() {
            match std::os::windows::fs::FileExt::seek_write(f, &buf[done..], off + done as u64) {
                Ok(0) => return Err(io::ErrorKind::WriteZero.into()),
                Ok(n) => done += n,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }
}

/// Where Ghidra is usually unpacked on Windows: folders named ghidra… in these places
pub fn ghidra_roots() -> Vec<PathBuf> {
    #[cfg(windows)]
    {
        let mut v = vec![PathBuf::from(r"C:\"), PathBuf::from(r"C:\Program Files"), PathBuf::from(r"C:\Tools")];
        if let Some(h) = std::env::var_os("USERPROFILE").map(PathBuf::from) {
            v.extend([h.join("Downloads"), h.join("Documents"), h.join("Desktop"), h]);
        }
        return v;
    }
    #[cfg(not(windows))]
    Vec::new()
}

/// Ghidra folders found in `ghidra_roots`, the newest name first (a zip unpacked into its own folder is looked into)
pub fn ghidra_dirs() -> Vec<PathBuf> {
    let named = |d: &Path| -> Vec<PathBuf> {
        let mut v: Vec<PathBuf> = std::fs::read_dir(d).into_iter().flatten().flatten().map(|e| e.path())
            .filter(|p| p.is_dir() && p.file_name().is_some_and(|n| n.to_string_lossy().to_lowercase().starts_with("ghidra")))
            .collect();
        v.sort();
        v.reverse();
        v
    };
    let mut out = Vec::new();
    for r in ghidra_roots() {
        for d in named(&r) {
            out.extend(named(&d));
            out.push(d);
        }
    }
    out.retain(|d| d.join("support").join(HEADLESS).is_file());
    out
}

/// Started from a Windows terminal, the command-line options print there (a window program has no output of its own)
pub fn attach_console() {
    #[cfg(windows)]
    {
        #[link(name = "kernel32")]
        unsafe extern "system" {
            fn AttachConsole(pid: u32) -> i32;
            fn GetStdHandle(n: u32) -> isize;
        }
        // keep output that is already redirected to a file or pipe
        unsafe {
            if GetStdHandle(-11i32 as u32) == 0 {
                AttachConsole(u32::MAX);
            }
        }
    }
}

/// Fonts Windows has, next to the ones looked for on Linux
pub const WIN_BOLD: &str = "C:/Windows/Fonts/segoeuib.ttf";
pub const WIN_SYMBOLS: &str = "C:/Windows/Fonts/seguisym.ttf";
