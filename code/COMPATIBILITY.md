# Omni-Station compatibility (0.7.0 - 0.9.0)

Tested on a PS4 Slim with Omni-Station 0.7.0 - 0.9.0 test builds (2026-12-08 to 12-16), plus logs from two
testers (one PS4 Slim, one PS4 Pro). Most games were started by a script, played or left running for about
6 minutes, and checked for crashes and freezes; some were played for an hour or more. fps = frames per second
the game shows (Switch games mostly target 30 or 60). Your results may vary by firmware, settings and save.

**PS4 Pro: turn on Boost Mode** (PS4 Settings > System > Boost Mode). Omni-Station runs a Pro like a normal
PS4, and the CPU is what makes games slow. With Boost Mode the CPU is about 30% faster (seen in a tester's logs).

| Game | Status | fps seen | Notes |
|---|---|---|---|
| PICO PARK | Playable | 57-60 | Runs at full speed. Earlier rare freeze fixed in 0.6.0. |
| Metroid Dread | Playable | 45-60, 12-17 in the heaviest areas | Plays well. Some big areas drop to 12-17 fps: the game's own code is too heavy for one PS4 CPU core there. Memory, freeze and wrong-graphics-on-return fixes in 0.8.2. |
| Boomerang Fu | Playable | 30 (60 in menus) | A rare freeze (about 1 in 10 runs, a game-side lock problem) is fixed in 0.7.0. The first load after the menus takes about 30 s with a still picture: that is the game loading on one core, not a freeze - wait for it. |
| Mario + Rabbids Sparks of Hope | Playable | 27-30 | Close to the game's 30 fps target. |
| Celeste | Playable (tester) | 60 | Full speed; loading is slow. |
| Super Mario 3D World + Bowser's Fury | Playable (tester) | - | A tester played 23 minutes with no problem. |
| Super Mario Party Jamboree | Plays, can freeze | 23-35 | Plays, but can stop with a GPU hang (the picture freezes) after new effects show up. If it freezes, press the PS button and close the app. Fix after 1.0. |
| Animal Crossing: New Horizons | Runs | ~25 | Reaches the island intro; not tested further. |
| Super Mario Odyssey | Runs, slow | 15-21 | Playable but slow (CPU-bound). The OUT OF MEMORY crash in the Sand Kingdom (at the upside-down pyramid boss) is fixed in 0.8.3, but not yet checked again at that boss. |
| Mario Kart 8 Deluxe | Runs | 42-60 menus, 40-44 most races | Some tracks are slower (10-16 fps) the first time. **Miis need Switch firmware**: without firmware, a new save gets stuck at "select a Mii". Install firmware (see the Setup check). |
| Tomodachi Life | Runs (tester) | 25-30 | Once showed a black screen with sound on the first start; a restart fixed it. |
| The Legend of Zelda: Tears of the Kingdom | Runs, slow | 8-10 | Reaches gameplay; short loading pauses (5-10 s). Memory crash fixed in 0.6.0. |
| Super Mario 3D All-Stars | Not tested yet | - | Picking a game froze before 0.9.0 (the collection starts each game as a separate program). Fixed in 0.9.0-dev3, not yet tested on a PS4. Also check your dump: one tester's file was damaged. |
| Fire Emblem: Three Houses | Crashes | - | Crashes after about 20 s, every time. Known; will be looked at after 1.0. |
| Xenoblade Chronicles: Definitive Edition | Crashes at start | - | Crashes while loading at start (scene settings file). Known; after 1.0. You can try the flag `fs-read-unchunked` (an empty file `/data/switch-emu/fs-read-unchunked`) and tell us if it helps. |
| Ninjala | Doesn't get past the start | - | Online-only game: stops at the publisher logo (no Switch online service). |

Statuses: **Playable** = can be played start to end as far as tested. **Runs** = works, but slow or only partly
tested. **Plays, can freeze** = playable, with a known freeze. **Crashes** / **Doesn't get past the start** = not
usable. **(tester)** = from a tester's report, not tested by us.

Tested a game that isn't here? With tester mode on, Omni-Station saves a review and the log of every session in
`/data/switch-emu/tester/<game>/`. Send that folder with your report.
