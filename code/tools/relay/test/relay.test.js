// Unit tests for the relay (no network: GitHub is a mock fetch, KV an in-memory map).
//   node --test test/        (or: npm test)
import { test } from "node:test";
import assert from "node:assert/strict";
import { handle, scrub, issueTitle, validateReport, cleanGame, MAX_BODY_BYTES } from "../src/relay.js";

function memoryKv() {
  const map = new Map();
  return {
    map,
    async get(k) { return map.has(k) ? map.get(k) : null; },
    opts: new Map(),
    async put(k, v, o) { map.set(k, String(v)); this.opts.set(k, o); },
  };
}

// A fake GitHub: issues kept in memory; every call recorded.
function fakeGitHub({ failWith = 0 } = {}) {
  const issues = [];
  const calls = [];
  const fetchFn = async (url, init = {}) => {
    const u = new URL(url);
    const method = init.method || "GET";
    calls.push({ method, path: u.pathname + u.search, headers: init.headers, body: init.body ? JSON.parse(init.body) : null });
    if (failWith) return new Response("nope", { status: failWith });
    let m;
    if (method === "GET" && (m = u.pathname.match(/^\/repos\/([^/]+\/[^/]+)\/issues$/))) {
      const page = parseInt(u.searchParams.get("page") || "1", 10);
      const list = issues.filter((i) => i.labels.includes("diagnosis")).slice().reverse();
      return Response.json(list.slice((page - 1) * 100, page * 100));
    }
    if (method === "POST" && (m = u.pathname.match(/^\/repos\/([^/]+\/[^/]+)\/issues$/))) {
      const b = JSON.parse(init.body);
      const issue = { number: issues.length + 1, title: b.title, body: b.body, labels: b.labels || [], comments: [] };
      issues.push(issue);
      return Response.json(issue, { status: 201 });
    }
    if (method === "POST" && (m = u.pathname.match(/^\/repos\/([^/]+\/[^/]+)\/issues\/(\d+)\/comments$/))) {
      const issue = issues.find((i) => i.number === parseInt(m[2], 10));
      if (!issue) return new Response("not found", { status: 404 });
      issue.comments.push(JSON.parse(init.body).body);
      return Response.json({ id: issue.comments.length }, { status: 201 });
    }
    return new Response("unexpected " + method + " " + u.pathname, { status: 500 });
  };
  return { issues, calls, fetchFn };
}

function env(kv = memoryKv()) {
  return { GITHUB_TOKEN: "test-token-not-real", GITHUB_REPO: "OlusenBg/relay-test", MAX_PER_INSTALL_PER_DAY: "3", MAX_PER_DAY: "10", RELAY_KV: kv };
}

function report(over = {}) {
  return {
    v: 1,
    install_id: "0123456789abcdef0123456789abcdef",
    kind: "crash",
    model: "PS4 Slim",
    game: "Super Mario Odyssey",
    title_id: "0100000000010000",
    game_version: "1.3.0",
    app_version: "1.2.0",
    avg_fps: 28.4,
    minutes: 12,
    crash: "=== signal 11 (code 2), fault address 0x0, thread GPU\nrip 0x8001234 elf 0x401234\n",
    trace: "[ 1.000] perf: game 28.0 fps\n[ 2.000] net: 10.0.0.42 user 5a17c0de-1234-4abc-8def-0123456789ab\n",
    ...over,
  };
}

function post(body, headers = {}) {
  const text = typeof body === "string" ? body : JSON.stringify(body);
  return new Request("https://report.omni-station.com/v1/report", {
    method: "POST",
    headers: { "User-Agent": "Omni-Station/1.2.0", "Content-Type": "application/json", "Content-Length": String(new TextEncoder().encode(text).length), ...headers },
    body: text,
  });
}

test("first report creates the issue with the exact title and the label", async () => {
  const gh = fakeGitHub();
  const res = await handle(post(report()), env(), gh.fetchFn);
  assert.equal(res.status, 201);
  assert.deepEqual(await res.json(), { ok: true, action: "created", issue: 1 });
  assert.equal(gh.issues.length, 1);
  assert.equal(gh.issues[0].title, "[PS4 Slim] Super Mario Odyssey [Diagnosis]");
  assert.deepEqual(gh.issues[0].labels, ["diagnosis"]);
  const create = gh.calls.find((c) => c.method === "POST");
  assert.equal(create.headers.Authorization, "Bearer test-token-not-real");
  assert.equal(create.path, "/repos/OlusenBg/relay-test/issues");
});

test("a repeat report for the same model and game adds a comment", async () => {
  const gh = fakeGitHub();
  const e = env();
  await handle(post(report()), e, gh.fetchFn);
  const res = await handle(post(report({ install_id: "ffffffffffffffffffffffffffffffff", kind: "slow", avg_fps: 9.5 })), e, gh.fetchFn);
  assert.equal(res.status, 201);
  assert.deepEqual(await res.json(), { ok: true, action: "commented", issue: 1 });
  assert.equal(gh.issues.length, 1);
  assert.equal(gh.issues[0].comments.length, 1);
  assert.match(gh.issues[0].comments[0], /ran slowly/);
});

test("an existing issue is found on GitHub when KV doesn't know it (e.g. a new namespace)", async () => {
  const gh = fakeGitHub();
  await handle(post(report()), env(), gh.fetchFn);
  const res = await handle(post(report()), env(memoryKv()), gh.fetchFn); // fresh KV
  assert.deepEqual(await res.json(), { ok: true, action: "commented", issue: 1 });
  assert.equal(gh.issues.length, 1);
});

test("other model or other game: a new issue", async () => {
  const gh = fakeGitHub();
  const e = env();
  await handle(post(report()), e, gh.fetchFn);
  await handle(post(report({ model: "PS4 Pro" })), e, gh.fetchFn);
  await handle(post(report({ game: "Metroid Dread" })), e, gh.fetchFn);
  assert.deepEqual(gh.issues.map((i) => i.title), [
    "[PS4 Slim] Super Mario Odyssey [Diagnosis]",
    "[PS4 Pro] Super Mario Odyssey [Diagnosis]",
    "[PS4 Slim] Metroid Dread [Diagnosis]",
  ]);
});

test("the body: table, code blocks, scrubbed, no raw install ID, no mentions", async () => {
  const gh = fakeGitHub();
  await handle(post(report({ trace: "hi @someone ``` x\n" + report().trace })), env(), gh.fetchFn);
  const body = gh.issues[0].body;
  assert.match(body, /\| PS4 model \| PS4 Slim \|/);
  assert.match(body, /\| Title ID \| 0100000000010000 \|/);
  assert.match(body, /\| Average fps \| 28\.4 over 12 min/);
  assert.ok(!body.includes("0123456789abcdef0123456789abcdef"), "install ID not published");
  assert.ok(!body.includes("10.0.0.42") && body.includes("<ip>"));
  assert.ok(!body.includes("5a17c0de") && body.includes("<id>"));
  assert.ok(!body.includes("@someone"));
  assert.equal(body.match(/```/g).length, 4, "only our own fences");
});

test("format checks: 400", async () => {
  const gh = fakeGitHub();
  const bads = [
    "not json",
    JSON.stringify([1, 2]),
    JSON.stringify(report({ v: 2 })),
    JSON.stringify(report({ install_id: "xyz" })),
    JSON.stringify(report({ model: "PS5" })),
    JSON.stringify(report({ kind: "other" })),
    JSON.stringify(report({ game: "" })),
    JSON.stringify(report({ title_id: "12345" })),
    JSON.stringify(report({ avg_fps: "fast" })),
    JSON.stringify(report({ minutes: 1.5 })),
    JSON.stringify(report({ kind: "slow", avg_fps: 30 })),
    JSON.stringify(report({ app_version: "<script>" })),
  ];
  for (const b of bads) {
    const res = await handle(post(b), env(), gh.fetchFn);
    assert.equal(res.status, 400, b.slice(0, 60));
  }
  assert.equal(gh.calls.length, 0, "GitHub never called");
});

test("size, method, path and type checks", async () => {
  const gh = fakeGitHub();
  const big = JSON.stringify(report({ trace: "x".repeat(MAX_BODY_BYTES) }));
  assert.equal((await handle(post(big), env(), gh.fetchFn)).status, 413);
  assert.equal((await handle(new Request("https://r/v1/report"), env(), gh.fetchFn)).status, 405);
  assert.equal((await handle(new Request("https://r/other", { method: "POST" }), env(), gh.fetchFn)).status, 404);
  assert.equal((await handle(post(report(), { "Content-Type": "text/plain" }), env(), gh.fetchFn)).status, 415);
  assert.equal((await handle(new Request("https://r/"), env(), gh.fetchFn)).status, 200);
  assert.equal(gh.calls.length, 0);
});

test("rate limit per install ID and per day: 429", async () => {
  const gh = fakeGitHub();
  const e = env();
  // (1.2.0: each report differs in whole fps, so none is dropped as a duplicate)
  for (let i = 0; i < 3; i++) assert.equal((await handle(post(report({ avg_fps: i })), e, gh.fetchFn)).status, 201);
  assert.equal((await handle(post(report({ avg_fps: 3 })), e, gh.fetchFn)).status, 429);
  // other installs until the daily total (10)
  for (let i = 0; i < 7; i++) {
    const id = String(i).repeat(32).slice(0, 32).replace(/[^0-9a-f]/g, "a");
    assert.equal((await handle(post(report({ install_id: id, avg_fps: 10 + i })), e, gh.fetchFn)).status, 201);
  }
  assert.equal((await handle(post(report({ install_id: "b".repeat(32), avg_fps: 50 })), e, gh.fetchFn)).status, 429);
});

test("GitHub failing or no token: 5xx (the app keeps the report and tries again later)", async () => {
  const res = await handle(post(report()), env(), fakeGitHub({ failWith: 403 }).fetchFn);
  assert.equal(res.status, 502);
  const body = await res.json();
  assert.ok(!JSON.stringify(body).includes("test-token"), "no token in the answer");
  const e = env();
  delete e.GITHUB_TOKEN;
  assert.equal((await handle(post(report({ install_id: "c".repeat(32) })), e, fakeGitHub().fetchFn)).status, 500);
});

test("helpers: title, game cleaning, scrub", () => {
  assert.equal(issueTitle({ model: "PS4", game: "Pikmin 4" }), "[PS4] Pikmin 4 [Diagnosis]");
  assert.equal(cleanGame("  Zelda @here `x` [beta]\n"), "Zelda here x beta");
  assert.equal(cleanGame("@@@"), "Unknown game");
  assert.equal(scrub("a 10.0.0.1 b"), "a <ip> b");
  assert.equal(scrub("tid 0100000000010000 acct 1234567890abcdef"), "tid 0100000000010000 acct <id>");
  assert.equal(scrub("pc 0x1020a15300abcdef12"), "pc 0x1020a15300abcdef12");
  assert.equal(scrub("mail me@example.com"), "mail <email>");
  assert.equal(scrub("/user/home/1a2b3c/x"), "/user/home/<id>/x");
  assert.equal(validateReport(report({ title_id: "0100f2c0115b6000" })).title_id, "0100F2C0115B6000");
});

// --- 1.2.0 anti-spam (agent BL) ---------------------------------------------------------------------

// n distinct install IDs (32 lowercase hex)
function ids(n, base = 0) {
  return Array.from({ length: n }, (_, i) => (base + i).toString(16).padStart(32, "0"));
}

function spamEnv(over = {}) {
  return { ...env(), MAX_PER_INSTALL_PER_DAY: "5", MAX_PER_DAY: "300", ...over };
}

test("per-issue cap: at most MAX_COMMENTS_PER_ISSUE_PER_DAY comments a day, then 429 and nothing posted", async () => {
  const gh = fakeGitHub();
  const e = spamEnv({ MAX_COMMENTS_PER_ISSUE_PER_DAY: "4" });
  const installs = ids(10);
  assert.equal((await handle(post(report({ install_id: installs[0], avg_fps: 0 })), e, gh.fetchFn)).status, 201); // created
  for (let i = 1; i <= 4; i++) {
    const res = await handle(post(report({ install_id: installs[i], avg_fps: i })), e, gh.fetchFn);
    assert.deepEqual(await res.json(), { ok: true, action: "commented", issue: 1 });
  }
  const before = gh.calls.length;
  const res = await handle(post(report({ install_id: installs[5], avg_fps: 5 })), e, gh.fetchFn);
  assert.equal(res.status, 429);
  assert.equal(gh.calls.length, before, "GitHub not called over the cap");
  assert.equal(gh.issues[0].comments.length, 4);
  // another issue is not affected
  assert.equal((await handle(post(report({ install_id: installs[6], game: "Metroid Dread" })), e, gh.fetchFn)).status, 201);
  // the default is 10
  const gh2 = fakeGitHub();
  const e2 = spamEnv();
  for (let i = 0; i <= 10; i++) assert.equal((await handle(post(report({ install_id: ids(1, 100 + i)[0], avg_fps: i })), e2, gh2.fetchFn)).status, 201);
  assert.equal((await handle(post(report({ install_id: ids(1, 200)[0], avg_fps: 11 })), e2, gh2.fetchFn)).status, 429);
  assert.equal(gh2.issues[0].comments.length, 10);
});

test("per-issue cap resets on a new UTC day (the record keeps its day)", async () => {
  const gh = fakeGitHub();
  const kv = memoryKv();
  const e = spamEnv({ MAX_COMMENTS_PER_ISSUE_PER_DAY: "1", RELAY_KV: kv });
  await handle(post(report({ avg_fps: 1 })), e, gh.fetchFn);
  await handle(post(report({ install_id: ids(1)[0], avg_fps: 2 })), e, gh.fetchFn);
  assert.equal((await handle(post(report({ install_id: ids(1, 1)[0], avg_fps: 3 })), e, gh.fetchFn)).status, 429);
  const key = "OlusenBg/relay-test|issue:[PS4 Slim] Super Mario Odyssey [Diagnosis]";
  const rec = JSON.parse(kv.map.get(key));
  rec.d = "2000-01-01";
  kv.map.set(key, JSON.stringify(rec));
  assert.equal((await handle(post(report({ install_id: ids(1, 2)[0], avg_fps: 4 })), e, gh.fetchFn)).status, 201);
});

test("duplicate within 24 h: 200 duplicate, nothing posted, no counter used", async () => {
  const gh = fakeGitHub();
  const kv = memoryKv();
  const e = spamEnv({ RELAY_KV: kv });
  assert.equal((await handle(post(report()), e, gh.fetchFn)).status, 201);
  const calls = gh.calls.length;
  const counters = [...kv.map.entries()].filter(([k]) => k.includes("|rl:")).map(([k, v]) => k + "=" + v).join();
  // same report again, also from another install and with other minutes / fps decimals / trace
  for (const over of [{}, { install_id: "e".repeat(32), minutes: 99, avg_fps: 28.9, trace: "other" }]) {
    const res = await handle(post(report(over)), e, gh.fetchFn);
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { ok: true, action: "duplicate", issue: 1 });
  }
  assert.equal(gh.calls.length, calls, "GitHub not called");
  assert.equal([...kv.map.entries()].filter(([k]) => k.includes("|rl:")).map(([k, v]) => k + "=" + v).join(), counters);
  // what makes it different: whole fps, game version, app version, title ID, kind, crash summary, model, game
  const differs = [{ avg_fps: 27.9 }, { game_version: "1.3.1" }, { app_version: "1.2.1" }, { title_id: "0100000000010001" },
    { kind: "slow", avg_fps: 9 }, { crash: "other crash" }, { model: "PS4 Pro" }, { game: "Pikmin 4" }];
  for (const over of differs) {
    assert.equal((await handle(post(report({ install_id: ids(1, 50 + differs.indexOf(over))[0], ...over })), e, gh.fetchFn)).status, 201, JSON.stringify(over));
  }
});

test("duplicate window: an older-than-24 h fingerprint no longer counts", async () => {
  const gh = fakeGitHub();
  const kv = memoryKv();
  const e = spamEnv({ RELAY_KV: kv });
  await handle(post(report()), e, gh.fetchFn);
  const key = "OlusenBg/relay-test|issue:[PS4 Slim] Super Mario Odyssey [Diagnosis]";
  const rec = JSON.parse(kv.map.get(key));
  rec.h = rec.h.map(([f, t]) => [f, t - 25 * 3600 * 1000]);
  kv.map.set(key, JSON.stringify(rec));
  const res = await handle(post(report({ install_id: ids(1)[0] })), e, gh.fetchFn);
  assert.deepEqual(await res.json(), { ok: true, action: "commented", issue: 1 });
});

test("a failed post (GitHub 5xx) is not remembered as a duplicate: the app's retry gets through", async () => {
  const kv = memoryKv();
  const e = spamEnv({ RELAY_KV: kv });
  const ok = fakeGitHub();
  await handle(post(report()), e, ok.fetchFn); // issue 1 exists, record in KV
  const failing = { ...ok, fetchFn: async (u, i) => (i && i.method === "POST" ? new Response("x", { status: 503 }) : ok.fetchFn(u, i)) };
  assert.equal((await handle(post(report({ avg_fps: 3 })), e, failing.fetchFn)).status, 502);
  const res = await handle(post(report({ avg_fps: 3 })), e, ok.fetchFn);
  assert.deepEqual(await res.json(), { ok: true, action: "commented", issue: 1 });
});

test("stricter validation: app_version, title_id, model, unknown fields -> 400", async () => {
  const gh = fakeGitHub();
  const bads = [
    { app_version: "1.1.0" }, { app_version: "1.0.9" }, { app_version: "0.9.0-dev4" }, { app_version: "unknown" },
    { app_version: "1.2" }, { app_version: "1.2.0 beta" }, { app_version: "1.2.0-" }, { app_version: "01.20" },
    { app_version: "1.2.0-dev1<x>" }, { app_version: 120 },
    { title_id: "" }, { title_id: "0000000000000000" }, { title_id: "0500000000010000" }, { title_id: "01000000000100" },
    { title_id: "010000000001000G" },
    { model: "PS4 slim" }, { model: "" }, { model: "PS5" },
    { extra: 1 }, { ip: "1.2.3.4" },
  ];
  for (const over of bads) {
    const res = await handle(post(report(over)), spamEnv(), gh.fetchFn);
    assert.equal(res.status, 400, JSON.stringify(over));
  }
  assert.equal(gh.calls.length, 0, "GitHub never called");
  const goods = ["1.2.0", "1.2.0-dev3", "1.2.0-test", "v1.2.0", "1.2.1", "1.3.0", "2.0.0", "1.10.0-rc.1"];
  for (const [i, v] of goods.entries()) {
    const res = await handle(post(report({ app_version: v, install_id: ids(1, i)[0] })), spamEnv(), gh.fetchFn);
    assert.ok(res.status === 201, v + " " + res.status);
  }
  for (const m of ["PS4", "PS4 Slim", "PS4 Pro"]) assert.equal(validateReport(report({ model: m })).model, m);
  assert.equal(validateReport(report({ app_version: "v1.2.0" })).app_version, "1.2.0");
  // a slow report the app rounded to 15.0 (14.96 printed with %.1f) is still taken
  assert.equal(validateReport(report({ kind: "slow", avg_fps: 15.0 })).kind, "slow");
});

test("test builds (XX.YY) only with ACCEPT_TEST_BUILDS=1 (the test env)", async () => {
  const gh = fakeGitHub();
  assert.equal((await handle(post(report({ app_version: "01.20" })), spamEnv(), gh.fetchFn)).status, 400);
  assert.equal((await handle(post(report({ app_version: "01.20" })), spamEnv({ ACCEPT_TEST_BUILDS: "1" }), gh.fetchFn)).status, 201);
  assert.equal((await handle(post(report({ app_version: "1.1.0" })), spamEnv({ ACCEPT_TEST_BUILDS: "1" }), gh.fetchFn)).status, 400);
});

test("headers: the app's User-Agent and Content-Type are required", async () => {
  const gh = fakeGitHub();
  const e = spamEnv();
  for (const ua of ["", "curl/8.5.0", "Mozilla/5.0", "omni-station/1.2.0", "Omni-Station/", "xOmni-Station/1.2.0"]) {
    assert.equal((await handle(post(report(), { "User-Agent": ua }), e, gh.fetchFn)).status, 403, ua);
  }
  for (const ct of ["text/plain", "application/jsonx", "application/x-www-form-urlencoded", "multipart/form-data"]) {
    assert.equal((await handle(post(report(), { "Content-Type": ct }), e, gh.fetchFn)).status, 415, ct);
  }
  assert.equal(gh.calls.length, 0);
  assert.equal((await handle(post(report(), { "User-Agent": "Omni-Station/1.2.0-dev2", "Content-Type": "application/json; charset=utf-8" }), e, gh.fetchFn)).status, 201);
});

test("global brake: past NEW_ISSUES_STOP_AT no new issues (no GitHub call), comments go on until MAX_PER_DAY", async () => {
  const gh = fakeGitHub();
  const e = spamEnv({ NEW_ISSUES_STOP_AT: "3", MAX_PER_DAY: "6" });
  const games = ["A", "B", "C", "D"];
  const inst = ids(20);
  let k = 0;
  for (const g of games.slice(0, 3)) assert.equal((await handle(post(report({ game: g, install_id: inst[k++] })), e, gh.fetchFn)).status, 201);
  const before = gh.calls.length;
  const res = await handle(post(report({ game: "D", install_id: inst[k++] })), e, gh.fetchFn);
  assert.equal(res.status, 429);
  assert.match((await res.json()).error, /no new issues/);
  assert.equal(gh.calls.length, before, "no GitHub lookup for an unknown title under the brake");
  // comments on the existing issues still work, up to the hard total (6)
  for (let i = 0; i < 3; i++) {
    const r = await handle(post(report({ game: games[i], install_id: inst[k++], avg_fps: 1 })), e, gh.fetchFn);
    assert.equal((await r.json()).action, "commented");
  }
  assert.equal((await handle(post(report({ game: "A", install_id: inst[k++], avg_fps: 2 })), e, gh.fetchFn)).status, 429);
  assert.equal(gh.issues.length, 3);
});

test("rotating install IDs can't flood: the daily total stops them, duplicates use nothing", async () => {
  const gh = fakeGitHub();
  const e = spamEnv({ MAX_PER_DAY: "20", NEW_ISSUES_STOP_AT: "10" });
  let filed = 0;
  const inst = ids(200);
  for (let i = 0; i < 200; i++) {
    const res = await handle(post(report({ install_id: inst[i], game: "Spam " + (i % 50), avg_fps: i % 7 })), e, gh.fetchFn);
    if (res.status === 201) filed++;
  }
  assert.ok(filed <= 20, "filed " + filed);
  assert.ok(gh.issues.length <= 10, "issues " + gh.issues.length);
});

test("KV: every key expires; no IP is read or stored", async () => {
  const gh = fakeGitHub();
  const kv = memoryKv();
  const e = spamEnv({ RELAY_KV: kv });
  const req = post(report(), { "CF-Connecting-IP": "203.0.113.7", "X-Forwarded-For": "203.0.113.7", "X-Real-IP": "203.0.113.7" });
  const seen = [];
  const get = req.headers.get.bind(req.headers);
  req.headers.get = (name) => (seen.push(name.toLowerCase()), get(name));
  await handle(req, e, gh.fetchFn);
  await handle(post(report({ install_id: ids(1)[0], avg_fps: 1 })), e, gh.fetchFn);
  assert.ok(kv.map.size > 0);
  for (const [k] of kv.map) {
    const o = kv.opts.get(k);
    assert.ok(o && o.expirationTtl > 0 && o.expirationTtl <= 30 * 86400, "TTL on " + k);
  }
  const everything = [...kv.map].join("\n") + JSON.stringify(gh.calls);
  assert.ok(!everything.includes("203.0.113.7"), "IP not stored or posted");
  assert.ok(!seen.some((h) => /ip|forwarded/.test(h)), "IP headers never read: " + seen.join());
  // the record stays small
  const rec = [...kv.map].find(([k]) => k.includes("|issue:"))[1];
  assert.ok(rec.length < 200, rec);
});

test("KV keys start with the repository: a test env sharing the namespace doesn't collide", async () => {
  const kv = memoryKv();
  const real = fakeGitHub();
  const testRepo = fakeGitHub();
  await handle(post(report()), spamEnv({ RELAY_KV: kv }), real.fetchFn);
  const res = await handle(post(report()), spamEnv({ RELAY_KV: kv, GITHUB_REPO: "OlusenBg/other-test" }), testRepo.fetchFn);
  assert.deepEqual(await res.json(), { ok: true, action: "created", issue: 1 }, "not a duplicate, not the real repo's issue");
  assert.equal(testRepo.issues.length, 1);
  for (const [k] of kv.map) assert.match(k, /^OlusenBg\/(relay-test|other-test)\|(rl|issue):/);
});
