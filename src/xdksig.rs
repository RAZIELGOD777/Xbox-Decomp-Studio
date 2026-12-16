//! Finds the Xbox libraries' functions (Direct3D, DirectSound, XAPI, XInput, XNet, Bink ...) in any game
//! built with an XDK the studio has signatures for, without a map made for that game.
//!
//! A Rust port of the scan in `xbe_symbols` from TGP482's XboxXBE-Recomp SDK (MIT licence,
//! https://github.com/TGP482/XboxXBE-Recomp), using that SDK's `xdk/<build>/signatures.toml`
//! (in the studio's `xdk/` folder). A signature is the length and hash of a function's bytes with
//! addresses and call targets masked, plus the same for the functions it calls, two levels deep; no
//! library code is stored. The executable's code sections are swept linearly with the same masking and
//! every instruction start is hashed against the signatures.
//!
//! Written here: the byte match, link-order picks among identical functions, shared claims, .XTLID
//! exports and the data addresses read from found functions. Not ported: the SDK's fallback that
//! matches functions by their constants (for link time code generated libraries).

use crate::xbe::Xbe;
use iced_x86::{Decoder, DecoderOptions, FlowControl, Mnemonic, OpKind};
use std::collections::{BTreeMap, BTreeSet, HashMap};

const SIGS: &[(u16, &str)] = &[
    (4831, include_str!("../xdk/4831/signatures.toml")),
    (5849, include_str!("../xdk/5849/signatures.toml")),
];

const K_MUL: u64 = 0x100000001B3; // FNV 64 bit prime, the rolling hash base
const MASKED: u16 = 0x100;
const ALIGN: u32 = 16;

fn is_addr(v: u32) -> bool { (0x10000..0x4000000).contains(&v) }

#[derive(Default, Clone, Debug)]
struct Sig {
    len: u32,
    hash: u64,
    calls: Vec<Sig>,
    leaf: bool,
    deep: bool,
    sec: String,
    count: u32,
    nth: u32,
    xtlid: u32,
}

struct DataRef { inside: String, insn: u32, imm: bool, xtlid: u32, deref: Vec<u32> }

#[derive(Default)]
struct SigFile {
    symbols: BTreeMap<String, Sig>,
    anchors: BTreeMap<String, Sig>,
    data: BTreeMap<String, DataRef>,
}

fn num(v: &toml::Value) -> u64 {
    match v {
        toml::Value::Integer(i) => *i as u64,
        toml::Value::String(s) => {
            let s = s.trim();
            s.strip_prefix("0x").or_else(|| s.strip_prefix("0X"))
                .map(|h| u64::from_str_radix(h, 16).unwrap_or(0)).unwrap_or_else(|| s.parse().unwrap_or(0))
        }
        _ => 0,
    }
}

fn read_calls(a: &[toml::Value], out: &mut Vec<Sig>) {
    for e in a {
        let Some(c) = e.as_array() else { continue };
        if c.len() < 2 { continue; }
        let mut k = Sig { len: num(&c[0]) as u32, hash: num(&c[1]), leaf: true, count: 1, ..Default::default() };
        if let Some(sub) = c.get(2).and_then(|v| v.as_array()) {
            k.leaf = false;
            read_calls(sub, &mut k.calls);
        }
        out.push(k);
    }
}

fn read_sig(t: &toml::Table) -> Sig {
    let g = |k: &str| t.get(k).map(num).unwrap_or(0);
    let mut s = Sig {
        len: g("len") as u32, hash: g("hash"), count: t.get("count").map(num).unwrap_or(1) as u32,
        nth: g("nth") as u32, xtlid: g("xtlid") as u32, leaf: false,
        deep: t.get("deep").and_then(|v| v.as_bool()).unwrap_or(false),
        sec: t.get("sec").and_then(|v| v.as_str()).unwrap_or("").to_string(),
        ..Default::default()
    };
    if let Some(a) = t.get("calls").and_then(|v| v.as_array()) { read_calls(a, &mut s.calls); }
    s
}

fn load_sigs(text: &str) -> Result<SigFile, String> {
    let t: toml::Table = text.parse().map_err(|e| format!("signatures: {e}"))?;
    let mut f = SigFile::default();
    for (key, out) in [("symbols", &mut f.symbols), ("anchors", &mut f.anchors)] {
        if let Some(s) = t.get(key).and_then(|v| v.as_table()) {
            for (k, v) in s {
                out.insert(k.clone(), v.as_table().map(read_sig).unwrap_or_default());
            }
        }
    }
    if let Some(s) = t.get("data").and_then(|v| v.as_table()) {
        for (k, v) in s {
            let e = v.as_table();
            let get = |n: &str| e.and_then(|e| e.get(n));
            f.data.insert(k.clone(), DataRef {
                inside: get("in").and_then(|v| v.as_str()).unwrap_or("").to_string(),
                insn: get("insn").map(num).unwrap_or(0) as u32,
                imm: get("op").and_then(|v| v.as_str()) == Some("imm"),
                xtlid: get("xtlid").map(num).unwrap_or(0) as u32,
                deref: get("deref").and_then(|v| v.as_array()).map(|a| a.iter().map(|o| num(o) as u32).collect()).unwrap_or_default(),
            });
        }
    }
    Ok(f)
}

/// What an instruction is for the sweep.
struct Insn {
    len: u32,
    flow: FlowControl,
    mnemonic: Mnemonic,
    branch: bool,          // relative branch (call, jmp, jcc, loop, jecxz)
    rel32: bool,           // ... with a 4 byte offset
    target: u32,
    disp: Option<(u32, u32, u32)>, // offset, size, value
    imms: [(u32, u32); 2],         // offset, size (0 = none)
}

struct Code {
    name: String,
    va: u32,
    b: Vec<u8>,
    m: Vec<u16>,
    start: Vec<bool>,
    h: Vec<u64>,
}

struct Image<'a> {
    xbe: &'a Xbe,
    code: Vec<Code>,
    calls: Vec<u32>,
    labels: BTreeSet<u32>,
    pow: Vec<u64>,
}

fn le(b: &[u8], o: usize, n: u32) -> u32 {
    let mut v = 0u32;
    for i in 0..n as usize { v |= (*b.get(o + i).unwrap_or(&0) as u32) << (8 * i); }
    v
}

fn decode_in(b: &[u8], o: usize, va: u32) -> Option<Insn> {
    let end = (o + 15).min(b.len());
    let mut d = Decoder::with_ip(32, &b[o..end], va as u64, DecoderOptions::NONE);
    let i = d.decode();
    if i.is_invalid() { return None; }
    let c = d.get_constant_offsets(&i);
    let branch = matches!(i.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16);
    let mut imms = [(0, 0); 2];
    if c.has_immediate() { imms[0] = (c.immediate_offset() as u32, c.immediate_size() as u32); }
    if c.has_immediate2() { imms[1] = (c.immediate_offset2() as u32, c.immediate_size2() as u32); }
    let disp = c.has_displacement().then(|| {
        let (off, sz) = (c.displacement_offset() as u32, c.displacement_size() as u32);
        (off, sz, le(b, o + off as usize, sz))
    });
    Some(Insn {
        len: i.len() as u32, flow: i.flow_control(), mnemonic: i.mnemonic(), branch,
        rel32: branch && imms[0].1 == 4, target: if branch { i.near_branch_target() as u32 } else { 0 },
        disp, imms,
    })
}

fn stops(i: &Insn) -> bool {
    i.flow == FlowControl::Return || matches!(i.mnemonic, Mnemonic::Int3 | Mnemonic::Hlt)
}

impl<'a> Image<'a> {
    fn new(xbe: &'a Xbe) -> Self {
        let mut img = Image { xbe, code: Vec::new(), calls: Vec::new(), labels: BTreeSet::new(), pow: vec![1] };
        let skip = [".rdata", ".data", ".data1", ".XTLID", "DOLBY", "XON_RD", "dsstdfx"];
        let mut names: Vec<String> = Vec::new();
        for s in &xbe.info.sections {
            let n = &s.name;
            if !s.executable() || skip.contains(&n.as_str()) || n.starts_with("$$") || (n.len() > 4 && n.ends_with("DATA")) { continue; }
            if !names.contains(n) { names.push(n.clone()); }
        }
        for s in &xbe.info.sections {
            if !names.contains(&s.name) { continue; }
            let n = s.vsize.min(s.rsize) as usize;
            let (raw, fl) = (s.raw as usize, xbe.data.len());
            if raw >= fl { continue; }
            let b = xbe.data[raw..(raw + n).min(fl)].to_vec();
            let n = b.len();
            let mut c = Code { name: s.name.clone(), va: s.va, b, m: vec![0; n], start: vec![false; n], h: Vec::new() };
            let mut o = 0;
            while o < n { o += img.sweep_insn(&mut c, o) as usize; }
            img.code.push(c);
        }
        // restart decoding at call targets the sweep ran past
        for va in img.calls.clone() {
            let Some(ci) = img.code_index(va) else { continue };
            let mut o = (va - img.code[ci].va) as usize;
            if img.code[ci].start[o] { continue; }
            let mut c = std::mem::replace(&mut img.code[ci], Code { name: String::new(), va: 0, b: vec![], m: vec![], start: vec![], h: vec![] });
            loop {
                o += img.sweep_insn(&mut c, o) as usize;
                if o >= c.b.len() || c.start[o] { break; }
            }
            img.code[ci] = c;
        }
        img.calls.sort_unstable();
        img.calls.dedup();
        for c in &mut img.code {
            c.h = vec![0; c.m.len() + 1];
            for i in 0..c.m.len() { c.h[i + 1] = c.h[i].wrapping_mul(K_MUL).wrapping_add(c.m[i] as u64 + 1); }
        }
        let longest = img.code.iter().map(|c| c.m.len()).max().unwrap_or(0).min(0x10000);
        while img.pow.len() <= longest { let p = *img.pow.last().unwrap(); img.pow.push(p.wrapping_mul(K_MUL)); }
        img
    }

    fn pow(&self, n: u32) -> u64 {
        if let Some(p) = self.pow.get(n as usize) { return *p; }
        let mut p = *self.pow.last().unwrap();
        for _ in self.pow.len() - 1..n as usize { p = p.wrapping_mul(K_MUL); }
        p
    }

    fn code_index(&self, va: u32) -> Option<usize> {
        self.code.iter().position(|c| va >= c.va && ((va - c.va) as usize) < c.b.len())
    }

    fn sweep_insn(&mut self, c: &mut Code, o: usize) -> u32 {
        c.start[o] = true;
        // zero fill between library data and code would swallow the next function's first bytes
        let va = c.va + o as u32;
        let ins = if c.b[o] == 0 { None } else { decode_in(&c.b, o, va) };
        let Some(i) = ins else { c.m[o] = c.b[o] as u16; return 1; };
        for k in 0..i.len as usize {
            c.m[o + k] = c.b[o + k] as u16;
            if k > 0 { c.start[o + k] = false; }
        }
        let mut mask = |off: u32| for k in 0..4 { if let Some(x) = c.m.get_mut(o + off as usize + k) { *x = MASKED; } };
        if let Some((off, 4, v)) = i.disp { if is_addr(v) { mask(off); } }
        for (n, &(off, sz)) in i.imms.iter().enumerate() {
            if sz != 4 { continue; }
            let relative = n == 0 && i.branch;
            if relative || is_addr(le(&c.b, o + off as usize, 4)) { mask(off); }
        }
        if i.flow == FlowControl::Call && i.rel32 {
            self.calls.push(i.target);
        } else if i.branch && (i.flow == FlowControl::ConditionalBranch || i.imms[0].1 == 1) {
            self.labels.insert(i.target);
        }
        i.len
    }

    fn decode(&self, va: u32) -> Option<Insn> {
        let c = &self.code[self.code_index(va)?];
        decode_in(&c.b, (va - c.va) as usize, va)
    }

    fn hash(&self, va: u32, len: u32) -> Option<u64> {
        let c = &self.code[self.code_index(va)?];
        let a = (va - c.va) as usize;
        if len == 0 || a + len as usize > c.m.len() { return None; }
        Some(c.h[a + len as usize].wrapping_sub(c.h[a].wrapping_mul(self.pow(len))))
    }

    /// rel32 call and jump targets leaving [va, va + len), in order
    fn external_targets(&self, va: u32, len: u32) -> Vec<u32> {
        let mut r = Vec::new();
        let mut p = va;
        while p < va + len {
            let Some(i) = self.decode(p) else { break };
            if i.rel32 && (i.target < va || i.target >= va + len) { r.push(i.target); }
            p += i.len;
        }
        r
    }

    fn calls_match(&self, va: u32, s: &Sig, deep: bool) -> bool {
        let out = self.external_targets(va, s.len);
        if out.len() != s.calls.len() { return false; }
        for (t, c) in out.iter().zip(&s.calls) {
            if c.len == 0 { continue; }
            if self.hash(*t, c.len) != Some(c.hash) { return false; }
            if deep && !c.leaf && !self.calls_match(*t, c, false) { return false; }
        }
        true
    }

    fn find(&self, sigs: &[&Sig]) -> Vec<Vec<u32>> {
        let mut by_len: BTreeMap<u32, HashMap<u64, Vec<usize>>> = BTreeMap::new();
        for (i, s) in sigs.iter().enumerate() {
            if s.len > 0 { by_len.entry(s.len).or_default().entry(s.hash).or_default().push(i); }
        }
        let mut r = vec![Vec::new(); sigs.len()];
        for c in &self.code {
            for o in 0..c.m.len() {
                if !c.start[o] { continue; }
                let va = c.va + o as u32;
                for (&len, idx) in &by_len {
                    if o + len as usize > c.m.len() { break; }
                    let h = c.h[o + len as usize].wrapping_sub(c.h[o].wrapping_mul(self.pow(len)));
                    let Some(hit) = idx.get(&h) else { continue };
                    for &i in hit {
                        let in_section = sigs[i].sec.is_empty() || sigs[i].sec == c.name;
                        if in_section && self.calls_match(va, sigs[i], false) { r[i].push(va); }
                    }
                }
            }
        }
        // several hits or known lookalikes: keep the hits whose callees' callees match too
        for (i, s) in sigs.iter().enumerate() {
            if r[i].len() <= 1 && !s.deep { continue; }
            let deep: Vec<u32> = r[i].iter().copied().filter(|&va| self.calls_match(va, s, true)).collect();
            if !deep.is_empty() || s.deep { r[i] = deep; }
        }
        r
    }

    fn operand(&self, va: u32, len: u32, d: &DataRef) -> Option<u32> {
        let mut p = va;
        let mut n = 0;
        while p < va + len {
            let c = &self.code[self.code_index(p)?];
            let o = (p - c.va) as usize;
            let i = decode_in(&c.b, o, p)?;
            if n == d.insn {
                if d.imm {
                    let mut r = None;
                    for (k, &(off, sz)) in i.imms.iter().enumerate() {
                        if sz == 4 && !(k == 0 && i.branch) { r = Some(le(&c.b, o + off as usize, 4)); }
                    }
                    return r;
                }
                return i.disp.and_then(|(_, sz, v)| (sz == 4).then_some(v));
            }
            n += 1;
            p += i.len;
        }
        None
    }

    fn read32(&self, va: u32) -> Option<u32> {
        let s = self.xbe.info.sections.iter().find(|s| va >= s.va && (va as u64 + 4) <= s.va as u64 + s.rsize.min(s.vsize) as u64)?;
        let o = (s.raw + (va - s.va)) as usize;
        Some(u32::from_le_bytes(self.xbe.data.get(o..o + 4)?.try_into().ok()?))
    }

    fn exports(&self) -> Vec<(u32, u32)> {
        let mut r = Vec::new();
        for s in self.xbe.info.sections.iter().filter(|s| s.name == ".XTLID") {
            let n = s.vsize.min(s.rsize) as usize;
            let mut o = 0;
            while o + 8 <= n {
                let at = s.raw as usize + o;
                if let (Some(a), Some(b)) = (self.xbe.data.get(at..at + 4), self.xbe.data.get(at + 4..at + 8)) {
                    r.push((u32::from_le_bytes(a.try_into().unwrap()), u32::from_le_bytes(b.try_into().unwrap())));
                }
                o += 8;
            }
        }
        r
    }
}

/// The result of a scan.
pub struct Scan {
    pub build: u16,
    pub functions: Vec<(u32, String)>,
    pub data: Vec<(u32, String)>,
    pub wanted: usize,
    pub ambiguous: Vec<String>,
}

/// The XDK build whose signatures fit this game: D3D8 or XAPILIB first, then any library's.
pub fn build_for(xbe: &Xbe) -> Option<u16> {
    let libs = &xbe.info.libraries;
    let mut want: Vec<u16> = ["D3D8", "D3D8LTCG", "XAPILIB"].iter()
        .flat_map(|p| libs.iter().filter(move |l| l.name == *p).map(|l| l.build)).collect();
    want.extend(libs.iter().map(|l| l.build));
    want.into_iter().find(|b| SIGS.iter().any(|s| s.0 == *b))
}

pub fn builds() -> Vec<u16> { SIGS.iter().map(|s| s.0).collect() }

pub fn scan(xbe: &Xbe) -> Result<Scan, String> {
    let build = build_for(xbe).ok_or_else(|| format!("no library signatures for XDK {} (the studio has {})",
        xbe.info.xdk(), builds().iter().map(|b| b.to_string()).collect::<Vec<_>>().join(", ")))?;
    let sf = load_sigs(SIGS.iter().find(|s| s.0 == build).unwrap().1)?;
    let img = Image::new(xbe);

    let mut v: Vec<&Sig> = Vec::new();
    let mut n: Vec<&String> = Vec::new();
    for m in [&sf.symbols, &sf.anchors] {
        for (k, s) in m { if s.len > 0 { v.push(s); n.push(k); } }
    }
    let hits = img.find(&v);
    let mut found: BTreeMap<String, u32> = BTreeMap::new();
    let mut ambiguous = Vec::new();
    for i in 0..v.len() {
        let (h, s) = (&hits[i], v[i]);
        if s.count == 1 && h.len() == 1 {
            found.insert(n[i].clone(), h[0]);
        } else if s.count > 1 && h.len() == s.count as usize {
            if let Some(a) = h.get(s.nth as usize) { found.insert(n[i].clone(), *a); }
        } else if h.len() > 1 {
            ambiguous.push(format!("{}: {}", n[i], h.iter().map(|a| format!("0x{a:X}")).collect::<Vec<_>>().join(" ")));
        }
    }
    // one address claimed by several names: keep the one whose callees' callees also match
    let mut claims: BTreeMap<u32, Vec<usize>> = BTreeMap::new();
    for i in 0..v.len() { if let Some(a) = found.get(n[i]) { claims.entry(*a).or_default().push(i); } }
    for (va, who) in claims {
        if who.len() < 2 { continue; }
        let ok: Vec<usize> = who.iter().copied().filter(|&i| img.calls_match(va, v[i], true)).collect();
        for &i in &who { if ok.len() != 1 || ok[0] != i { found.remove(n[i]); } }
    }
    let exports = img.exports();
    let mut functions = Vec::new();
    for (k, s) in &sf.symbols {
        let mut va = found.get(k).copied().unwrap_or(0);
        if va == 0 && s.xtlid != 0 {
            if let Some(e) = exports.iter().find(|e| e.0 == s.xtlid) { va = e.1; }
        }
        if va != 0 { functions.push((va, k.clone())); }
    }
    let mut data = Vec::new();
    for (k, d) in &sf.data {
        let sig = sf.symbols.get(&d.inside).or_else(|| sf.anchors.get(&d.inside));
        let mut a = 0;
        if let (Some(sig), Some(&at)) = (sig, found.get(&d.inside)) {
            a = img.operand(at, sig.len, d).unwrap_or(0);
            for off in &d.deref {
                if a == 0 { break; }
                a = img.read32(a.wrapping_add(*off)).unwrap_or(0);
            }
        }
        if a == 0 && d.xtlid != 0 {
            if let Some(e) = exports.iter().find(|e| e.0 == d.xtlid) { a = e.1; }
        }
        if a != 0 { data.push((a, k.clone())); }
    }
    functions.sort();
    data.sort();
    Ok(Scan { build, functions, data, wanted: sf.symbols.len() + sf.data.len(), ambiguous })
}

/// "0xADDR name" lines, the plain format `symbols::parse` reads.
pub fn to_text(s: &Scan, title: &str) -> String {
    let mut t = format!("# {title}: XDK {} library names found by the studio (signatures from TGP482's XboxXBE-Recomp, MIT)\n", s.build);
    for (a, n) in s.functions.iter().chain(&s.data) { t += &format!("0x{a:08X} {n}\n"); }
    t
}
