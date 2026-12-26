// Omni-Station diagnosis relay (1.1.0, agent BC): a Cloudflare Worker at report.omni-station.com.
//
// The PS4 app (externals/ps4sup/diagnosis.cpp) POSTs an opt-in report as JSON to /v1/report. This
// Worker checks its format and size, rate-limits each install ID (Workers KV), and files it on GitHub:
// one issue per PS4 model and game, titled exactly "[PS4 Slim] Super Mario Odyssey [Diagnosis]" with
// the label "diagnosis"; later reports for the same model and game become comments on it.
//
// Secrets: the GitHub token comes only from the Worker secret GITHUB_TOKEN (wrangler secret put);
// it is never in this code or in wrangler.toml. Nothing is stored about the sender: no IP address is
// read or kept (no CF-Connecting-IP / X-Forwarded-For); KV holds only expiring keys: daily counters
// (by install ID and in total, 2 days) and one record per issue (its number, today's comment count
// and short fingerprints of the last day's reports, 30 days, renewed by each report).
//
// Anti-spam (1.2.0, agent BL), in this order - see README.md "Anti-spam":
//   1. User-Agent "Omni-Station/<version>" and Content-Type application/json (what the app sends).
//   2. Strict format: exactly the app's fields, app_version >= 1.2.0, title_id 01 + 14 hex digits.
//   3. Duplicate drop: the same report on the same issue within 24 h -> 200 "duplicate" (the app
//      deletes it), nothing posted, no counter used.
//   4. Per install per day (MAX_PER_INSTALL_PER_DAY), 429.
//   5. Per issue per day: at most MAX_COMMENTS_PER_ISSUE_PER_DAY new comments, 429.
//   6. Global brake: new issues only while today's total < NEW_ISSUES_STOP_AT; comments on known
//      issues go on until MAX_PER_DAY, the hard ceiling for everything, 429.

export const MAX_BODY_BYTES = 24 * 1024;
export const MODELS = ["PS4", "PS4 Slim", "PS4 Pro"];
export const KINDS = ["crash", "slow"];
export const FIELDS = ["v", "install_id", "kind", "model", "game", "title_id", "game_version", "app_version",
  "avg_fps", "minutes", "crash", "trace"];
export const MIN_APP_VERSION = [1, 2, 0];
export const DAY_TTL = 2 * 86400;          // daily counters
export const ISSUE_TTL = 30 * 86400;       // an issue's record (renewed by each report)
export const DUPLICATE_WINDOW_MS = 24 * 3600 * 1000;

export class HttpError extends Error {
  constructor(status, message) {
    super(message);
    this.status = status;
  }
}

function isString(v, max) {
  return typeof v === "string" && v.length <= max;
}

// Control characters out, spaces collapsed, trimmed, cut to max.
export function clean(text, max) {
  return String(text)
    .replace(/[\u0000-\u001f\u007f-\u009f\u200b-\u200f\u2028-\u202e\u2066-\u2069]/g, " ")
    .replace(/\s+/g, " ")
    .trim()
    .slice(0, max);
}

// The game's name as it may appear in an issue title / table: no markdown or mention characters.
export function cleanGame(text) {
  return clean(String(text).replace(/[<>@#`*_|[\]\\]/g, " "), 100) || "Unknown game";
}

// A second scrub on the relay (the app already scrubs): IPv4, e-mail addresses, MACs, UUIDs and long
// hex IDs (16+ digits, except Switch title IDs 01... and 0x-prefixed addresses), /user/home/<id>.
export function scrub(text) {
  return String(text)
    .replace(/[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}/g, "<email>")
    .replace(/\b(?:\d{1,3}\.){3}\d{1,3}\b/g, "<ip>")
    .replace(/\b[0-9A-Fa-f]{2}(?:[:-][0-9A-Fa-f]{2}){5}\b/g, "<mac>")
    .replace(/\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b/g, "<id>")
    .replace(/(^|[^0-9A-Za-z])([0-9A-Fa-f]{16,})(?![0-9A-Za-z])/g, (m, pre, hex) =>
      hex.length === 16 && hex.startsWith("01") ? m : pre + "<id>")
    .replace(/\/user\/home\/[^/\s"]+/g, "/user/home/<id>");
}

// Text for a fenced code block: no way to close the fence early, no mentions.
export function codeBlock(text) {
  return scrub(text).replace(/`{3,}/g, "'''").replace(/@/g, "(at)");
}

// "1.2.0", "1.2.0-dev3", "v1.2.0" -> "1.2.0..." if it is a real Omni-Station version >= 1.2.0, else
// null. With acceptTestBuilds (the test env only), package-eden.sh's test-build numbers "XX.YY" too.
export function appVersionOk(v, acceptTestBuilds = false) {
  if (typeof v !== "string" || v.length > 40) return null;
  if (acceptTestBuilds && /^\d{2}\.\d{2}$/.test(v)) return v;
  const m = /^[vV]?(\d{1,3})\.(\d{1,3})\.(\d{1,3})(-[0-9A-Za-z][0-9A-Za-z.]{0,23})?$/.exec(v);
  if (!m) return null;
  const nums = [m[1], m[2], m[3]].map(Number);
  for (let i = 0; i < 3; i++) {
    if (nums[i] > MIN_APP_VERSION[i]) break;
    if (nums[i] < MIN_APP_VERSION[i]) return null;
  }
  return v.replace(/^[vV]/, "");
}

// Checks a parsed report; returns the cleaned fields or throws HttpError(400).
export function validateReport(r, { acceptTestBuilds = false } = {}) {
  const bad = (why) => {
    throw new HttpError(400, "bad report: " + why);
  };
  if (!r || typeof r !== "object" || Array.isArray(r)) bad("not an object");
  for (const k of Object.keys(r)) if (!FIELDS.includes(k)) bad("unknown field");
  if (r.v !== 1) bad("version");
  if (!isString(r.install_id, 32) || !/^[0-9a-f]{32}$/.test(r.install_id)) bad("install_id");
  if (!KINDS.includes(r.kind)) bad("kind");
  if (!MODELS.includes(r.model)) bad("model");
  if (!isString(r.game, 200) || !clean(r.game, 100)) bad("game");
  // (the app always sends 16 hex digits: yuzu.cpp's "diagnosis: game {:016X}"; Switch titles start 01)
  if (!isString(r.title_id, 16) || !/^01[0-9A-Fa-f]{14}$/.test(r.title_id)) bad("title_id");
  if (!isString(r.game_version, 32) || !/^[\w.\- ()]*$/.test(r.game_version)) bad("game_version");
  const appVersion = appVersionOk(r.app_version, acceptTestBuilds);
  if (!appVersion) bad("app_version (Omni-Station 1.2.0 or newer)");
  if (typeof r.avg_fps !== "number" || !Number.isFinite(r.avg_fps) || r.avg_fps < 0 || r.avg_fps > 1000) bad("avg_fps");
  if (!Number.isInteger(r.minutes) || r.minutes < 0 || r.minutes > 100000) bad("minutes");
  if (!isString(r.crash, 6000)) bad("crash");
  if (!isString(r.trace, 20000)) bad("trace");
  // (the app sends "%.1f" of an average under 15: 14.96 arrives as 15.0, so 15.0 itself is allowed)
  if (r.kind === "slow" && r.avg_fps > 15) bad("a slow report needs an average under 15 fps");
  return {
    install_id: r.install_id,
    kind: r.kind,
    model: r.model,
    game: cleanGame(r.game),
    title_id: r.title_id.toUpperCase(),
    game_version: clean(r.game_version, 32) || "unknown",
    app_version: appVersion,
    avg_fps: Math.round(r.avg_fps * 10) / 10,
    minutes: r.minutes,
    crash: r.crash,
    trace: r.trace,
  };
}

// "[PS4 Slim] Super Mario Odyssey [Diagnosis]"
export function issueTitle(report) {
  return `[${report.model}] ${report.game} [Diagnosis]`;
}

async function sha256Hex(text) {
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text));
  return [...new Uint8Array(digest)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

// The issue body / comment. The install ID itself is never published: only 8 digits of its hash, so
// repeat reports from one PS4 can be told apart from many PS4s.
export async function reportMarkdown(report) {
  const who = (await sha256Hex("omni-station-install:" + report.install_id)).slice(0, 8);
  const what = report.kind === "crash" ? "The game crashed" : "The game ran slowly";
  const lines = [
    `**${what}** - automatic diagnosis report (opt-in, sent by the app).`,
    "",
    "| | |",
    "|---|---|",
    `| PS4 model | ${report.model} |`,
    `| Game | ${report.game} |`,
    `| Title ID | ${report.title_id || "unknown"} |`,
    `| Game version | ${report.game_version} |`,
    `| Omni-Station | ${report.app_version} |`,
    `| Average fps | ${report.avg_fps.toFixed(1)} over ${report.minutes} min with frames |`,
    `| Reporter | \`${who}\` (anonymous) |`,
    "",
  ];
  if (report.crash.trim()) {
    lines.push("<details><summary>Crash summary (crash.log)</summary>", "", "```", codeBlock(report.crash.trim()), "```", "</details>", "");
  }
  if (report.trace.trim()) {
    lines.push("<details><summary>Last lines of the log (boot-trace)</summary>", "", "```", codeBlock(report.trace.trim()), "```", "</details>", "");
  }
  return lines.join("\n");
}

// --- KV: rate limits, issue records, duplicates ----------------------------------------------------

function today() {
  return new Date().toISOString().slice(0, 10);
}

// Every key starts with the repository, so the test env can share the namespace with the real one
// (same titles and the same "all" counter would otherwise collide).
function kvKey(env, key) {
  return repoOf(env) + "|" + key;
}

function intVar(env, name, fallback) {
  const n = parseInt(env[name] ?? "", 10);
  return Number.isFinite(n) && n >= 0 ? n : fallback;
}

export function limitsOf(env) {
  const perDay = intVar(env, "MAX_PER_DAY", 300);
  return {
    perInstall: intVar(env, "MAX_PER_INSTALL_PER_DAY", 5),
    perDay,
    newIssuesStopAt: Math.min(intVar(env, "NEW_ISSUES_STOP_AT", 200), perDay),
    perIssue: intVar(env, "MAX_COMMENTS_PER_ISSUE_PER_DAY", 10),
  };
}

// What makes two reports "the same" on one issue (the issue = model + game): title ID, game version,
// app version, kind, whole fps and the crash summary. 16 hex digits of a SHA-256.
export async function reportFingerprint(report) {
  const key = JSON.stringify([report.title_id, report.game_version, report.app_version, report.kind,
    Math.floor(report.avg_fps), report.crash.trim()]);
  return (await sha256Hex("omni-station-report:" + key)).slice(0, 16);
}

// The record kept for an issue: { n: issue number, d: UTC day, c: comments that day,
// h: [[fingerprint, ms], ...] of the last 24 h }. A plain number (older format) is read too.
export async function readIssueRecord(env, title) {
  const raw = await env.RELAY_KV.get(kvKey(env, "issue:" + title));
  if (!raw) return null;
  if (/^\d+$/.test(raw)) return { n: parseInt(raw, 10), d: "", c: 0, h: [] };
  try {
    const r = JSON.parse(raw);
    if (!r || !Number.isInteger(r.n) || r.n <= 0) return null;
    return { n: r.n, d: String(r.d || ""), c: Number.isInteger(r.c) ? r.c : 0, h: Array.isArray(r.h) ? r.h : [] };
  } catch {
    return null;
  }
}

async function writeIssueRecord(env, title, rec) {
  await env.RELAY_KV.put(kvKey(env, "issue:" + title), JSON.stringify(rec), { expirationTtl: ISSUE_TTL });
}

// Today's counters; throws 429 when this install is over its limit or the hard daily total is reached.
async function readCounters(env, installId, limits) {
  const day = today();
  const installKey = kvKey(env, `rl:${day}:${installId}`);
  const globalKey = kvKey(env, `rl:${day}:all`);
  const [mine, all] = await Promise.all([env.RELAY_KV.get(installKey), env.RELAY_KV.get(globalKey)]);
  const counters = { installKey, globalKey, mine: parseInt(mine || "0", 10), total: parseInt(all || "0", 10) };
  if (counters.mine >= limits.perInstall) throw new HttpError(429, "too many reports from this install today");
  if (counters.total >= limits.perDay) throw new HttpError(429, "too many reports today");
  return counters;
}

// Counted before GitHub is called (a failing GitHub still uses up the count, so it can't be hammered).
// (KV is eventually consistent: a burst can slip a few past a limit; fine for this use)
async function countReport(env, counters) {
  await Promise.all([
    env.RELAY_KV.put(counters.installKey, String(counters.mine + 1), { expirationTtl: DAY_TTL }),
    env.RELAY_KV.put(counters.globalKey, String(counters.total + 1), { expirationTtl: DAY_TTL }),
  ]);
}

// --- GitHub ----------------------------------------------------------------------------------------

export function repoOf(env) {
  const repo = env.GITHUB_REPO || "";
  if (!/^[\w.-]+\/[\w.-]+$/.test(repo)) throw new HttpError(500, "GITHUB_REPO is not owner/name");
  return repo;
}

async function github(env, fetchFn, method, path, body) {
  if (!env.GITHUB_TOKEN) throw new HttpError(500, "the GITHUB_TOKEN secret is not set");
  const res = await fetchFn("https://api.github.com" + path, {
    method,
    headers: {
      Authorization: `Bearer ${env.GITHUB_TOKEN}`,
      Accept: "application/vnd.github+json",
      "X-GitHub-Api-Version": "2022-11-28",
      "User-Agent": "omni-station-relay",
      ...(body ? { "Content-Type": "application/json" } : {}),
    },
    body: body ? JSON.stringify(body) : undefined,
  });
  if (!res.ok) {
    const text = await res.text().catch(() => "");
    throw new HttpError(502, `GitHub ${method} ${path.split("?")[0]}: ${res.status} ${text.slice(0, 200)}`);
  }
  return res.status === 204 ? null : res.json();
}

// The issue for this title on GitHub: the repo's "diagnosis" issues (open and closed, newest first, up
// to 500), else null. Only used when KV has no record (a new title, or a record that expired).
export async function findIssue(env, fetchFn, title) {
  const repo = repoOf(env);
  for (let page = 1; page <= 5; page++) {
    const issues = await github(env, fetchFn, "GET",
      `/repos/${repo}/issues?labels=diagnosis&state=all&per_page=100&page=${page}`);
    if (!Array.isArray(issues)) break;
    const hit = issues.find((i) => !i.pull_request && i.title === title);
    if (hit) return hit.number;
    if (issues.length < 100) break;
  }
  return null;
}

// Files a checked report, or answers "duplicate", or throws 429/5xx. The order keeps spam cheap:
// duplicates use nothing; nothing reaches GitHub over a limit; KV writes per filed report: 3.
export async function fileReport(env, fetchFn, report) {
  const repo = repoOf(env);
  const limits = limitsOf(env);
  const title = issueTitle(report);
  const now = Date.now();
  const day = today();
  const fingerprint = await reportFingerprint(report);
  let rec = await readIssueRecord(env, title);
  if (rec) {
    rec.h = rec.h.filter((e) => Array.isArray(e) && typeof e[1] === "number" && now - e[1] < DUPLICATE_WINDOW_MS);
    if (rec.h.some((e) => e[0] === fingerprint)) return { action: "duplicate", issue: rec.n };
  }
  const counters = await readCounters(env, report.install_id, limits);
  if (!rec) {
    // Global brake: past NEW_ISSUES_STOP_AT no new issues (and no GitHub lookup for unknown titles).
    if (counters.total >= limits.newIssuesStopAt) throw new HttpError(429, "no new issues today, try again later");
    const found = await findIssue(env, fetchFn, title);
    if (found) rec = { n: found, d: day, c: 0, h: [] };
  }
  if (rec) {
    if (rec.d !== day) rec.d = day, rec.c = 0;
    if (rec.c >= limits.perIssue) throw new HttpError(429, "this issue has enough reports today");
  }
  await countReport(env, counters);
  const body = await reportMarkdown(report);
  let result;
  if (rec) {
    await github(env, fetchFn, "POST", `/repos/${repo}/issues/${rec.n}/comments`, { body });
    rec.c += 1;
    result = { action: "commented", issue: rec.n };
  } else {
    const created = await github(env, fetchFn, "POST", `/repos/${repo}/issues`, { title, body, labels: ["diagnosis"] });
    rec = { n: created.number, d: day, c: 0, h: [] };
    result = { action: "created", issue: created.number };
  }
  rec.h = [...rec.h, [fingerprint, now]].slice(-24);
  await writeIssueRecord(env, title, rec);
  return result;
}

// --- the request -----------------------------------------------------------------------------------

function json(status, value) {
  return new Response(JSON.stringify(value), {
    status,
    headers: { "Content-Type": "application/json; charset=utf-8" },
  });
}

export async function handle(request, env, fetchFn = fetch) {
  try {
    const url = new URL(request.url);
    if (url.pathname === "/" && request.method === "GET") return json(200, { ok: true, service: "omni-station-relay" });
    if (url.pathname !== "/v1/report") throw new HttpError(404, "not found");
    if (request.method !== "POST") throw new HttpError(405, "POST only");
    // (the app: updater.cpp FetchOnce, User-Agent "Omni-Station/" + version, Content-Type application/json)
    const agent = request.headers.get("User-Agent") || "";
    if (!/^Omni-Station\/\S/.test(agent)) throw new HttpError(403, "reports come from the Omni-Station app");
    const type = request.headers.get("Content-Type") || "";
    if (!/^application\/json\s*(;|$)/i.test(type)) throw new HttpError(415, "JSON only");
    const declared = parseInt(request.headers.get("Content-Length") || "0", 10);
    if (declared > MAX_BODY_BYTES) throw new HttpError(413, "too large");
    const raw = await request.arrayBuffer();
    if (raw.byteLength > MAX_BODY_BYTES) throw new HttpError(413, "too large");
    let parsed;
    try {
      parsed = JSON.parse(new TextDecoder().decode(raw));
    } catch {
      throw new HttpError(400, "bad report: not JSON");
    }
    const report = validateReport(parsed, { acceptTestBuilds: env.ACCEPT_TEST_BUILDS === "1" });
    const result = await fileReport(env, fetchFn, report);
    // 200 for a duplicate: the app deletes the report (any 2xx) and nothing was posted
    return json(result.action === "duplicate" ? 200 : 201, { ok: true, ...result });
  } catch (e) {
    const status = e instanceof HttpError ? e.status : 500;
    if (status >= 500) console.log("relay error:", e && e.message ? e.message : String(e));
    // (details of a server-side failure stay in the Worker's log, not in the answer)
    return json(status, { ok: false, error: status >= 500 ? "server error, try again later" : e.message });
  }
}
