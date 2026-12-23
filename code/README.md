<p align="center">
  <img src="docs/images/social-preview.png" width="100%" alt="Omni-Station: a Nintendo Switch emulator for jailbroken PS4">
</p>

<!-- status:start -->
<p align="center">
  <img alt="status: unreleased" src="https://img.shields.io/badge/status-unreleased-f0883e?style=for-the-badge&labelColor=161b2e">
  <img alt="1.0.0: in 22 days" src="https://img.shields.io/badge/1.0.0-in%2022%20days-58a6ff?style=for-the-badge&labelColor=161b2e">
</p>
<p align="center"><b>1.0.0 arrives on Christmas Eve, December 24, 2026.</b><br><sub>22 days to go. Watch the repository to be told when it is out.</sub></p>
<!-- status:end -->

<p align="center">
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/license-GPL--3.0--or--later-8b949e?style=flat-square&labelColor=161b2e"></a>
  <img alt="Platform: PS4 with GoldHEN" src="https://img.shields.io/badge/platform-PS4%20%C2%B7%20GoldHEN-2f6feb?style=flat-square&labelColor=161b2e">
  <img alt="Based on Eden" src="https://img.shields.io/badge/based%20on-Eden-e5484d?style=flat-square&labelColor=161b2e">
</p>

<p align="center">
  <a href="#what-works">What works</a> ·
  <a href="#performance">Performance</a> ·
  <a href="#installing">Installing</a> ·
  <a href="#using-it">Using it</a> ·
  <a href="#building-from-source">Building</a> ·
  <a href="#credits-and-license">Credits</a>
</p>

**Omni-Station** (by Olusen_Bg) is a Nintendo Switch emulator that runs **natively on a jailbroken PS4**: installed as a `.pkg`,
started from the home screen and played with a DualShock 4. It is a port of the
[Eden](https://git.eden-emu.dev/eden-emu/eden) emulator, with a console launcher built for the TV.

<p align="center">
  <img src="docs/images/01-games.png" width="49%" alt="Games library as a grid">
  <img src="docs/images/02b-games-row.png" width="49%" alt="Games library as one row, console style">
</p>

> [!IMPORTANT]
> **Unofficial, and not Eden.** This project was made with AI assistance, which the Eden project
> does not allow in its own codebase and community. It is not affiliated with or endorsed by the
> Eden team, Nintendo or Sony. **Please don't report problems to Eden**; use this repository's
> issues instead.

## What works

| | |
|---|---|
| **CPU** | ARM64 games recompiled to x86-64 by dynarmic, multi-core, with fastmem |
| **Graphics** | Vulkan on the PS4's GPU (Mesa RADV). Geometry and tessellation shaders are skipped, so some effects are missing |
| **Audio** | Yes |
| **Controllers** | One DualShock 4 per signed-in PS4 user, with rumble, light bar, touchpad and motion |
| **Saves** | Yes, plus a one-button backup |
| **Updates and DLC** | Installable from the launcher |
| **Launcher** | Game library with icons and play time, per-game settings, Home menu in game, performance overlay |

## Performance

Measured on a **base PS4 Slim** (1.6 GHz Jaguar CPU), the slowest PS4 there is. A PS4 Pro should
do a little better.

| Game | Frame rate | |
|---|---|---|
| Pico Park | 57-60 fps | 🟢 Full speed |
| Metroid Dread | 45-60 fps | 🟢 Plays well |
| Mario Kart 8 Deluxe | 40-44 fps in races | 🟢 Plays well |
| Mario + Rabbids Sparks of Hope | 27-30 fps | 🟡 Playable |
| Boomerang Fu | about 30 fps | 🟡 Playable |
| Super Mario Odyssey | 17 fps | 🟠 Slow |
| Zelda: Tears of the Kingdom | about 10 fps | 🔴 Boots and plays, very slow |

Light 2D and older 3D games run best. The PS4's CPU cores are slow compared with a PC's, so heavy
open-world games are limited by the CPU, not the GPU. Tried a game? Open a
[game report](../../issues/new/choose).

## What you need

- **A jailbroken PS4** running [GoldHEN](https://github.com/GoldHEN/GoldHEN), with a way to copy
  files to it (GoldHEN's FTP server is easiest).
- **A modded Nintendo Switch you own**, to dump from it:
  - your **keys** (`prod.keys` and `title.keys`)
  - the Switch **firmware**
  - your **games**, as `.nsp` or `.xci` files

> This project does not include and will not provide keys, firmware or games. Dump them from your
> own console; requests for them will be closed.

Homebrew `.nro` files run without keys or firmware.

## Installing

1. Get the package `IV0000-SWEM00001_00-SWITCHEMU0000000.pkg`, either from the
   [Releases](../../releases) page when one is published or by [building it](#building-from-source).
2. Copy it to the PS4 (for example to `/data/pkg/`) and install it with GoldHEN's
   **Package Installer**.
3. Start **Omni-Station** from the PS4 home screen. The first start creates its folder,
   `/data/switch-emu/`, with everything below in place and a `README.txt` saying what goes where.

## Setting up your games

Copy these into the app's folders on the PS4 (over FTP, for example):

| What | Where |
|---|---|
| `prod.keys`, `title.keys` | `/data/switch-emu/keys/` |
| Firmware (the `.nca` files, loose) | `/data/switch-emu/nand/system/Contents/registered/` |
| Games (`.nsp`, `.xci`) and homebrew (`.nro`) | `/data/switch-emu/games/` |
| Updates and DLC (`.nsp`) to install | `/data/switch-emu/install/` |

Dump the keys **after** updating the Switch to the firmware you dump, so they are new enough for
it. **Settings → System** shows whether the keys and firmware were found.

## Using it

### Launcher

<p align="center">
  <img src="docs/images/03-settings.png" width="49%" alt="Settings">
  <img src="docs/images/08-loading.png" width="49%" alt="Loading screen">
</p>
<p align="center">
  <img src="docs/images/05a-settings-debug.png" width="49%" alt="Debug settings">
  <img src="docs/images/05b-settings-setup.png" width="49%" alt="Setup: keys and firmware">
</p>

| Button | Games | Controllers | Settings |
|---|---|---|---|
| L1 / R1 | Switch tabs | Switch tabs | Switch tabs |
| D-pad | Move around the games | | Categories (left), then their settings (right) |
| Cross | Play | | Open a category / change the setting |
| Square | This game's own settings | | Switch between all games and the selected game |
| Triangle | Install the updates/DLC waiting in `/data/switch-emu/install` | | |
| Circle | | | Back (to the categories, then to Games) |
| L2 / R2 | | Rumble test (how hard you press) | |

Each game's name and icon are read from its file when the app starts (the first time only, so
later starts are quick). Under the games: the selected one's play time, when it was last played
and its file.

The library comes in two layouts (**Settings → Launcher → Games layout**):

- **Grid:** 21 games at a time.
- **Shelf:** one row, the selected game first and large, its details and Play / Game settings
  below, like a console's home screen.

After a few idle minutes (**Settings → Launcher → Screensaver**: off, 2, 5 or 10 minutes) the
launcher shows a slow slideshow of your games' pictures; any button brings it back without doing
anything else.

### Controllers

Every signed-in user's DualShock 4, as the player it will be in games (players follow sign-in
order), with each button, stick, trigger and touchpad finger lighting up live. The light bars
show the players' colours while the tab is open; L2 and R2 run each controller's motors.

### Settings

| Category | Settings |
|---|---|
| Graphics | Renderer, Console mode (Docked / Handheld), Resolution, GPU accuracy |
| Performance | Multi-core, Fastmem, CPU accuracy, Async shaders, Spread game threads, Pin threads to cores |
| Controls | Button layout (Switch positions, or Cross = A), Test controllers |
| Overlay & debug | Performance overlay, Overlay position, Profiler, Debug mode |
| Launcher | Games layout, Sort games, Screensaver |
| Tools | Install updates and DLC, Back up saves, Run all benchmarks |
| System | Whether your keys and firmware were found, the app's version, your PS4's firmware |

The focused setting's help shows under the list. Settings can be set for all games, or for one
game only: press Square on a game (or in Settings) - a dot marks each value that differs from the
settings for all games, and **This game → Use the settings for all games** removes them. For a
slow game, try **Console mode: Handheld** (720p instead of 1080p) and **Spread game threads: On**.

### In game

- **Hold L3 + R3** (press both sticks) for about a second to open the **Home menu**: Resume,
  Restart game, Quit to launcher, and the performance overlay.
- The **performance overlay** (Settings → Overlay & debug) shows the frame rate in a corner of your choice,
  or a detailed panel with frame times, GPU load, shader builds and free memory.
- Close the emulator with the PS button like any PS4 app.

<p align="center">
  <img src="docs/images/09-home-menu.png" width="49%" alt="Home menu">
  <img src="docs/images/12-overlay-detailed.png" width="49%" alt="Performance overlay">
</p>

### Saves

Saves live in `/data/switch-emu/nand/user/save/`. **Settings → Tools → Back up saves** copies them
all to `/data/switch-emu/save-backups/<date and time>/`. To restore a backup, copy its folders back.

### When something goes wrong

Everything the app logs goes in `/data/switch-emu/logs/`. Please attach these to bug reports:

| File | What's in it |
|---|---|
| `boot-trace.log` | How far startup got, plus frame-rate lines while playing |
| `emulator.log` | The emulator's own log |
| `crash.log` | Registers and code addresses, if it crashed |
| `radv-ps4.log`, `gpu-fault.txt`, `gpu-hang.txt` | GPU driver messages, and details if the GPU faulted or hung |
| `samples.log` | Profiler output, if Settings → Overlay & debug → Profiler is on |

## Building from source

Everything builds inside a container (Ubuntu 24.04 with clang 21 and the OpenOrbis PS4 toolchain),
so the computer you build on only needs Git and Docker or Podman.

| | |
|---|---|
| Fastest | An x86-64 Linux PC with Docker or Podman |
| Also works | macOS or Windows (WSL2) with Docker Desktop; much slower on Apple silicon (x86-64 emulation) |
| Disk | About 15 GB (container image plus build cache) |
| Memory | 16 GB recommended |

### 1. Get the code

```sh
git clone --recursive https://github.com/OlusenBg/Omni-Station.git
cd Omni-Station
```

`--recursive` also fetches the two submodules: the emulator (`eden/`) and DolphinPS4
(`vendor/DolphinPS4/`). If you cloned without it, run `git submodule update --init`.

### 2. Build

Each step runs in the container through `docker/run.sh`. The first run builds the container image.

```sh
docker/run.sh scripts/setup-toolchain.sh   # PS4 sysroot: libc++ 21 and runtime (once)
docker/run.sh scripts/build-mesa.sh        # Vulkan driver for the PS4 GPU (once)
docker/run.sh scripts/build-eden.sh        # the emulator (re-run after changes)
docker/run.sh scripts/package-eden.sh 0.1.0   # a release; test builds use 00.NN
```

The package lands in `out/`. Build trees and downloads are kept in a container volume named
`edenps4-build`, so later builds only recompile what changed. `docker/run.sh` with no arguments
opens a shell in the container.

### Building on another machine

To build on a faster Linux machine over SSH while editing on this one, name it in
`build-host.env` (ignored by git) at the top of the project:

```sh
EDENPS4_HOST=my-build-pc          # anything ssh accepts: a host name, user@host or an ssh config entry
EDENPS4_FALLBACK_IP=100.64.0.10   # optional: a second address to try, e.g. over a VPN
```

The same commands then sync the project there, build, and copy `out/` back. Set
`EDENPS4_LOCAL=1` to build locally anyway.

### Test programs and tools

| | |
|---|---|
| `scripts/build-gfx-test.sh`, `build-gpu-test.sh`, `build-pad-test.sh`, `build-audio-test.sh`, `build-test-nro.sh` | Small Switch homebrew programs for checking graphics, 3D, the controller, audio and CPU speed on the PS4. Built with devkitPro's container into `out/*.nro` |
| `tools/ui-preview/run.sh` | Renders every launcher screen to PNG files on your computer (needs clang++); used for the screenshots here |
| `tools/menu-test/run.sh` | Scripted tests of the launcher's menu logic (needs clang++) |
| `tools/summarize-samples.py` | Turns `samples.log` from the profiler into a per-thread summary |

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for debugging crashes and profiling.

## How it works

| Piece | What it does |
|---|---|
| Runtime | DolphinPS4's PS4 runtime: memory allocator, executable memory for the JIT, crash logging |
| CPU | Eden's dynarmic JIT, with fixes for the PS4's address layout. Guest memory sits in PS4 direct memory and is committed on first use |
| GPU | Mesa's RADV Vulkan driver running on the PS4's GNM interface (from DolphinPS4); frames go to the TV through VideoOut |
| Input and audio | SDL3 with a PS4 controller driver; audio through AudioOut |
| Launcher | Drawn by the CPU straight into the screen (`eden/externals/ps4sup/`), with no UI toolkit |

| Path | What |
|---|---|
| `eden/` | The emulator: Eden plus the PS4 port ([ps4-switch-emu-core](https://github.com/ps4-switch-emu/ps4-switch-emu-core)) |
| `vendor/DolphinPS4/` | [DolphinPS4](https://github.com/iHaiDeeZ/DolphinPS4): PS4 runtime, Mesa patch, toolchain scripts |
| `assets/` | The logo (`logo.svg`) and the PS4 icon (`icon.svg`) |
| `docker/` | Container image and `run.sh` |
| `cmake/ps4-eden.cmake` | CMake toolchain file for the PS4 |
| `scripts/` | Build and packaging steps |
| `tools/` | Test programs, launcher preview, menu tests, profiler summary |

## Credits and license

Built on the work of:

- [Eden](https://git.eden-emu.dev/eden-emu/eden) and [yuzu](https://github.com/yuzu-mirror/yuzu)
  before it, the emulator itself
- [DolphinPS4](https://github.com/iHaiDeeZ/DolphinPS4), whose PS4 runtime and Vulkan-on-PS4 work
  made this port possible
- [OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain) and PacBrew, the PS4 toolchain
- [Mesa](https://mesa3d.org/) (RADV), [SDL](https://libsdl.org/), [dynarmic](https://github.com/lioncash/dynarmic)
- [GoldHEN](https://github.com/GoldHEN/GoldHEN)
- [devkitPro](https://devkitpro.org/), for building the test programs

Licensed under the **GNU General Public License v3.0 or later** ([LICENSE](LICENSE)). The emulator
and DolphinPS4 keep their own licenses and copyright notices.

"Nintendo Switch" is a trademark of Nintendo, and "PlayStation" and "PS4" are trademarks of Sony
Interactive Entertainment. This project is not affiliated with either.
