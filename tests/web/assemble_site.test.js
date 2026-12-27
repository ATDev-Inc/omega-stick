"use strict";
// Tests for scripts/assemble_site.mjs (ESM, so loaded with import()). The
// firmware fixtures are written by the real scripts/release_feed.mjs, so the
// two scripts are checked against each other.

const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { spawnSync } = require("node:child_process");
const { pathToFileURL } = require("node:url");

const scriptsDir = path.join(__dirname, "..", "..", "scripts");
const asmPath = path.join(scriptsDir, "assemble_site.mjs");
const asmUrl = pathToFileURL(asmPath).href;
const feedUrl = pathToFileURL(path.join(scriptsDir, "release_feed.mjs")).href;

const TAG = "v0.2.0";
const APP = "omega_stick-0.2.0.bin";
const FULL = "omega_stick-0.2.0-full.bin";

const sha = (bytes) => require("node:crypto").createHash("sha256").update(bytes).digest("hex");

// Builds <root>/{tree,firmware,release.json,out} and returns the args.
async function fixture({ withSw = true, tag = TAG } = {}) {
  const feed = await import(feedUrl);
  const root = fs.mkdtempSync(path.join(os.tmpdir(), "assemble-site-"));
  const tree = path.join(root, "tree");
  const fw = path.join(root, "firmware");
  const write = (rel, text) => {
    const p = path.join(tree, ...rel.split("/"));
    fs.mkdirSync(path.dirname(p), { recursive: true });
    fs.writeFileSync(p, text);
  };
  write("site/index.html", "<html>index\r\n</html>");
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
    version: tag.slice(1),
    tag,
    "notes-url": "https://example.test/notes",
    "published-at": "2026-10-11T12:00:00Z",
    out: fw,
  });
  const args = {
    tree,
    firmware: fw,
    release: path.join(root, "release.json"),
    tag,
    out: path.join(root, "out"),
  };
  const fx = { root, args, fw, tree };
  fx.writeRelease = (patch = {}, mutateAssets = (a) => a) => {
    const assets = fs.readdirSync(fw).map((name) => {
      const bytes = fs.readFileSync(path.join(fw, name));
      return { name, size: bytes.length, digest: `sha256:${sha(bytes)}` };
    });
    const rel = { tagName: tag, isDraft: false, isPrerelease: false, assets: mutateAssets(assets), ...patch };
    fs.writeFileSync(args.release, JSON.stringify(rel));
  };
  fx.writeRelease();
  fx.cleanup = () => fs.rmSync(root, { recursive: true, force: true });
  return fx;
}

// Runs the check and asserts it throws, and that --out was not created.
async function refuses(fx, pattern) {
  const m = await import(asmUrl);
  assert.throws(() => m.run(fx.args), pattern);
  assert.equal(fs.existsSync(fx.args.out), false, "nothing may be written when a check fails");
}

async function withFixture(opts, fn) {
  const fx = await fixture(opts);
  try {
    await fn(fx);
  } finally {
    fx.cleanup();
  }
}

const rewriteJson = (file, fn) => {
  const obj = JSON.parse(fs.readFileSync(file, "utf8"));
  fn(obj);
  fs.writeFileSync(file, JSON.stringify(obj, null, 2) + "\n");
};

test("assembles the current layout, byte for byte", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    const res = m.run(fx.args);
    const out = fx.args.out;
    assert.deepEqual(res.missingOptional, []);
    assert.equal(fs.statSync(path.join(out, ".nojekyll")).size, 0);
    for (const [src, dest] of [
      ["site/index.html", "index.html"],
      ["site/flash.html", "flash.html"],
      ["site/site.css", "site.css"],
      ["components/omega_calibration/web/calibration_console.html", "console/index.html"],
      ["site/console-sw.js", "console/sw.js"],
    ]) {
      assert.deepEqual(
        fs.readFileSync(path.join(out, dest)),
        fs.readFileSync(path.join(fx.tree, ...src.split("/"))),
        dest
      );
    }
    for (const name of ["latest.json", "manifest.json", "SHA256SUMS", APP, FULL]) {
      assert.deepEqual(
        fs.readFileSync(path.join(out, "firmware", name)),
        fs.readFileSync(path.join(fx.fw, name)),
        name
      );
    }
    assert.equal(res.written.length, 11);
  });
});

const NEXT_SHA = "0123456789abcdef0123456789abcdef01234567";

// A second tree standing in for the default branch: its console differs from
// the release's, so a copy from the wrong tree is caught.
function addNext(fx, { withConsole = true } = {}) {
  const next = path.join(fx.root, "next_tree");
  const rel = "components/omega_calibration/web/calibration_console.html";
  if (withConsole) {
    fs.mkdirSync(path.dirname(path.join(next, ...rel.split("/"))), { recursive: true });
    fs.writeFileSync(path.join(next, ...rel.split("/")), "<html>newer console\r\n</html>");
  } else {
    fs.mkdirSync(next);
  }
  fx.args["next-tree"] = next;
  fx.args["next-commit"] = NEXT_SHA;
  return next;
}

test("--next-tree puts the other tree's console at next/index.html, byte for byte", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    const next = addNext(fx);
    const res = m.run(fx.args);
    const out = fx.args.out;
    assert.deepEqual(res.next, { commit: NEXT_SHA });
    assert.deepEqual(
      fs.readFileSync(path.join(out, "next", "index.html")),
      fs.readFileSync(path.join(next, "components/omega_calibration/web/calibration_console.html"))
    );
    assert.match(fs.readFileSync(path.join(out, "console", "index.html"), "utf8"), /<html>console/);
    assert.equal(fs.existsSync(path.join(out, "next", "sw.js")), false);
    assert.equal(res.written.length, 12);
    assert.ok(res.written.some((w) => w.path === "next/index.html"));
  });
});

test("without --next-tree there is no next/", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    const res = m.run(fx.args);
    assert.equal(res.next, null);
    assert.equal(fs.existsSync(path.join(fx.args.out, "next")), false);
  });
});

test("--next-tree without --next-commit is refused", async () => {
  await withFixture({}, async (fx) => {
    addNext(fx);
    delete fx.args["next-commit"];
    await refuses(fx, /--next-commit must be 40/);
  });
});

test("--next-commit without --next-tree is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.args["next-commit"] = NEXT_SHA;
    await refuses(fx, /--next-commit needs --next-tree/);
  });
});

test("a --next-commit that is not 40 lowercase hex is refused", async () => {
  await withFixture({}, async (fx) => {
    for (const bad of ["abc123", NEXT_SHA.toUpperCase(), NEXT_SHA + "0", "main"]) {
      addNext(fx);
      fx.args["next-commit"] = bad;
      await refuses(fx, /--next-commit must be 40/);
    }
  });
});

test("a next tree without the console is refused and nothing is written", async () => {
  await withFixture({}, async (fx) => {
    addNext(fx, { withConsole: false });
    await refuses(fx, /next tree is missing components\/omega_calibration\/web\/calibration_console\.html/);
  });
});

test("an old tree without the service worker succeeds without console/sw.js", async () => {
  const m = await import(asmUrl);
  await withFixture({ withSw: false }, (fx) => {
    const res = m.run(fx.args);
    assert.deepEqual(res.missingOptional, ["site/console-sw.js"]);
    assert.equal(fs.existsSync(path.join(fx.args.out, "console", "sw.js")), false);
    assert.equal(fs.existsSync(path.join(fx.args.out, "console", "index.html")), true);
  });
});

test("extra files in the firmware directory are ignored", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    fs.writeFileSync(path.join(fx.fw, "notes.txt"), "extra");
    m.run(fx.args);
    assert.equal(fs.existsSync(path.join(fx.args.out, "firmware", "notes.txt")), false);
  });
});

test("an empty existing out directory is accepted", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    fs.mkdirSync(fx.args.out);
    m.run(fx.args);
    assert.equal(fs.existsSync(path.join(fx.args.out, "index.html")), true);
  });
});

test("a pre-release is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({ isPrerelease: true });
    await refuses(fx, /v0\.2\.0 is a pre-release: only a full release can go on the Pages site/);
  });
});

test("a draft is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({ isDraft: true });
    await refuses(fx, /is a draft/);
  });
});

test("a tagName mismatch is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({ tagName: "v0.2.1" });
    await refuses(fx, /v0\.2\.1/);
  });
});

test("--release-id: a matching id passes, a different or missing one is refused", async () => {
  const m = await import(asmUrl);
  await withFixture({}, async (fx) => {
    fx.writeRelease({ databaseId: 42 });
    fx.args["release-id"] = "42";
    m.run(fx.args);
  });
  await withFixture({}, async (fx) => {
    fx.writeRelease({ databaseId: 43 });
    fx.args["release-id"] = "42";
    await refuses(fx, /not the one that started this run/);
  });
  await withFixture({}, async (fx) => {
    fx.writeRelease({ databaseId: 42 });
    fx.args["release-id"] = "abc";
    await refuses(fx, /--release-id must be a number/);
  });
  await withFixture({}, async (fx) => {
    fx.writeRelease(); // no databaseId in the JSON
    fx.args["release-id"] = "42";
    await refuses(fx, /not the one that started this run/);
  });
});

test("a bad tag format is refused", async () => {
  const m = await import(asmUrl);
  for (const tag of ["0.2.0", "v0.2", "v0.2.0-rc1", "v0.2.0 ", "vx.y.z"]) {
    assert.throws(() => m.checkTag(tag), /--tag must look like/, tag);
  }
  await withFixture({}, async (fx) => {
    fx.args.tag = "0.2.0";
    await refuses(fx, /--tag must look like/);
  });
});

test("a file whose bytes differ from SHA256SUMS is refused", async () => {
  await withFixture({}, async (fx) => {
    // Same size, so only the checksum can tell.
    fs.writeFileSync(path.join(fx.fw, APP), "APP IMAGE BYTES");
    fx.writeRelease(); // keep the release digests in step with the new bytes
    await refuses(fx, /omega_stick-0\.2\.0\.bin does not match its SHA256SUMS entry/);
  });
});

test("SHA256SUMS listing an extra file is refused", async () => {
  await withFixture({}, async (fx) => {
    const p = path.join(fx.fw, "SHA256SUMS");
    fs.appendFileSync(p, `${"a".repeat(64)}  stray.bin\n`);
    fx.writeRelease();
    await refuses(fx, /unexpected file stray\.bin/);
  });
});

test("SHA256SUMS missing a file is refused", async () => {
  await withFixture({}, async (fx) => {
    const p = path.join(fx.fw, "SHA256SUMS");
    const kept = fs
      .readFileSync(p, "utf8")
      .split("\n")
      .filter((l) => l && !l.endsWith("  manifest.json"));
    fs.writeFileSync(p, kept.join("\n") + "\n");
    fx.writeRelease();
    await refuses(fx, /does not list manifest\.json/);
  });
});

test("a release asset digest mismatch is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({}, (assets) =>
      assets.map((a) => (a.name === FULL ? { ...a, digest: `sha256:${"0".repeat(64)}` } : a))
    );
    await refuses(fx, /does not match the release asset digest/);
  });
});

test("a release asset size mismatch is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({}, (assets) => assets.map((a) => (a.name === APP ? { ...a, size: 1 } : a)));
    await refuses(fx, /does not match the release asset size/);
  });
});

test("an asset missing from the release JSON is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({}, (assets) => assets.filter((a) => a.name !== "latest.json"));
    await refuses(fx, /no asset named latest\.json/);
  });
});

test("an asset without a digest is refused", async () => {
  await withFixture({}, async (fx) => {
    fx.writeRelease({}, (assets) =>
      assets.map((a) => {
        if (a.name !== "SHA256SUMS") return a;
        const { digest, ...rest } = a;
        return rest;
      })
    );
    await refuses(fx, /SHA256SUMS has no sha256 digest/);
  });
});

test("latest.json with the wrong version or path is refused", async () => {
  // Each edit rewrites latest.json and then re-syncs SHA256SUMS and the release.
  const cases = [
    [(l) => (l.version = "0.2.1"), /latest\.json version/],
    [(l) => (l.tag = "v0.2.1"), /latest\.json tag/],
    [(l) => (l.app.path = "other.bin"), /latest\.json app\.path/],
    [(l) => (l.full.path = APP), /latest\.json full\.path/],
    [(l) => (l.app.size += 1), /latest\.json app\.size/],
    [(l) => (l.full.sha256 = "0".repeat(64)), /latest\.json full\.sha256/],
  ];
  for (const [edit, pattern] of cases) {
    await withFixture({}, async (fx) => {
      rewriteJson(path.join(fx.fw, "latest.json"), edit);
      resyncSums(fx);
      await refuses(fx, pattern);
    });
  }
});

test("a manifest that does not install the full image is refused", async () => {
  await withFixture({}, async (fx) => {
    rewriteJson(path.join(fx.fw, "manifest.json"), (mf) => (mf.builds[0].parts[0].path = APP));
    resyncSums(fx);
    await refuses(fx, /manifest\.json part path/);
  });
  await withFixture({}, async (fx) => {
    rewriteJson(path.join(fx.fw, "manifest.json"), (mf) => (mf.version = "0.1.0"));
    resyncSums(fx);
    await refuses(fx, /manifest\.json version/);
  });
});

test("a missing firmware file is refused", async () => {
  await withFixture({}, async (fx) => {
    fs.rmSync(path.join(fx.fw, FULL));
    await refuses(fx, /firmware directory is missing omega_stick-0\.2\.0-full\.bin/);
  });
});

test("a missing required tree file is refused", async () => {
  await withFixture({}, async (fx) => {
    fs.rmSync(path.join(fx.tree, "site", "flash.html"));
    await refuses(fx, /source tree is missing site\/flash\.html/);
  });
});

test("a non-empty out directory is refused and left alone", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    fs.mkdirSync(fx.args.out);
    fs.writeFileSync(path.join(fx.args.out, "keep.txt"), "x");
    assert.throws(() => m.run(fx.args), /is not empty/);
    assert.deepEqual(fs.readdirSync(fx.args.out), ["keep.txt"]);
  });
});

test("parseArgs requires every option", async () => {
  const m = await import(asmUrl);
  assert.throws(() => m.parseArgs(["--tree", "x"]), /missing --firmware/);
  assert.throws(() => m.parseArgs(["tree"]), /bad argument/);
});

test("CLI exits 0 with a summary, and 1 with one line on stderr", async () => {
  await withFixture({}, (fx) => {
    const a = fx.args;
    const argv = [
      asmPath,
      "--tree", a.tree,
      "--firmware", a.firmware,
      "--release", a.release,
      "--tag", a.tag,
      "--out", a.out,
    ];
    const ok = spawnSync(process.execPath, argv, { encoding: "utf8" });
    assert.equal(ok.status, 0, ok.stderr);
    assert.match(ok.stdout, /firmware\/latest\.json {2}\d+ bytes {2}[0-9a-f]{64}/);
    assert.match(ok.stdout, /index\.html/);

    // Second run: --out is now non-empty.
    const bad = spawnSync(process.execPath, argv, { encoding: "utf8" });
    assert.equal(bad.status, 1);
    assert.match(bad.stderr, /assemble_site\.mjs: .*is not empty/);
    assert.equal(bad.stderr.trim().split("\n").length, 1);
  });
});

// Rewrites SHA256SUMS and the release assets from what is on disk, so a test
// can break exactly one thing (the content of one file) and see that check.
function resyncSums(fx) {
  const names = fs.readdirSync(fx.fw).filter((n) => n !== "SHA256SUMS");
  const lines = names
    .sort()
    .map((n) => `${sha(fs.readFileSync(path.join(fx.fw, n)))}  ${n}\n`)
    .join("");
  fs.writeFileSync(path.join(fx.fw, "SHA256SUMS"), lines);
  fx.writeRelease();
}

// The previous release: a second fixture for an older tag, wired in as the
// --previous-* arguments of the first.
async function withPrevious(opts, fn) {
  const { prevTag = "v0.1.1", ...rest } = opts;
  await withFixture(rest, async (fx) => {
    const prev = await fixture({ tag: prevTag, withSw: false });
    try {
      fx.prev = prev;
      Object.assign(fx.args, {
        "previous-tag": prevTag,
        "previous-tree": prev.tree,
        "previous-firmware": prev.fw,
        "previous-release": prev.args.release,
      });
      await fn(fx);
    } finally {
      prev.cleanup();
    }
  });
}

test("previous release: its own small site goes under previous/<tag>/, byte for byte", async () => {
  const m = await import(asmUrl);
  await withPrevious({}, (fx) => {
    // Even a tree that has a service worker must not publish it for previous.
    fs.writeFileSync(path.join(fx.prev.tree, "site", "console-sw.js"), "// sw");
    const res = m.run(fx.args);
    const out = fx.args.out;
    const base = path.join(out, "previous", "v0.1.1");
    assert.equal(res.previousVersion, "0.1.1");
    for (const [src, dest] of [
      ["site/index.html", "index.html"],
      ["site/flash.html", "flash.html"],
      ["site/site.css", "site.css"],
      ["components/omega_calibration/web/calibration_console.html", "console/index.html"],
    ]) {
      assert.deepEqual(
        fs.readFileSync(path.join(base, ...dest.split("/"))),
        fs.readFileSync(path.join(fx.prev.tree, ...src.split("/"))),
        dest
      );
    }
    for (const name of [
      "latest.json",
      "manifest.json",
      "SHA256SUMS",
      "omega_stick-0.1.1.bin",
      "omega_stick-0.1.1-full.bin",
    ]) {
      assert.deepEqual(
        fs.readFileSync(path.join(base, "firmware", name)),
        fs.readFileSync(path.join(fx.prev.fw, name)),
        name
      );
    }
    // The one fixed path is a byte copy of the previous release's feed.
    assert.deepEqual(
      fs.readFileSync(path.join(out, "previous", "latest.json")),
      fs.readFileSync(path.join(fx.prev.fw, "latest.json"))
    );
    // Only the console at console/ may register the service worker.
    const all = res.written.map((w) => w.path);
    assert.equal(all.some((p) => p.startsWith("previous/") && p.endsWith("sw.js")), false);
    assert.equal(fs.existsSync(path.join(out, "console", "sw.js")), true);
    assert.equal(all.filter((p) => p.startsWith("previous/")).length, 4 + 5 + 1);
    assert.equal(all.length, 11 + 10);
  });
});

test("previous release: a legacy-style tree without console-sw.js works", async () => {
  const m = await import(asmUrl);
  await withPrevious({}, (fx) => {
    assert.equal(fs.existsSync(path.join(fx.prev.tree, "site", "console-sw.js")), false);
    const res = m.run(fx.args);
    assert.equal(res.previousVersion, "0.1.1");
    assert.equal(fs.existsSync(path.join(fx.args.out, "previous", "v0.1.1", "flash.html")), true);
  });
});

test("without previous arguments nothing is written under previous/", async () => {
  const m = await import(asmUrl);
  await withFixture({}, (fx) => {
    const res = m.run(fx.args);
    assert.equal(res.previousVersion, null);
    assert.equal(fs.existsSync(path.join(fx.args.out, "previous")), false);
  });
});

test("previous release: a partial set of --previous-* arguments is refused", async () => {
  const m = await import(asmUrl);
  await withPrevious({}, async (fx) => {
    for (const key of ["previous-tag", "previous-tree", "previous-firmware", "previous-release"]) {
      const args = { ...fx.args };
      delete args[key];
      assert.throws(() => m.run(args), new RegExp(`missing --${key}`), key);
      const argv = Object.entries(args).flatMap(([k, v]) => [`--${k}`, v]);
      assert.throws(() => m.parseArgs(argv), new RegExp(`missing --${key}`), key);
      assert.equal(fs.existsSync(fx.args.out), false);
    }
  });
});

test("previous release: one that is not older is refused", async () => {
  await withPrevious({ prevTag: "v0.2.0" }, async (fx) => {
    await refuses(fx, /previous release v0\.2\.0 must be older than v0\.2\.0/);
  });
  await withPrevious({ prevTag: "v0.3.0" }, async (fx) => {
    await refuses(fx, /previous release v0\.3\.0 must be older than v0\.2\.0/);
  });
});

test("previous release: a failed firmware check writes nothing", async () => {
  await withPrevious({}, async (fx) => {
    fs.appendFileSync(path.join(fx.prev.fw, "omega_stick-0.1.1-full.bin"), "tampered");
    await refuses(fx, /omega_stick-0\.1\.1-full\.bin does not match/);
  });
});

test("previous release: a pre-release, a missing console and a missing file are refused", async () => {
  await withPrevious({}, async (fx) => {
    fx.prev.writeRelease({ isPrerelease: true });
    await refuses(fx, /v0\.1\.1 is a pre-release/);
  });
  await withPrevious({}, async (fx) => {
    fs.rmSync(path.join(fx.prev.tree, "components"), { recursive: true });
    await refuses(fx, /source tree is missing components/);
  });
  await withPrevious({}, async (fx) => {
    fs.rmSync(path.join(fx.prev.fw, "latest.json"));
    await refuses(fx, /missing latest\.json/);
  });
});

test("previous release: the main release failing its checks writes nothing either", async () => {
  await withPrevious({}, async (fx) => {
    fx.writeRelease({ isPrerelease: true });
    await refuses(fx, /is a pre-release/);
  });
});
