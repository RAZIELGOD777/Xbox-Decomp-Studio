#![cfg_attr(windows, windows_subsystem = "windows")]
mod plat;
mod workbench;
mod builder;
mod config;
mod ghidra;
mod kernel;
mod play;
mod project;
mod rust;
mod sources;
mod symbols;
mod syntax;
mod ui;
mod xbe;
mod xdksig;
mod xiso;

use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;

fn arg_after(args: &[String], flag: &str) -> Option<(usize, PathBuf)> {
    args.iter().position(|a| a == flag).map(|i| (i, PathBuf::from(args.get(i + 1).cloned().unwrap_or_default())))
}

fn main() -> eframe::Result<()> {
    plat::attach_console();
    let args: Vec<String> = std::env::args().collect();
    // --compare <project> <function name or hex address>
    if let Some((i, dir)) = arg_after(&args, "--compare") {
        let p = project::Project::load(&dir);
        let key = args.get(i + 2).map(String::as_str).unwrap_or("");
        let addr = u32::from_str_radix(key.trim_start_matches("0x"),16).ok();
        let f = p.functions.iter().find(|f| f.name == key || (addr.is_some() &&
            u32::from_str_radix(f.address.trim_start_matches("0x"),16).ok() == addr));
        match f.ok_or_else(|| "Select a function name or hexadecimal address".to_owned())
               .and_then(|f|workbench::check(&p,f)) {
            Ok(s) => {print!("{s}"); return Ok(());}
            Err(e) => {eprintln!("{e}");std::process::exit(1);}
        }
    }
    // --info <game>: what the studio reads from a game (folder, .iso or .xbe)
    if let Some((_, g)) = arg_after(&args, "--info") {
        match project::Game::load(&g) {
            Ok(game) => {
                let x = &game.info;
                println!("{} | {} | region {} | {} | XDK {} | entry 0x{:X} | {} sections | {} kernel imports | title image {}",
                    x.title, x.title_id_text(), x.region_text(), x.kind, x.xdk(), x.entry, x.sections.len(), x.kernel_imports.len(),
                    game.image.as_ref().map(|i| format!("{}x{}", i.0, i.1)).unwrap_or("none".into()));
                std::process::exit(0)
            }
            Err(e) => { eprintln!("{}: {}", g.display(), e); std::process::exit(1) }
        }
    }
    // --names <game>: fetch the community map of names for the game's executable, if one is known
    if let Some((_, g)) = arg_after(&args, "--names") {
        let game = match project::Game::load(&g) { Ok(x) => x, Err(e) => { eprintln!("{}: {}", g.display(), e); std::process::exit(1) } };
        let (t, e) = (game.info.title_id, game.info.entry);
        for (id, repo, what) in symbols::LINKS { if *id == t { println!("also: https://github.com/{repo} ({what})"); } }
        match symbols::fetch(t, e) {
            Ok(n) => { println!("{} names for {} from {}", n, game.info.title, symbols::source(t).unwrap_or_default()); std::process::exit(0) }
            Err(err) => { eprintln!("{}: {err}", game.info.title); std::process::exit(1) }
        }
    }
    // --xdk-names <game>: find the XDK library functions with the studio's signatures
    if let Some((_, g)) = arg_after(&args, "--xdk-names") {
        let t0 = std::time::Instant::now();
        match symbols::scan_xdk(&g) {
            Ok((f, d, w, b)) => { println!("XDK {b}: found {f} functions and {d} data of {w} library names in {:.1} s, saved to {}",
                t0.elapsed().as_secs_f32(), symbols::dir().display()); std::process::exit(0) }
            Err(e) => { eprintln!("{}: {e}", g.display()); std::process::exit(1) }
        }
    }
    // --sources <project>: which source file each function came from (asserts' file names)
    if let Some((_, d)) = arg_after(&args, "--sources") {
        let p = project::Project::load(&d);
        match sources::compute(&d, &p.functions, &p.sections()) {
            Ok(s) => {
                let direct = s.values().filter(|v| v.1).count();
                let mut files: Vec<&String> = s.values().map(|v| &v.0).collect();
                files.sort(); files.dedup();
                println!("{} of {} functions placed in {} source files ({} name their file, {} lie between two that do)",
                         s.len(), p.functions.len(), files.len(), direct, s.len() - direct);
                std::process::exit(0)
            }
            Err(e) => { eprintln!("{e}"); std::process::exit(1) }
        }
    }
    // --to-pe <game> <out.exe>: the PE file Ghidra gets
    if let Some((i, g)) = arg_after(&args, "--to-pe") {
        let out = PathBuf::from(args.get(i + 2).cloned().unwrap_or("game.exe".into()));
        let r = xiso::read_game_xbe(&g).and_then(xbe::Xbe::parse).and_then(|x| x.to_pe());
        match r {
            Ok(pe) => { std::fs::write(&out, &pe).unwrap(); println!("{} ({} KB)", out.display(), pe.len() / 1024); std::process::exit(0) }
            Err(e) => { eprintln!("{}", e); std::process::exit(1) }
        }
    }
    // --decompile <game> [project dir]: the whole Decompile step without the window
    if let Some((i, g)) = arg_after(&args, "--decompile") {
        let s = config::Settings::load();
        let game = project::Game::load(&g).unwrap_or_else(|e| { eprintln!("{}", e); std::process::exit(1) });
        let dir = args.get(i + 2).map(PathBuf::from).unwrap_or_else(|| game.project_dir(&s.projects_dir));
        let (tx, rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            for ev in rx {
                match ev {
                    ghidra::Event::Log(m) => if m.contains("XBOX_STUDIO") || m.contains("ERROR") { println!("{}", m) },
                    ghidra::Event::Stage(m, f) => println!("[{:3.0}%] {}", f * 100.0, m),
                    ghidra::Event::Done(_) => {}
                }
            }
        });
        match ghidra::decompile(&g, &dir, &s, &tx, Arc::new(AtomicBool::new(false))) {
            Ok(p) => { println!("project: {}", p.display()); std::process::exit(0) }
            Err(e) => { eprintln!("{}", e); std::process::exit(1) }
        }
    }
    // --build <project dir> [c|cpp|rust]: compile the decompiled code (the Build page without the window)
    if let Some((i, dir)) = arg_after(&args, "--build") {
        let (tx, rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || { for ev in rx { if let builder::BuildEvent::Log(m) = ev { println!("{}", m) } } });
        let lang = args.get(i + 2).map(|s| s.as_str()).unwrap_or("c");
        if lang == "rust" {
            match rust::to_rust(&dir, &tx, Arc::new(AtomicBool::new(false))) {
                Ok(r) => { println!("{} of {} functions translated; {} Rust files in {}", r.translated, r.total, r.rs_files, r.dir.display()); std::process::exit(0) }
                Err(e) => { eprintln!("{}", e); std::process::exit(1) }
            }
        }
        let lang = if lang == "cpp" || lang == "c++" { builder::Lang::Cpp } else { builder::Lang::C };
        match builder::build_lang(&dir, lang, &tx, Arc::new(AtomicBool::new(false))) {
            Ok(r) => {
                println!("{} of {} functions compile; {} failed; {:.0} s", r.ok, r.total, r.failed.len(), r.seconds);
                std::process::exit(0)
            }
            Err(e) => { eprintln!("{}", e); std::process::exit(1) }
        }
    }

    // --convert <project dir> <function> cpp|rust: one function's C as C++ or Rust, printed
    if let Some((i, dir)) = arg_after(&args, "--convert") {
        let name = args.get(i + 2).cloned().unwrap_or_default();
        let to = args.get(i + 3).map(|s| s.as_str()).unwrap_or("cpp");
        let r = if to == "rust" {
            rust::rust_one(&dir, &name)
        } else {
            builder::convert_one(&dir, builder::Lang::Cpp, &name).map(|o| match o.error {
                None => o.code,
                Some(e) => { eprintln!("g++ does not compile it yet:\n{}", e.trim()); o.code }
            })
        };
        match r {
            Ok(t) => { print!("{}", t); std::process::exit(0) }
            Err(e) => { eprintln!("{}", e); std::process::exit(1) }
        }
    }

    // --play <game> [seconds]: run the game on the native runtime and print its report
    if let Some((i, g)) = arg_after(&args, "--play") {
        let s = config::Settings::load();
        let game = project::Game::load(&g).unwrap_or_else(|e| { eprintln!("{}", e); std::process::exit(1) });
        let secs = args.get(i + 2).and_then(|x| x.parse().ok()).unwrap_or(20);
        let xbe = xiso::read_game_xbe(&g).unwrap_or_else(|e| { eprintln!("{}", e); std::process::exit(1) });
        let pd = game.project_dir(&s.projects_dir);
        let pd = project::Project::exported(&pd).then_some(pd);
        match play::play(&g, &xbe, game.info.title_id, secs, pd.as_deref(), s.play_volume, Arc::new(AtomicBool::new(false)), Default::default(), |m| println!("{m}")) {
            Ok(r) => {
                println!("{} — {}", game.info.title, r.headline());
                if r.status == "crashed" { println!("  {}", r.detail); }
                println!("  {} kernel functions used ({} calls), {} files opened, {} threads, {} bytes of GPU commands",
                    r.kernel_calls.len(), r.kernel_calls_total, r.files.iter().filter(|f| f.found).count(), r.threads, r.hardware.gpu_command_bytes);
                println!("  GPU: {} frames finished, {} screen clears, {} vblanks{}", r.hardware.frames, r.hardware.clears, r.hardware.vblanks,
                    if r.frame.is_some() { format!("; last frame saved to {}", r.log.with_file_name("frame.ppm").display()) } else { String::new() });
                let m = r.missing();
                if !m.is_empty() { println!("  not written yet: {}", m.join(", ")); }
                for h in r.hot.iter().take(5) { println!("  hot {} {:5.1}% {}", h.eip, h.share * 100.0, h.function); }
                println!("  log: {}", r.log.display());
                std::process::exit(0)
            }
            Err(e) => { eprintln!("{}", e); std::process::exit(1) }
        }
    }

    let opts = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("Xbox Studio")
            .with_app_id("xbox-studio")
            .with_inner_size([1360.0, 860.0])
            .with_min_inner_size([980.0, 640.0])
            .with_icon(std::sync::Arc::new(ui::icon())),
        ..Default::default()
    };
    eframe::run_native("Xbox Studio", opts, Box::new(|cc| Ok(Box::new(ui::App::new(cc)))))
}
