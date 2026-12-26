# Development notes

## Debugging a crash

After a crash, `/data/switch-emu/logs/crash.log` on the PS4 lists the signal, the registers and a backtrace of
code addresses. These are addresses in the emulator's ELF. `scripts/package-eden.sh` keeps each
packaged version's ELF in the build volume as `/build/oelf/eden-cli-v<version>.elf`, so the
addresses can be turned into function names in the container:

```sh
docker/run.sh llvm-symbolizer-21 --demangle --obj=/build/oelf/eden-cli-v01.00.elf 0x1234560 0x1234abc
```

Use the version of the package that crashed. `crash.log` also names the crashing thread. When the app is started
again after a crash, the crashed run's trace is kept as `/data/switch-emu/logs/boot-trace.prev.log`.

The PS4 build logs only warnings and errors to `logs/emulator.log`. To log everything while
chasing a bug, turn on Settings > Debug > Debug mode in the launcher (it slows the emulator down; it
takes effect when a game starts). It manages the switch file `/data/switch-emu/verbose-log`, which the
launcher now rewrites from its settings at every game start - a hand-made one is removed if the setting is off.
Debug mode also logs which DualShock 4 (scePad handle, PS4 user) became which Switch player. `/data/switch-emu/logs/boot-trace.log` shows how far startup
got: one line per stage, the memory setup, and which executable-memory method the jailbreak
allowed.

## Profiling

Turn on **Settings → Debug → Profiler**, then play for a minute. A helper thread samples every
emulator thread 1000 times a second and appends a report to `/data/switch-emu/logs/samples.log` every 10
seconds:

- per thread: CPU use, and how the time splits between recompiled game code (`jit`), the emulator
  (`eden`) and PS4 system libraries (`sys`)
- the busiest addresses in each

Copy `samples.log` into `out/` and summarize it by function:

```sh
docker/run.sh python3 tools/summarize-samples.py out/samples.log /build/oelf/eden-cli-v01.00.elf
```

While a game runs, `boot-trace.log` gets a `perf:` line every 5 seconds (frame rate, emulation
speed and share of time waiting for the GPU) and a `frame:` line for every unusually long frame,
with the fastmem faults and new shaders since the previous one.

### Profiling (1.2.0)

The profiler also writes `/data/switch-emu/logs/frametime.log`: once a second, where the PS4's
CPU time went, and every 10 seconds which PS4 core each thread ran on.
`tools/profile-report.py` turns that file and `samples.log` into one ranked report per game.

**Turning it on.** Use the Profiler setting, or create the flag file
`/data/switch-emu/profiler-on`. The launcher rewrites `profile` at every game start, but it never
touches `profiler-on`, so a remote script can use it. Both are read when the game starts. The
boot trace says `profiler: on (setting ..., flag file profiler-on ...)`. Related flag files:

| File | Effect |
|---|---|
| `profiler-on` | Turns the profiler on, whatever the setting says |
| `profile-hz` | Holds a number from 50 to 1000: samples per second per thread (default 1000, in practice about 500). Lower it if the profiler costs too much fps |
| `profile-no-chains` | No call chains (cheaper, but the report can't say what the waits were for) |
| `profile-guest` | Guest-function `gfn` lines (opt-in, see 0.5.0) |

**`frametime.log`.** Lines starting with `#` are the header: version, game file, what was
available. After that come three kinds of line.

- **`sec` lines**, one a second, as `key=value` words:
  - `fps`, `frames`, and `ft_avg` / `ft_p95` / `ft_max`: the game's frame times in ms for that
    second, from `PerfStats::EndGameFrame`. A second without any frame has `no_frame_ms` instead.
  - `cores=88/89/90/3`: CPU use of each emulated core (`CPUCore_N`). The busiest one usually sets
    the game's speed.
  - `<group>_busy`: the group's CPU use, from each thread's own CPU clock, in % of one PS4 core,
    summed over the group's threads. Groups: `core`, `gputhr` (the GPU emulation thread), `vk`
    (Vulkan worker, present and fence threads), `shader` (pipeline builders, texture decoder), `hle`
    (service threads), `prof` (sampler and watchdog: the profiler's own cost), `other`.
  - `<group>_<kind>`: for `core`, `gputhr` and `vk`, the share of that group's samples of each
    kind, in the same units:
    - `jit`: game code in the JIT's code caches.
    - `disp`: the code cache's prelude (dynarmic's dispatcher, exits and thunks).
    - `eden`: the emulator's own code.
    - `lock`: in `pthread_mutex_lock` or a rwlock.
    - `wait`: in a condition variable, semaphore, barrier, sleep, yield, poll or select.
    - `gpuwait`: in `sceKernelWaitEqueue`, where Mesa's winsys waits for the GPU.
    - `sys`: any other system call.
  - `<group>_preempt`: an estimate of the time a thread was ready but not running (samples in its
    own code minus its CPU clock).
  - `core_missed`: the share of signals that never arrived. That happens when a thread didn't run
    for a whole sampling period.
  - `proc_busy`: the whole app's CPU use (the process CPU clock). `unreg_busy` is the part used by
    threads the profiler doesn't know by name.
  - `compile_ms`, `compiles`: JIT compile time and blocks compiled, per second.
  - `faults`, `fault_ms`: fastmem faults, and their estimated cost (signal round trip plus handler).
  - `pipelines`: new Vulkan pipelines.
  - `svc`, `ipc`: supervisor calls, and of those the HLE service requests.
  - `gpu_busy`: how busy the PS4 GPU was, in %.
  - `gpu_hostwait`: the share of time the presenter waited for the GPU, as in the `perf:` line.
- **`place` lines**, every 10 s, one per thread that ran at least 2% of the time:
  - `running`: the share of samples taken while it was in its own code
  - its priority and affinity mask
  - `on=core:share`: which PS4 cores it ran on, from `sceKernelGetCurrentCpu` in the signal handler
- **`coreload` lines**, every 10 s: each PS4 core's load from the named threads, with its top
  three threads.

**How exact these figures are.**

- `busy`, `fps` and the frame times are measured, not estimated.
- The `<kind>` shares are sampled. At ~500 samples a second, one second of one thread is ±2-4
  points, so read them over tens of seconds, as the report does.
- Waiting threads are sampled too. On a thread that is 40% busy, `wait` + `lock` + `gpuwait`
  ≈ 60 is time spent blocked, not CPU time.
- `preempt` is a rough estimate. It also absorbs differences between the sampled and the measured
  time.
- `gpu_busy` comes from GPU timestamps that the winsys writes around every submission: the
  command processor's clock when it starts the submission and the bottom-of-pipe time when all its
  work is done. It is the union of those intervals divided by the time from the first start to the
  last end (`ac_ps4_get_gpu_busy`).
  - It is an upper bound: a submission counts as busy for its whole length, even when only part
    of the GPU is working or it waits on a semaphore.
  - Flips are not counted.
  - The header's `GPU timestamp clock ~N MHz` line, written once after 20 s, checks that the
    timestamps are being written.
  - Below ~50% there is GPU time left for frame generation. Above ~80% the GPU itself limits the
    scene.
- The `place` and `coreload` lines only see samples taken in the app's own code (time inside
  system calls is not counted), so they understate the load a little.

**The report.** Copy both logs from the same run, then pass the same build's ELF. Without an ELF,
the report has no function names.

```sh
tools/profile-report.py samples.log frametime.log out/eden-cli-v1.2.0-devN.elf [--skip 60] [--game "TotK"]
```

`llvm-symbolizer` on the PC is enough, so this runs outside the container too. The report has:

- the speed figures
- a "where the time goes" table with % of a core and ms per frame for each group and kind; the
  emulator's own code is split by function into JIT compiler, fastmem faults, memory slow path,
  scheduler, HLE, GPU commands, buffer and texture cache, shaders, RADV and so on
- what the waits were for, from the call chains
- the core placement
- the hottest functions per group, and how spread out the JIT samples are
- a ranked list of likely optimisation targets, with the GPU-headroom verdict

`--skip` leaves out the loading at the start; the default is 60 s.

**Remote run, one game.** Each run truncates both logs at the start, so pull them before starting
the next game. Example for Tears of the Kingdom (the presses get from the title screen into the
game):

```
id prof-totk-1
flag profiler-on on
launch The Legend of Zelda Tears of the Kingdom [0100F2C0115B6000][v0].xci
wait 120
press A
wait 10
press A
wait 30
press A
wait 5
press A
wait 120
screenshot prof-totk-in
wait 600
screenshot prof-totk-10
quit
flag profiler-on off
```

After the script finishes, download `logs/frametime.log`, `logs/samples.log` and
`logs/boot-trace.log`. The boot trace has the `perf:` lines and shows which build ran. To check
the profiler's cost, run the same script without the `flag profiler-on on` line and compare the
`perf:` lines' fps over the same stretch of time.

## Settings files

The launcher stores settings as files in `/data/switch-emu/`, which the emulator reads when it starts:

| File | Meaning |
|---|---|
| `options.txt` | All-games settings, as the launcher shows them |
| `titles/<game file>.opts` | One game's own settings |
| `null-renderer` | Graphics off: the status screen instead of the game's video |
| `handheld` | Console mode Handheld |
| `res-075`, `res-050` | Resolution 0.75x or 0.5x |
| `singlecore`, `no-fastmem`, `cpu-unsafe`, `async-shaders` | The matching Performance settings (async shaders: on by default since 0.1.8; `options.txt` without `options_version=2` gets it switched on once) |
| `flat-colours` | Tools > Rendering test = Flat colours: every fragment shader replaced by one plain colour per shader, fragment textures not bound (Rendering test = No drawing is `null-renderer`) |
| `spread-threads` | Spread game threads |
| `gpu-high` | GPU accuracy High |
| `cross-is-a` | Button layout Cross = A |
| `profile` | Profiler |
| `profiler-on` | (1.2.0, create by hand or with a remote `flag`) the profiler on whatever the setting says; never rewritten by the launcher. See "Profiling (1.2.0)" |
| `launcher.txt` | The launcher's own settings: `layout`, `sort`, `saver`, `remote`, and (0.8.2) `ui` - Settings > Launcher > Interface, 1 New (default), 0 Old. Read again by the splash, the loading screen and the Home menu at each start |
| `new-ui-off` | (0.8.2, off switch, create by hand) keeps the Old interface whatever `ui` says - e.g. if the New one ever fails to draw |

Rendering diagnostics (no launcher setting: create the empty file by hand, e.g. over FTP; none of
them present = the normal behaviour; read when a game starts unless noted):

| File | Meaning |
|---|---|
| `astc-cpu` | ASTC textures decoded on the CPU synchronously (default: on the CPU in a background thread; a new texture can show blank for a frame or two) |
| `astc-gpu` | ASTC textures decoded by Eden's compute shader on the GPU (garbles textures on the PS4, e.g. MK8D's karts) |
| `shader-stats` | Log graphics pipelines RADV compiled with scratch memory or register spills |
| `skip-scratch` | As `shader-stats`, and skip those pipelines' draws |
| `tex-lod0` | Sample only mip level 0 of every texture |
| `tex-no-aniso` | Anisotropic filtering off |
| `shader-threads` | A number, 1-7: pipeline builder threads (default 6 since 0.1.8; 3 before). They build the disk shader cache during the loading screen and, at the lowest priority, new shaders in game |
| `skip-features` | Skip draws whose shaders use any feature listed in the file: `cube array2d tex3d shadow texarray secondary shuffle quad fswzadd deriv vote fp16 fp64 int64 local demote shadowlod cbufindirect image globalmem texbuffer`. Re-read about every second, so it can be edited while the game runs; an empty file skips nothing. The file must exist when the game starts (`flag skip-features off` before a launch disables the live edits for that whole session). The log names the pipelines skipped. |
| `shfl-off` | Fragment-shader warp shuffles (SHFL) return the lane's own value: shows whether a broken material depends on them |
| `shfl-swizzle` | Fragment-shader SHFL.BFLY with a constant mask and SHFL.IDX within a quad become ShuffleXor / QuadBroadcast (ds_swizzle on the PS4) instead of a generic shuffle (a 64-step `v_readlane` loop on GFX7). The first 256 fragment shuffles are logged (`PS4: FS shuffle`) either way |
| `diag-textures` | Live (create/edit any time). Writes each pipeline's first texture sets to `logs/diag.log` (its own file, not truncated with emulator.log): pipeline hash, feature bits, render target, then per texture the descriptor, raw TIC/TSC words, view and image (format, type, size, levels, layers, block layout, flags). Words in the file: pipeline hashes (`0x...`) to log only those; a number = texture sets per pipeline (default 2, max 64) |
| `tex-null` | Live. Textures to replace with the null view (sample as zero): PixelFormat names (`BC4_UNORM`) or numbers, or image/view GPU addresses (`0x...`) from diag.log |
| `tex-dump` | Live. Image GPU addresses (`0x...`): their guest bytes are saved once to `logs/tex-<addr>.bin`, with a line in diag.log |
| `no-vi-dyn` | VK_EXT_vertex_input_dynamic_state off (vertex fetch compiled into each pipeline instead of RADV's VS prolog) |
| `eds0` | All extended dynamic state off |
| `vtx-align-relaxed` | Mesa (patches/mesa-ps4-vtx-align.patch): back to upstream's assumption that GFX7 handles misaligned typed vertex fetches. Default on the PS4: they are split like on GFX6 (fixes Odyssey's eyes: R16G16 UVs with a 6-byte stride) |

`boot-trace.log` has a `render diagnostics:` line with what was in effect.

0.5.0 memory/stutter fixes (on by default; each file below turns one off, or turns an opt-in one on;
read when a game starts, the trace line names the state):

| File | Meaning |
|---|---|
| `trace-klog-sync` | Copy each boot-trace line to the kernel log on the calling thread again (~25 ms per line: the 5 s memory report froze Pico Park for ~115 ms). Default: copied by a writer thread; the file write stays synchronous. `no-trace-klog`: no kernel-log copy at all. Trace line `trace: 0.5.0 kernel-log copy ...` |
| `fs-read-unchunked` | HLE file reads (IStorage/IFile) of 8 MiB or more through one host buffer of the whole size again (Metroid: 103-175 MiB each). Default: 4 MiB pieces straight to guest memory. Trace line `fs: 0.5.0 fs-read-chunked ...` |
| `tex-astc-whole` | ASTC array textures converting to 32 MiB or more decoded and uploaded in one piece again (TotK: a 162 MiB buffer plus a 162 MiB staging buffer). Default: ~16 MiB layer ranges. Trace line `texture cache: 0.5.0 tex-astc-chunked ...` |
| `gpumem-report-async` | Opt-in: the `gpumem:` memory report lines written by a writer thread instead of the GPU thread |
| `malloc-fast-tls` | Opt-in: malloc skips its per-thread arena lookup (an emulated-TLS call) while no thread has a private arena |

The old opt-in files `trace-klog-async`, `fs-read-chunked` and `tex-astc-chunked` are ignored (same as the default).

0.8.2: `trace-klog-early-off` (off switch) - the first 32 trace lines are copied to the kernel log on the calling
thread again (~10 ms each, ~300 ms of every start). Default: they are queued too and the writer thread starts in
`SDL_AppInit` (trace line `trace: ... 0.8.2 early lines queued ...`).

`no-descriptor-buffer` was removed in 0.8.2 (it never had an effect: the PS4 driver has no descriptor buffers).

JIT code cache (1.2.0; read once when a game starts; trace lines `settings: jit 0.4.0 P / 1.1.0 AX: ...` and
`jit: shared code cache N MiB ...`):

| File | Meaning |
|---|---|
| `jit-shared-cache-off` | Off switch: one code cache per core again (64/64/64/16 MiB, `jit-cache-mb` applies). Default since 1.2.0: one cache shared by all cores of a 64-bit game, 256 MiB asked and stepped down by 8 MiB until 288 MiB of flexible memory stays free (at worst 160 MiB, the old 48+48+48+16). TotK walking: 7.4 -> 10.2 fps, compile storms 36% -> 1% of seconds. 32-bit (A32) games such as MK8D, single-core mode and the Accurate/Paranoid/Debugging CPU presets keep per-core caches |
| `jit-shared-cache` | Optional size in MiB, 64-256 (`flagtext jit-shared-cache 224`); an empty file = the default 256. Before 1.2.0 this file turned the shared cache on |

Settings like multi-core and fastmem only take effect in a new process. **Run all benchmarks**
therefore restarts the app between its configurations and adds a line per run to
`/data/switch-emu/logs/bench-results.txt`.

## Folders on the console

The first start creates `/data/switch-emu/` and its folders (`games`, `keys`, `install`, `logs`,
`nand/system/Contents/registered`, `save-backups`, `titles`, `sdmc`) plus a `README.txt` guide
(`dev/`, for dev builds, comes with the first start of a build that has them);
see `createFolders()` in `eden/externals/ps4sup/crashlog.cpp`. Everything written for debugging
goes to `logs/`, including the GPU driver's diagnostics (`scripts/build-mesa.sh` points the driver
there).

## The logo

`assets/logo.svg` is the logo; `assets/icon.svg` is the same on a square background and becomes
the PS4 icon when packaging. The launcher's header shows a 64x64 copy built into the app: after
changing the logo, render `assets/icon.svg` to a 512x512 PNG and run
`tools/gen_logo_header.py <png>` to regenerate `eden/externals/ps4sup/status_logo.h`.

## Working on the launcher without a PS4

The launcher (`eden/externals/ps4sup/status_screen.cpp` for drawing, `ps4_menu.cpp` for logic)
builds and runs on a desktop computer too:

```sh
tools/ui-preview/run.sh     # every screen as PNGs in tools/ui-preview/out/
tools/menu-test/run.sh      # scripted button presses against the menu logic
```

Both need `clang++` (C++20). The preview converts images with `sips` on macOS or ImageMagick
(`magick`) elsewhere.

## Test programs

`scripts/build-*-test.sh` build small Switch homebrew programs into `out/` with devkitPro's
container. Copy one to `/data/switch-emu/games/` and start it from the launcher:

| Program | Checks |
|---|---|
| `gfx-test.nro` | Drawing to the screen (CPU framebuffer) |
| `gpu-test.nro` | 3D on the GPU (deko3d examples, one after another) |
| `pad-test.nro` | Controller input |
| `audio-test.nro` | Audio output |
| `test.nro` | CPU and memory speed, without graphics; also run by **Run all benchmarks** |

`scripts/build-eden-linux.sh` and `scripts/bench-pc.sh` build a desktop Linux version and run
`test.nro` on it, as a speed reference.

## Remote testing

With **Settings > Tools > Remote testing** on, a PC on the same network can run tests on the PS4
without anyone holding the controller. Everything goes through files in
`/data/switch-emu/remote/`, moved by GoldHEN's FTP server (`ftp://<ps4>:2121`). Off (the default),
the app checks nothing.

```sh
tools/remote/ps4remote.sh <ps4-ip> <script-file> <out-dir> [timeout seconds]
```

uploads the script, follows its progress, and downloads `status.txt`, `log.txt` and the script's
screenshots into `<out-dir>`. It exits 0 when the script finished without errors.

### Files

| File | Written by | Meaning |
|---|---|---|
| `cmd.txt` | the PC | A script to run. Taken once its size and time hold for a second (upload as `cmd.tmp` and rename it, as the helper does, to be safe); it then moves to `active.txt` |
| `active.txt` | the app | The script running (or that ran last) |
| `status.txt` | the app | `id`, `state` (`idle`, `running`, `done`, `error`, `cancelled`), `line <n> of <total>`, `command` (running now), `context` (`launcher`, `booting`, `game`), `started`, `updated`, `errors`, `last_error`, `build` (the running program: `installed v0.1.8` or `dev <version> (<built>)`, see "Dev builds") |
| `log.txt` | the app | One line per command and event, appended (delete it to start over) |
| `state.txt` | the app | Where the script is, for after a restart (internal) |
| `shots/<name>.png` | the app | Screenshots, 1280x720 |
| `cmd-<id>.txt`, `cmd-bad.txt` | the app | Scripts not run: an id already run, or no id line |

The app checks for `cmd.txt` once a second (a `stat`). A script whose id differs from the last
one's runs, even while another runs: that one is cancelled. To stop a script, send one with a new
id and nothing else. A script with the same id as the last is not run again.

### The command language

One command per line, top to bottom. Lines starting with `#` are comments; blank lines are
skipped. Commands are not case sensitive. A malformed line, or a command that fails (a press with
no game running, a screenshot that times out), is noted in `status.txt` and `log.txt` and skipped;
a game that doesn't start, or crashes while the script runs, ends the script with `state error`.

| Command | Does |
|---|---|
| `id <name>` | The script's id (letters, digits, `-`, `_`, `.`; up to 32). Required, anywhere, usually first |
| `launch <file>` | Starts `/data/switch-emu/games/<file>` (exact file name, spaces allowed) as the launcher would, with its own settings, and waits for its first frame (up to 300 s). From a game, the app goes back to the launcher first |
| `wait <seconds>` | Waits (fractions allowed, up to 3600) |
| `press <button[+button...]> [hold ms]` | Holds the buttons (default 100 ms), lets go, waits 100 ms. Buttons: `A B X Y L R ZL ZR PLUS MINUS DUP DDOWN DLEFT DRIGHT LSTICK RSTICK` (also `UP DOWN LEFT RIGHT`, `L3 R3`) |
| `ui <button[+button...]> [count]` | Presses a launcher button (`count` times, 1..50, default 1), one press per launcher frame, each taken before the next, 150 ms apart. Buttons: `cross circle square triangle up down left right l1 r1 l2 r2 options`. Launcher only: in a game it fails (`ui: a game is running, use press`). Each `ui` line adds a `ui 0x<bits> x<count>: <n> taken by the launcher` line to `log.txt` |
| `stick <left\|right> <x> <y> <ms>` | Holds a stick at x, y (-1..1; y = 1 is up) for ms, then centres it |
| `screenshot <name>` | Saves the screen to `shots/<name>.png` |
| `flag <name> on\|off` | Creates (empty) or deletes `/data/switch-emu/<name>`, e.g. `flag tex-lod0 on` |
| `flagtext <name> <text>` | Writes `<text>` (`\n` for a line break) into `/data/switch-emu/<name>`, e.g. `flagtext skip-features cube shadow` |
| `log <text>` | Adds a line to `log.txt` |
| `quit` | Back to the launcher (the app restarts; the script goes on there) |
| `restart` | Restarts the game (as the Home menu's Restart game) and waits for its first frame |
| `update` | Restarts into the dev build in `/data/switch-emu/dev` (waits up to 30 s for an upload to complete; from a game, via the launcher). Already running it: does nothing. None usable: fails. The script goes on in the new build |

In a game, presses and sticks reach Player 1 the way a controller's do (through the emulator's
virtual gamepad, next to the real controller, which keeps working). A scripted stick only takes
over from the real one when pushed past about half way. In the launcher, presses work the menu:
`A` is Cross, `B` Circle, `X` Triangle, `Y` Square, `L`/`R` are L1/R1, `PLUS` Options, the D-pad
moves; `stick` needs a game.

`ui` is the clearer way to drive the launcher: it names the PS4 buttons and reaches every launcher
screen that reads the pad through the launcher's loop (the tabs and Settings rows, the tester
review, the error and setup pages, the updater's dialogs). The PS4 keyboard is not opened while
Remote testing is on (the review is saved without text). The screensaver also comes on during a
long `wait`: the first press after it only wakes the screen (add a `ui circle` first, or keep
waits short). Examples:

```
# Settings > System > Check for updates. A freshly started launcher shows the Games tab, Settings
# on its category list at the top (Graphics). Categories (0.7.0): Graphics, Performance, Controls,
# Overlay & debug, Launcher, Tools, Saves, Tester, System, About. System rows: Keys, Firmware,
# Setup check, Username, Version, Check for updates, PS4. Launcher rows (0.8.2): Games layout, Sort games,
# Screensaver, Interface (New / Old: the same categories, rows and buttons in both).
id ui-updates-1
ui l1 2
ui r1 2
ui up 9
ui down 8
ui cross
ui down 5
screenshot check-updates-row
ui cross
wait 5
screenshot check-updates-result
```

`ui l1 2`, `ui r1 2`, `ui up 9` bring the launcher to a known place (Settings, category list, the
first category) whatever it showed before - unless a game's own settings were opened (Square on a
game); a script that never presses Square, or a freshly started launcher, doesn't have that.

Flags that are read when a game starts (most of the switch files above) need a `launch` or
`restart` after them; `skip-features` is read again every second. The launcher writes the switch files of its own
settings (`async-shaders`, `null-renderer`, `flat-colours`, ...) from the game's settings when it
starts one, so `flag` changes to those only last until the next `launch`: use `restart`, or change
the setting through the launcher.

Screenshots: in a game, the renderer draws its next frame once more at 1280x720 into a buffer
(only while one is wanted: one flag test per frame otherwise) - the game's picture, without the
performance overlay. In the launcher it is the launcher's screen, scaled. A screenshot is
written as `<name>.png.tmp` and renamed when complete. They take about a second to encode.

Example:

```
id boot-smoke-1
flag tex-lod0 off
launch Sample Platformer.nsp
wait 20
screenshot title
press A
wait 5
press PLUS 200
stick left 0 1 1500
screenshot walked
quit
screenshot launcher
```

The script survives the app's restarts: before each line its place is saved to `state.txt`, and
after `launch` from a game, `restart` or `quit` the new process carries on from there (after the
game's first frame, for a game). If the app instead comes back to the launcher (a crash), the
script ends with an error naming the line. `boot-trace.log` has `remote:` lines for the key events.

## Dev builds

A new build can go onto the PS4 over FTP without reinstalling the .pkg and without the app ever
going back to the home screen (nothing could start it again from a PC):

```sh
docker/run.sh env EBOOT_ONLY=1 scripts/package-eden.sh 00.70   # out/eboot.bin (EBOOT_ONLY: no .pkg)
tools/remote/ps4deploy.sh <ps4-ip> out/eboot.bin [version]     # waits for "build dev <version>"
tools/remote/ps4deploy.sh --update <ps4-ip> out/eboot.bin      # also while a game runs
```

The file is the fake-signed `eboot.bin` that goes into the package (`create-fself`'s output,
`/build/build/eden-fself/eboot.bin` in the build volume; `package-eden.sh` copies it to
`out/eboot.bin`) - not the plain ELF (`bin/eden-cli`), which the script refuses. It runs with the
installed package's `/app0` (its `sce_module/` libraries, `version.txt` - Settings > Version still
shows the installed version; Settings > Tools > Dev build shows the dev build's).

`ps4deploy.sh` uploads it as `dev/eboot.tmp`, writes `dev/info.txt` (`version`, `built`, `size`)
and renames `eboot.tmp` over `eboot.bin`, then polls `remote/status.txt` until its `build` line
names the new version (written by the new process's remote runner, so Remote testing must be on).

How the app uses it (`eden/externals/ps4sup/ps4_dev.cpp`):

- Every restart (launcher to game and back, benchmark runs, after a crash in a game, remote
  `quit`/`launch`) goes through `ps4_exec_self()`: `dev/eboot.bin` when usable, else
  `/app0/eboot.bin`. The installed program, started from the home screen, switches to a usable
  dev build first thing in `SDL_AppInit`.
- Usable: a SELF (magic `4F 15 3D 1D`), at least 1 MiB, unchanged for 2 s, the size in `info.txt`
  (if any) matching, not skipped, and fewer than 3 starts that never reached the launcher.
- With Remote testing on and the launcher showing, a new usable `eboot.bin` (unchanged over two
  checks a second apart) restarts the app into it, between script lines - a running script goes
  on in the new build. A running game is never interrupted; going back to the launcher (or
  `update`) picks the new build up.
- `dev/exec.txt`, written just before each LoadExec, tells the new process which program it is.

Safety:

| Problem | What happens |
|---|---|
| Upload incomplete | Not used (size/time still changing, or size differs from `info.txt`) |
| The dev build crashes while starting | `dev/boot.txt` counts starts that didn't reach the launcher; a crash before it goes back to `/app0`, which tries the dev build again; at 3 it is renamed `eboot.bad` (`bad.txt`: why) and the installed program runs |
| It crashes in its launcher | Back to `/app0`, the build skipped (`skip.txt`) until a new one arrives or the app is started from the home screen |
| The system refuses the LoadExec | `dev: LoadExec ... failed 0x...` in `boot-trace.log`, renamed `eboot.bad`, the installed program goes on |
| It hangs while starting | Not caught: close the app by hand (L1 at the next start skips it) |
| L1 held while the app starts | The installed program, for this session (until the next start from the home screen or a new upload) |
| Older than the installed version | `info.txt`'s version has lower numbers than `/app0/version.txt` (`0.9.0-dev4` under `1.0.0`): not used, the file is kept. Only the numbers count: `1.2.0-dev3` over an installed `1.2.0` runs (1.2.0; the updater still treats it as older). A label such as `dev-1225-101500` always runs |

Settings > Tools > Dev build shows `Off`, the running dev build's version and date, `<version>
(next restart)`, `Arriving...`, `Skipped this session`, `Bad (crashed at start)` / `Bad
(LoadExec refused)`, or `Off (installed in use)`. Cross switches back to the installed version
(`eboot.bin` renamed `eboot.off`, nothing deleted; restarts if the dev build runs) or on again
(`eboot.off`/`eboot.bad` back to `eboot.bin`, then a restart into it).

`boot-trace.log` (each process starts a new one; the one before is `boot-trace.prev.log`):
`dev: running <path> (installed v... | dev <version> (<built>), size ...) - started from the home
screen | restarted by the app, argv[0] "..."`, then `dev: LoadExec ...` lines for each switch.

Every dev build must itself contain this code (anything built from this tree does): an older
build would restart into `/app0`, and after three such starts the dev build is set aside.
