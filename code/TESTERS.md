# Omni-Station beta - tester guide (0.7.0)

Thanks for testing Omni-Station by Olusen_Bg! This is a test build: things will break, and that's what
we want to hear about.

## Install
1. Install `OMNI-STATION-v0.7.0.pkg` on a jailbroken PS4 (like any homebrew .pkg).
2. Start Omni-Station once. It creates `/data/switch-emu/` and a `README.txt` there.
3. Copy over FTP, from **your own Switch** (no keys or games are included or provided):
   - `prod.keys` (and `title.keys`) into `/data/switch-emu/keys/`
   - your Switch firmware (.nca files, loose) into `/data/switch-emu/nand/system/Contents/registered/`
   - your games (.nsp or .xci) into `/data/switch-emu/games/`
4. Start Omni-Station again. The setup check tells you if anything is still missing
   (Settings > System > Setup check).

## Testing
- **Tester mode is on.** After every game you play, Omni-Station asks "How did it run?" (0-5 stars).
  Under 5 stars, write what went wrong with the PS4 keyboard. Each session is saved, with its log, in
  `/data/switch-emu/tester/<game name>/`.
- If a game crashes or freezes, Omni-Station shows what happened and asks for the review on the next start.
- **Sending your results: send the whole `tester` folder**, not only the `logs` folder inside it.
  The reviews (stars and your comments) are next to the logs, and without them we can't tell which
  log belongs to which problem.
  - Easiest: Settings > Tester > **Copy tester folder to USB**. It copies everything to
    `Omni-Station-tester` on the USB drive; zip that folder and send it to Olusen_Bg.
  - Or over FTP: copy the whole `/data/switch-emu/tester/` folder, plus `/data/switch-emu/logs/`
    (the newest logs, also when a game didn't start), zip both and send them.
- **USB drive:** use a drive formatted as **FAT32 or exFAT** (the PS4 can't read NTFS or Mac
  drives), plugged into a front USB port. If Omni-Station still says "No USB drive found", close
  Omni-Station, plug the drive in, check the PS4 sees it (Settings > Devices > USB Storage Devices),
  then start Omni-Station again with the drive already in, and try once more. If it still fails,
  copy the folder over FTP instead and tell us - the log says which places were checked.
- Want to keep your saves safe between versions? Settings > Saves > Back up saves to USB.
- New test versions are installed by hand (a new .pkg). Settings > System > Check for updates will say
  "This is not released yet, you might be a beta tester then!" until the public release.

## A game won't start
- **"This game file couldn't be read"** (or the library says **"Can't read this file"** under the
  game): the file on the PS4 is damaged or incomplete, usually a copy that stopped early. Copy the
  game to `/data/switch-emu/games/` again and wait until the copy has fully finished (compare the
  file size with the one on your computer). The mark goes away by itself once the new copy can be read.
- **"Keys missing or don't match"**: open Settings > System > Setup check. Newer games need keys
  dumped from a Switch on a newer firmware.
- **"Firmware missing"**: copy your Switch's firmware as described in Install, step 3.
- Anything else shows an error number: please send it with the `logs` folder.

Known game results are in COMPATIBILITY.md.

## License
Omni-Station is free software under the GNU GPL v3 or later; the source code is available to you at
github.com/OlusenBg/Omni-Station (or ask Olusen_Bg for the source of this exact build).
