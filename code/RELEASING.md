# Releasing Omni-Station

How to publish a version so that Omni-Station on a PS4 can find it and install it by itself
(Settings > System > Check for updates, and the check when the app starts).

How the updater works, in short: the app asks GitHub for the latest release of
`OlusenBg/Omni-Station`, compares its tag (`v1.0.1`) with its own version, asks the player, then
downloads two files from the release, `eboot.bin` and `eboot.bin.sig`. It installs the new
`eboot.bin` only if its SHA-256 and its Ed25519 signature check out against the public key built
into the app. Only someone with the private key (you) can make a signature it accepts. If the new
version fails to start three times, the app sets it aside and goes back to the installed one.

The tools need only Python 3 (no extra packages).

## Once: create the release key

Do this before you build 1.0.0. A build with the placeholder key can't install updates (it says
"Install the new version's .pkg by hand").

1. On your PC, in the project folder:

       tools/release/keygen

   It writes the **private** key to `~/.omni-station/release-key.txt` (only you can read it) and
   prints the **public** key as two lines of `0x..` numbers.
2. Back up `~/.omni-station/release-key.txt` now (for example on a USB stick you keep in a drawer).
   - Never put it in the repository, never upload it, never send it to anyone.
   - If you lose it you can't sign updates any more: every player would need a new .pkg by hand.
   - If someone else gets it, they could sign updates: make a new key and ship a new .pkg.
3. Open `src/eden/externals/ps4sup/updater.cpp`, find `kReleasePublicKey` (marked PLACEHOLDER),
   and replace the two lines of `0x00` with the two lines keygen printed. Remove the word
   PLACEHOLDER from those lines. Commit that change (the public key is not secret).
4. Build and package as usual. From now on every build can install signed updates.

## Every release

Example: version 1.0.1.

1. Build and package it (`docker/run.sh scripts/package-eden.sh 1.0.1 public`). This gives the .pkg and
   `out/eboot.bin` (the same program, for the updater).
2. Sign it:

       tools/release/sign-eboot 1.0.1

   This writes `out/eboot.bin.sig`. The version you type must be exactly the release's version
   (the app checks that the signature is for the version the release says).
3. Optional check (the public key is printed by sign-eboot and keygen):

       tools/release/sign-eboot --verify <public key hex> out/eboot.bin

4. On GitHub (github.com/OlusenBg/Omni-Station > Releases > Draft a new release):
   - Tag: `v1.0.1` (a `v`, then three numbers; nothing after them).
   - Title: anything, e.g. `Omni-Station 1.0.1`.
   - Description: the release notes. The first five lines are shown on the PS4 under
     "What's new", so put the most important changes first, one per line (`- Faster loading`).
   - Attach these files, with exactly these names:
     - `eboot.bin` (from `out/`)
     - `eboot.bin.sig` (from `out/`)
     - the .pkg (for new players and for people who prefer to install by hand)
     - the source code (GPL: players get binaries, so the source must be there too; GitHub adds
       the tag's source automatically as "Source code (zip)")
   - Do NOT tick "Set as a pre-release" and don't leave it as a draft: the app only sees the
     latest full release.
   - Publish.

   Or with the GitHub CLI:

       gh release create v1.0.1 out/eboot.bin out/eboot.bin.sig out/OMNI-STATION-v1.0.1.pkg \
           --repo OlusenBg/Omni-Station --title "Omni-Station 1.0.1" --notes-file notes.md

5. On a PS4 with the previous version: Settings > System > Check for updates. It should offer
   1.0.1, install it after you press Cross, restart, and Settings > System > Version shows v1.0.1.

## When a .pkg is needed

The updater replaces only the program (`eboot.bin`). If a release changes the app's name, icon,
title ID or anything else in the package (`param.sfo`, `sce_sys/`), players must install the .pkg
by hand: say so at the top of the release notes. When a player installs a newer .pkg by hand, the
app sets an older downloaded update aside by itself.

## Tester and public editions (0.8.0)

One build gives both editions. The edition is a small file in the .pkg (`edition.txt`, next to
`version.txt`), not part of the program, so you build once and package as often as you like.
`out/eboot.bin` (what the updater installs) is the same for every edition and tester.

- **Tester edition** (0.8.0, 0.9.0): shows "v0.8.0 (tester)", Dev mode on (tester mode, review
  screen, Tester settings), the tester ID in Settings > About and in every log and review, and the
  "This beta has ended" message at every start after 2026-12-24 (the app still works; nothing is
  deleted). Only for versions below 1.0.0: the script refuses `1.0.0 tester`.
- **Public edition** (1.0.0 and later): no "(tester)", no ID, no expiry, Dev mode off (the testing
  settings are hidden until the player turns Dev mode on in Settings > Tools).
- Same title ID: a public .pkg installs over a tester one and keeps settings and saves. A 1.0.0
  installed by the updater over a tester .pkg counts as public (1.0.0 and later always do).

One .pkg per tester (the ID: 1-24 letters, digits, `.`, `_` or `-`, e.g. their name or handle):

    docker/run.sh scripts/package-eden.sh 0.8.0 tester TOREX     # out/OMNI-STATION-v0.8.0-tester-TOREX.pkg
    docker/run.sh scripts/package-eden.sh 0.8.0 tester Olusen    # out/OMNI-STATION-v0.8.0-tester-Olusen.pkg

or for a list (each run only repackages, the build is not repeated):

    for id in TOREX Olusen; do docker/run.sh scripts/package-eden.sh 0.8.0 tester "$id"; done

The public .pkg:

    docker/run.sh scripts/package-eden.sh 1.0.0 public           # out/OMNI-STATION-v1.0.0.pkg

Without an edition (`package-eden.sh 0.8.0`) you get the tester edition without an ID under the
old name (`out/IV0000-OMNI00001_00-OMNISTATION00000.pkg`), as before.

Flag files in `/data/switch-emu/` (empty files unless said):
- `dev-mode-off` (tester edition) / `dev-mode-on` (public edition): what Settings > Tools > Dev mode
  writes. The other switches (`tester-mode-off`, ...) keep working underneath.
- `expiry-test-date`: one line `YYYY-MM-DD` used as "today" for the beta expiry, to see the message
  without changing the PS4's clock (e.g. `2026-12-25`). Delete it afterwards.

The boot trace says which edition runs (`edition: 0.8.0 tester edition, tester ID TOREX`), the
Dev mode state and the expiry check (`edition: beta expiry: today ... still running/ended`).

## If something goes wrong

- The PS4's `/data/switch-emu/logs/boot-trace.log` has a line for every step (`update: ...`):
  the check and its result, the download, the signature check, the install, the restart, and
  `dev: update: ...` lines for the update slot (starts counted, set aside after three failed
  starts).
- An update that didn't start is kept as `/data/switch-emu/update/eboot.bad` (`bad.txt` says
  why). The app doesn't offer that version again at start (Check for updates still can).
- Players can hold L1 while the app starts to run the installed version for that session.
- `/data/switch-emu/updater-off` (an empty file) turns off the check at start.

## Testing the updater without GitHub (developers)

Two files on the PS4 (`/data/switch-emu/`) make the app use a test release instead of GitHub.
They do nothing on players' consoles unless someone puts them there over FTP.

- `update-test-url`: one line, a URL used instead of the GitHub API. `https://`, `http://` (a
  server on your network) or `file:///data/...` (files on the PS4 itself). It must return JSON
  shaped like GitHub's release (`tag_name`, `body`, `assets` with `name`, `size`,
  `browser_download_url`), or 404 for "no release yet". With the test URL, the asset URLs may be
  `http://` or `file://` too; real releases are HTTPS only.
- `update-test-key`: one line, a test public key (64 hex digits), used only together with
  `update-test-url`. Make a test key with `tools/release/keygen /tmp/test-key.txt` (its `public`
  line) and sign with `tools/release/sign-eboot 0.7.1 out/eboot.bin /tmp/test-key.txt`.

Example `latest.json` for `file://`:

    {"tag_name": "v0.7.1", "body": "- Test update",
     "assets": [
       {"name": "eboot.bin", "size": 63000000, "browser_download_url": "file:///data/switch-emu/test-rel/eboot.bin"},
       {"name": "eboot.bin.sig", "size": 300, "browser_download_url": "file:///data/switch-emu/test-rel/eboot.bin.sig"}]}

(`size` of eboot.bin must be its real size in bytes, or left out.)
