"use strict";
// Tests for scripts/release_signoff.mjs (ESM, so loaded with import()).
//
// The esp_app_desc_t layout used by app-version was checked against a real
// image: `gh release download v0.1.1 --pattern omega_stick.bin` gives magic
// 0xABCD5432 at byte 32 and version "0.1.1" at byte 48. No binary is
// committed: these tests build a synthetic image.

const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { spawnSync } = require("node:child_process");
const { pathToFileURL } = require("node:url");

const script = path.join(__dirname, "..", "..", "scripts", "release_signoff.mjs");
const load = () => import(pathToFileURL(script).href);

const COMMIT = "a".repeat(40);
const OTHER = "b".repeat(40);

const CHANGELOG = `# Changelog

## [Unreleased]

### Added

- Something not released.

## [0.2.0] - 2026-12-01

### Fixed

- **A fix.** Details.

## [0.1.1] - 2026-10-26

### Fixed

- Old fix.

## [0.1.0]

### Added

- First.

## [0.0.9]

### Added

[0.2.0]: https://example.com/compare/v0.1.1...v0.2.0
[0.1.1]: https://example.com/compare/v0.1.0...v0.1.1
`;

function image(version, magic = 0xabcd5432) {
  const b = Buffer.alloc(256);
  b.writeUInt32LE(magic, 32);
  b.write(version, 48, "latin1");
  return b;
}

function tmp(t) {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), "signoff-"));
  t.after(() => fs.rmSync(d, { recursive: true, force: true }));
  return d;
}

const ASSETS = [
  { name: "omega_stick-0.2.0.bin", size: 10, sha256: "1".repeat(64) },
  { name: "omega_stick-0.2.0-full.bin", size: 20, sha256: "2".repeat(64) },
];

async function releaseJson(overrides = {}) {
  const m = await load();
  const body = m.renderNotes({
    version: "0.2.0",
    section: "### Fixed\n\n- x",
    commit: COMMIT,
    repo: "o/r",
    assets: ASSETS,
  });
  return {
    tagName: "v0.2.0",
    databaseId: 1,
    isDraft: false,
    isPrerelease: false,
    body,
    assets: ASSETS.map((a) => ({ name: a.name, size: a.size, digest: `sha256:${a.sha256}` })),
    ...overrides,
  };
}

test("changelogSection with and without a date", async () => {
  const m = await load();
  assert.equal(m.changelogSection(CHANGELOG, "0.2.0"), "### Fixed\n\n- **A fix.** Details.");
  assert.equal(m.changelogSection(CHANGELOG, "0.1.0"), "### Added\n\n- First.");
});

test("changelogSection stops at the next heading and at the link block", async () => {
  const m = await load();
  assert.doesNotMatch(m.changelogSection(CHANGELOG, "0.2.0"), /Old fix/);
  const tail = "## [0.3.0] - 2026-12-02\n\n- last\n\n[0.3.0]: https://example.com\n";
  assert.equal(m.changelogSection(tail, "0.3.0"), "- last");
});

test("changelogSection refuses a missing or empty section", async () => {
  const m = await load();
  assert.throws(() => m.changelogSection(CHANGELOG, "9.9.9"), /no section for 9\.9\.9.*PR first/);
  assert.throws(() => m.changelogSection(CHANGELOG, "0.0.9"), /section for 0\.0\.9 is empty.*PR first/);
  assert.throws(() => m.changelogSection("## [0.2.0]\n\n### Added\n\n", "0.2.0"), /empty/);
});

test("compareVersions is numeric", async () => {
  const m = await load();
  assert.equal(m.compareVersions("0.10.0", "0.9.9"), 1);
  assert.equal(m.compareVersions("0.9.9", "0.10.0"), -1);
  assert.equal(m.compareVersions("1.2.3", "1.2.3"), 0);
  assert.equal(m.compareVersions("1.0.0", "0.99.99"), 1);
});

test("preflight", async () => {
  const m = await load();
  const ok = (version, tags) => m.preflight({ version, changelog: CHANGELOG, tags });
  assert.deepEqual(ok("0.2.0", ""), { version: "0.2.0", sectionLines: 3 });
  assert.equal(ok("0.2.0", "v0.1.1\nv0.1.0\nnightly\nv0.2.0-rc1\n").version, "0.2.0");
  assert.throws(() => ok("0.2.0", "v0.2.0\n"), /already exists/);
  assert.throws(() => ok("0.2.0", "v0.1.1\nv0.3.0\n"), /not greater than.*v0\.3\.0/);
  assert.throws(() => ok("0.1.1", "v0.1.1\n"), /already exists/);
  assert.throws(() => ok("0.2", ""), /MAJOR\.MINOR\.PATCH/);
  assert.throws(
    () => m.preflight({ version: "0.3.0", changelog: CHANGELOG, tags: "" }),
    /no section for 0\.3\.0/
  );
});

test("parseAppVersion and checkAppVersion", async () => {
  const m = await load();
  assert.equal(m.parseAppVersion(image("0.2.0")), "0.2.0");
  assert.equal(m.checkAppVersion(image("0.2.0"), "0.2.0"), "0.2.0");
  assert.throws(() => m.checkAppVersion(image("0.2.0+1a2b3c4"), "0.2.0"), /0\.2\.0\+1a2b3c4/);
  assert.throws(() => m.parseAppVersion(image("0.2.0", 0x12345678)), /no app descriptor/);
  assert.throws(() => m.parseAppVersion(Buffer.alloc(60)), /too short/);
});

test("renderNotes contains section, table and a marker parseMarker round-trips", async () => {
  const m = await load();
  const notes = m.renderNotes({
    version: "0.2.0",
    section: "### Fixed\n\n- x\n",
    commit: COMMIT,
    repo: "o/r",
    assets: [...ASSETS].reverse(),
  });
  assert.match(notes, /^### Fixed\n\n- x\n\n## Hardware sign-off/);
  assert.match(notes, /- \[ \] First flash of `omega_stick-0\.2\.0-full\.bin`/);
  assert.match(notes, /https:\/\/github\.com\/o\/r\/commit\/a{40}/);
  assert.match(notes, /\| File \| Size \| SHA-256 \|/);
  assert.ok(notes.indexOf("omega_stick-0.2.0-full.bin |") < notes.indexOf("omega_stick-0.2.0.bin |"));
  assert.ok(notes.trimEnd().split("\n").pop().startsWith("<!-- omega-release-signoff v1 {"));
  assert.deepEqual(m.parseMarker(notes), {
    version: "0.2.0",
    commit: COMMIT,
    assets: {
      "omega_stick-0.2.0-full.bin": { size: 20, sha256: "2".repeat(64) },
      "omega_stick-0.2.0.bin": { size: 10, sha256: "1".repeat(64) },
    },
  });
  assert.throws(() => m.renderNotes({ version: "0.2.0", section: "x", commit: "abc", repo: "o/r", assets: ASSETS }), /40/);
  assert.throws(() => m.renderNotes({ version: "0.2.0", section: "x", commit: COMMIT, repo: "bad", assets: ASSETS }), /owner\/name/);
  assert.throws(() => m.renderNotes({ version: "0.2.0", section: "x", commit: COMMIT, repo: "o/r", assets: [] }), /no assets/);
});

test("checkRelease passes on a consistent release", async () => {
  const m = await load();
  const r = m.checkRelease(await releaseJson(), "v0.2.0", COMMIT);
  assert.deepEqual(r, { version: "0.2.0", commit: COMMIT, files: 2 });
});

test("checkRelease refusals", async () => {
  const m = await load();
  const base0 = await releaseJson();
  const bad = async (overrides, tagCommit, re, tag = "v0.2.0") =>
    assert.throws(() => m.checkRelease({ ...base0, ...overrides }, tag, tagCommit ?? COMMIT), re);
  await bad({ isDraft: true }, null, /draft/);
  await bad({ isPrerelease: true }, null, /pre-release/);
  await bad({ tagName: "v0.2.1" }, null, /expected 'v0\.2\.0'/);
  await bad({ body: "no marker here" }, null, /no sign-off record/);
  const base = await releaseJson();
  const marker = base.body.trimEnd().split("\n").pop();
  await bad({ body: base.body + marker + "\n" }, null, /more than one/);
  await bad({}, OTHER, /points at b{40}.*built from a{40}/);
  await bad({ tagName: "v0.3.0" }, null, /sign-off record is for 0\.2\.0, not v0\.3\.0/, "v0.3.0");
  const a = base.assets;
  await bad({ assets: [{ ...a[0], digest: "sha256:" + "9".repeat(64) }, a[1]] }, null, /omega_stick-0\.2\.0\.bin has digest.*changed after it was prepared/);
  await bad({ assets: [{ ...a[0], size: 11 }, a[1]] }, null, /size 11, recorded 10/);
  await bad({ assets: [a[0]] }, null, /omega_stick-0\.2\.0-full\.bin is missing/);
  await bad({ assets: [...a, { name: "evil.bin", size: 1, digest: "sha256:" + "3".repeat(64) }] }, null, /evil\.bin was added.*Prepare release again/);
});

test("CLI: one run per subcommand", async (t) => {
  const d = tmp(t);
  const cl = path.join(d, "CHANGELOG.md");
  const tags = path.join(d, "tags.txt");
  const bin = path.join(d, "app.bin");
  const assets = path.join(d, "assets");
  const out = path.join(d, "notes.md");
  const rel = path.join(d, "release.json");
  fs.mkdirSync(assets);
  fs.writeFileSync(cl, CHANGELOG);
  fs.writeFileSync(tags, "v0.1.1\n");
  fs.writeFileSync(bin, image("0.2.0"));
  fs.writeFileSync(path.join(assets, "omega_stick-0.2.0.bin"), "app");
  fs.writeFileSync(path.join(assets, "omega_stick-0.2.0-full.bin"), "full");
  const cli = (...args) => spawnSync(process.execPath, [script, ...args], { encoding: "utf8" });

  let r = cli("preflight", "--version", "0.2.0", "--changelog", cl, "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.match(r.stdout, /0\.2\.0/);
  r = cli("preflight", "--version", "0.1.1", "--changelog", cl, "--tags", tags);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /already exists/);

  r = cli("app-version", "--bin", bin, "--expect", "0.2.0");
  assert.equal(r.status, 0, r.stderr);
  r = cli("app-version", "--bin", bin, "--expect", "0.2.1");
  assert.equal(r.status, 1);

  r = cli("notes", "--version", "0.2.0", "--changelog", cl, "--commit", COMMIT, "--repo", "o/r", "--assets", assets, "--out", out);
  assert.equal(r.status, 0, r.stderr);
  const notes = fs.readFileSync(out, "utf8");
  assert.match(notes, /omega_stick-0\.2\.0-full\.bin \| 4 \|/);

  const m = await load();
  const marker = m.parseMarker(notes);
  const release = {
    tagName: "v0.2.0",
    databaseId: 1,
    isDraft: false,
    isPrerelease: false,
    body: notes,
    assets: Object.entries(marker.assets).map(([name, a]) => ({ name, size: a.size, digest: `sha256:${a.sha256}` })),
  };
  fs.writeFileSync(rel, JSON.stringify(release));
  r = cli("check", "--release", rel, "--tag", "v0.2.0", "--tag-commit", COMMIT);
  assert.equal(r.status, 0, r.stderr);
  r = cli("check", "--release", rel, "--tag", "v0.2.0", "--tag-commit", OTHER);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /built from/);

  r = cli("bogus");
  assert.equal(r.status, 1);
  r = cli("notes", "--version", "0.2.0");
  assert.equal(r.status, 1);
  assert.match(r.stderr, /missing --/);
});
