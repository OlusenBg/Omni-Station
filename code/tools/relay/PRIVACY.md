# Omni-Station privacy

*Last updated: December 2026.*

Omni-Station can send **crash and performance reports** to help speed up its development. This is
**off unless you say yes**. The app asks once, and you can change your answer at any time in
**Settings → System → Send reports**.

## If you choose "No thank you"

Nothing is collected, saved for sending or sent. Omni-Station keeps only your answer.

## If you choose "Yes please"

Omni-Station sends a short report in two cases:

- when a game **crashes**, or
- when a game runs **below 15 frames per second on average** over at least 5 minutes of play.

The report is sent the next time you start Omni-Station. If it can't be sent, it waits on your PS4
for up to 5 tries.

### What a report contains

- **Your PS4 model:** PS4, PS4 Slim or PS4 Pro.
- **The game:** its name, title ID and version.
- **Omni-Station:** its version.
- **How it ran:** the average frame rate and the number of minutes played.
- **The crash summary**, if it crashed: where in Omni-Station's code it happened, as code addresses.
- **The last 40 lines of Omni-Station's own log** from that session. These are technical messages
  about the emulator, and they can include the game's file name.
- **A random install ID.** It is made once when you say yes and deleted when you say no. It isn't
  tied to your PS4 or your account. It only lets us limit how many reports one install can send, and
  tell repeat reports from one install apart from reports by many.

### What a report never contains

- Your PSN name or account, or the name of your Switch profile. Lines that mention them are removed
  before sending.
- Anything that identifies your console: serial numbers, console IDs, MAC addresses.
- Your saves, your game files, your keys or your firmware.

## Reports are public

1. Reports go over an encrypted connection (HTTPS) to our relay at `report.omni-station.com`, which
   runs on Cloudflare Workers.
2. The relay checks each report and posts it as an issue or a comment in the **public** GitHub
   repository [OlusenBg/Omni-Station](https://github.com/OlusenBg/Omni-Station/issues?q=label%3Adiagnosis),
   with the label `diagnosis`. **Anyone can read what a report contains.**
3. The install ID itself is not published. The issue shows only a short code made from it.

## Your IP address

Like every website, the connection to `report.omni-station.com` comes from your IP address.
**Cloudflare**, which runs the relay, sees it and uses it to block floods: too many requests from one
address in a short time are refused for a while.

**Our relay never reads or stores your IP address**, and it never appears in a report or on GitHub.

## What the relay keeps

Only small records that delete themselves:

- **Counters** per install ID and in total for the day, so that no one can send too many reports.
  Deleted after 2 days.
- **For each GitHub issue:** its number, how many reports it got today, and short fingerprints of the
  last day's reports, so the same report isn't posted twice. Deleted 30 days after the last report
  for that game.

Cloudflare and GitHub process data as described in their own privacy policies.

## Turning reports off

Choose **Off** in **Settings → System → Send reports**. Nothing more is sent. Reports still waiting
on your PS4 and your install ID are deleted at once.

Reports that were already posted stay public on GitHub. To have one removed, open an issue on
[GitHub](https://github.com/OlusenBg/Omni-Station/issues). Say which game and PS4 model it was, and
roughly when it happened.

## Questions

Open an issue at https://github.com/OlusenBg/Omni-Station/issues.
