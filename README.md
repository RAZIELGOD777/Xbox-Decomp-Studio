# Xbox Studio

A desktop studio for decompiling **original Xbox** games into C with [Ghidra](https://ghidra-sre.org/).
It is written in Rust with egui.

![icon](assets/xbox-studio.png)

## What it does

- **Library**: finds your games and shows each one with its own title image (the XBE's `$$XTIMAGE`).
  It reads game folders containing `default.xbe`, `.iso` images (XDVDFS, read in place) and loose `.xbe` files.
  When a game exists both as a folder and as an ISO, it appears as one tile.
- **Game page**: shows the title, title ID, region, XDK version, sections, XDK libraries and the
  `xboxkrnl.exe` kernel calls the game imports, by name.
- **Decompile & Build** (one button):
  1. Turns the XBE into a standard PE (`game.exe`).
  2. Gives it an import table for `xboxkrnl.exe`, so Ghidra names every kernel call
     (`NtCreateFile`, `KeSetEvent`, …).
  3. Runs Ghidra headless and exports every function as C and as assembly.
  4. Compiles each function as 32-bit C with GCC, to show how much already builds.
- **Code**: a searchable function list, with syntax-highlighted C and assembly views, each function's
  details, Save .c, and your own notes per function (saved in the project).
- **Build**: three tabs, one per language:
  - **C**: every function compiled as 32-bit C with GCC (for Corvette, 96% of functions compile);
  - **C++**: a C++ project with CMake (`export/cpp`), built with g++ (86%);
  - **Rust**: the C is checked with clang and translated by [c2rust](https://github.com/immunant/c2rust)
    into a Cargo project (`export/rust`). Files rustc rejects are set aside until the crate compiles on stable Rust.
  Each tab lists the functions that don't build yet, with their errors.
- **Disc Files**: every file on the disc or in the game folder; extract all of them or a selection.
- **Hex Inspector**: the XBE byte by byte; jump to any section, file offset or memory address.
- **Strings & Symbols**: everything Ghidra found, searchable; click a symbol to open its code.
- **Ghidra Pipeline**: the steps of a run, the current one highlighted, and the full log.

## Requirements

- Ghidra 11 or later (set its folder in Settings; it is detected automatically when possible)
- GCC with 32-bit support (`gcc -m32`, `g++ -m32`) for the Build step
- For Rust: clang, c2rust (`cargo install --git https://github.com/immunant/c2rust c2rust`) and Rust stable

## Command line

```
xbox-studio --info <game folder | .iso | .xbe>
xbox-studio --to-pe <game> out.exe
xbox-studio --decompile <game> [project dir]
xbox-studio --build <project dir> [c|cpp|rust]
```

## Build

```
cargo build --release
./build_appimage.sh        # dist/XboxStudio-x86_64.AppImage
```

## Notes

- No game data, keys or Microsoft code are included. Bring your own legally dumped games.
- The kernel export names come from nxdk's `xboxkrnl.exe.def` (CC0-1.0).
- Xbox is a trademark of Microsoft. This project is not affiliated with Microsoft.

## License

MIT. See [LICENSE](LICENSE).
