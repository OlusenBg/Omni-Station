<p align="center">
  <img src="docs/images/banner.png" width="100%" alt="Omni-Station: Nintendo Switch emulation for jailbroken PS4">
</p>

<!-- status:start -->
<p align="center">
  <img alt="status: released" src="https://img.shields.io/badge/status-released-3fb950?style=for-the-badge&labelColor=000000">
  <img alt="version: 1.2.0" src="https://img.shields.io/badge/version-1.2.0-58a6ff?style=for-the-badge&labelColor=000000">
</p>
<p align="center"><b>1.2.0 is out: much faster in big games (Zelda TotK +38%), Smooth frames and more.</b><br><sub>Get it from the <a href="../../releases/latest">Releases</a> page.</sub></p>
<!-- status:end -->

<p align="center">
  <img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/license-GPL--3.0--or--later-ffffff?style=flat-square&labelColor=000000">
  <img alt="Platform: PS4 with GoldHEN" src="https://img.shields.io/badge/platform-PS4%20%C2%B7%20GoldHEN-ffffff?style=flat-square&labelColor=000000">
  <img alt="Based on Switch Emu, an Eden fork" src="https://img.shields.io/badge/based%20on-Switch%20Emu%20%C2%B7%20Eden%20fork-ffffff?style=flat-square&labelColor=000000">
</p>

<p align="center">
  <a href="#what-it-is">What it is</a> ·
  <a href="#performance">Performance</a> ·
  <a href="#road-to-100">Road to 1.0.0</a> ·
  <a href="#what-youll-need">What you'll need</a> ·
  <a href="#install-and-set-up">Install</a> ·
  <a href="#faq">FAQ</a> ·
  <a href="#credits-and-license">Credits</a>
</p>

## What it is

**Omni-Station** is a Nintendo Switch 1 emulator that runs **natively on a jailbroken PS4 ONLY**. It
installs as a `.pkg` and is played with a DualShock 4 (Joy-Con support is planned after 1.0). No PC,
no streaming: the games run on the PS4 itself.

It is based on [PS4 Switch Emu](https://github.com/ps4-switch-emu/ps4-switch-emu), a PS4 port
of the [Eden](https://git.eden-emu.dev/eden-emu/eden) emulator, with its own console launcher
built for the TV.

<p align="center">
  <img src="docs/images/game-pico-park.jpg" width="49%" alt="Pico Park at 60 fps">
  <img src="docs/images/game-metroid-dread.jpg" width="49%" alt="Metroid Dread">
</p>
<p align="center">
  <img src="docs/images/game-boomerang-fu.jpg" width="49%" alt="Boomerang Fu">
  <img src="docs/images/game-zelda-totk.jpg" width="49%" alt="Zelda: Tears of the Kingdom">
</p>
<p align="center"><sub>Real screenshots from a PS4 Slim, with the performance overlay on.</sub></p>

| | |
|---|---|
| **CPU** | ARM64 games recompiled to x86-64 by dynarmic, multi-core, with fastmem |
| **Graphics** | Vulkan on the PS4's own GPU (Mesa RADV) |
| **Audio** | Yes |
| **Controllers** | One DualShock 4 per signed-in PS4 user, with rumble, light bar, touchpad and motion. Joy-Con support is planned after 1.0 |
| **Saves** | Yes, plus a one-button backup |
| **Storage** | Games on the PS4's internal drive or on a USB drive |
| **Updates and DLC** | Installable from the launcher |
| **Launcher** | Game library with icons and play time, per-game settings, in-game Home menu, performance overlay |
| **Language** | 16 languages from 0.9.0, picked on first start with a short setup (language, user name, files check) |

## Performance

Measured on a **base PS4 Slim**, the slowest PS4 there is (8 × 1.6 GHz Jaguar). On a **PS4 Pro**,
turn on **Boost Mode** (Settings → System): tester logs show about 30% more CPU speed with it.

| Game | Frame rate | |
|---|---|---|
| Pico Park | 57-60 fps | 🟢 Full speed |
| Metroid Dread | 45-60 fps, 12-17 fps in the heaviest areas | 🟡 Plays well, slower in big areas |
| Mario Kart 8 Deluxe | 40-44 fps in races | 🟢 Plays well |
| Mario + Rabbids Sparks of Hope | 27-30 fps | 🟡 Playable |
| Boomerang Fu | about 30 fps | 🟡 Playable |
| Super Mario Odyssey | 15-21 fps | 🟠 Slow |
| Zelda: Tears of the Kingdom | about 10 fps | 🔴 Boots and plays, very slow |

The PS4's CPU cores are slow next to any modern PC, so heavy open-world games are held back by the CPU; most
of the lag doesn't come from the GPU. Light 2D and older 3D games run best.

## Road to 1.0.0

| Version | What it brings | |
|---|---|---|
| 0.8.0 | First tester version | ✅ Done |
| 0.8.2 | New launcher look (with the old one still available), fewer crashes and freezes in long sessions, less memory used, fixed graphics going wrong when revisiting old areas | ✅ Done, with testers |
| 0.8.3 | Games on a USB drive, PS4 Pro detection, fix for Super Mario Odyssey running out of memory, clearer messages for broken game files | ✅ Done |
| 0.9.0 | Pre-release for supporters: 16 languages, first-start setup, Super Mario 3D All-Stars game launching, small fixes | ✅ Done |
| **1.0.0** | **Public release** | ✅ **Done** |

## What you'll need

- A **PS4 running [GoldHEN](https://github.com/GoldHEN/GoldHEN)** with a way to copy files to it
  (GoldHEN's FTP server is easiest) for fast transfer.
- A **modded Nintendo Switch you own**, to dump your **keys**, **firmware** and **games**
  (`.nsp` / `.xci`) from it.

> [!NOTE]
> Omni-Station does not include and will never provide keys, firmware or games, and this project
> does not support piracy. Requests for them will be closed.

## Install and set up

You need a PS4 running GoldHEN, a computer with an FTP program (for example
[FileZilla](https://filezilla-project.org/)) on the same network, and keys, firmware and games
**dumped from your own Switch**. Other sources aren't supported.

1. Download `OMNI-STATION-v<version>.pkg` from the [latest release](../../releases/latest) and
   install it with GoldHEN's **Package Installer**.
2. Start **Omni-Station** once, so it creates its folders.
3. Turn on GoldHEN's FTP server and find your PS4's IP address
   (**Settings → System → System Information**).
4. In your FTP program, connect to that address on port `2121`. A warning that the connection is
   not encrypted is normal on your home network.
5. Copy your files, extracted (not zipped), into `/data/switch-emu/`:

   | Files | Folder |
   |---|---|
   | Games (`.nsp`, `.xci`) and homebrew (`.nro`) | `games/` |
   | `prod.keys`, `title.keys` | `keys/` |
   | Firmware `.nca` files, loose (no subfolder) | `nand/system/Contents/registered/` |
   | Updates and DLC (`.nsp`) | `install/` |

6. Restart Omni-Station. To install updates and DLC, press **Triangle** in the launcher (or use
   **Settings → Tools → Install updates and DLC**).
7. Check that **Settings → System** shows your keys and firmware were found.

## FAQ

**Where do I get it?** From this repository's [Releases](../../releases/latest) page. 1.0.0 came out on
December 24, 2026. The official domain is **omni-station.com** (site coming soon).

**Where is the source code?** In the [`code/`](code/) folder of this repository, and as a zip attached to every release, under the GPL-3.0-or-later.

**Does it work on PS5?** No. It is built for the PS4 and needs GoldHEN. Support for PS5 is still not planned.

**Is my game supported?** See the table above for what has been tested. You can
send a game report through this repository's issues or in the [Discord Server](https://discord.gg/Dd9ZcEmBw).

> [!IMPORTANT]
> **Unofficial, and not Eden.** Omni-Station was made with the help of an AI assistant called Claude, which the Eden project
> does not allow in its own codebase and community. It's not affiliated with or endorsed by the
> Eden team, Nintendo or Sony. **Please don't report Omni-Station problems to Eden**; use this
> repository's issues instead. While this was made with an AI assistant, a project workflow was
> made for Omni-Station to stay consistent and stable.

## Credits and license

Omni-Station is made and sustained by **Olusen_Bg**, and built on the work of:

- [PS4 Switch Emu](https://github.com/ps4-switch-emu/ps4-switch-emu), the PS4 port of Eden this project
  started from
- [Eden](https://git.eden-emu.dev/eden-emu/eden), and [yuzu](https://github.com/yuzu-mirror/yuzu)
  before it: the emulator itself
- [DolphinPS4](https://github.com/iHaiDeeZ/DolphinPS4), whose PS4 runtime and Vulkan-on-PS4 work
  made this port possible
- [OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain), the PS4 toolchain
- [Mesa](https://mesa3d.org/) (RADV), [SDL](https://libsdl.org/), [dynarmic](https://github.com/lioncash/dynarmic)
- [GoldHEN](https://github.com/GoldHEN/GoldHEN)

Thanks to **adeena**, **him**, **ASH** and **TOREX** on Discord for helping test the pre-released versions.

Licensed under the **GNU General Public License v3.0 or later** ([LICENSE](LICENSE)). Eden, PS4
Switch Emu and DolphinPS4 keep their own licenses and copyright notices.

### Forking

You're welcome to fork Omni-Station, change it and share your version. One
thing asked in return is an additional term under section 7(b) of the GPL (see [NOTICE](NOTICE)):
**keep the credit to Olusen_Bg**, with a link to this repository, in your README and in your app's
about or credits screen if it has one.

**Don't pose as Omni-Station.** A modified version must use a different name, be marked as different
from the original and never be presented as official Omni-Station, or pose as the official
[Discord server](https://discord.gg/Dd9ZcEmBw) or website (**omni-station.com**). These are terms under
sections 7(c) and 7(e), see [NOTICE](NOTICE).

<sub>"Nintendo Switch" is a trademark of Nintendo, and "PlayStation", "PS4" and "PS5" are trademarks of
Sony Interactive Entertainment. Omni-Station is not affiliated with either.</sub>
