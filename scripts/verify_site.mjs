#!/usr/bin/env node
// verify_site.mjs: after a Pages deploy, checks that the live site serves
// exactly what was deployed. Every file under --site must come back from
// --base-url byte for byte (sha256 and size), and the optional files the tag
// did not have (today console/sw.js) must not be served at all (a 404). It
// catches a deploy that did not take, a stale CDN copy, and a leftover file
// from a newer release.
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
  const files = present.map((path) => {
    const bytes = readFileSync(join(siteDir, ...path.split("/")));
    return { path, size: bytes.length, sha256: sha256Hex(bytes) };
  });
  const have = new Set(present);
  const absent = TREE_FILES.filter((f) => !f.required && !have.has(f.dest)).map((f) => f.dest);
  return { files, absent };
}

// One request for one path. Never throws: a network error is a result.
async function probe(fetchFn, base, path) {
  const url = new URL(path, base).href;
  try {
    const res = await fetchFn(url, {
      cache: "no-store",
      headers: { "Cache-Control": "no-cache", Pragma: "no-cache" },
    });
    const bytes = Buffer.from(await res.arrayBuffer());
    return { status: res.status, size: bytes.length, sha256: sha256Hex(bytes) };
  } catch (e) {
    return { error: String((e && e.message) || e) };
  }
}

// Compares one live response with what is expected. `want` is
// { path, size, sha256 } for a file that must be served, or { path } for one
// that must be absent.
export function judge(want, live) {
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

// Repeats passes until every target passes or the timeout elapses; each pass
// fetches only the targets that have not passed yet.
//   opts: { files, absent, baseUrl, timeoutS = 720, intervalS = 30 }
//   deps: { fetch, sleep, now, log }  (all injectable)
// Returns { ok, passes, results } where results is one entry per target:
// { path, want, live, ok, reason }.
export async function verifySite(opts, deps = {}) {
  const fetchFn = deps.fetch || globalThis.fetch;
  const sleep = deps.sleep || defaultSleep;
  const now = deps.now || Date.now;
  const log = deps.log || (() => {});
  const timeoutMs = (opts.timeoutS ?? 720) * 1000;
  const intervalMs = (opts.intervalS ?? 30) * 1000;
  const base = normalizeBase(opts.baseUrl);

  const results = [
    ...opts.files.map((f) => ({ path: f.path, want: f, ok: false })),
    ...opts.absent.map((p) => ({ path: p, want: { path: p }, ok: false })),
  ];
  const start = now();
  let passes = 0;
  for (;;) {
    passes += 1;
    const pending = results.filter((r) => !r.ok);
    await Promise.all(
      pending.map(async (r) => {
        r.live = await probe(fetchFn, base, r.path);
        const verdict = judge(r.want, r.live);
        r.ok = verdict.ok;
        r.reason = verdict.reason;
      })
    );
    const failing = results.filter((r) => !r.ok);
    if (failing.length === 0) {
      log(`pass ${passes}: all ${results.length} files match`);
      return { ok: true, passes, results };
    }
    log(`pass ${passes}: ${failing.length} still differ: ${failing.map((r) => r.path).join(", ")}`);
    if (now() - start + intervalMs > timeoutMs) return { ok: false, passes, results };
    await sleep(intervalMs);
  }
}

function describe(side) {
  if (!side) return "not fetched";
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
