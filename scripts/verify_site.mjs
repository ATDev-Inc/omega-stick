#!/usr/bin/env node
// verify_site.mjs: after a Pages deploy, checks that the live site serves
// exactly what was deployed. Every file under --site must come back from
// --base-url byte for byte (sha256 and size), and the optional files the tag
// did not have (console/sw.js, and previous/latest.json when there is no
// previous release) must not be served at all (a 404). It catches a deploy
// that did not take, a stale CDN copy, and a leftover file from a newer
// release.
//
// No dependencies (Node 22 or newer, global fetch). The pure parts are
// exported so tests/web/verify_site.test.js can exercise them; the file I/O
// and the process exit are in run() and the main guard.
//
//   node scripts/verify_site.mjs --site _site \
//     --base-url https://atdev-inc.github.io/omega-stick/ \
//     [--timeout-s 720] [--interval-s 30]
//
// Pages answers with Cache-Control: max-age=600 and its CDN ignores query
// strings, so a cache-busting URL does not help: the check retries, only for
// the files that have not matched yet, until everything matches or --timeout-s
// (default 720, the 600 s max-age plus margin) has passed. Exit 0 when the
// live site matches, 1 when it does not or the arguments are bad.
// .nojekyll is not checked (Pages does not serve it).
//
// Every index.html also gets a directory target ("/", "console/", and with a
// previous release previous/<tag>/ and previous/<tag>/console/), which must
// serve the same bytes: that is the URL users and the stick open. Once
// every target has matched, one more pass fetches them all again, and only a
// pass where all of them match counts, so matches from different moments
// cannot combine. No request outlives the deadline (headers and body both),
// a request is also capped at 60 s, and a pass that ends after the deadline
// fails even if it matched. The script runs under the shared `pages` lock.

import { readFileSync, readdirSync, statSync } from "node:fs";
import { basename, join } from "node:path";
import { fileURLToPath } from "node:url";
import { sha256Hex } from "./release_feed.mjs";
import { TREE_FILES } from "./assemble_site.mjs";

const NOT_SERVED = ["/.nojekyll"];

export function parseArgs(argv) {
  const out = {};
  for (let i = 0; i < argv.length; i += 2) {
    const k = argv[i];
    if (!k.startsWith("--") || i + 1 >= argv.length) throw new Error(`bad argument '${k}'`);
    out[k.slice(2)] = argv[i + 1];
  }
  for (const req of ["site", "base-url"]) {
    if (!out[req]) throw new Error(`missing --${req}`);
  }
  for (const key of ["timeout-s", "interval-s"]) {
    if (out[key] !== undefined && !/^[0-9]+(\.[0-9]+)?$/.test(out[key])) {
      throw new Error(`--${key} must be a non-negative number, got '${out[key]}'`);
    }
  }
  return out;
}

// Exactly one trailing slash, so new URL(path, base) keeps the project path.
export function normalizeBase(baseUrl) {
  let u;
  try {
    u = new URL(baseUrl);
  } catch {
    throw new Error(`--base-url is not a URL: '${baseUrl}'`);
  }
  if (u.protocol !== "http:" && u.protocol !== "https:") {
    throw new Error(`--base-url must be http or https, got '${baseUrl}'`);
  }
  return u.href.replace(/\/+$/, "") + "/";
}

function listFiles(dir, prefix = "") {
  const found = [];
  for (const entry of readdirSync(dir, { withFileTypes: true })) {
    const rel = prefix + entry.name;
    if (entry.isDirectory()) found.push(...listFiles(join(dir, entry.name), rel + "/"));
    else if (entry.isFile()) found.push(rel);
  }
  return found;
}

const PREVIOUS_POINTER = "previous/latest.json";

// Reads --site: the files that must be served (with sha256 and size) and the
// optional tree files that are not in it and so must not be served.

export function expectedSite(siteDir) {
  let isDir = false;
  try {
    isDir = statSync(siteDir).isDirectory();
  } catch {
    // reported below
  }
  if (!isDir) throw new Error(`--site ${siteDir} is not a directory`);
  const present = listFiles(siteDir)
    .filter((p) => !NOT_SERVED.includes("/" + p))
    .sort();
  if (present.length === 0) throw new Error(`--site ${siteDir} has no files`);
  const files = [];
  for (const path of present) {
    const bytes = readFileSync(join(siteDir, ...path.split("/")));
    const entry = { path, size: bytes.length, sha256: sha256Hex(bytes) };
    files.push(entry);
    // The directory URL of an index.html serves the same bytes. `path` is the
    // label in reports, `url` is what is fetched ("" is the base URL itself).
    if (basename(path) === "index.html") {
      const dir = path.slice(0, path.length - "index.html".length);
      files.push({ ...entry, path: dir === "" ? "/" : dir, url: dir });
    }
  }
  const have = new Set(present);
  const absent = TREE_FILES.filter((f) => !f.required && !have.has(f.dest)).map((f) => f.dest);
  // A site with no previous release must not serve the pointer to one: a stale
  // previous/latest.json would keep offering a release that was withdrawn.
  if (!have.has(PREVIOUS_POINTER)) absent.push(PREVIOUS_POINTER);
  return { files, absent };
}

const REQUEST_CAP_MS = 60000;

// One request for one url. Never throws: a network error or a timeout is a
// result. The signal aborts at `limitMs`, covering the body read as well as
// the headers; the race below covers a fetch that ignores the signal.
async function probe(fetchFn, base, url, limitMs, timers) {
  const href = new URL(url, base).href;
  const ctl = new AbortController();
  let timedOut = false;
  let timer;
  const expiry = new Promise((_, reject) => {
    timer = timers.setTimeout(() => {
      timedOut = true;
      ctl.abort();
      reject(new Error("timed out"));
    }, Math.max(0, limitMs));
  });
  expiry.catch(() => {});
  try {
    const work = (async () => {
      const res = await fetchFn(href, {
        cache: "no-store",
        headers: { "Cache-Control": "no-cache", Pragma: "no-cache" },
        signal: ctl.signal,
      });
      const bytes = Buffer.from(await res.arrayBuffer());
      return { status: res.status, size: bytes.length, sha256: sha256Hex(bytes) };
    })();
    work.catch(() => {});
    return await Promise.race([work, expiry]);
  } catch (e) {
    if (timedOut) return { timedOut: true };
    return { error: String((e && e.message) || e) };
  } finally {
    timers.clearTimeout(timer);
  }
}

// Compares one live response with what is expected. `want` is
// { path, size, sha256 } for a file that must be served, or { path } for one
// that must be absent.
export function judge(want, live) {
  if (live.timedOut) return { ok: false, reason: "timed out" };
  if (live.error) return { ok: false, reason: `request failed: ${live.error}` };
  if (want.sha256 === undefined) {
    if (live.status === 404) return { ok: true };
    if (live.status >= 200 && live.status < 300) {
      return { ok: false, reason: "served, but this release does not have it" };
    }
    return { ok: false, reason: `HTTP ${live.status}, expected 404` };
  }
  if (live.status !== 200) return { ok: false, reason: `HTTP ${live.status}` };
  if (live.size !== want.size || live.sha256 !== want.sha256) {
    return { ok: false, reason: "content differs" };
  }
  return { ok: true };
}

const defaultSleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Repeats passes until the live site matches or the deadline passes. A pass
// fetches only the targets that have not matched yet; once all have matched,
// one confirmation pass fetches every target again, and only a pass that
// fetched every target and matched them all succeeds. A target that fails in
// the confirmation pass goes back to pending. A pass that ends after the
// deadline fails, and every request is aborted at the deadline.
//   opts: { files, absent, baseUrl, timeoutS = 720, intervalS = 30 }
//   deps: { fetch, sleep, now, log, setTimeout, clearTimeout }  (all injectable)
// Returns { ok, passes, results } where results is one entry per target:
// { path, want, live, ok, reason }.
export async function verifySite(opts, deps = {}) {
  const fetchFn = deps.fetch || globalThis.fetch;
  const sleep = deps.sleep || defaultSleep;
  const now = deps.now || Date.now;
  const log = deps.log || (() => {});
  const timers = {
    setTimeout: deps.setTimeout || globalThis.setTimeout,
    clearTimeout: deps.clearTimeout || globalThis.clearTimeout,
  };
  const timeoutMs = (opts.timeoutS ?? 720) * 1000;
  const intervalMs = (opts.intervalS ?? 30) * 1000;
  const base = normalizeBase(opts.baseUrl);

  const results = [
    ...opts.files.map((f) => ({ path: f.path, url: f.url ?? f.path, want: f, ok: false })),
    ...opts.absent.map((p) => ({ path: p, url: p, want: { path: p }, ok: false })),
  ];
  const start = now();
  const deadline = start + timeoutMs;
  let passes = 0;
  let confirming = false;
  for (;;) {
    passes += 1;
    const pending = confirming ? results : results.filter((r) => !r.ok);
    const full = pending.length === results.length;
    await Promise.all(
      pending.map(async (r) => {
        const limit = Math.min(REQUEST_CAP_MS, deadline - now());
        r.live = await probe(fetchFn, base, r.url, limit, timers);
        const verdict = judge(r.want, r.live);
        r.ok = verdict.ok;
        r.reason = verdict.reason;
      })
    );
    const failing = results.filter((r) => !r.ok);
    const label = confirming ? "confirmation pass (all targets)" : "pass";
    if (now() > deadline) {
      log(`${label} ${passes}: finished after the deadline, so the check fails`);
      return { ok: false, passes, results };
    }
    if (failing.length === 0 && full) {
      log(`${label} ${passes}: all ${results.length} files match`);
      return { ok: true, passes, results };
    }
    if (failing.length === 0) {
      // Every target has matched, but not all in one pass: confirm.
      log(`pass ${passes}: all ${results.length} files have matched; one more full pass`);
      confirming = true;
      continue;
    }
    confirming = false;
    log(`${label} ${passes}: ${failing.length} still differ: ${failing.map((r) => r.path).join(", ")}`);
    // Never sleep past the deadline, and never start a pass that has no time.
    if (now() + intervalMs >= deadline) return { ok: false, passes, results };
    await sleep(intervalMs);
  }
}

function describe(side) {
  if (!side) return "not fetched";
  if (side.timedOut) return "timed out";
  if (side.error) return `error: ${side.error}`;
  return `status ${side.status}, size ${side.size}, sha256 ${side.sha256}`;
}

// Prints the final report; returns the exit code.
export function report(outcome, log) {
  if (outcome.ok) {
    for (const r of outcome.results) {
      if (r.want.sha256 === undefined) log(`${r.path}  absent  ok`);
      else log(`${r.path}  ${r.want.size}  ${r.want.sha256}  ok`);
    }
    return 0;
  }
  for (const r of outcome.results.filter((x) => !x.ok)) {
    const want = r.want.sha256 === undefined
      ? "not served (404)"
      : `status 200, size ${r.want.size}, sha256 ${r.want.sha256}`;
    log(`${r.path}: ${r.reason}`);
    log(`  expected: ${want}`);
    log(`  live:     ${describe(r.live)}`);
  }
  log(
    "The live site does not match the release. See docs/firmware-updates.md, " +
      '"Pulling a bad release".'
  );
  return 1;
}

export async function run(args, deps = {}) {
  const base = normalizeBase(args["base-url"]);
  const { files, absent } = expectedSite(args.site);
  const log = deps.log || ((line) => console.log(line));
  const outcome = await verifySite(
    {
      files,
      absent,
      baseUrl: base,
      timeoutS: args["timeout-s"] === undefined ? 720 : Number(args["timeout-s"]),
      intervalS: args["interval-s"] === undefined ? 30 : Number(args["interval-s"]),
    },
    { ...deps, log }
  );
  return { code: report(outcome, log), outcome };
}

if (process.argv[1] && fileURLToPath(import.meta.url) === process.argv[1]) {
  try {
    const { code } = await run(parseArgs(process.argv.slice(2)));
    process.exit(code);
  } catch (e) {
    console.error(`${basename(process.argv[1])}: ${e.message}`);
    process.exit(1);
  }
}
