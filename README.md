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
- **Play**: runs the game on Xbox Studio's own native runtime (`runtime/`, no emulator) for a time you choose or until you stop it,
  then shows how far it got: kernel functions used, files opened, threads, GPU commands sent, where the code
  spends its time (named after the decompiled functions), and the last things it did. See *Native runtime* below.
- **Decompile & Build** (one button):
  1. Turns the XBE into a standard PE (`game.exe`).
  2. Gives it an import table for `xboxkrnl.exe`, so Ghidra names every kernel call
     (`NtCreateFile`, `KeSetEvent`, …).
  3. Runs Ghidra headless and exports every function as C and as assembly.
  4. Compiles each function as 32-bit C with GCC, to show how much already builds.
- **Code**: a searchable function list, with syntax-highlighted C and assembly views, each function's
  details, Copy and Save, and your own notes per function (saved in the project). **C to C++** and
  **C to Rust** convert the function you are looking at, as the Build tab does for the whole game: C++
  checked with g++, Rust translated by c2rust from the C clang accepts. The first conversion in a project
  prepares the whole game's header (one to a few minutes, by the size of the game); after that each function takes under a second.
- **Code → Recompile**: edit a function's C, compile just that function, and compare the new x86 instructions with
  the original ones side by side. Saving keeps the previous version in the project's `edit-history` folder. Build the C once first.
  Formatting needs `clang-format` and the comparison needs `llvm-objdump`.
  From a terminal: `--compare <project> <function name or address>`.
- **Build**: three tabs, one per language:
  - **C**: every function compiled as 32-bit C with GCC (for Corvette, 96% of functions compile);
  - **C++**: a C++ project with CMake (`export/cpp`), built with g++ (86%);
  - **Rust**: the C is checked with clang and translated by [c2rust](https://github.com/immunant/c2rust)
    into a Cargo project (`export/rust`). Files rustc rejects are set aside until the crate compiles on stable Rust.
  Each tab lists the functions that don't build yet, with their errors.
  Building again only compiles the functions that changed.
- **Decompile again** keeps the previous export in a `previous-…` folder inside the project.
- **Disc Files**: every file on the disc or in the game folder; extract all of them or a selection.
- **Hex Inspector**: the XBE byte by byte; jump to any section, file offset or memory address.
- **Strings & Symbols**: everything Ghidra found, searchable; click a symbol to open its code.
- **Ghidra Pipeline**: the steps of a run, the current one highlighted, and the full log.

## Requirements

- Ghidra 11 or later (set its folder in Settings; it is detected automatically when possible)
- GCC with 32-bit support (`gcc -m32`, `g++ -m32`) for the Build step and for Play
  (Arch: `lib32-glibc lib32-gcc-libs`; Debian/Ubuntu: `gcc-multilib`; Fedora: `glibc-devel.i686 libgcc.i686`)
- For Rust: clang, c2rust (`cargo install --git https://github.com/immunant/c2rust c2rust`) and Rust stable

## Windows

Download `Xbox-Decomp-Studio-Windows.zip` from [Releases](../../releases), unzip it and run `Xbox Studio.exe`.
You also need [Ghidra](https://github.com/NationalSecurityAgency/ghidra/releases) and a [JDK 25 or newer](https://adoptium.net) (tick "Set JAVA_HOME" in its installer). Unpack Ghidra to `C:\` or your Downloads or Documents folder and the studio finds it.

- **Works on Windows:** the library, decompiling with Ghidra, the code, disc files, hex and strings pages. The Build page needs compilers (see above).
- **Linux only for now:** **Play**: the runtime uses Linux's own system calls.

The Windows version was tested with Wine, not yet on a real Windows PC. Please report problems under Issues.

On Linux: download `Xbox-Decomp-Studio-x86_64.AppImage`, make it executable and run it.

## Command line

```
xbox-studio --info <game folder | .iso | .xbe>
xbox-studio --to-pe <game> out.exe
xbox-studio --decompile <game> [project dir]
xbox-studio --build <project dir> [c|cpp|rust]
xbox-studio --convert <project dir> <function> cpp|rust
xbox-studio --play <game> [seconds]
xbox-studio --names <game>        # download the known community map for the game
xbox-studio --xdk-names <game>    # find the XDK library functions by their signatures
```

## Names from community projects

Recompilation projects for some games publish a map of the game's executable (where its Direct3D,
DirectSound, XInput, movie and game functions are). For a game the studio knows a map of, the Game
page's **Get names** button (or `--names <game>`) downloads it, checks it describes the same
executable (title ID and entry point), and keeps it in `~/.local/share/xbox-studio/symbols/`.
The names then replace Ghidra's `FUN_xxxxxxxx` in the function list and the decompiled C, and name
Play's hot spots. Maps known so far, both MIT-licensed, by TGP482:
[BLACK-XBERecomp](https://github.com/TGP482/BLACK-XBERecomp) (Black) and
[007FRWL-XBERecomp](https://github.com/TGP482/007FRWL-XBERecomp) (007: From Russia With Love).
The studio doesn't ship their data; it downloads it on request. Your own maps can go in the same folder
(`<title ID>.toml` in XboxXBE-Recomp's `game.toml` form, or `.txt` lines `0xADDR name`). The card
also links other projects for the game (Halo's decompilations, the Android ports, JSRF's and Forza's
recompilations) whose licences don't allow using their data here.

**Library names for any game.** For games built with XDK 4831 or 5849 the card also has **Find
library names** (`--xdk-names <game>`): it finds the game's Direct3D, DirectSound, XAPI, XInput, XNet,
Bink and C library functions (and Direct3D's device and state tables) by signatures, in a few
seconds and without a map made for that game. The signatures (`xdk/`) and the scan (`src/xdksig.rs`,
a Rust port of `xbe_symbols`) come from TGP482's [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp)
SDK (MIT); they hold lengths and hashes of the library functions with addresses masked, never library
code. Checked against the hand-made maps: 007 gets 195 of its map's 203 library names, all at the same
addresses; Black gets 84, also all matching (its Direct3D is the link-time optimised build, which
the SDK finds by constants, not ported here). Army Men, Close Combat and Forza get 190-205 each.
Names from a map or your own file win over these.

## Source files from asserts

Many games keep their asserts' `__FILE__` strings even in retail builds (Forza Motorsport keeps 95,
007: From Russia With Love and Army Men some). A function that names a source file came from it,
and a run of functions between two from the same `.c`/`.cpp` file in one section came from it too,
since the linker keeps each object file's code together. When a decompiled project is opened, the
studio works this out once (`export/source_files.json`, or `--sources <project>`). The Code page
then shows each function's file and finds functions by file name. On Forza, 658 functions land in 65
files. The idea comes from [xboxrecomp](https://github.com/sp00nznet/xboxrecomp)'s debug-symbol
tool (MIT); the implementation is the studio's own.

## Native runtime

The Xbox has a Pentium III, so its game code is ordinary 32-bit x86. The runtime (`runtime/*.c`, written for this
project; where it follows xemu's code the file says so, see License) runs that code directly on your PC instead of emulating a CPU:

- **Loader**: maps the XBE at its own address (0x10000 and up) in a 32-bit Linux process, sets up TLS and
  each thread's processor block (`fs`), and points the game's kernel imports at our functions.
- **Kernel**: our own versions of about 210 `xboxkrnl.exe` functions: memory (the console's 64 MB by page:
  contiguous memory in the exact address ranges some games ask for, and virtual memory and the pool
  backed by the same pages, so physical addresses are real and a game gets no more memory than it
  would on the console), threads, events, semaphores, timers and DPCs,
  user APCs (I/O completion routines), critical sections, files, devices, strings, settings, and the
  SHA-1/HMAC/RC4 helpers (written from the public specs). Console key exports are all zeros.
- **One CPU**: like the Xbox, only one game thread runs at a time (5 ms time slices; waits hand the CPU
  over), so a game's threads never race in ways the console never allowed. A slice that ends while the
  thread is in the runtime's own code (a kernel call, an emulated instruction) is given up on the way
  back to the game, so a game polling the clock in a loop can't keep the CPU from its interrupts.
- **Time stamp counter**: games read `rdtsc` and take it to count at the Xbox's 733 MHz. Game threads
  have it trap and get the same 733 MHz count `KeQueryPerformanceCounter` gives (`XR_HOST_TSC=1`
  leaves the PC's own counter, which runs several times faster).
- **Drives**: `D:` is the game folder or its `.iso` (read in place); `E:`, `T:`, `U:`, `Z:` are folders under
  `~/.local/share/xbox-studio/saves/<title ID>`.
- **GPU stand-in** (`gpu.c`): runs the game's command buffer (jumps, calls, returns), finds DMA objects in
  instance memory, releases semaphores and fences, writes visibility-test reports, handles software
  methods (and, for Direct3D builds whose software methods are off, runs push-buffer callbacks on the
  DPC thread), clears the screen, raises 60 Hz vertical blank interrupts and calls the game's GPU interrupt
  handler. Triangles are drawn by `nv2a.c` (below). The last finished frame is saved and shown on the Play card.
- **Audio processor** (`apu.c`): the AC97 codec reports ready and the DSPs' command mailbox is answered,
  so DirectSound starts. The voice processor's commands are decoded into per-voice records as on the
  hardware; stream voices play through their scatter lists in real time and notify the driver as each
  list finishes (movies pace themselves on this). As in xemu, a voice turned on goes onto its voice
  list, a voice turned off has its notifier marked done, and a voice that stopped is reported "idle"
  once through the front end's trap (`XR_APU_LISTWALK=1` finds idle voices by walking the lists every
  frame, as xemu does).
- **Sound**: every voice is mixed at 48 kHz at its own pitch and volumes: 8/16/24/32-bit PCM and Xbox
  ADPCM, mono or stereo, from stream segments or from buffers (through the scatter-gather table),
  looping or playing to the end. The speaker mix bins (front, centre, back) go to stereo and play through
  the desktop's sound server (`pw-cat`, `pacat` or `aplay`). The effects DSPs (reverb and the like) are
  not emulated yet. Halo's menu music, Army Men's movie sound, and 007, Corvette and Close Combat's
  sounds play. Settings → Play volume sets the volume (0: silent).
- **Video overlay**: movie frames queued on the overlay are taken at vertical blank, and the TV field
  (odd/even) is reported, which movie players wait on.
- **Port I/O and privileged instructions** (`out`, `wbinvd`, …) are acted out; device registers whose
  bits clear when written with 1 behave that way.

- **Drawing (NV2A 3D engine, `runtime/nv2a.c`)**: vertex arrays and immediate vertices, an
  interpreter for vertex programs (and the fixed-function composite matrix), near-plane clipping,
  perspective-correct attributes; textures (swizzled, linear, DXT1/3/5, palettized, YUV, 8/16/32-bit)
  with bilinear filtering; the register combiners (general stages and the final combiner); alpha
  test, blending, colour mask; a 16/24-bit depth buffer; 16-bit (R5G6B5, X1R5G5B5), 32-bit,
  swizzled and anti-aliased render targets. Triangles are queued and drawn by up to 8 threads.
- **Cache drives**: delete-on-close, rename, and FATX-like overwrite (a file overwritten and given a
  length again keeps its bytes) — JSRF's and Forza's cache copies depend on these.

- **2D objects**: the surface (0x62), image blit (0x9F) and memory copy (0x39) objects keep their own
  state, so their DMA contexts no longer replace the 3D engine's.
- **Asynchronous reads past the end of a file** fail at once, as on NT (no status, event or APC);
  Forza's and JSRF's loaders rely on it.

- **Controller (`runtime/usb.c`)**: the first USB host controller (OHCI, written from the public
  OHCI 1.0 specification: registers, the HCCA, endpoint and transfer descriptor lists, the done queue,
  IRQ 1) with an Xbox controller plugged into player 1's port: the controller's own hub, then the
  gamepad behind it (XID descriptors, capabilities, 20-byte input reports, rumble reports taken and
  ignored). Each game's own USB driver enumerates them as on the console. While a game plays, its
  window takes the keyboard as the gamepad — arrows d-pad, Enter Start, Backspace Back, Z/Space A,
  X B, C X, V Y, Q/E left/right trigger, 1/2 white/black, WASD left stick, IJKL right stick — and a
  joystick on `/dev/input/js*` (Xbox-style layout) works too.

Status (45-second runs): all 8 test games run without crashing, also six JSRFs at once. Halo shows its main menu (and with the gamepad goes on through profile, difficulty and into its first level's opening cutscene, drawn in 3D), Black its
title screen (Start takes it on through the hard disk check, the opening credits and the next
movie to its main menu, about 3 minutes in; that movie's scan lines are in the movie itself. With
`runtime/patches.c`, A or Start ends any of Black's films, and Settings' **Skip intro films** ends the
logo and intro films by themselves: the main menu comes up in about 23 seconds), 007 its legal screen, Close Combat its title background, JSRF its intro logos (and with the gamepad, past the anti-graffiti notice into its opening
cutscene in 3D, drawn with its cel-shading ramps; the colours may still be off), Army
Men its intro movie and loading screen, Forza its intro movie, Corvette its legal screens (its TDK
movie stays black; with the gamepad it goes through its menus, shows the car on the colour screen,
and races). Corvette's TDK movie needs looking at. Halo, Army Men, 007, Corvette and Close Combat make sound. Next: getting into
menus and 3D scenes, then the effects DSPs.

Debugging aids (environment variables for `runtime/`): `XR_PROBE=addr,…` logs registers each time the
game reaches an address (`XR_PROBE_SKIP=n` skips the first n), `XR_TRACE_IO=n` logs file opens, reads
and writes, `XR_FIFO_TRACE=n` logs command-buffer jumps, `XR_TRACE_METHODS=n` logs GPU methods, `XR_TRACE_APU=n`
logs audio processor commands, `XR_AUDIO=0` turns sound off, `XR_VOLUME=0…1` sets its volume,
`XR_WAV=file.wav` records it, `XR_NO_DRAW=1` skips drawing, `XR_RASTER_THREADS=n` sets the drawing
threads, `XR_TRACE_VERTS=n` logs vertices, `XR_DUMP_VP=n` dumps vertex programs, `XR_TRACE_TEX=1` and
`XR_TRACE_COMB=1` log textures and combiner setups, `XR_TRACE_VERTS_SKIP=n` skips vertices before
logging, `XR_TRACE_2D=n` logs 2D object methods, `XR_TRACE_USB=n` logs USB registers and transfers,
`XR_TRACE_INPUT=1` logs each gamepad report, `XR_PRESS=start@26,a@30+0.5,…` presses buttons at those
seconds (held 0.15 s or `+seconds`), `XR_TRACE_PCI=1` logs PCI configuration accesses, `XR_STRICT_MEMORY=1` turns off overflow pages
(virtual memory past the console's 64 MB, used only when a game runs out), `XR_DUMP_RAW=addr:pitch:w:h:file.ppm` saves a buffer, `XR_TRACE_FLIPS=1` logs frames, `XR_TRACE_MEM=1` logs allocations, `XR_PEEK=addr[:off],…` prints game
memory at the end (`addr:off` follows a pointer), `XR_PROBE_STR=1` shows the text probe registers point
to, and the end of every run lists each thread with the kernel call it is in and the objects it waits
on. `XR_PROBE_AFTER=seconds`, `XR_PROBE_THREAD=n` and `XR_PROBE_STACK=1` limit probes to a time and a
thread and list likely callers; `XR_TRACE_EVENT=addr` logs who sets and waits on one event,
`XR_TRACE_TIMER=1` timers set, cancelled and fired, `XR_TRACE_WAIT=1` waits of 50 ms or more that
time out, `XR_TRACE_HOLD=1` a thread keeping the CPU from others for half a second,
`XR_TRACE_SLICE=n` every n-th time slice, and `XR_TRACE_FECTL=1` the audio front end's control
register and late audio interrupts. For drawing: `XR_SNAP_EVERY=n` keeps every n-th saved frame
(`<frame>.NNN.ppm`) to see a game's progress, `XR_SHOW_REG=n` draws one combiner register instead of
the result (4 diffuse, 5 specular, 8–11 textures, 12 spare 0), `XR_SKIP_DRAW=shader:src:dst` (hex, `*`
for any) leaves out draws with that texture shader and blend, and `XR_TRACE_DIFFUSE=n` logs every
n-th triangle's vertex colours and setup.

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

GPL-2.0-only. See [LICENSE](LICENSE). Copyright (c) 2026 RAZIELGOD777 and the authors credited below.

Up to version 3289b21 the studio was MIT; from then on it is GPL-2.0, so it can take code from the
Xbox emulator xemu (https://github.com/xemu-project/xemu, GPL-2, parts LGPL-2.1-or-later). Where the
runtime follows xemu's code, the file says which xemu file and whose copyright:

- `runtime/apu.c`: voice lists, idle-voice traps and voice-off notifiers, after xemu's
  `hw/xbox/mcpx/apu/vp/vp.c` (LGPL-2.1-or-later; (c) 2012 espes, 2018-2019 Jannik Vogel,
  2019-2025 Matt Borgerson).

From TGP482's MIT-licensed projects (Copyright (c) 2026 TGP482; MIT licence text in
`xdk/LICENSE-XboxXBE-Recomp`):

- `xdk/4831/signatures.toml`, `xdk/5849/signatures.toml` and the scan in `src/xdksig.rs`, from
  [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp) (`tools/symbols/main.cpp`).
- `runtime/patches.c`: Black's film-player addresses (the game, player and film records, the end
  flag) from [BLACK-XBERecomp](https://github.com/TGP482/BLACK-XBERecomp) (`src/game/layout.h`,
  `src/game/hooks.cpp` SkipVideo).
