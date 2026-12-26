# Omni-Station diagnosis relay

A small Cloudflare Worker at `https://report.omni-station.com`. It takes the opt-in reports that
Omni-Station 1.2.0+ sends (`externals/ps4sup/diagnosis.cpp`) and files them as GitHub issues on
`OlusenBg/Omni-Station`:

- **One issue per PS4 model and game.** The title is exactly `[PS4 Slim] Super Mario Odyssey [Diagnosis]`
  and the issue has the label `diagnosis`. A later report for the same model and game is added as a
  comment.
- **Checks.** Each report's headers, format and size are checked: 24 KiB at most, JSON only, exactly the
  app's fields, a real Omni-Station version (1.2.0 or newer). See "Anti-spam" below.
- **Limits** use Workers KV: 5 reports per install per day, 10 new comments per issue per day, a
  duplicate drop, and 300 reports in total per day. All can be changed in `wrangler.toml`.
- **What it stores.** Nothing about the sender: no IP address is read or kept. KV holds only keys that
  expire: the daily counters (2 days) and one small record per issue (30 days). The install ID is never
  published: the issue shows only 8 characters of its hash.
- **The GitHub token** comes only from the Worker secret `GITHUB_TOKEN`. It is never in the code or
  in `wrangler.toml`.

**Files:**

| File | What it is |
|---|---|
| `src/relay.js` | All the logic |
| `src/index.js` | The Worker's entry point |
| `wrangler.toml` | The settings |
| `test/relay.test.js` | Unit tests (no network) |
| `test/sample-report.json` | A report for manual tests |
| `PRIVACY.md` | The text for omni-station.com/privacy |

You run every command below yourself. Nothing here has been deployed.

## 0. Once: the tools

You need Node.js 18 or newer. Wrangler runs through `npx`, so there is nothing else to install.

```sh
cd src/tools/relay
npm test                    # the unit tests: 22 should pass
npx wrangler login          # opens the browser to sign in to Cloudflare
```

## 1. Test first: a test repository and `wrangler dev`

1. **Make a private test repository and the label.**

   ```sh
   gh repo create OlusenBg/omni-station-relay-test --private
   gh label create diagnosis --repo OlusenBg/omni-station-relay-test --color D93F0B --description "Automatic diagnosis reports"
   ```

2. **Make a fine-grained token for the test repository only.**
   1. On GitHub, go to Settings → Developer settings → Personal access tokens → Fine-grained tokens →
      **Generate new token**.
   2. Name: `omni-station-relay-test`. Expiration: 30 days.
   3. Repository access: **Only select repositories** → `OlusenBg/omni-station-relay-test`.
   4. Permissions → Repository permissions → **Issues: Read and write**. "Metadata: Read-only" is
      added by itself. Leave everything else at "No access".

3. **Store the token for local runs.** Create the file `src/tools/relay/.dev.vars` yourself, with this
   one line:

   ```
   GITHUB_TOKEN=github_pat_...your test token...
   ```

   `.gitignore` keeps it out of git. Never commit it.

4. **Run the relay on this PC**, using the `test` settings from `wrangler.toml` (the repository
   `OlusenBg/omni-station-relay-test`). Locally, wrangler simulates KV.

   ```sh
   npx wrangler dev --env test --ip 0.0.0.0 --port 8787
   ```

5. **In a second terminal, send the sample report twice.**

   The relay only takes requests that look like the app's, so curl must send the app's User-Agent.

   ```sh
   curl -s -X POST http://localhost:8787/v1/report -A 'Omni-Station/1.2.0-test' -H 'Content-Type: application/json' --data @test/sample-report.json
   curl -s -X POST http://localhost:8787/v1/report -A 'Omni-Station/1.2.0-test' -H 'Content-Type: application/json' --data @test/sample-report.json
   sed 's/"avg_fps": 24.5/"avg_fps": 20.5/' test/sample-report.json | curl -s -X POST http://localhost:8787/v1/report -A 'Omni-Station/1.2.0-test' -H 'Content-Type: application/json' --data @-
   ```

   - The first call answers `{"ok":true,"action":"created","issue":1}`. The issue
     `[PS4 Slim] Relay Test Game [Diagnosis]` appears in the test repository.
   - The second call is the same report, so it answers `"action":"duplicate"` with status 200. Nothing is
     posted.
   - The third call differs (20 fps instead of 24), so it answers `"action":"commented"`: the same issue
     gets a comment, and no new issue is made.
   - Bad input answers 400, a missing app User-Agent answers 403, a body over 24 KiB answers 413, and
     too many reports answer 429.

6. **Optional: from the PS4, against this PC.**
   1. Put one line in `/data/switch-emu/diagnosis-test-url` on the PS4:
      `http://<this PC's IP>:8787/v1/report`. A test URL may use plain http.
   2. Start Omni-Station and choose **Yes please**.
   3. Make a game crash, then start Omni-Station again. The report goes to the test repository.
      The test env also takes test builds numbered `XX.YY` (`ACCEPT_TEST_BUILDS`). The real relay
      takes only versions 1.2.0 and newer, so a test build's reports are refused there.
   4. Delete `diagnosis-test-url` afterwards.

## 2. The real one: deploy to report.omni-station.com

1. **Make the label in the real repository** (once).

   ```sh
   gh label create diagnosis --repo OlusenBg/Omni-Station --color D93F0B --description "Automatic diagnosis reports"
   ```

2. **Make a fine-grained token for the real repository only**, the same way as in part 1:
   - Name: `omni-station-relay`. Expiration: up to 1 year. Put a reminder in your calendar to renew it.
   - Repository access: **Only select repositories** → `OlusenBg/Omni-Station`.
   - Permissions: **Issues: Read and write** only.

3. **Make the KV namespace**, then copy the `id` it prints into **both** `id = "PUT_THE_ID..."` lines
   in `wrangler.toml`. The test env can share it: its keys don't collide.

   ```sh
   npx wrangler kv namespace create RELAY_KV
   ```

4. **Store the token as a Worker secret.** Paste the token when you are asked. It goes to Cloudflare
   only.

   ```sh
   npx wrangler secret put GITHUB_TOKEN
   ```

5. **Deploy.**

   ```sh
   npx wrangler deploy
   ```

   - **Route.** `wrangler.toml` has `report.omni-station.com` as a custom domain
     (`custom_domain = true`). If omni-station.com's DNS is on Cloudflare, the deploy creates the DNS
     record and the certificate by itself.
   - **If it doesn't:** in the Cloudflare dashboard, go to Workers & Pages → omni-station-relay →
     Settings → Domains & Routes → **Add** → Custom domain → `report.omni-station.com`.

6. **Check it.**

   ```sh
   curl -s https://report.omni-station.com/          # {"ok":true,"service":"omni-station-relay"}
   npx wrangler tail                                 # live log; shows errors such as a bad token
   ```

7. **Add the Cloudflare rate-limit rule** (see "Cloudflare WAF rate-limit rule" below).

8. **Publish the privacy page.** Put `PRIVACY.md` on the site at **omni-station.com/privacy**. The app's
   popup and its Settings row point there.

## Changing things later

| To change | Do this |
|---|---|
| A limit | Edit `[vars]` in `wrangler.toml`, then `npx wrangler deploy` |
| An expired token | Make a new one, then `npx wrangler secret put GITHUB_TOKEN` (no redeploy needed) |
| Stop taking reports | `npx wrangler delete`. The app keeps each report for 5 tries over its next starts, then drops it |
| A deleted issue | The relay's KV still has its number for up to 30 days. Delete the key `OlusenBg/Omni-Station\|issue:<title>` (Cloudflare dashboard → KV), or the next reports fail with 502 and are kept for later. Closed issues are fine: reports are added as comments |
| A spam wave got through | Lower `NEW_ISSUES_STOP_AT` / `MAX_PER_DAY` and deploy, or turn on the Cloudflare rule below. Delete the spam issues on GitHub and their `issue:` keys in KV |

## Anti-spam

The install ID is chosen by the app, so a spammer can make up a new one for every request. The
per-install limit alone can't stop that. These checks are in the Worker, in this order. A request
refused by one of them never reaches GitHub.

1. **Headers.** The `User-Agent` must start with `Omni-Station/` (the app sends
   `Omni-Station/<version>`, see `updater.cpp`), else 403. The `Content-Type` must be
   `application/json`, else 415. These are easy to fake. They only stop browsers, forms and casual
   scripts.
2. **Format.** The body must have exactly the app's 12 fields, else 400. In particular:
   - `app_version` must be a real Omni-Station version, 1.2.0 or newer, with an optional `-suffix`
     (`1.2.0`, `1.2.0-dev3`). A leading `v` is allowed and removed.
   - `title_id` must be 16 hex digits starting with `01`. The app always sends one.
   - `model` must be `PS4`, `PS4 Slim` or `PS4 Pro`.
3. **Duplicates.** A report is dropped if it is the same as one posted on the same issue in the last
   24 hours. "The same" means the same title ID, game version, app version, kind (crash or slow),
   whole fps (24.1 and 24.9 count as the same) and crash summary. The answer is 200
   `{"ok":true,"action":"duplicate","issue":N}`, so the app deletes its copy. Nothing is posted and no
   limit is used up.
4. **Per install:** `MAX_PER_INSTALL_PER_DAY` (5) reports per install per day, then 429.
5. **Per issue:** `MAX_COMMENTS_PER_ISSUE_PER_DAY` (10) new comments on one issue per UTC day, then
   429. Nothing is posted.
6. **Global brake, in two steps.**
   - **New issues stop** once today's total of filed reports reaches `NEW_ISSUES_STOP_AT` (200). A
     report for a game that has no issue yet then gets 429, and GitHub isn't even searched.
   - **Comments on issues that already exist go on** (within the per-issue cap) until the total
     reaches `MAX_PER_DAY` (300). That is the hard ceiling for everything, comments included.

   Why a hard ceiling for comments too: issues pile up over the days, so "10 comments × every issue"
   has no upper limit. Why 300: the Workers KV free plan allows 1,000 writes a day, and each filed
   report writes 3 keys (the install counter, the daily total and the issue's record). Duplicates and
   refused requests write nothing.

A spammer who rotates install IDs and game names can still fill the day's budget: at most 200 junk
issues and 300 reports a day. After that, real reports wait on the PS4 (429 means "try again at a
later start", up to 5 tries) until the next UTC day. The Cloudflare rule below stops one machine
from doing even that quickly.

**What KV holds** (every key expires, every key starts with the repository name):

| Key | Value | Expires |
|---|---|---|
| `<repo>\|rl:<day>:<install ID>` | that install's count today | 2 days |
| `<repo>\|rl:<day>:all` | today's total | 2 days |
| `<repo>\|issue:<title>` | `{"n":issue number,"d":day,"c":comments that day,"h":[[fingerprint,time],...]}`, at most 24 fingerprints of 16 hex digits | 30 days, renewed by each report |

When an issue's record has expired, the next report finds the issue again on GitHub by its title.

## Cloudflare WAF rate-limit rule

This rule runs before the Worker and limits each IP address. Cloudflare counts the IPs itself. The
Worker never sees them. The free plan allows one rate-limiting rule.

1. In the Cloudflare dashboard, open **omni-station.com**, then go to **Security → WAF → Rate limiting
   rules → Create rule**.
2. **Rule name:** `relay reports`.
3. **If incoming requests match:** use "Edit expression" and paste:

   ```
   (http.host eq "report.omni-station.com" and http.request.uri.path eq "/v1/report")
   ```

   Or with the fields: Hostname equals `report.omni-station.com` **and** URI Path equals `/v1/report`.
4. **With the same characteristics:** IP (the only choice on the free plan).
5. **When rate exceeds:** 10 requests per 1 minute. The app sends at most 3 reports per start, so a
   real PS4 never comes near this.
6. **Then take action:** Block, **for 10 minutes**.
7. **Deploy.**

The free plan may offer only short periods and block times (for example 10 seconds). Then choose the
closest it allows, such as 3 requests per 10 seconds with a 10-second block. That still slows a flood
from one machine a lot, and the Worker's own limits do the rest.

Check it: Security → Events shows the blocked requests.

## What the app sends

A POST to `/v1/report` with `Content-Type: application/json` and `User-Agent: Omni-Station/<version>`:

```json
{
  "v": 1,
  "install_id": "32 lowercase hex digits, random, made once per install",
  "kind": "crash | slow",
  "model": "PS4 | PS4 Slim | PS4 Pro",
  "game": "the game's name",
  "title_id": "0100000000010000  (16 hex digits, starts with 01)",
  "game_version": "1.3.0",
  "app_version": "1.2.0  (1.2.0 or newer, optional -suffix)",
  "avg_fps": 12.3,
  "minutes": 14,
  "crash": "crash.log's last entry (no registers), or empty",
  "trace": "the last 40 lines of the boot trace, scrubbed"
}
```

**Answers:**

| Status | Meaning | What the app does |
|---|---|---|
| 201 | Filed (`created` or `commented`) | Deletes the report |
| 200 | A duplicate (`duplicate`): already posted in the last 24 h | Deletes the report |
| 400 / 403 / 413 / 415 | Refused | Drops the report |
| 429, 5xx or no answer | Not filed this time (a limit, GitHub down) | Keeps the report for its next start (5 tries in all, then drops it) |
