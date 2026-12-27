"use strict";
// Tests for scripts/verify_site.mjs (ESM, so loaded with import()). A real
// local HTTP server stands in for the live Pages site; the clock and sleep are
// fake, so nothing waits. The _site fixture is built by the real
// scripts/assemble_site.mjs.

const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
const os = require("node:os");
const path = require("node:path");
const { spawn, spawnSync } = require("node:child_process");
const { pathToFileURL } = require("node:url");

const scriptsDir = path.join(__dirname, "..", "..", "scripts");
const verPath = path.join(scriptsDir, "verify_site.mjs");
const verUrl = pathToFileURL(verPath).href;
const asmUrl = pathToFileURL(path.join(scriptsDir, "assemble_site.mjs")).href;
const feedUrl = pathToFileURL(path.join(scriptsDir, "release_feed.mjs")).href;

const TAG = "v0.2.0";
const sha = (bytes) => require("node:crypto").createHash("sha256").update(bytes).digest("hex");

// Builds <root>/site with the real assemble_site.mjs, and an empty <root>/live
// that the local server serves.
async function fixture({ withSw = false, withPrevious = false } = {}) {
  const feed = await import(feedUrl);
  const asm = await import(asmUrl);
  const root = fs.mkdtempSync(path.join(os.tmpdir(), "verify-site-"));
  const tree = path.join(root, "tree");
  const fw = path.join(root, "firmware");
  const write = (rel, text) => {
    const p = path.join(tree, ...rel.split("/"));
    fs.mkdirSync(path.dirname(p), { recursive: true });
    fs.writeFileSync(p, text);
  };
  write("site/index.html", "<html>index</html>");
  write("site/flash.html", "<html>flash</html>");
  write("site/site.css", "body{}");
  write("components/omega_calibration/web/calibration_console.html", "<html>console</html>");
  if (withSw) write("site/console-sw.js", "// sw");
  fs.mkdirSync(fw);
  fs.writeFileSync(path.join(root, "app.bin"), "app image bytes");
  fs.writeFileSync(path.join(root, "full.bin"), "full image bytes, longer");
  feed.run({
    app: path.join(root, "app.bin"),
    full: path.join(root, "full.bin"),
    version: TAG.slice(1),
    tag: TAG,
    "notes-url": "https://example.test/notes",
    "published-at": "2026-10-11T12:00:00Z",
    out: fw,
  });
  const assets = fs.readdirSync(fw).map((name) => {
    const bytes = fs.readFileSync(path.join(fw, name));
    return { name, size: bytes.length, digest: `sha256:${sha(bytes)}` };
  });
  const releaseFile = path.join(root, "release.json");
  fs.writeFileSync(
    releaseFile,
    JSON.stringify({ tagName: TAG, isDraft: false, isPrerelease: false, assets })
  );
  const site = path.join(root, "site");
  const asmArgs = { tree, firmware: fw, release: releaseFile, tag: TAG, out: site };
  if (withPrevious) {
    // An older release with its own tree and feed files, as the deploy stages it.
    const PTAG = "v0.1.1";
    const pfw = path.join(root, "previous-firmware");
    fs.mkdirSync(pfw);
    feed.run({
      app: path.join(root, "app.bin"),
      full: path.join(root, "full.bin"),
      version: PTAG.slice(1),
      tag: PTAG,
      "notes-url": "https://example.test/notes",
      "published-at": "2026-10-01T12:00:00Z",
      out: pfw,
    });
    const passets = fs.readdirSync(pfw).map((name) => {
      const bytes = fs.readFileSync(path.join(pfw, name));
      return { name, size: bytes.length, digest: `sha256:${sha(bytes)}` };
    });
    const preleaseFile = path.join(root, "previous-release.json");
    fs.writeFileSync(
      preleaseFile,
      JSON.stringify({ tagName: PTAG, isDraft: false, isPrerelease: false, assets: passets })
    );
    Object.assign(asmArgs, {
      "previous-tag": PTAG,
      "previous-tree": tree,
      "previous-firmware": pfw,
      "previous-release": preleaseFile,
    });
  }
  asm.run(asmArgs);

  const live = path.join(root, "live");
  fs.cpSync(site, live, { recursive: true });
  fs.rmSync(path.join(live, ".nojekyll"));

  // Local server. `override(urlPath)` may return a status to send instead;
  // `body(urlPath)` may return bytes to send with 200 instead; `stall(urlPath)`
  // true sends headers and one byte, then never finishes. A directory URL
  // (trailing slash) serves its index.html, as GitHub Pages does.
  const requests = [];
  const state = { override: () => undefined, body: () => undefined, stall: () => false };
  const server = http.createServer((req, res) => {
    const urlPath = decodeURIComponent(new URL(req.url, "http://x").pathname);
    requests.push({ path: urlPath, headers: req.headers });
    const forced = state.override(urlPath);
    if (forced !== undefined) {
      res.writeHead(forced);
      res.end("forced");
      return;
    }
    if (state.stall(urlPath)) {
      res.writeHead(200, { "Content-Length": "100000" });
      res.write("x");
      return;
    }
    const bytes = state.body(urlPath);
    if (bytes !== undefined) {
      res.writeHead(200);
      res.end(bytes);
      return;
    }
    let file = path.join(live, ...urlPath.replace(/^\/omega-stick\//, "").split("/"));
    if (urlPath.endsWith("/") && fs.existsSync(file) && fs.statSync(file).isDirectory()) {
      file = path.join(file, "index.html");
    }
    if (fs.existsSync(file) && fs.statSync(file).isFile()) {
      res.writeHead(200);
      res.end(fs.readFileSync(file));
    } else {
      res.writeHead(404);
      res.end("not found");
    }
  });
  await new Promise((r) => server.listen(0, "127.0.0.1", r));
  const base = `http://127.0.0.1:${server.address().port}/omega-stick/`;
  const fx = { root, site, live, base, requests, state, server };
  fx.cleanup = async () => {
    server.closeAllConnections(); // a stalled response would keep close() waiting
    await new Promise((r) => server.close(r));
    fs.rmSync(root, { recursive: true, force: true });
  };
  return fx;
}

async function withFixture(opts, fn) {
  const fx = await fixture(opts);
  try {
    await fn(fx);
  } finally {
    await fx.cleanup();
  }
}

// A fake clock: sleep advances it and runs the hook for the pass just done.
function fakeTime(onSleep = () => {}) {
  let t = 0;
  let sleeps = 0;
  return {
    now: () => t,
    advance: (ms) => {
      t += ms;
    },
    sleep: async (ms) => {
      t += ms;
      sleeps += 1;
      onSleep(sleeps);
    },
    get sleeps() {
      return sleeps;
    },
  };
}

async function runVerify(
  fx,
  { baseUrl = fx.base, timeoutS = 720, intervalS = 30, time, fetch } = {}
) {
  const m = await import(verUrl);
  const { files, absent } = m.expectedSite(fx.site);
  const lines = [];
  const clock = time || fakeTime();
  const outcome = await m.verifySite(
    { files, absent, baseUrl, timeoutS, intervalS },
    { now: clock.now, sleep: clock.sleep, log: (l) => lines.push(l), ...(fetch && { fetch }) }
  );
  const reportLines = [];
  const code = m.report(outcome, (l) => reportLines.push(l));
  return { outcome, lines, reportLines, code, clock };
}

test("live equals the site: passes on the first pass", async () => {
  await withFixture({}, async (fx) => {
    const r = await runVerify(fx);
    assert.equal(r.outcome.ok, true);
    assert.equal(r.outcome.passes, 1);
    assert.equal(r.code, 0);
    assert.equal(r.clock.sleeps, 0);
    assert.match(r.reportLines.join("\n"), /index\.html {2}\d+ {2}[0-9a-f]{64} {2}ok/);
    assert.match(r.reportLines.join("\n"), /console\/sw\.js {2}absent {2}ok/);
  });
});

test("requests carry the no-cache headers", async () => {
  await withFixture({}, async (fx) => {
    await runVerify(fx);
    assert.ok(fx.requests.length > 0);
    for (const q of fx.requests) {
      assert.equal(q.headers["cache-control"], "no-cache");
      assert.equal(q.headers.pragma, "no-cache");
    }
  });
});

test("a stale file that becomes correct on the third pass passes after one extra full pass", async () => {
  await withFixture({}, async (fx) => {
    const target = path.join(fx.live, "index.html");
    fs.writeFileSync(target, "<html>OLD</html>");
    const time = fakeTime((n) => {
      if (n === 2) fs.copyFileSync(path.join(fx.site, "index.html"), target);
    });
    const r = await runVerify(fx, { time });
    assert.equal(r.outcome.ok, true);
    assert.equal(r.outcome.passes, 4); // full, targeted, targeted, confirmation
    assert.equal(r.code, 0);
    const hits = (p) => fx.requests.filter((q) => q.path === p).length;
    assert.equal(hits("/omega-stick/index.html"), 4);
    assert.equal(hits("/omega-stick/"), 4); // the root directory URL serves the same bytes
    assert.equal(hits("/omega-stick/site.css"), 2); // first pass and the confirmation pass
    assert.match(r.lines[0], /pass 1: 2 still differ: index\.html, \//);
    assert.equal(r.lines.filter((l) => /confirmation pass/.test(l)).length, 1);
    assert.equal(r.clock.sleeps, 2);
  });
});

test("matches from different moments do not combine: only a full matching pass passes", async () => {
  await withFixture({}, async (fx) => {
    const css = path.join(fx.live, "site.css");
    const flash = path.join(fx.live, "flash.html");
    const goodCss = fs.readFileSync(css);
    const goodFlash = fs.readFileSync(flash);
    fs.writeFileSync(css, "stale css");
    const time = fakeTime((n) => {
      if (n === 1) {
        fs.writeFileSync(css, goodCss); // css converges ...
        fs.writeFileSync(flash, "stale flash"); // ... as flash goes stale
      }
      if (n === 2) fs.writeFileSync(flash, goodFlash);
    });
    const r = await runVerify(fx, { time });
    // 1 full (css stale), 2 css matches, 3 confirmation (flash stale),
    // 4 flash matches, 5 confirmation matches. The old logic stopped at 2.
    assert.equal(r.outcome.ok, true);
    assert.equal(r.outcome.passes, 5);
    assert.equal(r.clock.sleeps, 2);
    assert.match(r.lines.join("\n"), /confirmation pass \(all targets\) 3: 1 still differ: flash\.html/);
    assert.equal(r.lines.filter((l) => /all \d+ files match/.test(l)).length, 1);
  });
});

test("a pass that matches only after the deadline is a failure", async () => {
  await withFixture({}, async (fx) => {
    const time = fakeTime();
    const slowFetch = async (url, init) => {
      time.advance(200000); // the clock passes the 100 s deadline during the pass
      return globalThis.fetch(url, init);
    };
    const r = await runVerify(fx, { timeoutS: 100, time, fetch: slowFetch });
    assert.equal(r.outcome.ok, false);
    assert.equal(r.code, 1);
    assert.match(r.lines.join("\n"), /after the deadline/);
  });
});

test("a response that stalls its body fails at the deadline, in bounded real time", async () => {
  await withFixture({}, async (fx) => {
    fx.state.stall = (p) => p === "/omega-stick/site.css";
    const m = await import(verUrl);
    const { files, absent } = m.expectedSite(fx.site);
    const t0 = Date.now();
    const outcome = await m.verifySite(
      { files, absent, baseUrl: fx.base, timeoutS: 0.3, intervalS: 0.05 },
      {}
    );
    const elapsed = Date.now() - t0;
    console.log(`stall test took ${elapsed} ms`);
    assert.equal(outcome.ok, false);
    assert.ok(elapsed < 3000, `took ${elapsed} ms`);
    const css = outcome.results.find((x) => x.path === "site.css");
    assert.equal(css.ok, false);
    assert.equal(css.reason, "timed out");
    assert.match(
      (() => {
        const out = [];
        m.report(outcome, (l) => out.push(l));
        return out.join("\n");
      })(),
      /site\.css: timed out/
    );
  });
});

test("a file that never matches fails at the timeout with expected vs live", async () => {
  await withFixture({}, async (fx) => {
    fs.writeFileSync(path.join(fx.live, "site.css"), "body{color:red}");
    const r = await runVerify(fx, { timeoutS: 100, intervalS: 30 });
    assert.equal(r.outcome.ok, false);
    assert.equal(r.code, 1);
    assert.equal(r.clock.sleeps, 3); // 30, 60, 90 s; a fourth would pass 100 s
    const text = r.reportLines.join("\n");
    assert.match(text, /site\.css: content differs/);
    assert.match(text, /expected: status 200, size 6, sha256 [0-9a-f]{64}/);
    assert.match(text, /live: {5}status 200, size 15, sha256 [0-9a-f]{64}/);
    assert.match(text, /does not match the release.*Pulling a bad release/s);
    assert.equal(r.reportLines.some((l) => /^index\.html/.test(l)), false);
  });
});

test("the directory URLs are checked: / and console/ are probed and reported", async () => {
  await withFixture({}, async (fx) => {
    const r = await runVerify(fx);
    assert.equal(r.outcome.ok, true);
    const paths = fx.requests.map((q) => q.path);
    assert.ok(paths.includes("/omega-stick/"));
    assert.ok(paths.includes("/omega-stick/console/"));
    assert.ok(paths.includes("/omega-stick/console/index.html"));
    const text = r.reportLines.join("\n");
    assert.match(text, /^\/ {2}\d+ {2}[0-9a-f]{64} {2}ok$/m);
    assert.match(text, /^console\/ {2}\d+ {2}[0-9a-f]{64} {2}ok$/m);
  });
});

test("a site with next/index.html gets the next/ directory target", async () => {
  await withFixture({}, async (fx) => {
    const m = await import(verUrl);
    const asm = await import(asmUrl);
    // Rebuild the site with a development console, and serve a copy of it.
    const tree = path.join(fx.root, "tree");
    const nextTree = path.join(fx.root, "next_tree");
    const rel = path.join(nextTree, "components", "omega_calibration", "web");
    fs.mkdirSync(rel, { recursive: true });
    fs.writeFileSync(path.join(rel, "calibration_console.html"), "<html>next console</html>");
    const site = path.join(fx.root, "site2");
    asm.run({
      tree,
      firmware: path.join(fx.root, "firmware"),
      release: path.join(fx.root, "release.json"),
      tag: TAG,
      out: site,
      "next-tree": nextTree,
      "next-commit": "0123456789abcdef0123456789abcdef01234567",
    });
    const { files } = m.expectedSite(site);
    const paths = files.map((f) => f.path);
    assert.ok(paths.includes("next/index.html"));
    const dir = files.find((f) => f.path === "next/");
    assert.ok(dir, "next/ is a target");
    assert.equal(dir.url, "next/");
    assert.equal(dir.sha256, files.find((f) => f.path === "next/index.html").sha256);
  });
});

test("console/ answering 404 while console/index.html is fine fails", async () => {
  await withFixture({}, async (fx) => {
    fx.state.override = (p) => (p === "/omega-stick/console/" ? 404 : undefined);
    const r = await runVerify(fx, { timeoutS: 60 });
    assert.equal(r.outcome.ok, false);
    assert.match(r.reportLines.join("\n"), /^console\/: HTTP 404$/m);
  });
});

test("console/ serving stale bytes while console/index.html is fine fails", async () => {
  await withFixture({}, async (fx) => {
    fx.state.body = (p) => (p === "/omega-stick/console/" ? Buffer.from("old console") : undefined);
    const r = await runVerify(fx, { timeoutS: 60 });
    assert.equal(r.outcome.ok, false);
    assert.match(r.reportLines.join("\n"), /^console\/: content differs$/m);
  });
});

test("the root directory URL serving stale bytes fails", async () => {
  await withFixture({}, async (fx) => {
    fx.state.body = (p) => (p === "/omega-stick/" ? Buffer.from("old root") : undefined);
    const r = await runVerify(fx, { timeoutS: 60 });
    assert.equal(r.outcome.ok, false);
    assert.match(r.reportLines.join("\n"), /^\/: content differs$/m);
  });
});

test("a missing live file (404) fails", async () => {
  await withFixture({}, async (fx) => {
    fs.rmSync(path.join(fx.live, "flash.html"));
    const r = await runVerify(fx, { timeoutS: 60 });
    assert.equal(r.outcome.ok, false);
    assert.match(r.reportLines.join("\n"), /flash\.html: HTTP 404/);
  });
});

test("console/sw.js served with 200 fails when the site lacks it, and 404 passes", async () => {
  await withFixture({}, async (fx) => {
    fs.writeFileSync(path.join(fx.live, "console", "sw.js"), "// leftover");
    const bad = await runVerify(fx, { timeoutS: 60 });
    assert.equal(bad.outcome.ok, false);
    assert.match(
      bad.reportLines.join("\n"),
      /console\/sw\.js: served, but this release does not have it/
    );
    fs.rmSync(path.join(fx.live, "console", "sw.js"));
    const good = await runVerify(fx);
    assert.equal(good.outcome.ok, true);
  });
});

test("when the site has console/sw.js it must be served, and is not a must-be-absent path", async () => {
  await withFixture({ withSw: true }, async (fx) => {
    const m = await import(verUrl);
    assert.deepEqual(m.expectedSite(fx.site).absent, ["previous/latest.json"]);
    assert.equal((await runVerify(fx)).outcome.ok, true);
  });
});

test("without a previous release, previous/latest.json served with 200 fails, and 404 passes", async () => {
  await withFixture({}, async (fx) => {
    const m = await import(verUrl);
    assert.ok(m.expectedSite(fx.site).absent.includes("previous/latest.json"));
    fs.mkdirSync(path.join(fx.live, "previous"));
    fs.writeFileSync(path.join(fx.live, "previous", "latest.json"), "{}");
    const bad = await runVerify(fx, { timeoutS: 60 });
    assert.equal(bad.outcome.ok, false);
    assert.match(
      bad.reportLines.join("\n"),
      /previous\/latest\.json: served, but this release does not have it/
    );
    fs.rmSync(path.join(fx.live, "previous"), { recursive: true });
    const good = await runVerify(fx);
    assert.equal(good.outcome.ok, true);
    assert.match(good.reportLines.join("\n"), /previous\/latest\.json {2}absent {2}ok/);
  });
});

test("with a previous release: its pointer is byte checked, and its directory URLs are probed", async () => {
  await withFixture({ withPrevious: true }, async (fx) => {
    const m = await import(verUrl);
    const { files, absent } = m.expectedSite(fx.site);
    assert.deepEqual(absent, ["console/sw.js"]);
    const paths = files.map((f) => f.path);
    for (const p of ["previous/latest.json", "previous/v0.1.1/", "previous/v0.1.1/console/"]) {
      assert.ok(paths.includes(p), p);
    }
    assert.equal(files.find((f) => f.path === "previous/v0.1.1/console/").url, "previous/v0.1.1/console/");
    assert.equal((await runVerify(fx)).outcome.ok, true);
    fx.state.override = (u) => (u === "/omega-stick/previous/latest.json" ? 404 : undefined);
    const gone = await runVerify(fx, { timeoutS: 60 });
    assert.equal(gone.outcome.ok, false);
    assert.match(gone.reportLines.join("\n"), /previous\/latest\.json: HTTP 404/);
  });
});

test("a 500 for one pass, then OK, passes", async () => {
  await withFixture({}, async (fx) => {
    fx.state.override = (p) => (p === "/omega-stick/site.css" ? 500 : undefined);
    const time = fakeTime((n) => {
      if (n === 1) fx.state.override = () => undefined;
    });
    const r = await runVerify(fx, { time });
    assert.equal(r.outcome.ok, true);
    assert.equal(r.outcome.passes, 3); // full, targeted, confirmation
  });
});

test("a connection error is a failure for that file, not a crash", async () => {
  await withFixture({}, async (fx) => {
    const dead = fx.base.replace(/:\d+\//, ":1/"); // nothing listens on port 1
    const r = await runVerify(fx, { baseUrl: dead, timeoutS: 30, intervalS: 30 });
    assert.equal(r.outcome.ok, false);
    assert.match(r.reportLines.join("\n"), /request failed/);
  });
});

test("the base URL works with and without a trailing slash", async () => {
  await withFixture({}, async (fx) => {
    const withSlash = await runVerify(fx, { baseUrl: fx.base });
    const without = await runVerify(fx, { baseUrl: fx.base.replace(/\/$/, "") });
    const many = await runVerify(fx, { baseUrl: fx.base + "//" });
    assert.equal(withSlash.outcome.ok, true);
    assert.equal(without.outcome.ok, true);
    assert.equal(many.outcome.ok, true);
  });
});

test(".nojekyll is not checked", async () => {
  await withFixture({}, async (fx) => {
    const m = await import(verUrl);
    assert.equal(fs.existsSync(path.join(fx.site, ".nojekyll")), true);
    assert.equal(m.expectedSite(fx.site).files.some((f) => f.path === ".nojekyll"), false);
    await runVerify(fx);
    assert.equal(fx.requests.some((q) => q.path.endsWith(".nojekyll")), false);
  });
});

test("bad arguments are refused", async () => {
  const m = await import(verUrl);
  assert.throws(() => m.parseArgs(["--site", "x"]), /missing --base-url/);
  assert.throws(() => m.parseArgs(["site"]), /bad argument/);
  assert.throws(
    () => m.parseArgs(["--site", "x", "--base-url", "y", "--timeout-s", "soon"]),
    /--timeout-s must be/
  );
  assert.throws(() => m.normalizeBase("ftp://example.test/"), /must be http or https/);
  assert.throws(() => m.normalizeBase("not a url"), /not a URL/);
  const empty = fs.mkdtempSync(path.join(os.tmpdir(), "verify-empty-"));
  try {
    assert.throws(() => m.expectedSite(empty), /has no files/);
    assert.throws(() => m.expectedSite(path.join(empty, "nope")), /not a directory/);
    fs.writeFileSync(path.join(empty, ".nojekyll"), "");
    assert.throws(() => m.expectedSite(empty), /has no files/);
  } finally {
    fs.rmSync(empty, { recursive: true, force: true });
  }
});

test("CLI exits 0 on a match, 1 on a mismatch, and 1 with one line on bad arguments", async () => {
  await withFixture({}, async (fx) => {
    const argv = (extra = []) => [
      verPath, "--site", fx.site, "--base-url", fx.base, "--interval-s", "0", ...extra,
    ];
    // spawnSync blocks this process's event loop, which would stop the local
    // server answering, so run the CLI in an async child instead.
    const runAsync = (a) =>
      new Promise((resolve) => {
        const child = spawn(process.execPath, a);
        let stdout = "";
        let stderr = "";
        child.stdout.on("data", (d) => (stdout += d));
        child.stderr.on("data", (d) => (stderr += d));
        child.on("close", (status) => resolve({ status, stdout, stderr }));
      });

    const ok = await runAsync(argv());
    assert.equal(ok.status, 0, ok.stderr);
    assert.match(ok.stdout, /pass 1: all \d+ files match/);
    assert.match(ok.stdout, /firmware\/latest\.json {2}\d+ {2}[0-9a-f]{64} {2}ok/);

    fs.writeFileSync(path.join(fx.live, "site.css"), "different");
    // A later --interval-s wins, so the run gives up after the first pass.
    const bad = await runAsync(argv(["--timeout-s", "5", "--interval-s", "10"]));
    assert.equal(bad.status, 1);
    assert.match(bad.stdout, /site\.css: content differs/);
    assert.match(bad.stdout, /Pulling a bad release/);

    // No server needed for argument errors.
    const noSite = spawnSync(process.execPath, [verPath, "--site", path.join(fx.root, "none"), "--base-url", fx.base], {
      encoding: "utf8",
    });
    assert.equal(noSite.status, 1);
    assert.match(noSite.stderr, /verify_site\.mjs: .*not a directory/);
    assert.equal(noSite.stderr.trim().split("\n").length, 1);
    const badUrl = spawnSync(process.execPath, [verPath, "--site", fx.site, "--base-url", "file:///x"], {
      encoding: "utf8",
    });
    assert.equal(badUrl.status, 1);
    assert.match(badUrl.stderr, /must be http or https/);
  });
});
