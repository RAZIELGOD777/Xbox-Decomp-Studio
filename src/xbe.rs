//! Original Xbox executables (XBE): header, certificate, sections, XDK libraries, kernel imports, the
//! title image, and a conversion to a Windows PE file so Ghidra's own PE loader can analyse the game.
//!
//! Layout (all little-endian), from the public XBE documentation:
//!   0x000 "XBEH", 0x004 signature (256 bytes), 0x104 base address, 0x108 size of headers,
//!   0x10C size of image, 0x118 certificate address, 0x11C section count, 0x120 section headers,
//!   0x128 entry point (XORed with a retail or debug value), 0x158 kernel thunk table (XORed too),
//!   0x160 library version count, 0x164 library versions.
//!   Certificate: +8 title ID, +12 title name (40 UTF-16 chars), +0xA0 game region, +0xAC version.
//!   Section header (56 bytes): flags, virtual address, virtual size, raw address, raw size, name address.
//!   Kernel thunks: 0x80000000 | ordinal per import, ending with 0.

use crate::kernel;
use serde::{Deserialize, Serialize};

const ENTRY_KEYS: [(u32, &str); 2] = [(0xA8FC57AB, "retail"), (0x94859D4B, "debug")];
const THUNK_KEYS: [u32; 2] = [0x5B6D40B6, 0xEFB1F152];

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct Section {
    pub name: String,
    pub flags: u32,
    pub va: u32,
    pub vsize: u32,
    pub raw: u32,
    pub rsize: u32,
}
impl Section {
    pub fn writable(&self) -> bool { self.flags & 1 != 0 }
    pub fn preload(&self) -> bool { self.flags & 2 != 0 }
    pub fn executable(&self) -> bool { self.flags & 4 != 0 }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct Library {
    pub name: String,
    pub major: u16,
    pub minor: u16,
    pub build: u16,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct XbeInfo {
    pub title: String,
    pub title_id: u32,
    pub region: u32,
    pub version: u32,
    pub kind: String,            // retail / debug
    pub base: u32,
    pub image_size: u32,
    pub header_size: u32,
    pub entry: u32,
    pub kernel_thunks: u32,
    pub sections: Vec<Section>,
    pub libraries: Vec<Library>,
    pub kernel_imports: Vec<u32>, // ordinals
}

impl XbeInfo {
    /// the title ID as Xbox tools show it: publisher letters and a number, e.g. MS-004
    pub fn title_id_text(&self) -> String {
        let a = ((self.title_id >> 24) & 0xFF) as u8;
        let b = ((self.title_id >> 16) & 0xFF) as u8;
        let num = self.title_id & 0xFFFF;
        if a.is_ascii_graphic() && b.is_ascii_graphic() {
            format!("{}{}-{:03}", a as char, b as char, num)
        } else {
            format!("{:08X}", self.title_id)
        }
    }
    pub fn region_text(&self) -> String {
        let mut r = Vec::new();
        if self.region & 1 != 0 { r.push("NA"); }
        if self.region & 2 != 0 { r.push("JP"); }
        if self.region & 4 != 0 { r.push("EU/AU"); }
        if self.region & 0x8000_0000 != 0 { r.push("DEV"); }
        if r.is_empty() { "—".into() } else { r.join(" · ") }
    }
    /// the XDK build the game was made with (the XAPI library's build number)
    pub fn xdk(&self) -> String {
        self.libraries.iter().find(|l| l.name == "XAPILIB").or(self.libraries.first())
            .map(|l| format!("{}", l.build)).unwrap_or_else(|| "?".into())
    }
    pub fn code_size(&self) -> u64 {
        self.sections.iter().filter(|s| s.executable()).map(|s| s.vsize as u64).sum()
    }
}

fn u32_at(d: &[u8], o: usize) -> Result<u32, String> {
    d.get(o..o + 4).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]])).ok_or_else(|| format!("XBE cut short at 0x{:X}", o))
}
fn u16_at(d: &[u8], o: usize) -> u16 {
    d.get(o..o + 2).map(|b| u16::from_le_bytes([b[0], b[1]])).unwrap_or(0)
}

pub struct Xbe {
    pub data: Vec<u8>,
    pub info: XbeInfo,
}

impl Xbe {
    pub fn parse(data: Vec<u8>) -> Result<Xbe, String> {
        if data.len() < 0x178 || &data[0..4] != b"XBEH" {
            return Err("not an Xbox executable (no XBEH header)".into());
        }
        let d = &data;
        let base = u32_at(d, 0x104)?;
        let header_size = u32_at(d, 0x108)?;
        let image_size = u32_at(d, 0x10C)?;
        let hoff = |va: u32| -> usize { va.wrapping_sub(base) as usize };
        // sections first: addresses past the headers are found through them
        let nsec = u32_at(d, 0x11C)? as usize;
        let sh = hoff(u32_at(d, 0x120)?);
        let mut sections = Vec::new();
        for i in 0..nsec.min(256) {
            let o = sh + 56 * i;
            let name_va = u32_at(d, o + 20)?;
            sections.push(Section {
                flags: u32_at(d, o)?,
                va: u32_at(d, o + 4)?,
                vsize: u32_at(d, o + 8)?,
                raw: u32_at(d, o + 12)?,
                rsize: u32_at(d, o + 16)?,
                name: cstr(d, hoff(name_va)),
            });
        }
        let mut x = XbeInfo { base, header_size, image_size, sections, ..Default::default() };
        let raw_ep = u32_at(d, 0x128)?;
        let raw_th = u32_at(d, 0x158)?;
        let inside = |a: u32| a >= base && a < base.wrapping_add(image_size);
        let mut k = 0;
        for (i, (key, kind)) in ENTRY_KEYS.iter().enumerate() {
            if inside(raw_ep ^ key) { k = i; x.kind = kind.to_string(); break; }
        }
        if x.kind.is_empty() { x.kind = "unknown".into(); }
        x.entry = raw_ep ^ ENTRY_KEYS[k].0;
        x.kernel_thunks = raw_th ^ THUNK_KEYS[k];
        let tmp = Xbe { data: Vec::new(), info: x.clone() };
        let file_of = |va: u32| tmp.file_offset_in(va);
        // certificate
        if let Some(c) = file_of(u32_at(d, 0x118)?) {
            x.title_id = u32_at(d, c + 8).unwrap_or(0);
            x.title = utf16(d.get(c + 12..c + 12 + 80).unwrap_or(&[]));
            x.region = u32_at(d, c + 0xA0).unwrap_or(0);
            x.version = u32_at(d, c + 0xAC).unwrap_or(0);
        }
        // XDK libraries: name[8], major, minor, build, flags
        let nlib = u32_at(d, 0x160)? as usize;
        if let Some(lo) = file_of(u32_at(d, 0x164)?) {
            for i in 0..nlib.min(64) {
                let o = lo + 16 * i;
                if o + 16 > d.len() { break; }
                x.libraries.push(Library {
                    name: String::from_utf8_lossy(&d[o..o + 8]).trim_end_matches('\0').to_string(),
                    major: u16_at(d, o + 8),
                    minor: u16_at(d, o + 10),
                    build: u16_at(d, o + 12),
                });
            }
        }
        // kernel imports
        if let Some(t) = file_of(x.kernel_thunks) {
            let mut i = 0;
            while let Ok(v) = u32_at(d, t + 4 * i) {
                if v == 0 || i > 1000 { break; }
                x.kernel_imports.push(v & 0x7FFF_FFFF);
                i += 1;
            }
        }
        if x.title.trim().is_empty() { x.title = "Untitled Xbox game".into(); }
        Ok(Xbe { data, info: x })
    }

    fn file_offset_in(&self, va: u32) -> Option<usize> {
        let x = &self.info;
        for s in &x.sections {
            if va >= s.va && va < s.va.wrapping_add(s.rsize) {
                return Some((s.raw + (va - s.va)) as usize);
            }
        }
        if va >= x.base && va < x.base.wrapping_add(x.header_size) {
            return Some((va - x.base) as usize);
        }
        None
    }

    /// the title image ($$XTIMAGE section, an XPR0 texture) as RGBA pixels
    pub fn title_image(&self) -> Option<(usize, usize, Vec<u8>)> {
        let s = self.info.sections.iter().find(|s| s.name == "$$XTIMAGE")?;
        let r = self.data.get(s.raw as usize..(s.raw + s.rsize) as usize)?;
        decode_xpr(r)
    }

    /// The game as a 32-bit Windows PE file: a flat image (file offset = address - base), the XBE
    /// sections as PE sections, and an import table naming the kernel functions (xboxkrnl.exe) at the
    /// game's own kernel thunk table, so Ghidra's PE loader names every kernel call.
    pub fn to_pe(&self) -> Result<Vec<u8>, String> {
        let x = &self.info;
        let base = x.base;
        let secs: Vec<&Section> = x.sections.iter().filter(|s| s.va >= base && s.vsize > 0).collect();
        if secs.is_empty() { return Err("the XBE has no sections".into()); }
        // the alignment every section start shares (PE: section and file alignment equal, offsets = RVAs)
        let mut align: u32 = 0x1000;
        for s in &secs { while align > 4 && (s.va - base) % align != 0 { align /= 2; } }
        let end = secs.iter().map(|s| s.va - base + s.vsize).max().unwrap_or(0);
        let up = |v: u32| (v + align - 1) / align * align;
        let kimp_rva = up(end.max(x.image_size));
        // the import section: descriptor + null descriptor, lookup table, hint/name entries, DLL name
        let n = x.kernel_imports.len() as u32;
        let ilt = 40u32;
        let mut names: Vec<u8> = Vec::new();
        let names_at = ilt + 4 * (n + 1);
        let mut entries: Vec<u32> = Vec::new();
        for &o in &x.kernel_imports {
            match kernel::name(o) {
                Some(nm) => {
                    entries.push(kimp_rva + names_at + names.len() as u32);
                    names.extend_from_slice(&(o as u16).to_le_bytes());
                    names.extend_from_slice(nm.as_bytes());
                    names.push(0);
                    if names.len() % 2 == 1 { names.push(0); }
                }
                None => entries.push(0x8000_0000 | o),
            }
        }
        let dll_at = names_at + names.len() as u32;
        let dll = b"xboxkrnl.exe\0";
        let kimp_size = dll_at + dll.len() as u32;
        let image_size = up(kimp_rva + kimp_size);
        let mut img = vec![0u8; image_size as usize];
        // the XBE headers stay where the game has them (its certificate, library list ...)
        let hs = (x.header_size as usize).min(self.data.len()).min(img.len());
        img[..hs].copy_from_slice(&self.data[..hs]);
        for s in &secs {
            let o = (s.va - base) as usize;
            let n = s.rsize.min(s.vsize) as usize;               /* raw bytes past vsize are padding */
            if let Some(src) = self.data.get(s.raw as usize..s.raw as usize + n) {
                let n = n.min(img.len() - o);
                img[o..o + n].copy_from_slice(&src[..n]);
            }
        }
        // imports
        let w32 = |img: &mut Vec<u8>, o: u32, v: u32| { let o = o as usize; img[o..o + 4].copy_from_slice(&v.to_le_bytes()); };
        let k = kimp_rva;
        w32(&mut img, k, k + ilt);                                // OriginalFirstThunk
        w32(&mut img, k + 12, k + dll_at);                        // Name
        w32(&mut img, k + 16, x.kernel_thunks - base);            // FirstThunk: the game's thunk table
        for (i, &e) in entries.iter().enumerate() {
            w32(&mut img, k + ilt + 4 * i as u32, e);
            let iat = x.kernel_thunks - base + 4 * i as u32;
            if (iat as usize) + 4 <= img.len() { w32(&mut img, iat, e); }
        }
        let no = (k + names_at) as usize;
        img[no..no + names.len()].copy_from_slice(&names);
        let dl = (k + dll_at) as usize;
        img[dl..dl + dll.len()].copy_from_slice(dll);

        // headers: DOS stub, PE, optional header, section table (they overwrite the start of the XBE header)
        let nsec = secs.len() + 1;
        let first = secs.iter().map(|s| s.va - base).min().unwrap_or(0);
        let hdr_end = 0x40 + 4 + 20 + 224 + 40 * nsec as u32;
        if hdr_end > first {
            return Err(format!("no room for the PE headers before the first section (0x{:X} > 0x{:X})", hdr_end, first));
        }
        // Clear the overlapping XBE header before writing the PE. Otherwise the XBE
        // image size and base masquerade as a load config and TLS directory in Ghidra.
        img[..hdr_end as usize].fill(0);
        img[0] = b'M'; img[1] = b'Z';
        w32(&mut img, 0x3C, 0x40);
        img[0x40..0x44].copy_from_slice(b"PE\0\0");
        let c = 0x44u32;
        let w16 = |img: &mut Vec<u8>, o: u32, v: u16| { let o = o as usize; img[o..o + 2].copy_from_slice(&v.to_le_bytes()); };
        w16(&mut img, c, 0x14C);                                  // i386
        w16(&mut img, c + 2, nsec as u16);
        w32(&mut img, c + 4, 0);
        w32(&mut img, c + 8, 0);
        w32(&mut img, c + 12, 0);
        w16(&mut img, c + 16, 224);
        w16(&mut img, c + 18, 0x0103);                            // executable, 32-bit, no relocations
        let o = c + 20;
        let code: u32 = secs.iter().filter(|s| s.executable()).map(|s| s.vsize).sum();
        let data: u32 = secs.iter().filter(|s| !s.executable()).map(|s| s.vsize).sum();
        let code_base = secs.iter().find(|s| s.executable()).map(|s| s.va - base).unwrap_or(first);
        w16(&mut img, o, 0x10B);
        w32(&mut img, o + 4, code);
        w32(&mut img, o + 8, data);
        w32(&mut img, o + 16, x.entry - base);
        w32(&mut img, o + 20, code_base);
        w32(&mut img, o + 24, first);
        w32(&mut img, o + 28, base);
        w32(&mut img, o + 32, align);
        w32(&mut img, o + 36, align);
        w16(&mut img, o + 40, 4);                                 // OS 4.0
        w16(&mut img, o + 48, 4);                                 // subsystem 4.0
        w32(&mut img, o + 56, image_size);
        w32(&mut img, o + 60, first);
        w16(&mut img, o + 68, 14);                                // subsystem: Xbox
        w32(&mut img, o + 72, 0x10_0000);
        w32(&mut img, o + 76, 0x1000);
        w32(&mut img, o + 80, 0x10_0000);
        w32(&mut img, o + 84, 0x1000);
        w32(&mut img, o + 92, 16);
        w32(&mut img, o + 96 + 8, k);                              // import directory
        w32(&mut img, o + 96 + 12, 40);
        w32(&mut img, o + 96 + 12 * 8, x.kernel_thunks - base);   // import address table
        w32(&mut img, o + 96 + 12 * 8 + 4, 4 * (n + 1));
        let mut t = o + 224;
        let mut put_sec = |img: &mut Vec<u8>, name: &str, va: u32, vs: u32, rs: u32, ch: u32| {
            let nb = name.as_bytes();
            for i in 0..8 { img[(t + i) as usize] = *nb.get(i as usize).unwrap_or(&0); }
            w32(img, t + 8, vs);
            w32(img, t + 12, va);
            w32(img, t + 16, rs);
            w32(img, t + 20, va);
            w32(img, t + 36, ch);
            t += 40;
        };
        for s in &secs {
            let ch = if s.executable() { 0x6000_0020 } else { 0x4000_0040 } | if s.writable() { 0x8000_0000 } else { 0 };
            let rs = up(s.rsize.min(s.vsize));
            put_sec(&mut img, &s.name, s.va - base, s.vsize, rs.min(image_size - (s.va - base)), ch);
        }
        put_sec(&mut img, ".kimport", k, kimp_size, up(kimp_size), 0x4000_0040);
        Ok(img)
    }
}

fn cstr(d: &[u8], o: usize) -> String {
    let s = d.get(o..).unwrap_or(&[]);
    let n = s.iter().position(|&b| b == 0).unwrap_or(s.len()).min(64);
    String::from_utf8_lossy(&s[..n]).to_string()
}
fn utf16(b: &[u8]) -> String {
    let w: Vec<u16> = b.chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).take_while(|&c| c != 0).collect();
    String::from_utf16_lossy(&w).trim().to_string()
}

// ---- title images: XPR0 textures (DXT1/3/5 or swizzled 16/32-bit) --------------------------------------
pub fn decode_xpr(r: &[u8]) -> Option<(usize, usize, Vec<u8>)> {
    if r.len() < 32 || &r[0..4] != b"XPR0" { return None; }
    let header = u32::from_le_bytes(r[8..12].try_into().ok()?) as usize;
    let format = u32::from_le_bytes(r[24..28].try_into().ok()?);
    let fmt = (format >> 8) & 0xFF;
    let w = 1usize << ((format >> 20) & 15);
    let h = 1usize << ((format >> 24) & 15);
    if w > 1024 || h > 1024 { return None; }
    let px = r.get(header..)?;
    let mut out = vec![0u8; w * h * 4];
    match fmt {
        0x0C | 0x0E | 0x0F => {
            let block = if fmt == 0x0C { 8 } else { 16 };
            let (bw, bh) = ((w + 3) / 4, (h + 3) / 4);
            for by in 0..bh {
                for bx in 0..bw {
                    let b = px.get((by * bw + bx) * block..(by * bw + bx + 1) * block)?;
                    let (alpha, col) = if block == 16 { (Some(&b[0..8]), &b[8..16]) } else { (None, &b[0..8]) };
                    let c0 = u16::from_le_bytes([col[0], col[1]]);
                    let c1 = u16::from_le_bytes([col[2], col[3]]);
                    let e = |c: u16| [((c >> 11) & 31) as u32 * 255 / 31, ((c >> 5) & 63) as u32 * 255 / 63, (c & 31) as u32 * 255 / 31];
                    let (a, b2) = (e(c0), e(c1));
                    let mix = |p: u32, q: u32, x: [u32; 3], y: [u32; 3]| [(x[0] * p + y[0] * q) / (p + q), (x[1] * p + y[1] * q) / (p + q), (x[2] * p + y[2] * q) / (p + q)];
                    let four = c0 > c1 || block == 16;
                    let pal: [[u32; 4]; 4] = {
                        let c2 = if four { mix(2, 1, a, b2) } else { mix(1, 1, a, b2) };
                        let c3 = if four { mix(1, 2, a, b2) } else { [0, 0, 0] };
                        [[a[0], a[1], a[2], 255], [b2[0], b2[1], b2[2], 255], [c2[0], c2[1], c2[2], 255],
                         [c3[0], c3[1], c3[2], if four { 255 } else { 0 }]]
                    };
                    let bits = u32::from_le_bytes([col[4], col[5], col[6], col[7]]);
                    for i in 0..16 {
                        let (x, y) = (bx * 4 + i % 4, by * 4 + i / 4);
                        if x >= w || y >= h { continue; }
                        let mut p = pal[((bits >> (2 * i)) & 3) as usize];
                        if let Some(al) = alpha {
                            if fmt == 0x0E {
                                let v = (al[i / 2] >> (4 * (i % 2))) & 15;
                                p[3] = v as u32 * 17;
                            } else {
                                let (a0, a1) = (al[0] as u32, al[1] as u32);
                                let ab = u64::from_le_bytes([al[2], al[3], al[4], al[5], al[6], al[7], 0, 0]);
                                let idx = ((ab >> (3 * i)) & 7) as u32;
                                p[3] = match idx {
                                    0 => a0,
                                    1 => a1,
                                    _ if a0 > a1 => ((8 - idx) * a0 + (idx - 1) * a1) / 7,
                                    6 => 0,
                                    7 => 255,
                                    _ => ((6 - idx) * a0 + (idx - 1) * a1) / 5,
                                };
                            }
                        }
                        let o = (y * w + x) * 4;
                        out[o..o + 4].copy_from_slice(&[p[0] as u8, p[1] as u8, p[2] as u8, p[3] as u8]);
                    }
                }
            }
        }
        0x06 | 0x07 | 0x05 | 0x04 | 0x02 | 0x03 => {
            let bpp = if fmt == 0x06 || fmt == 0x07 { 4 } else { 2 };
            for y in 0..h {
                for x in 0..w {
                    let s = swizzle(x, y, w, h) * bpp;
                    let b = px.get(s..s + bpp)?;
                    let p = match fmt {
                        0x06 => [b[2], b[1], b[0], b[3]],
                        0x07 => [b[2], b[1], b[0], 255],
                        0x05 => { let c = u16::from_le_bytes([b[0], b[1]]); [((c >> 11) << 3) as u8, (((c >> 5) & 63) << 2) as u8, ((c & 31) << 3) as u8, 255] }
                        0x04 => { let c = u16::from_le_bytes([b[0], b[1]]); [(((c >> 8) & 15) * 17) as u8, (((c >> 4) & 15) * 17) as u8, ((c & 15) * 17) as u8, ((c >> 12) * 17) as u8] }
                        _ => { let c = u16::from_le_bytes([b[0], b[1]]); [(((c >> 10) & 31) << 3) as u8, (((c >> 5) & 31) << 3) as u8, ((c & 31) << 3) as u8, if fmt == 0x02 && c & 0x8000 == 0 { 0 } else { 255 }] }
                    };
                    let o = (y * w + x) * 4;
                    out[o..o + 4].copy_from_slice(&p);
                }
            }
        }
        _ => return None,
    }
    Some((w, h, out))
}

/// Xbox (NV2A) swizzled texel order: the bits of x and y interleaved, x first, while both last
fn swizzle(x: usize, y: usize, w: usize, h: usize) -> usize {
    let (mut o, mut bit, mut xm, mut ym) = (0usize, 0usize, 1usize, 1usize);
    while xm < w || ym < h {
        if xm < w { if x & xm != 0 { o |= 1 << bit; } bit += 1; xm <<= 1; }
        if ym < h { if y & ym != 0 { o |= 1 << bit; } bit += 1; ym <<= 1; }
    }
    o
}
