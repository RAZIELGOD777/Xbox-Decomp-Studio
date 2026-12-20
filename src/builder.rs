//! Build: compile the decompiled C of a project, one function per file, so you can see how much of the
//! game's code is valid C and fix what is not.
//!
//! Ghidra's C uses its own types (undefined8, CONCAT44 …), the game's globals (DAT_…) and other functions
//! without declaring them. The build writes `build/include/ghidra.h` (the types and helpers) and
//! `build/include/game.h` (the program's data types when they compile, its globals with the types Ghidra
//! gave them, and a prototype for every function), then compiles each function with the system's C
//! compiler. Results: `build/report.txt`, `build/report.json`, `build/errors/<function>.txt` and the
//! compiled functions in `build/libgame.a`.

use regex::Regex;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex};

pub enum BuildEvent {
    Log(String),
    Progress(usize, usize),
    Finished(Result<BuildReport, String>),
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct BuildFailure {
    pub name: String,
    pub c_file: String,
    pub error: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct BuildReport {
    pub compiler: String,
    pub total: usize,
    pub ok: usize,
    #[serde(default)]
    pub reused: usize,
    pub failed: Vec<BuildFailure>,
    pub not_decompiled: usize,
    pub with_types: bool,
    pub library: String,
    pub seconds: f32,
}

impl BuildReport {
    pub fn load(project_dir: &Path) -> Option<BuildReport> {
        Self::load_lang(project_dir, Lang::C)
    }
    pub fn load_lang(project_dir: &Path, lang: Lang) -> Option<BuildReport> {
        serde_json::from_str(&fs::read_to_string(project_dir.join(lang.folder()).join("report.json")).ok()?).ok()
    }
}

/// What the decompiled code is built as.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Lang {
    /// C as Ghidra wrote it (loose prototypes), with gcc
    C,
    /// C++: every function fully prototyped, extern "C", C++ keywords renamed, with g++
    Cpp,
    /// C with full prototypes checked by clang: what c2rust translates to Rust
    RustC,
}

impl Lang {
    pub fn folder(self) -> &'static str {
        match self { Lang::C => "build", Lang::Cpp => "export/cpp", Lang::RustC => "export/rust-c" }
    }
    pub fn name(self) -> &'static str {
        match self { Lang::C => "C", Lang::Cpp => "C++", Lang::RustC => "C for Rust" }
    }
    fn ext(self) -> &'static str { if self == Lang::Cpp { "cpp" } else { "c" } }
    fn std(self) -> &'static str { if self == Lang::Cpp { "-std=gnu++20" } else { "-std=gnu17" } }
    /// what a function nobody declared takes: C++ needs `...`; C (and c2rust) take K&R `()`
    fn any_args(self) -> &'static str { if self == Lang::Cpp { "..." } else { "" } }
    /// file names: Rust modules cannot start with a digit
    pub fn file_prefix(self) -> &'static str { if self == Lang::RustC { "fn_" } else { "" } }
    fn compiler(self) -> Option<String> {
        let list: &[&str] = match self { Lang::C => &["gcc", "clang", "cc"], Lang::Cpp => &["g++", "clang++"], Lang::RustC => &["clang"] };
        list.iter().find(|c| crate::plat::cmd(c).arg("--version").output().map(|o| o.status.success()).unwrap_or(false)).map(|c| c.to_string())
    }
    /// flags that let Ghidra's loose integer/pointer mixing through
    fn lenient(self, cc: &str) -> Vec<&'static str> {
        let mut v = vec!["-m32", self.std(), "-w", "-fno-builtin"];
        if self == Lang::Cpp {
            v.push("-fpermissive");
        } else {
            v.extend(["-Wno-error=int-conversion", "-Wno-error=incompatible-pointer-types", "-Wno-error=implicit-function-declaration", "-Wno-error=implicit-int"]);
            if cc.contains("gcc") || cc == "cc" { v.push("-Wno-error=return-mismatch"); } else { v.push("-Wno-error=return-type"); }
        }
        v
    }
}

/// C++ keywords Ghidra uses as names (`this` for the object in __thiscall methods, …)
const CPP_WORDS: &[&str] = &["this", "new", "delete", "class", "template", "typename", "namespace", "private", "public",
    "protected", "operator", "friend", "virtual", "try", "catch", "throw", "explicit", "export", "mutable", "using",
    "and", "or", "not", "xor", "bitand", "bitor", "compl", "nullptr", "char8_t", "concept", "requires", "co_await",
    "co_return", "co_yield", "decltype", "noexcept", "static_assert", "thread_local", "alignas", "alignof", "typeid"];

fn cpp_safe(text: &str) -> String {
    static RE: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(&format!(r"\b({})\b", CPP_WORDS.join("|"))).unwrap());
    let re = &*RE;
    re.replace_all(text, "${1}_").into_owned()
}

#[derive(Deserialize)]
struct Func {
    name: String,
    #[serde(default)]
    decompiled: bool,
    #[serde(default)]
    c_file: String,
    #[serde(default)]
    decomp_sig: String,
    #[serde(default)]
    signature: String,
}

#[derive(Deserialize)]
struct Global {
    name: String,
    #[serde(rename = "type")]
    gtype: String,
}

pub fn find_compiler() -> Option<String> {
    for cc in ["gcc", "clang", "cc"] {
        if crate::plat::cmd(cc).arg("--version").output().map(|o| o.status.success()).unwrap_or(false) {
            return Some(cc.to_string());
        }
    }
    None
}

fn utype(n: u32) -> &'static str {
    match n {
        1 => "uint8_t",
        2 => "uint16_t",
        3 | 4 => "uint32_t",
        _ => "uint64_t",
    }
}
fn stype(n: u32) -> &'static str {
    match n {
        1 => "int8_t",
        2 => "int16_t",
        3 | 4 => "int32_t",
        _ => "int64_t",
    }
}

/// Ghidra's decompiler types and helper operations, for compiling its 32-bit x86 C (built with -m32).
pub fn ghidra_h() -> String {
    let mut l: Vec<String> = vec![
        "/* Ghidra's decompiler types and helper operations (Xbox Studio). */".into(),
        "#pragma once".into(),
        "#include <stdint.h>".into(),
        "#include <stddef.h>".into(),
        "#include <stdbool.h>".into(),
        "#include <string.h>".into(),
        "typedef uint8_t undefined; typedef uint8_t undefined1; typedef uint16_t undefined2;".into(),
        "typedef uint32_t undefined3; typedef uint32_t undefined4; typedef uint64_t undefined5;".into(),
        "typedef uint64_t undefined6; typedef uint64_t undefined7; typedef uint64_t undefined8;".into(),
        "typedef struct { uint64_t lo, hi; } undefined16;".into(),
        "typedef uint8_t byte; typedef int8_t sbyte; typedef uint16_t word; typedef uint32_t dword;".into(),
        "typedef uint64_t qword; typedef unsigned int uint; typedef uint16_t ushort; typedef uint8_t uchar;".into(),
        "typedef unsigned long ulong; typedef long long longlong; typedef unsigned long long ulonglong;".into(),
        "typedef uint32_t uint3; typedef int32_t int3; typedef uint64_t uint5; typedef int64_t int5;".into(),
        "typedef uint64_t uint6; typedef int64_t int6; typedef uint64_t uint7; typedef int64_t int7;".into(),
        "typedef struct { uint64_t lo, hi; } int16; typedef struct { uint64_t lo, hi; } uint16;   /* no __int128 in 32-bit */".into(),
        "typedef long double float10; typedef uint16_t wchar16; typedef uint32_t wchar32;".into(),
        "#ifdef __cplusplus\ntypedef uint64_t code(...);\n#else\ntypedef uint64_t code();\n#endif\ntypedef void *pointer; typedef void *pointer32; typedef uint64_t pointer64;".into(),
        "void halt_baddata(void); void halt_unimplemented(void);".into(),
        "/* 32-bit x86 calling conventions as Ghidra writes them (MSVC names, GCC attributes) */".into(),
        "#define __cdecl __attribute__((cdecl))".into(),
        "#define __stdcall __attribute__((stdcall))".into(),
        "#define __fastcall __attribute__((fastcall))".into(),
        "#define __thiscall __attribute__((thiscall))".into(),
        "#define __vectorcall".into(),
        "/* types the C names but never defines (C++ library classes and the like), as opaque structs */".into(),
        "#include \"opaque.h\"".into(),
        String::new(),
    ];
    for a in 1..=8u32 {
        for b in 1..=8u32 {
            if a + b <= 8 {
                let mask = if b < 8 { format!("0x{:X}ULL", (1u128 << (8 * b)) - 1) } else { "0xFFFFFFFFFFFFFFFFULL".into() };
                l.push(format!(
                    "#define CONCAT{a}{b}(a, b) (({})((((uint64_t)(a)) << {}) | (((uint64_t)(b)) & {mask})))",
                    utype(a + b),
                    8 * b
                ));
            }
            if b < a {
                l.push(format!("#define SUB{a}{b}(v, off) (({})(((uint64_t)(v)) >> ((off) * 8)))", utype(b)));
            }
            if b > a {
                l.push(format!("#define ZEXT{a}{b}(v) (({})({})(v))", utype(b), utype(a)));
                l.push(format!("#define SEXT{a}{b}(v) (({})({})(v))", stype(b), stype(a)));
            }
        }
    }
    for n in [1u32, 2, 4, 8] {
        let (u, s) = (utype(n), stype(n));
        l.push(format!("#define CARRY{n}(a, b) (({u})(({u})(a) + ({u})(b)) < ({u})(a))"));
        l.push(format!(
            "#define SCARRY{n}(a, b) (((({s})(a) ^ ({s})(({u})(a) + ({u})(b))) & (({s})(b) ^ ({s})(({u})(a) + ({u})(b)))) < 0)"
        ));
        l.push(format!(
            "#define SBORROW{n}(a, b) (((({s})(a) ^ ({s})(b)) & (({s})(a) ^ ({s})(({u})(a) - ({u})(b)))) < 0)"
        ));
    }
    // 16-byte helpers (vector registers) as plain 64-bit halves
    l.push("#define ZEXT816(v) ((uint64_t)(v))".into());
    l.push("#define SUB168(v, off) ((uint64_t)0)".into());
    l.push("#define POPCOUNT(v) __builtin_popcountll((uint64_t)(v))".into());
    l.push("#define LZCOUNT(v) ((v) ? __builtin_clzll((uint64_t)(v)) : 64)".into());
    l.join("\n") + "\n"
}

fn declare(gtype: &str, name: &str) -> Option<String> {
    let t = gtype.trim();
    if t == "code" || t.is_empty() {
        return None;
    }
    // arrays: "undefined1[16]" -> "undefined1 name[16]"
    if let Some(i) = t.find('[') {
        return Some(format!("{} {}{}", t[..i].trim(), name, &t[i..]));
    }
    Some(format!("{} {}", t, name))
}

/// The program's own types from Ghidra's types.h, without its basic typedefs (ghidra.h has them).
fn own_types(types_h: &str) -> String {
    let basic = Regex::new(r"^typedef\s+(unsigned|signed)?\s*(char|short|int|long|long long|float|double)\b[^;{]*\s+\w+;\s*$").unwrap();
    // Ghidra can emit a record more than once through different typedefs.
    // Only coalesce byte-identical definitions. Keep conflicting ones visible.
    let records = Regex::new(r"(?ms)^struct \w+ \{[^{}]*?^\};").unwrap();
    let mut seen = HashSet::new();
    let unique = records.replace_all(types_h, |m: &regex::Captures| {
        if seen.insert(m[0].to_owned()) { m[0].to_owned() } else { String::new() }
    });
    let empty = Regex::new(r"typedef enum (\w+) \{\s*\} (\w+);").unwrap();
    let types_h = empty.replace_all(&unique, "typedef enum $1 { xbox_placeholder_$1 = 0 } $2;");
    types_h.lines().filter(|l| !basic.is_match(l.trim())).collect::<Vec<_>>().join("\n") + "\n"
}

/// Like `compiles`, but type names the compiler does not know are declared as opaque structs in
/// opaque.h (C++ classes Ghidra names but never defines, e.g. `facet`), and it tries again.
fn compiles(cc: &str, dir: &Path, header: &str, lang: Lang) -> Result<(), String> {
    // gcc/clang: "unknown type name"; g++: "does not name a type", "has not been declared"
    let unknown = Regex::new(r"(?:unknown type name ['‘](\w+)['’])|(?:['‘](\w+)['’] (?:does not name a type|has not been declared|was not declared in this scope))").unwrap();
    let expected = Regex::new(r"(?m)^(\S+\.h):(\d+):\d+: error: expected ‘[,;]’ or ‘[,;]’ before").unwrap();
    let opaque = dir.join("opaque.h");
    if !opaque.exists() {
        fs::write(&opaque, "#pragma once\n").map_err(|e| e.to_string())?;
    }
    let mut last = String::new();
    for _ in 0..40 {
        match compiles_once(cc, dir, header, lang) {
            Ok(()) => return Ok(()),
            Err(e) => {
                let mut o = fs::read_to_string(&opaque).unwrap_or_default();
                let mut added = 0;
                let mut names: Vec<String> = unknown.captures_iter(&e).map(|c| c.get(1).or(c.get(2)).unwrap().as_str().to_string()).collect();
                // `T __cdecl f();` with T unknown reads as a variable T, and GCC says "expected ',' or ';'
                // before 'f'": then T is the first word of that line
                for c in expected.captures_iter(&e) {
                    let (file, line) = (c.get(1).unwrap().as_str(), c.get(2).unwrap().as_str().parse::<usize>().unwrap_or(0));
                    if let Some(text) = fs::read_to_string(file).ok().and_then(|t| t.lines().nth(line.wrapping_sub(1)).map(|s| s.to_string())) {
                        let w: Vec<&str> = text.split(|ch: char| !(ch.is_alphanumeric() || ch == '_')).filter(|w| !w.is_empty()).collect();
                        if let Some(first) = w.iter().find(|w| !["const", "volatile", "extern", "static", "unsigned", "signed"].contains(w)) {
                            if !C_WORDS.contains(first) && !first.chars().next().unwrap().is_ascii_digit() {
                                names.push(first.to_string());
                            }
                        }
                    }
                }
                for n in &names {
                    let n = n.as_str();
                    let line = format!("typedef struct {0} {0};\n", n);
                    if !o.contains(&line) {
                        o.push_str(&line);
                        added += 1;
                    }
                }
                if added == 0 {
                    return Err(e.lines().take(6).collect::<Vec<_>>().join("\n"));
                }
                fs::write(&opaque, o).map_err(|e| e.to_string())?;
                last = e;
            }
        }
    }
    Err(last.lines().take(6).collect::<Vec<_>>().join("\n"))
}

const C_WORDS: &[&str] = &["void", "char", "short", "int", "long", "float", "double", "struct", "union", "enum",
    "bool", "typedef", "inline", "__attribute__", "__cdecl", "__stdcall", "__fastcall", "__thiscall", "undefined", "undefined1",
    "undefined2", "undefined4", "undefined8", "byte", "word", "dword", "uint", "ushort", "uchar", "ulong", "code", "pointer"];

/// Ghidra declared the function void (before fix_signature made that undefined4)
fn returns_void(text: &str) -> bool {
    text.lines().map(|l| l.trim()).find(|l| !l.is_empty() && !l.starts_with("/*") && !l.starts_with("//"))
        .map(|l| l.starts_with("void ") && !l.starts_with("void *") && !l.starts_with("void*")).unwrap_or(false)
}

fn compiles_once(cc: &str, dir: &Path, header: &str, lang: Lang) -> Result<(), String> {
    let probe = dir.join(format!("probe.{}", lang.ext()));
    fs::write(&probe, format!("#include \"{}\"\nint dummy_probe;\n", header)).map_err(|e| e.to_string())?;
    let out = crate::plat::cmd(cc)
        .args(lang.lenient(cc))
        .args(["-fsyntax-only", "-I"])
        .arg(dir)
        .arg(&probe)
        .output()
        .map_err(|e| e.to_string())?;
    let _ = fs::remove_file(&probe);
    if out.status.success() {
        Ok(())
    } else {
        Err(String::from_utf8_lossy(&out.stderr).into_owned())
    }
}

/// Ghidra writes 16-byte values (vector registers) as `undefined1 [16]`: in a signature that is not C.
fn fix_signature(sig: &str) -> String {
    // Ghidra says void where callers still read EAX: on x86 every function leaves something there
    static VOID_RET: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"^(\s*)void\s+([^*\s])").unwrap());
    let void_ret = &*VOID_RET;
    let sig = &*void_ret.replace(sig, "${1}undefined4 $2").into_owned();
    static RET: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"undefined1\s+\[16\]").unwrap());
    let ret = &*RET;
    static PARAM: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"undefined1\s+(\w+)\s*\[16\]").unwrap());
    let param = &*PARAM;
    let s = param.replace_all(sig, "undefined16 $1");
    ret.replace_all(&s, "undefined16 ").into_owned()
}

/// The function's C with declarations for the registers it reads but never declares (in_x8, unaff_x19 …),
/// and the export's comment line dropped.
fn fix_function(text: &str, declared_elsewhere: &HashSet<String>) -> String {
    static REG: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"\b((?:in|unaff|extraout)_[A-Za-z0-9_]+|register0x[0-9a-f]+)\b").unwrap());
    let reg = &*REG;
    static DECL: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*;").unwrap());
    let decl = &*DECL;
    let lines: Vec<&str> = text.lines().filter(|l| !l.starts_with("/* Function:")).collect();
    let Some(open) = lines.iter().position(|l| l.trim() == "{") else { return lines.join("\n") };
    let mut declared: HashSet<String> = HashSet::new();
    let mut i = open + 1;
    while i < lines.len() && !lines[i].trim().is_empty() {
        for c in decl.captures_iter(lines[i]) {
            declared.insert(c[1].to_string());
        }
        i += 1;
    }
    let mut extra: BTreeSet<String> = BTreeSet::new();
    for l in &lines[open..] {
        for c in reg.captures_iter(l) {
            let n = c[1].to_string();
            if !declared.contains(&n) && !declared_elsewhere.contains(&n) {
                extra.insert(n);
            }
        }
    }
    let sig_line = lines[..open].join(" ");
    let mut out: Vec<String> = lines[..open].iter().map(|s| fix_signature(s)).collect();
    out.push(lines[open].to_string());
    for n in extra {
        if sig_line.contains(&n) {
            continue;
        }
        let reg_part = n.splitn(2, '_').nth(1).unwrap_or("");
        let t = match reg_part.chars().next() {
            Some('s') if reg_part[1..].chars().all(|c| c.is_ascii_digit()) => "float",
            Some('d') if reg_part[1..].chars().all(|c| c.is_ascii_digit()) => "double",
            Some('q') if reg_part[1..].chars().all(|c| c.is_ascii_digit()) => "undefined16",
            Some('w') if reg_part[1..].chars().all(|c| c.is_ascii_digit()) => "undefined4",
            _ => "undefined4",
        };
        let init = if t == "undefined16" { "{0}" } else { "0" };
        out.push(format!("  {} {} = {};", t, n, init));
    }
    // Ghidra's piece syntax, var._4_4_ (4 bytes at offset 4): a sized access through the variable's address
    static PIECE: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"([A-Za-z_]\w*(?:\[[^\]]*\])?)\._(\d+)_(\d+)_").unwrap());
    let piece = &*PIECE;
    for l in &lines[open + 1..] {
        let l = piece.replace_all(l, |c: &regex::Captures| {
            let size: u32 = c[3].parse().unwrap_or(8);
            let t = match size { 1 => "uint8_t", 2 => "uint16_t", 4 => "uint32_t", _ => "uint64_t" };
            format!("(*({} *)((uint8_t *)&({}) + {}))", t, &c[1], &c[2])
        });
        out.push(l.into_owned());
    }
    out.join("\n") + "\n"
}

/// A prototype that accepts whatever arguments a call passes: Ghidra often disagrees with itself about
/// how many a function takes. Unprototyped declarations allow that in C17, except for parameters of
/// types that C promotes (char, short, float), which need the full list.
fn loose_prototype(sig: &str) -> String {
    static PROMOTED: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"\b(char|short|ushort|uchar|byte|sbyte|bool|float|word|undefined1|undefined2|undefined|wchar16)\b(?:\s*[^\*\s,)])").unwrap());
    let promoted = &*PROMOTED;
    static RE: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"^(.*?\b[A-Za-z_]\w*)\s*\((.*)\)\s*$").unwrap());
    let re = &*RE;
    match re.captures(sig.trim()) {
        Some(c) if !promoted.is_match(&format!("{} ", &c[2])) && !c[2].contains("...") => format!("{}()", &c[1]),
        _ => sig.trim().to_string(),
    }
}

pub fn build(project_dir: &Path, tx: &Sender<BuildEvent>, cancel: Arc<AtomicBool>) -> Result<BuildReport, String> {
    build_lang(project_dir, Lang::C, tx, cancel)
}

pub fn build_lang(project_dir: &Path, lang: Lang, tx: &Sender<BuildEvent>, cancel: Arc<AtomicBool>) -> Result<BuildReport, String> {
    match build_inner(project_dir, lang, tx, cancel, None)? {
        Built::All(r) => Ok(r),
        Built::One(_) => Err("internal: one function built".into()),
    }
}

/// One function, made ready for a language and compiled on its own (the Code page's C to C++ / C to
/// Rust buttons). The header is the whole game's, as in a full build; the files go to `<folder>/one`,
/// so a full build's results are left alone.
pub struct OneFunction {
    /// the function as written for the language (with its #include lines)
    pub code: String,
    /// the file it was written to
    pub path: PathBuf,
    /// the compiler's complaint, if it does not compile
    pub error: Option<String>,
}

enum Built { All(BuildReport), One(OneFunction) }

pub fn convert_one(project_dir: &Path, lang: Lang, name: &str) -> Result<OneFunction, String> {
    let (tx, _rx) = std::sync::mpsc::channel();
    match build_inner(project_dir, lang, &tx, Arc::new(AtomicBool::new(false)), Some(name))? {
        Built::One(o) => Ok(o),
        Built::All(_) => Err("internal: whole build".into()),
    }
}

/// a decompiled function's C as written for a language: Ghidra's register variables declared, C++
/// keywords renamed and C linkage for C++, a return value on every way out for Rust
fn source_for(lang: Lang, name: &str, t: &str, declared: &HashSet<String>) -> String {
    let mut code = fix_function(t, declared);
    if lang == Lang::RustC && returns_void(t) {
        // it now returns EAX (undefined4): Rust needs a value on every way out, C did not
        code = code.replace("return;", "return 0;");
        if let Some(k) = code.rfind('}') { code.insert_str(k, "  return 0;\n"); }
    }
    static IDENT: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"^[A-Za-z_]\w*$").unwrap());
    let ident = &*IDENT;
    if lang == Lang::Cpp && ident.is_match(name) {
        // game.h declares every function as taking any arguments (C++ has no loose prototypes);
        // here that declaration is renamed away so the real one, with C linkage, can be defined
        let code = cpp_safe(&code);
        let at = code.lines().position(|l| !l.trim().is_empty() && !l.trim_start().starts_with("/*") && !l.trim_start().starts_with("//")).unwrap_or(0);
        let body: Vec<String> = code.lines().enumerate().map(|(k, l)| if k == at { format!("extern \"C\" {}", l) } else { l.to_string() }).collect();
        format!("#define {n} {n}__decl\n#include \"game.h\"\n#undef {n}\n\n{}\n", body.join("\n"), n = name)
    } else if lang == Lang::Cpp {
        format!("#include \"game.h\"\n\n{}", cpp_safe(&code))
    } else {
        format!("#include \"game.h\"\n\n{}", code)
    }
}

/// the single-function path, when game.h from an earlier run is still current: compile just this one
fn compile_one(lang: Lang, cc: &str, inc: &Path, work: &Path, c_file: &str, code: String) -> Result<OneFunction, String> {
    let (src, obj) = (work.join("src"), work.join("obj"));
    for d in [&src, &obj] { fs::create_dir_all(d).map_err(|e| e.to_string())?; }
    let stem = format!("{}{}", lang.file_prefix(), c_file.trim_end_matches(".c"));
    let path = src.join(format!("{}.{}", stem, lang.ext()));
    fs::write(&path, &code).map_err(|e| e.to_string())?;
    let out = crate::plat::cmd(cc).args(lang.lenient(cc)).args(["-O0", "-c", "-I"]).arg(inc).arg(&path)
        .arg("-o").arg(obj.join(format!("{}.o", stem))).output().map_err(|e| e.to_string())?;
    let error = if out.status.success() { None } else { Some(String::from_utf8_lossy(&out.stderr).into_owned()) };
    Ok(OneFunction { code, path, error })
}

fn modified(p: &Path) -> Option<std::time::SystemTime> { fs::metadata(p).ok()?.modified().ok() }

fn build_inner(project_dir: &Path, lang: Lang, tx: &Sender<BuildEvent>, cancel: Arc<AtomicBool>, only: Option<&str>) -> Result<Built, String> {
    let cxx = lang == Lang::Cpp;
    let strict = lang != Lang::C;
    let t0 = std::time::Instant::now();
    let log = |m: String| {
        let _ = tx.send(BuildEvent::Log(m));
    };
    let cc = lang.compiler().ok_or(match lang {
        Lang::C => "No C compiler found: install gcc or clang (sudo pacman -S gcc)",
        Lang::Cpp => "No C++ compiler found: install g++ (sudo pacman -S gcc)",
        Lang::RustC => "clang is needed to prepare the C for c2rust (sudo pacman -S clang)",
    })?;
    let export = project_dir.join("export");
    let funcs: Vec<Func> = serde_json::from_str(
        &fs::read_to_string(export.join("functions.json")).map_err(|_| "Decompile the game first (no export/functions.json)")?,
    )
    .map_err(|e| format!("functions.json: {}", e))?;
    let globals: Vec<Global> = fs::read_to_string(export.join("globals.json"))
        .ok()
        .and_then(|t| serde_json::from_str(&t).ok())
        .unwrap_or_default();
    if !export.join("globals.json").is_file() {
        log("This project was decompiled before the Build feature: globals are guessed. Decompile it again for a better build.".into());
    }

    let build = project_dir.join(lang.folder());
    if let Some(n) = only {
        // the headers from an earlier run (this button or a full build), newer than the decompile: reuse
        // them as they are and only make this one function ready
        let cached = build.join("include").join("declared.txt");
        let fresh = match (modified(&cached), modified(&export.join("functions.json"))) { (Some(a), Some(b)) => a >= b, _ => false };
        if let (true, Some(f)) = (fresh && build.join("include").join("game.h").is_file(), funcs.iter().find(|f| f.name == n && f.decompiled && !f.c_file.is_empty())) {
            let declared: HashSet<String> = fs::read_to_string(&cached).unwrap_or_default().lines().map(|l| l.to_string()).collect();
            let t = fs::read_to_string(export.join("decompiled").join(&f.c_file)).map_err(|e| e.to_string())?;
            return compile_one(lang, &cc, &build.join("include"), &build.join("one"), &f.c_file, source_for(lang, n, &t, &declared)).map(Built::One);
        }
    }
    let inc = build.join("include");
    let work = if only.is_some() { build.join("one") } else { build.clone() };
    let obj = work.join("obj");
    let errs = work.join("errors");

    let _ = fs::remove_dir_all(&errs);
    for d in [&inc, &obj, &errs] {
        fs::create_dir_all(d).map_err(|e| e.to_string())?;
    }
    let mut gh = ghidra_h();
    if lang == Lang::RustC {
        // c2rust cannot read functions with a calling-convention attribute; for translating, it does not matter
        for cc in ["cdecl", "stdcall", "fastcall", "thiscall"] {
            gh = gh.replace(&format!("#define __{} __attribute__(({}))", cc, cc), &format!("#define __{}", cc));
        }
        // Rust has no 80-bit float: c2rust would need the f128 crate
        gh = gh.replace("typedef long double float10;", "typedef double float10;");
    }
    fs::write(inc.join("ghidra.h"), gh).map_err(|e| e.to_string())?;
    fs::write(inc.join("opaque.h"), "#pragma once\n").map_err(|e| e.to_string())?;

    // the program's data types, if they compile on their own
    let mut with_types = false;
    if let Ok(t) = fs::read_to_string(export.join("types.h")) {
        if !t.starts_with("/* the data types could not") {
            fs::write(inc.join("types.h"), format!("#pragma once\n#include \"ghidra.h\"\n{}", own_types(&t))).map_err(|e| e.to_string())?;
            match compiles(&cc, &inc, "types.h", lang) {
                Ok(()) => with_types = true,
                Err(e) => log(format!("The program's data types do not compile as a whole, so they are left out:\n{}", e)),
            }
        }
    }

    if !with_types {
        fs::write(inc.join("opaque.h"), "#pragma once\n").map_err(|e| e.to_string())?;
    }
    let units: Vec<&Func> = funcs.iter().filter(|f| f.decompiled && !f.c_file.is_empty()).collect();
    if let Some(n) = only {
        if !units.iter().any(|f| f.name == n) { return Err(format!("{} was not decompiled, so there is no C to convert", n)); }
    }
    let not_decompiled = funcs.len() - units.len();
    static IDENT: std::sync::LazyLock<Regex> = std::sync::LazyLock::new(|| Regex::new(r"^[A-Za-z_]\w*$").unwrap());
    let ident = &*IDENT;
    let fnames: HashSet<String> = funcs.iter().map(|f| f.name.clone()).filter(|n| ident.is_match(n)).collect();

    // game.h: globals, then prototypes for every function and for anything else called
    let mut gl: BTreeMap<String, String> = BTreeMap::new();
    for g in &globals {
        if ident.is_match(&g.name) && !fnames.contains(&g.name) {
            gl.entry(g.name.clone()).or_insert(g.gtype.clone());
        }
    }
    log(format!("Reading {} decompiled files…", units.len()));
    let texts: Vec<(usize, String)> = units
        .iter()
        .enumerate()
        .map(|(i, f)| {
            let path = export.join("decompiled").join(&f.c_file);
            fs::read_to_string(&path).map(|t| (i, t))
                .map_err(|e| format!("Cannot read {} ({e}). Restore the file or decompile again.", path.display()))
        }).collect::<Result<_, _>>()?;
    let named = Regex::new(r"\b((?:_?(?:PTR|DAT|LAB|s|u|BYTE|WORD|DWORD|QWORD|FLOAT|DOUBLE|switchD|switchdataD)_\w*?[0-9a-f]{8,})|[A-Za-z]\w*_exref)\b").unwrap();
    let call = Regex::new(r"\b([A-Za-z_]\w*)\s*\(").unwrap();
    // keywords and built-in type names: `(unsigned long)(x)` is a cast, not a call to `long`
    const KW: &[&str] = &["if", "while", "for", "switch", "return", "sizeof", "do", "else", "case", "goto",
        "long", "int", "short", "char", "signed", "unsigned", "float", "double", "void", "bool", "_Bool",
        "const", "volatile", "struct", "union", "enum", "__attribute__", "__asm__", "asm", "typeof", "__typeof__"];
    let mut externals: BTreeSet<String> = BTreeSet::new();
    let mut guessed: BTreeSet<String> = BTreeSet::new();
    for (_, t) in &texts {
        for c in named.captures_iter(t) {
            let n = c[1].to_string();
            if !gl.contains_key(&n) && !fnames.contains(&n) {
                guessed.insert(n.clone());
                let ty = if n.starts_with("PTR_") { "undefined *" }
                    else if n.starts_with("s_") || n.starts_with("u_") || n.starts_with("LAB_") { "char[1]" }
                    else if n.ends_with("_exref") { "undefined4 *" }
                    else { "undefined8" };
                gl.insert(n, ty.to_string());
            }
        }
        let body = t.splitn(2, '{').nth(1).unwrap_or("");
        for c in call.captures_iter(body) {
            let n = &c[1];
            if KW.contains(&n) || fnames.contains(n) || gl.contains_key(n) || n.starts_with("CONCAT") || n.starts_with("SUB")
                || n.starts_with("ZEXT") || n.starts_with("SEXT") || n.starts_with("CARRY") || n.starts_with("SCARRY")
                || n.starts_with("SBORROW") || n == "POPCOUNT" || n == "LZCOUNT" || n.starts_with("halt_")
                || n.starts_with("in_") || n.starts_with("unaff_") || n.starts_with("extraout_") || n == "code"
            {
                continue;
            }
            externals.insert(n.to_string());
        }
    }
    // a guessed global the code dereferences (*DAT_…, DAT_…[i], DAT_…->) is a pointer
    if !guessed.is_empty() {
        // Scan each source once instead of scanning the entire game for each symbol.
        let deref = Regex::new(r"(?:[=(,!&|^~+\-*/<>?:;{]|return)\s*\*\s*(?:\([^)]*\)\s*)?(\w+)\b|\b(\w+)\s*(?:\[|->)").unwrap();
        for (_, text) in &texts {
            for m in deref.captures_iter(text) {
                let name = m.get(1).or_else(|| m.get(2)).unwrap().as_str();
                if guessed.contains(name) {
                    if let Some(ty) = gl.get_mut(name) {
                        if ty == "undefined8" { *ty = "undefined8 *".into(); }
                    }
                }
            }
        }
    }
    log("Preparing shared function declarations…".into());
    let mut h = vec![
        "/* The game's globals and functions, as Ghidra saw them (Xbox Studio Build). */".to_string(),
        "#pragma once".into(),
        if with_types { "#include \"types.h\"".into() } else { "#include \"ghidra.h\"".into() },
        String::new(),
    ];
    for (n, t) in &gl {
        if let Some(d) = declare(t, n) {
            h.push(format!("extern {};", d));
        }
    }
    h.push(String::new());
    // each decompiled function's own signature, from its C (what its definition will say)
    let mut own_sig: std::collections::HashMap<String, String> = std::collections::HashMap::new();
    let comments = Regex::new(r"(?s)/\*.*?\*/").unwrap();
    for (i, t) in &texts {
        let t = comments.replace_all(t, " ");
        let head: Vec<&str> = t
            .lines()
            .take_while(|l| l.trim() != "{")
            .filter(|l| !l.trim().is_empty() && !l.trim_start().starts_with("/*") && !l.trim_start().starts_with("//"))
            .collect();
        let sig = fix_signature(&head.iter().map(|l| l.trim()).collect::<Vec<_>>().join(" "));
        if !sig.is_empty() {
            own_sig.insert(units[*i].name.clone(), sig);
        }
    }
    let mut seen = HashSet::new();
    for f in &funcs {
        if !ident.is_match(&f.name) || !seen.insert(f.name.clone()) {
            continue;
        }
        let sig = own_sig.get(&f.name).cloned().unwrap_or_else(|| f.decomp_sig.clone());
        if sig.is_empty() || !sig.contains(&f.name) {
            h.push(format!("undefined8 {}({});", f.name, lang.any_args()));
        } else if cxx {
            // the return type and calling convention as declared, any arguments
            let s = cpp_safe(sig.trim_end_matches(';'));
            match s.find(&format!("{}(", f.name)).or_else(|| s.find(&format!("{} (", f.name))) {
                Some(k) => h.push(format!("{}{}(...);", &s[..k], f.name)),
                None => h.push(format!("{};", s)),
            }
        } else if strict {
            // full prototypes: c2rust needs them to type the calls
            h.push(format!("{};", sig.trim_end_matches(';')));
        } else {
            h.push(format!("{};", loose_prototype(sig.trim_end_matches(';'))));
        }
    }
    // a type name (undefined1, dword, …) cannot also be a function
    let typenames: HashSet<String> = Regex::new(r"typedef [^;]*?(\w+)\s*(?:\(\))?;").unwrap()
        .captures_iter(&ghidra_h()).map(|c| c[1].to_string()).collect();
    let typedef_list = Regex::new(r"typedef ([^;]*);").unwrap();
    let mut typenames = typenames;
    for c in typedef_list.captures_iter(&ghidra_h()) {
        if let Some(w) = c[1].split(|ch: char| !(ch.is_alphanumeric() || ch == '_')).filter(|w| !w.is_empty()).last() { typenames.insert(w.to_string()); }
    }
    for n in &externals {
        if !seen.contains(n) && !typenames.contains(n) {
            h.push(format!("undefined8 {}({});", n, lang.any_args()));
        }
    }
    if cxx {
        // C linkage for everything the game declares, so C and C++ objects link together
        let at = h.iter().position(|l| l.starts_with("#include")).map(|i| i + 1).unwrap_or(2);
        h.insert(at, "#ifdef __cplusplus\nextern \"C\" {\n#endif".into());
        h.push("#ifdef __cplusplus\n}\n#endif".into());
    }
    let _ = &funcs.iter().map(|f| &f.signature).count();
    fs::write(inc.join("game.h"), h.join("\n") + "\n").map_err(|e| e.to_string())?;
    if let Err(e) = compiles(&cc, &inc, "game.h", lang) {
        let _ = fs::remove_file(inc.join("declared.txt"));
        return Err(format!("The generated game.h does not compile, so nothing can be built:\n{}", e));
    }
    // the globals game.h declares, so one function can later be made ready without redoing game.h
    let _ = fs::write(inc.join("declared.txt"), gl.keys().cloned().collect::<Vec<_>>().join("\n"));
    log(format!(
        "Compiling {} functions as {} with {} ({} globals declared{}) …",
        units.len(),
        lang.name(),
        cc,
        gl.len(),
        if with_types { ", the program's data types included" } else { "" }
    ));

    // compile, in parallel
    let src = work.join("src");
    let _ = fs::remove_dir_all(&src);
    fs::create_dir_all(&src).map_err(|e| e.to_string())?;
    let declared: HashSet<String> = gl.keys().cloned().collect();
    let jobs: Vec<(String, String, String)> = texts
        .iter()
        .filter(|(i, _)| only.map(|n| units[*i].name == n).unwrap_or(true))
        .map(|(i, t)| (units[*i].name.clone(), units[*i].c_file.clone(), source_for(lang, &units[*i].name, t, &declared)))
        .collect();
    if only.is_some() {
        let (_, c_file, code) = jobs.into_iter().next().ok_or("the function's C file could not be read")?;
        return compile_one(lang, &cc, &inc, &work, &c_file, code).map(Built::One);
    }
    // Cache only verified, successful objects. A changed declaration invalidates every unit.
    use std::hash::{DefaultHasher, Hash, Hasher};
    let mut common = DefaultHasher::new();
    inc.hash(&mut common);
    cc.hash(&mut common);
    crate::plat::cmd(&cc).arg("--version").output().map_err(|e| e.to_string())?.stdout.hash(&mut common);
    lang.lenient(&cc).hash(&mut common);
    "-O0 -c v1".hash(&mut common);
    for file in ["game.h", "ghidra.h", "opaque.h", "types.h"] {
        if file == "types.h" && !with_types { continue; }
        fs::read(inc.join(file)).map_err(|e| e.to_string())?.hash(&mut common);
    }
    // Use a separate include directory so a precompiled header cannot affect probes or single builds.
    let pch = build.join("pch");
    let use_pch = lang == Lang::C && cc == "gcc" && jobs.len() >= 100 &&
        fs::create_dir_all(&pch).is_ok() &&
        crate::plat::cmd(&cc).args(lang.lenient(&cc)).args(["-O0", "-x", "c-header", "-I"])
            .arg(&inc).arg(inc.join("game.h")).arg("-o").arg(pch.join("game.h.gch"))
            .output().is_ok_and(|out| out.status.success());
    if use_pch { log("Prepared shared C declarations for parallel compilation".into()); }
    let reused = Arc::new(AtomicUsize::new(0));
    let total = jobs.len();
    let next = Arc::new(AtomicUsize::new(0));
    let done = Arc::new(AtomicUsize::new(0));
    let failed: Arc<Mutex<Vec<BuildFailure>>> = Arc::new(Mutex::new(Vec::new()));
    let jobs = Arc::new(jobs);
    let threads = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
    let mut hs = Vec::new();
    for _ in 0..threads {
        let (jobs, next, done, failed, cancel, tx) = (jobs.clone(), next.clone(), done.clone(), failed.clone(), cancel.clone(), tx.clone());
        let (cc, src, obj, inc, errs) = (cc.clone(), src.clone(), obj.clone(), inc.clone(), errs.clone());
        let (common, reused, pch) = (common.clone(), reused.clone(), pch.clone());
        hs.push(std::thread::spawn(move || loop {
            if cancel.load(Ordering::Relaxed) {
                break;
            }
            let i = next.fetch_add(1, Ordering::Relaxed);
            if i >= jobs.len() {
                break;
            }
            let (name, c_file, code) = &jobs[i];
            let stem = format!("{}{}", lang.file_prefix(), c_file.trim_end_matches(".c"));
            let cpath = src.join(format!("{}.{}", stem, lang.ext()));
            let object = obj.join(format!("{stem}.o"));
            let stamp = obj.join(format!("{stem}.key"));
            let mut key = common.clone();
            code.hash(&mut key);
            let signature = |bytes: &[u8]| {
                let mut hash = key.clone();
                bytes.hash(&mut hash);
                hash.finish().to_string()
            };
            let err = (|| -> Result<(), String> {
                fs::write(&cpath, code).map_err(|e| e.to_string())?;
                let cacheable = !code.lines().any(|l| {
                    let line = l.trim_start();
                    line.starts_with('#') && line.contains("include") && line != "#include \"game.h\""
                }) && !["__DATE__", "__TIME__", "__TIMESTAMP__"].iter().any(|m| code.contains(m));
                if cacheable {
                    if let (Ok(old), Ok(bytes)) = (fs::read_to_string(&stamp), fs::read(&object)) {
                        if !bytes.is_empty() && old == signature(&bytes) {
                            reused.fetch_add(1, Ordering::Relaxed);
                            return Ok(());
                        }
                    }
                }
                let _ = fs::remove_file(&stamp);
                let _ = fs::remove_file(&object);
                let mut cmd = crate::plat::cmd(&cc);
                if use_pch { cmd.arg("-I").arg(&pch); }
                let out = cmd.args(lang.lenient(&cc)).args(["-O0", "-c", "-I"])
                    .arg(&inc).arg(&cpath).arg("-o").arg(&object).output().map_err(|e| e.to_string())?;
                if !out.status.success() { return Err(String::from_utf8_lossy(&out.stderr).into_owned()); }
                if cacheable {
                    let bytes = fs::read(&object).map_err(|e| e.to_string())?;
                    let _ = fs::write(stamp, signature(&bytes));
                }
                Ok(())
            })().err();
            if let Some(e) = err {
                let _ = fs::write(errs.join(format!("{}.txt", name)), &e);
                let first = e.lines().find(|l| l.contains("error")).unwrap_or("").to_string();
                let first = first.splitn(2, "error: ").nth(1).unwrap_or(&first).to_string();
                failed.lock().unwrap().push(BuildFailure { name: name.clone(), c_file: c_file.clone(), error: first });
            }
            let d = done.fetch_add(1, Ordering::Relaxed) + 1;
            if d % 25 == 0 || d == jobs.len() {
                let _ = tx.send(BuildEvent::Progress(d, jobs.len()));
            }
        }));
    }
    for h in hs {
        h.join().map_err(|_| "A compiler worker stopped unexpectedly")?;
    }
    if cancel.load(Ordering::Relaxed) {
        return Err("Build cancelled".into());
    }
    let mut failed = std::mem::take(&mut *failed.lock().unwrap());
    failed.sort_by(|a, b| a.name.cmp(&b.name));
    let ok = total - failed.len();

    // the functions that compiled, as one library
    let lib = build.join("libgame.a");
    let reused = reused.load(Ordering::Relaxed);
    log(format!("Reused {reused} unchanged functions. Compiled {} this run.", total - reused));
    let bad: HashSet<_> = failed.iter().map(|f| &f.c_file).collect();
    let objs: Vec<_> = jobs.iter().filter(|(_, file, _)| !bad.contains(file))
        .map(|(_, file, _)| obj.join(format!("{}{}.o", lang.file_prefix(), file.trim_end_matches(".c")))).collect();
    if !objs.is_empty() {
        let tmp = build.join("libgame.new.a");
        if tmp.exists() { fs::remove_file(&tmp).map_err(|e| e.to_string())?; }
        // One archive pass, even for games with tens of thousands of functions.
        // GNU ar and llvm-ar accept quoted names in a response file.
        let list = build.join("objects.rsp");
        let mut names = String::new();
        for path in &objs {
            let name = path.to_str().ok_or("Object path is not UTF-8")?;
            names.push('"');
            names.push_str(&name.replace('\\', "\\\\").replace('"', "\\\""));
            names.push_str("\"\n");
        }
        fs::write(&list, names).map_err(|e| e.to_string())?;
        log(format!("Creating libgame.a with {ok} functions…"));
        let archiver = if crate::plat::cmd("llvm-ar").arg("--version").output().is_ok_and(|o| o.status.success()) {
            "llvm-ar"
        } else { "ar" };
        let result = crate::plat::cmd(archiver).arg("qcs").arg(&tmp).arg(format!("@{}", list.display()))
            .output().map_err(|e| format!("Could not start ar ({e})"))?;
        if !result.status.success() {
            return Err(format!("Library creation failed. {}", String::from_utf8_lossy(&result.stderr)));
        }
        fs::rename(tmp, &lib).map_err(|e| e.to_string())?;
    } else if lib.exists() { fs::remove_file(&lib).map_err(|e| e.to_string())?; }
    let report = BuildReport {
        compiler: cc,
        reused,
        total,
        ok,
        failed,
        not_decompiled,
        with_types,
        library: if lib.is_file() { lib.to_string_lossy().into_owned() } else { String::new() },
        seconds: t0.elapsed().as_secs_f32(),
    };
    let mut txt = format!(
        "{} build of {}: {} of {} functions compile ({:.0}%), {} not decompiled, {:.0} s with {}.\nLibrary: {}\n\n",
        lang.name(),
        project_dir.display(),
        ok,
        total,
        if total > 0 { 100.0 * ok as f32 / total as f32 } else { 0.0 },
        not_decompiled,
        report.seconds,
        report.compiler,
        if report.library.is_empty() { "none" } else { &report.library }
    );
    txt.push_str(&format!("Reused {} unchanged objects.\n", report.reused));
    for f in &report.failed {
        txt.push_str(&format!("FAIL {}: {}\n", f.name, f.error));
    }
    let _ = fs::write(build.join("report.txt"), txt);
    if cxx {
        let _ = fs::write(build.join("CMakeLists.txt"),
            "cmake_minimum_required(VERSION 3.16)\nproject(game CXX)\nfile(GLOB SOURCES src/*.cpp)\n\
             add_library(game STATIC ${SOURCES})\ntarget_include_directories(game PRIVATE include)\n\
             target_compile_options(game PRIVATE -m32 -std=gnu++20 -fpermissive -w)\n");
        let _ = fs::write(build.join("README.txt"),
            "The game's code as C++, exported by Xbox Studio from Ghidra's decompiled C.\n\n\
             src/<address>_<name>.cpp  one file per function\ninclude/game.h            every global and function (extern \"C\")\n\
             include/ghidra.h          the types and operations Ghidra's code uses\n\n\
             Built as 32-bit x86 (-m32). It compiles on a PC but is not a working game: the code still calls the\n\
             Xbox kernel and talks to Xbox hardware. report.txt lists the functions that do not compile yet.\n");
    }
    fs::write(build.join("report.json"), serde_json::to_string_pretty(&report).map_err(|e| e.to_string())?).map_err(|e| e.to_string())?;
    Ok(Built::All(report))
}

/// Check a draft against the same declarations and flags as a full C build.
/// Never write into the library's object directory.
pub fn preview_c(dir: &Path, draft: &str, work: &Path) -> Result<PathBuf, String> {
    let inc = dir.join("build/include");
    let cached = inc.join("declared.txt");
    let hint = "Run Rebuild C on the Game page first to prepare this project's headers.";
    match (modified(&cached), modified(&dir.join("export/functions.json"))) {
        (Some(a), Some(b)) if a >= b && inc.join("game.h").is_file() => {}
        _ => return Err(hint.into()),
    }
    let declared = fs::read_to_string(cached).map_err(|e| e.to_string())?
        .lines().map(str::to_owned).collect();
    let code = source_for(Lang::C, "", draft, &declared);
    let cc = Lang::C.compiler().ok_or("Install gcc or clang with 32-bit support.")?;
    let one = compile_one(Lang::C, &cc, &inc, work, "preview.c", code)?;
    if let Some(e) = one.error { return Err(e.replace(&one.path.display().to_string(), "generated C")); }
    Ok(work.join("obj/preview.o"))
}
