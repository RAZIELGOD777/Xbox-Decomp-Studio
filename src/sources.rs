//! Which source file a function was compiled from, recovered from the file names asserts leave in
//! the executable. A game's assert macro passes `__FILE__`, so wherever asserts survive in the build
//! (debug builds, and many retail ones: Forza keeps 95, 007 and Army Men some), the function holding
//! one names its own source file. Functions between two that name the same file, in the same
//! section, come from it too: the linker lays out each object file's functions together.
//!
//! The idea is the one xboxrecomp's debug-symbol tool describes (github.com/sp00nznet/xboxrecomp,
//! MIT); this is our own implementation over the studio's Ghidra export.

use crate::project::Function;
use std::collections::BTreeMap;
use std::path::Path;

/// address → (source file, true when the function itself names it)
pub type Sources = BTreeMap<u32, (String, bool)>;

fn is_source_path(s: &str) -> bool {
    let l = s.to_ascii_lowercase();
    (l.contains('\\') || l.contains('/'))
        && [".c", ".cpp", ".cc", ".cxx", ".h", ".hpp", ".inl"].iter().any(|e| l.ends_with(e))
        && s.len() < 260 && !s.contains('"')
}
fn is_header(s: &str) -> bool { let l = s.to_ascii_lowercase(); l.ends_with(".h") || l.ends_with(".hpp") || l.ends_with(".inl") }

pub fn load(dir: &Path) -> Option<Sources> {
    let t = std::fs::read_to_string(dir.join("export").join("source_files.json")).ok()?;
    let v: BTreeMap<String, (String, bool)> = serde_json::from_str(&t).ok()?;
    Some(v.into_iter().filter_map(|(a, s)| Some((u32::from_str_radix(a.trim_start_matches("0x"), 16).ok()?, s))).collect())
}

/// Work it out for a project (functions, strings and decompiled C from its export) and keep it.
/// `sections`: the executable's sections (start, end), so runs never cross one.
pub fn compute(dir: &Path, functions: &[Function], sections: &[(u32, u32)]) -> Result<Sources, String> {
    let export = dir.join("export");
    #[derive(serde::Deserialize)]
    struct S { #[serde(default)] value: String }
    let strings: Vec<S> = serde_json::from_str(&std::fs::read_to_string(export.join("strings.json")).map_err(|e| e.to_string())?)
        .map_err(|e| e.to_string())?;
    let mut paths: Vec<String> = strings.into_iter().map(|s| s.value).filter(|v| is_source_path(v)).collect();
    paths.sort();
    paths.dedup();
    let mut out = Sources::new();
    if !paths.is_empty() {
        // as Ghidra writes them inside C string literals (backslashes doubled)
        let quoted: Vec<String> = paths.iter().map(|p| format!("\"{}\"", p.replace('\\', "\\\\"))).collect();
        let mut fs: Vec<(u32, &Function)> = functions.iter()
            .filter_map(|f| Some((u32::from_str_radix(f.address.trim_start_matches("0x"), 16).ok()?, f))).collect();
        fs.sort_by_key(|f| f.0);
        // direct: the files a function names; most named wins, a .c/.cpp over a header on a tie
        for (a, f) in &fs {
            if f.c_file.is_empty() { continue; }
            let Ok(c) = std::fs::read_to_string(export.join("decompiled").join(&f.c_file)) else { continue };
            if !c.contains(".c") && !c.contains(".h") && !c.contains(".inl") { continue; }
            let mut votes: Vec<(usize, &String)> = quoted.iter().zip(&paths)
                .map(|(q, p)| (c.matches(q.as_str()).count(), p)).filter(|v| v.0 > 0).collect();
            if votes.is_empty() { continue; }
            votes.sort_by(|x, y| y.0.cmp(&x.0).then(is_header(x.1).cmp(&is_header(y.1))));
            out.insert(*a, (votes[0].1.clone(), true));
        }
        // between: a run of functions between two from the same file, in one section
        let section_of = |a: u32| sections.iter().position(|s| a >= s.0 && a < s.1);
        let direct: Vec<(usize, String)> = fs.iter().enumerate()
            .filter_map(|(i, (a, _))| out.get(a).map(|s| (i, s.0.clone()))).collect();
        for w in direct.windows(2) {
            let ((i, fa), (j, fb)) = (&w[0], &w[1]);
            // headers are inlined into many object files, so they say nothing about their neighbours
            if fa != fb || is_header(fa) || j - i < 2 || section_of(fs[*i].0) != section_of(fs[*j].0) { continue; }
            for k in i + 1..*j { out.entry(fs[k].0).or_insert((fa.clone(), false)); }
        }
    }
    let save: BTreeMap<String, &(String, bool)> = out.iter().map(|(a, s)| (format!("0x{a:08x}"), s)).collect();
    std::fs::write(export.join("source_files.json"), serde_json::to_string(&save).unwrap()).map_err(|e| e.to_string())?;
    Ok(out)
}

/// "Ai\AIDriverModel.cpp" from ".\Ai\AIDriverModel.cpp" or "d:\proj\src\Ai\AIDriverModel.cpp" (last 2 parts)
pub fn short(path: &str) -> String {
    let parts: Vec<&str> = path.split(['\\', '/']).filter(|p| !p.is_empty() && *p != ".").collect();
    parts[parts.len().saturating_sub(2)..].join("\\")
}
