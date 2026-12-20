//! Local per-function compilation. Drafts stay separate from the exported sources until saved.
use crate::project::{Function, Project};
use egui::{Color32, RichText, Ui};
use std::{
    fs,
    path::{Path, PathBuf},
    process::Command,
    sync::mpsc::{channel, Receiver},
};

fn unique() -> String {
    format!(
        "{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos()
    )
}

fn source(dir: &Path, f: &Function) -> Result<PathBuf, String> {
    let name = Path::new(&f.c_file);
    if !f.decompiled
        || name.file_name() != Some(name.as_os_str())
        || name.extension().is_none_or(|x| x != "c")
    {
        return Err("No editable C file for this function.".into());
    }
    let path = dir.join("export/decompiled").join(name);
    if !path
        .canonicalize()
        .map_err(|e| e.to_string())?
        .starts_with(dir.canonicalize().map_err(|e| e.to_string())?)
    {
        return Err("Source file is outside this project.".into());
    }
    Ok(path)
}

fn save(path: &Path, previous: &str, draft: &str) -> std::io::Result<PathBuf> {
    if fs::read_to_string(path)? != previous {
        return Err(std::io::Error::other(
            "Source changed on disk. Copy your draft before reloading.",
        ));
    }
    let versions = path
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .join("edit-history");
    fs::create_dir_all(&versions)?;
    let id = unique();
    let backup = versions.join(format!(
        "{id}-{}",
        path.file_name().unwrap().to_string_lossy()
    ));
    fs::copy(path, &backup)?;
    let tmp = path.with_extension(format!("{id}.tmp"));
    fs::write(&tmp, draft)?;
    fs::rename(tmp, path)?;
    Ok(backup)
}

#[derive(Default)]
pub struct Comparison {
    original: Vec<String>,
    rebuilt: Vec<String>,
    rows: Vec<(Option<usize>, Option<usize>)>,
    warning: String,
}

fn instructions(text: &str) -> Vec<String> {
    text.lines()
        .filter_map(|l| {
            let (addr, body) = l.trim().split_once(':')?;
            u64::from_str_radix(addr.trim_start_matches("0x"), 16).ok()?;
            let s = body
                .split_whitespace()
                .collect::<Vec<_>>()
                .join(" ")
                .to_ascii_lowercase()
                .replace(", ", ",")
                .replace(",", ", ");
            (!s.is_empty()).then_some(s)
        })
        .collect()
}

fn opcode(s: &str) -> &str {
    s.split_whitespace().next().unwrap_or("")
}

// Prefer complete instruction matches over repeated opcodes. Bound the matrix for unusually large functions.
fn align(a: &[String], b: &[String]) -> Vec<(Option<usize>, Option<usize>)> {
    let (n, m) = (a.len(), b.len());
    if n.saturating_mul(m) > 1_000_000 || n.max(m) > 8192 {
        return (0..n.max(m))
            .map(|i| ((i < n).then_some(i), (i < m).then_some(i)))
            .collect();
    }
    let mut lengths = vec![0u16; (n + 1) * (m + 1)];
    let k = |i: usize, j: usize| i * (m + 1) + j;
    let score = |i: usize, j: usize| {
        if a[i] == b[j] {
            6
        } else if opcode(&a[i]) == opcode(&b[j]) {
            match (a[i].rsplit_once(", "), b[j].rsplit_once(", ")) {
                (Some((_, x)), Some((_, y))) if x == y => 3,
                _ => 1,
            }
        } else {
            0
        }
    };
    for i in (0..n).rev() {
        for j in (0..m).rev() {
            lengths[k(i, j)] = (score(i, j) + lengths[k(i + 1, j + 1)])
                .max(lengths[k(i + 1, j)])
                .max(lengths[k(i, j + 1)]);
        }
    }
    let (mut i, mut j) = (0, 0);
    let mut rows = vec![];
    while i < n || j < m {
        if i < n
            && j < m
            && score(i, j) > 0
            && lengths[k(i, j)] == score(i, j) + lengths[k(i + 1, j + 1)]
        {
            rows.push((Some(i), Some(j)));
            i += 1;
            j += 1;
        } else if j == m || (i < n && lengths[k(i + 1, j)] >= lengths[k(i, j + 1)]) {
            rows.push((Some(i), None));
            i += 1;
        } else {
            rows.push((None, Some(j)));
            j += 1;
        }
    }
    rows
}

fn tool(cmd: &mut Command) -> Result<String, String> {
    let out = cmd.output().map_err(|e| {
        format!(
            "Could not run {} ({e})",
            cmd.get_program().to_string_lossy()
        )
    })?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).into_owned());
    }
    Ok(String::from_utf8_lossy(&out.stdout).into_owned())
}

enum Output {
    Formatted(String),
    Checked(Comparison),
}
fn run(dir: &Path, text: &str, asm: &str, format: bool) -> Result<Output, String> {
    let tmp = std::env::temp_dir().join(format!("xbox-preview-{}", unique()));
    fs::create_dir(&tmp).map_err(|e| e.to_string())?;
    let result = (|| {
        if format {
            let file = tmp.join("draft.c");
            fs::write(&file, text).map_err(|e| e.to_string())?;
            return tool(crate::plat::cmd("clang-format")
                .arg("--style={BasedOnStyle: LLVM, BreakBeforeBraces: Allman, AllowShortFunctionsOnASingleLine: None, SortIncludes: Never, ColumnLimit: 100}")
                .arg(file)).map(Output::Formatted);
        }
        let obj = crate::builder::preview_c(dir, text, &tmp)?;
        let mut comp = Comparison {
            original: instructions(asm),
            ..Default::default()
        };
        match tool(
            crate::plat::cmd("llvm-objdump")
                .args([
                    "-d",
                    "--section=.text",
                    "--no-show-raw-insn",
                    "--x86-asm-syntax=intel",
                ])
                .arg(obj),
        ) {
            Ok(s) => comp.rebuilt = instructions(&s),
            Err(e) => comp.warning = e,
        }
        if comp.warning.is_empty() && (comp.original.is_empty() || comp.rebuilt.is_empty()) {
            comp.warning =
                "One listing has no instructions. Check the export and function body.".into();
        }
        comp.rows = align(&comp.original, &comp.rebuilt);
        Ok(Output::Checked(comp))
    })();
    let _ = fs::remove_dir_all(tmp);
    result
}

pub fn check(p: &Project, f: &Function) -> Result<String, String> {
    let c = fs::read_to_string(source(&p.dir, f)?).map_err(|e| e.to_string())?;
    let Output::Checked(v) = run(&p.dir, &c, &p.asm_of(f), false)? else {
        unreachable!()
    };
    let mut s = format!(
        "{}  |  Xbox {} instructions  |  rebuilt {} instructions\n{}\n",
        f.name,
        v.original.len(),
        v.rebuilt.len(),
        v.warning
    );
    for (i, j) in v.rows {
        s.push_str(&format!(
            "{:<50} | {}\n",
            i.map(|i| v.original[i].as_str()).unwrap_or(""),
            j.map(|j| v.rebuilt[j].as_str()).unwrap_or("")
        ));
    }
    Ok(s)
}

#[derive(Default)]
pub struct Draft {
    disk: String,
    text: String,
    status: String,
    error: String,
    result: Option<Comparison>,
    pending: Option<Receiver<Result<Output, String>>>,
    compare: bool,
}

impl Draft {
    pub fn dirty(&self) -> bool {
        self.text != self.disk
    }
    pub fn running(&self) -> bool {
        self.pending.is_some()
    }
}
fn comparison(ui: &mut Ui, c: &Comparison) {
    let green = Color32::from_rgb(117, 238, 148);
    let amber = Color32::from_rgb(251, 192, 112);
    if !c.warning.is_empty() {
        ui.colored_label(amber, &c.warning);
    }
    let width = (ui.available_width() - 12.) * 0.5;
    ui.horizontal(|ui| {
        for (title, n) in [("Xbox", c.original.len()), ("Rebuilt C", c.rebuilt.len())] {
            ui.add_sized(
                [width, 24.],
                egui::Label::new(RichText::new(format!("{title}   ·   {n} instructions")).strong()),
            );
        }
    });
    ui.weak(
        if c.original.len().saturating_mul(c.rebuilt.len()) > 1_000_000
            || c.original.len().max(c.rebuilt.len()) > 8192
        {
            "Large function shown in listing order. Addresses and relocations may differ."
        } else {
            "Aligned by opcode. Matching lines do not prove equivalent behavior."
        },
    );
    ui.spacing_mut().item_spacing.y = 2.;
    egui::ScrollArea::vertical()
        .id_salt("instructions")
        .show_rows(ui, 21., c.rows.len(), |ui, range| {
            for row in range {
                let (i, j) = c.rows[row];
                let l = i.map(|x| c.original[x].as_str()).unwrap_or("");
                let r = j.map(|x| c.rebuilt[x].as_str()).unwrap_or("");
                let (rect, _) = ui.allocate_exact_size(
                    egui::vec2(ui.available_width(), 21.),
                    egui::Sense::hover(),
                );
                for (col, (s, tint)) in [(l, amber), (r, green)].into_iter().enumerate() {
                    let origin = rect.min + egui::vec2(col as f32 * (width + 12.), 0.);
                    let cell = egui::Rect::from_min_size(origin, egui::vec2(width, 21.));
                    let bg = if !s.is_empty() && l != r {
                        tint.gamma_multiply(0.08)
                    } else {
                        Color32::from_rgb(20, 24, 31)
                    };
                    ui.painter().rect_filled(cell, 3., bg);
                    let color = if l == r {
                        ui.visuals().text_color()
                    } else {
                        tint
                    };
                    ui.painter()
                        .with_clip_rect(ui.clip_rect().intersect(cell))
                        .text(
                            origin + egui::vec2(8., 10.5),
                            egui::Align2::LEFT_CENTER,
                            s,
                            egui::FontId::monospace(13.),
                            color,
                        );
                    if !s.is_empty() {
                        ui.interact(cell, ui.id().with((row, col)), egui::Sense::hover())
                            .on_hover_text(s);
                    }
                }
            }
        });
}

pub fn panel(
    ui: &mut Ui,
    p: &Project,
    f: &Function,
    drafts: &mut std::collections::HashMap<PathBuf, Draft>,
    busy: bool,
    previous_error: Option<&str>,
) -> bool {
    let path = match source(&p.dir, f) {
        Ok(v) => v,
        Err(e) => {
            ui.label(e);
            return false;
        }
    };
    let fresh = !drafts.contains_key(&path);
    if fresh {
        let Ok(text) = fs::read_to_string(&path) else {
            ui.label("Could not read exported C.");
            return false;
        };
        drafts.insert(
            path.clone(),
            Draft {
                disk: text.clone(),
                text,
                ..Default::default()
            },
        );
    }
    let d = drafts.get_mut(&path).unwrap();
    let mut saved = false;
    if let Some(rx) = &d.pending {
        use std::sync::mpsc::TryRecvError;
        let result = match rx.try_recv() {
            Ok(r) => Some(r),
            Err(TryRecvError::Disconnected) => Some(Err("Compiler worker stopped.".into())),
            Err(TryRecvError::Empty) => {
                ui.ctx()
                    .request_repaint_after(std::time::Duration::from_millis(80));
                None
            }
        };
        if let Some(r) = result {
            d.pending = None;
            match r {
                Ok(Output::Formatted(s)) => {
                    d.text = s;
                    d.status = "Formatted draft".into();
                }
                Ok(Output::Checked(v)) => {
                    d.result = Some(v);
                    d.compare = true;
                    d.status = "Compiled · 32-bit x86".into();
                }
                Err(e) => d.error = e,
            }
        }
    }
    let ready = d.pending.is_none() && !busy;
    let changed = d.text != d.disk;
    let green = Color32::from_rgb(124, 237, 148);
    ui.add_space(5.);
    ui.horizontal_wrapped(|ui| {
        let auto = fresh
            && ready
            && std::env::var_os("XBOXSTUDIO_SHOT").is_some()
            && std::env::var("XBOXSTUDIO_TAB").as_deref() == Ok("compare");
        let mut action = auto.then_some(false);
        if ui
            .add_enabled(
                ready,
                egui::Button::new(
                    RichText::new("Compile & compare")
                        .strong()
                        .color(Color32::BLACK),
                )
                .fill(green),
            )
            .clicked()
        {
            action = Some(false);
        }
        if ui
            .add_enabled(ready, egui::Button::new("Format C"))
            .on_hover_text("Apply clang-format to this draft")
            .clicked()
        {
            action = Some(true);
        }
        if ui
            .add_enabled(ready && changed, egui::Button::new("Save C"))
            .on_hover_text("Update the exported C and keep the previous version in edit-history")
            .clicked()
        {
            match save(&path, &d.disk, &d.text) {
                Ok(_) => {
                    d.disk = d.text.clone();
                    saved = true;
                    d.status = "Saved · Rebuild C to update the library".into();
                }
                Err(e) => d.error = e.to_string(),
            }
        }
        if ui
            .add_enabled(ready && changed, egui::Button::new("Undo edits"))
            .on_hover_text("Return to the last saved C")
            .clicked()
        {
            if let Ok(current) = fs::read_to_string(&path) {
                d.disk = current;
            }
            d.text = d.disk.clone();
            d.status.clear();
            d.result = None;
            d.error.clear();
            d.compare = false;
        }
        if let Some(format) = action {
            let (tx, rx) = channel();
            let (dir, text, asm) = (p.dir.clone(), d.text.clone(), p.asm_of(f));
            d.pending = Some(rx);
            d.status.clear();
            d.error.clear();
            d.result = None;
            d.compare = false;
            std::thread::spawn(move || {
                let _ = tx.send(run(&dir, &text, &asm, format));
            });
        }
        if d.pending.is_some() {
            ui.spinner();
        }
    });
    ui.horizontal_wrapped(|ui| {
        if d.result.is_some() {
            ui.selectable_value(&mut d.compare, false, "Editor");
            ui.selectable_value(&mut d.compare, true, "x86 comparison");
        }
        if d.text != d.disk {
            ui.colored_label(Color32::GOLD, "Unsaved draft");
        }
        if !d.status.is_empty() {
            ui.colored_label(green, &d.status);
        } else if d.pending.is_none() && d.error.is_empty() {
            ui.weak("Test edits locally before saving.");
        }
    });
    let error = if !d.error.is_empty() {
        Some(d.error.as_str())
    } else if d.result.is_none() && d.status.is_empty() {
        previous_error
    } else {
        None
    };
    if let Some(e) = error {
        egui::ScrollArea::vertical()
            .id_salt("draft-errors")
            .max_height(95.)
            .show(ui, |ui| {
                ui.label(
                    RichText::new(e)
                        .monospace()
                        .size(12.)
                        .color(Color32::LIGHT_RED),
                );
            });
    }
    ui.separator();
    if let Some(c) = d.result.as_ref().filter(|_| d.compare) {
        comparison(ui, c);
    } else {
        egui::ScrollArea::both()
            .id_salt(("draft-scroll", &path))
            .show(ui, |ui| {
                if ui
                    .add_enabled(
                        d.pending.is_none(),
                        egui::TextEdit::multiline(&mut d.text)
                            .id_salt(("draft", &path))
                            .code_editor()
                            .desired_width(f32::INFINITY)
                            .desired_rows(30),
                    )
                    .changed()
                {
                    d.status.clear();
                    d.error.clear();
                    d.result = None;
                }
            });
    }
    saved
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn compares_immediates_before_generic_mov() {
        let a = instructions("0x00011000: MOV EAX,0x2a\n0x00011005: ret");
        let b = instructions("0: mov ebp, esp\n2: mov eax, 0x2a\n7: ret");
        assert_eq!(
            align(&a, &b),
            vec![(None, Some(0)), (Some(0), Some(1)), (Some(1), Some(2))]
        );
        assert_eq!(align(&a, &[]).len(), 2);
    }
    #[test]
    fn preserve_previous_and_detect_external_change() {
        let base = std::env::temp_dir().join(unique());
        let dir = base.join("export/decompiled");
        fs::create_dir_all(&dir).unwrap();
        let file = dir.join("test.c");
        fs::write(&file, "one").unwrap();
        let backup = save(&file, "one", "two").unwrap();
        assert_eq!(fs::read_to_string(backup).unwrap(), "one");
        assert!(save(&file, "one", "three").is_err());
        assert_eq!(fs::read_to_string(&file).unwrap(), "two");
        fs::remove_dir_all(base).unwrap();
    }
}
