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

const PUB = (commit = COMMIT) => ({ tag: "v0.2.0", stage: "published", commit });
const DRAFT = (commit = COMMIT) => ({ tag: "v0.2.0", stage: "draft", commit });

// The REST API shape of the same release (how a draft is read, by id).
function restShape(r) {
  return {
    id: r.databaseId,
    tag_name: r.tagName,
    draft: r.isDraft,
    prerelease: r.isPrerelease,
    target_commitish: COMMIT,
    body: r.body,
    assets: r.assets,
  };
}

test("renderNotes checklist: safe sensor test, simulator scenario, publish from the workflow", async () => {
  const m = await load();
  const notes = (await releaseJson()).body;
  assert.doesNotMatch(notes, /unplugged mid-session/);
  assert.match(notes, /With USB unplugged, disconnect the sensor cable, then plug USB in/);
  assert.match(notes, /no cursor or gamepad input at all \(the stick does not start/);
  assert.match(notes, /Unplug USB, reconnect the sensor cable, plug USB in: the stick works normally/);
  assert.match(notes, /Never plug or unplug the sensor cable while USB is connected/);
  assert.doesNotMatch(notes, /console reports the sensor fault/);
  assert.match(
    notes,
    /^## Hardware sign-off\n\nTo publish after testing: Actions, Publish release, Run workflow, release id RELEASE_ID_PLACEHOLDER\.$/m
  );
  assert.equal(notes.split(m.RELEASE_ID_PLACEHOLDER).length, 2, "the placeholder appears exactly once");
  assert.match(notes, /simulator scenario `sensor_fault_recovers`/);
  assert.match(notes, /Do not click "Publish release" on this page/);
  const scenario = path.join(__dirname, "..", "..", "sim", "scenarios", "sensor_fault_recovers.json");
  assert.ok(fs.existsSync(scenario), "the named simulator scenario must exist");
  assert.ok(m.renderNotes);
});

test("checkRelease passes on a consistent published release", async () => {
  const m = await load();
  const r = m.checkRelease(await releaseJson(), PUB());
  assert.deepEqual({ ...r, summary: undefined }, { version: "0.2.0", commit: COMMIT, files: 2, summary: undefined });
  assert.match(r.summary, /published release v0\.2\.0 matches its sign-off/);
});

test("checkRelease refusals at the published stage point at the runbook and never say delete", async () => {
  const m = await load();
  const base0 = await releaseJson();
  const bad = async (overrides, commit, re, tag = "v0.2.0") => {
    let err;
    try {
      m.checkRelease({ ...base0, ...overrides }, { tag, stage: "published", commit: commit ?? COMMIT });
    } catch (e) {
      err = e;
    }
    assert.ok(err, "expected a refusal");
    assert.match(err.message, re);
    return err.message;
  };
  await bad({ isDraft: true }, null, /still a draft/);
  await bad({ isPrerelease: true }, null, /pre-release/);
  await bad({ tagName: "v0.2.1" }, null, /expected 'v0\.2\.0'/);
  const noMarker = await bad({ body: "no marker here" }, null, /no sign-off record/);
  assert.match(noMarker, /Pulling a bad release/);
  const base = await releaseJson();
  const marker = base.body.trimEnd().split("\n").pop();
  await bad({ body: base.body + marker + "\n" }, null, /more than one/);
  const moved = await bad({}, OTHER, /points at b{40}.*built from a{40}/);
  assert.match(moved, /do not delete the release or its tag/);
  assert.match(moved, /Pulling a bad release.*pre-release.*new patch version/);
  assert.doesNotMatch(moved, /delete it|delete the release and/);
  await bad({ tagName: "v0.3.0" }, null, /sign-off record is for 0\.2\.0, not v0\.3\.0/, "v0.3.0");
  const a = base.assets;
  await bad({ assets: [{ ...a[0], digest: "sha256:" + "9".repeat(64) }, a[1]] }, null, /omega_stick-0\.2\.0\.bin has digest.*Pulling a bad release/);
  await bad({ assets: [{ ...a[0], size: 11 }, a[1]] }, null, /size 11, recorded 10/);
  await bad({ assets: [a[0]] }, null, /omega_stick-0\.2\.0-full\.bin is missing/);
  await bad({ assets: [...a, { name: "evil.bin", size: 1, digest: "sha256:" + "3".repeat(64) }] }, null, /evil\.bin was added.*Pulling a bad release/);
});

test("checkRelease draft stage: pass and each refusal", async () => {
  const m = await load();
  const pub = await releaseJson();
  const draft = { ...pub, isDraft: true };
  const ok = m.checkRelease(draft, DRAFT());
  assert.equal(ok.files, 2);
  assert.match(ok.summary, /^draft release v0\.2\.0 matches/);
  const bad = (rel, re, commit = COMMIT) => {
    let err;
    try {
      m.checkRelease(rel, DRAFT(commit));
    } catch (e) {
      err = e;
    }
    assert.ok(err, "expected a refusal");
    assert.match(err.message, re);
    return err.message;
  };
  bad(pub, /is not a draft/);
  const pre = bad({ ...draft, isPrerelease: true }, /marked as a pre-release.*delete it/);
  assert.match(pre, /not published/);
  const a = draft.assets;
  const changed = bad({ ...draft, assets: [{ ...a[0], digest: "sha256:" + "9".repeat(64) }, a[1]] }, /omega_stick-0\.2\.0\.bin has digest/);
  assert.match(changed, /the draft was not published: delete it and run Prepare release again, then test again/);
  assert.doesNotMatch(changed, /Pulling a bad release/);
  bad({ ...draft, assets: [...a, { name: "evil.bin", size: 1, digest: "sha256:" + "3".repeat(64) }] }, /evil\.bin was added.*delete it/);
  bad({ ...draft, assets: [a[0]] }, /omega_stick-0\.2\.0-full\.bin is missing/);
  bad({ ...draft, assets: [...a, { name: "constructor", size: 1, digest: "sha256:" + "3".repeat(64) }] }, /constructor was added.*delete it/);
  bad({ ...draft, assets: [{ ...a[0], size: 11 }, a[1]] }, /size 11, recorded 10/);
  bad(draft, /targets b{40} but was built from a{40}.*delete it/, OTHER);
  bad(draft, /not a 40 character commit id/, "main");
  bad({ ...draft, body: "nothing" }, /no sign-off record.*delete it/);
});

test("checkRelease reads the gh and the REST shapes alike", async () => {
  const m = await load();
  const gh = { ...(await releaseJson()), isDraft: true, targetCommitish: COMMIT };
  const rest = restShape(gh);
  const n = m.normalizeRelease(rest);
  assert.equal(n.tagName, "v0.2.0");
  assert.equal(n.id, 1);
  assert.equal(n.isDraft, true);
  assert.equal(n.targetCommitish, COMMIT);
  assert.equal(m.checkRelease(rest, DRAFT()).files, 2);
  assert.equal(m.checkRelease(gh, DRAFT()).files, 2);
  assert.equal(m.checkRelease({ ...rest, draft: false }, PUB()).files, 2);
  assert.throws(() => m.checkRelease({ ...rest, draft: false, prerelease: true }, PUB()), /pre-release/);
  assert.throws(() => m.checkRelease(null, PUB()), /not an object/);
  assert.throws(() => m.checkRelease(rest, { tag: "v0.2.0", stage: "later", commit: COMMIT }), /stage must be/);
});

test("legacy releases pass without a marker, others are refused", async () => {
  const m = await load();
  assert.deepEqual(m.LEGACY_RELEASES, ["v0.1.0", "v0.1.1"]);
  const old = (tag) => ({ tagName: tag, databaseId: 5, isDraft: false, isPrerelease: false, body: "old notes", assets: [] });
  for (const tag of ["v0.1.0", "v0.1.1"]) {
    const r = m.checkRelease(old(tag), { tag, stage: "published", commit: COMMIT });
    assert.equal(r.legacy, true);
    assert.match(r.summary, /predates the sign-off flow.*skipped/);
  }
  assert.throws(
    () => m.checkRelease(old("v0.1.2"), { tag: "v0.1.2", stage: "published", commit: COMMIT }),
    /no sign-off record.*Pulling a bad release/
  );
  // Eligibility still applies to a legacy release.
  assert.throws(
    () => m.checkRelease({ ...old("v0.1.1"), isPrerelease: true }, { tag: "v0.1.1", stage: "published", commit: COMMIT }),
    /pre-release/
  );
  // A legacy tag is not a way around the draft stage.
  assert.throws(
    () => m.checkRelease({ ...old("v0.1.1"), isDraft: true }, { tag: "v0.1.1", stage: "draft", commit: COMMIT }),
    /no sign-off record/
  );
});

test("latestRelease", async () => {
  const m = await load();
  assert.equal(m.latestRelease({ tags: "" }), "");
  assert.equal(m.latestRelease({ tags: "main\nv1.2\nrelease-1\nv0.1.0-rc1\n\n" }), "");
  assert.equal(m.latestRelease({ tags: "v0.9.9\nv0.10.0\nv0.2.0\n" }), "v0.10.0");
  assert.equal(m.latestRelease({ tags: "v0.1.0\nbogus\nv0.1.1\n" }), "v0.1.1");
  assert.equal(m.latestRelease({ tags: "v1.0.0\nv0.99.99\n" }), "v1.0.0");
});

test("newerRelease", async () => {
  const m = await load();
  const tags = "v0.1.1\nv0.2.0\nv0.10.0\nnightly\nv0.3.0-rc1\nv0.9.0\n";
  assert.equal(m.newerRelease({ tag: "v0.2.0", tags }), "v0.10.0");
  assert.equal(m.newerRelease({ tag: "v0.10.0", tags }), "");
  assert.equal(m.newerRelease({ tag: "v0.11.0", tags }), "");
  assert.equal(m.newerRelease({ tag: "v0.1.0", tags: "" }), "");
  assert.equal(m.newerRelease({ tag: "v0.9.0", tags: "v0.9.0\r\nv0.9.1\r\n" }), "v0.9.1");
  assert.throws(() => m.newerRelease({ tag: "0.2.0", tags }), /vMAJOR/);
});

test("previousRelease", async () => {
  const m = await load();
  const tags = "v0.1.1\nv0.2.0\nv0.10.0\nnightly\nv0.3.0-rc1\nv0.9.0\nv1.0\n";
  assert.equal(m.previousRelease({ tag: "v0.10.0", tags }), "v0.9.0");
  assert.equal(m.previousRelease({ tag: "v0.9.0", tags }), "v0.2.0");
  assert.equal(m.previousRelease({ tag: "v0.2.0", tags }), "v0.1.1");
  assert.equal(m.previousRelease({ tag: "v0.1.1", tags: "v0.1.1\nv0.2.0\n" }), "");
  assert.equal(m.previousRelease({ tag: "v0.1.0", tags: "" }), "");
  assert.equal(m.previousRelease({ tag: "v0.9.1", tags: "v0.9.0\r\nv0.9.1\r\n" }), "v0.9.0");
  assert.equal(m.previousRelease({ tag: "v0.2.0", tags: "junk\nv0.2\nv0.3.0\n" }), "");
  assert.throws(() => m.previousRelease({ tag: "0.2.0", tags }), /vMAJOR/);
});

test("fillReleaseId writes the id into the placeholder and nothing else", async () => {
  const m = await load();
  const notes = (await releaseJson()).body;
  const filled = m.fillReleaseId(notes, "202");
  assert.match(filled, /Run workflow, release id 202\.$/m);
  assert.doesNotMatch(filled, /RELEASE_ID_PLACEHOLDER/);
  assert.equal(filled, notes.replace(m.RELEASE_ID_PLACEHOLDER, "202"));
  // The sign-off record is untouched.
  assert.deepEqual(m.parseMarker(filled), m.parseMarker(notes));
  assert.throws(() => m.fillReleaseId(notes, "20x"), /must be a number/);
  assert.throws(() => m.fillReleaseId(notes, ""), /must be a number/);
  assert.throws(() => m.fillReleaseId("no placeholder", "5"), /exactly once, found 0/);
  assert.throws(() => m.fillReleaseId(filled, "5"), /exactly once, found 0/);
  assert.throws(() => m.fillReleaseId(notes + notes, "5"), /exactly once, found 2/);
});

test("sameSnapshot: the draft must be exactly what was checked", async () => {
  const m = await load();
  const base = {
    id: 7,
    tag_name: "v0.2.0",
    draft: true,
    prerelease: false,
    target_commitish: COMMIT,
    body: "notes",
    assets: [
      { id: 11, name: "a.bin", size: 1, digest: "sha256:" + "1".repeat(64) },
      { id: 12, name: "b.bin", size: 2 },
    ],
  };
  const copy = () => JSON.parse(JSON.stringify(base));
  assert.doesNotThrow(() => m.sameSnapshot(base, copy()));
  // GitHub reporting a digest that was absent before is not a change.
  const later = copy();
  later.assets[1].digest = "sha256:" + "2".repeat(64);
  assert.doesNotThrow(() => m.sameSnapshot(base, later));
  const bad = (mutate, re) => {
    const after = copy();
    mutate(after);
    assert.throws(() => m.sameSnapshot(base, after), re);
  };
  bad((a) => (a.assets[0].id = 99), /replaced or removed/);
  bad((a) => (a.assets[0].name = "z.bin"), /renamed/);
  bad((a) => (a.assets[0].size = 5), /size/);
  bad((a) => (a.assets[0].digest = "sha256:" + "9".repeat(64)), /digest/);
  bad((a) => delete a.assets[0].digest, /digest/);
  bad((a) => a.assets.push({ id: 13, name: "c.bin", size: 1 }), /number of files/);
  bad((a) => a.assets.pop(), /number of files/);
  bad((a) => (a.target_commitish = OTHER), /target commit/);
  bad((a) => (a.prerelease = true), /pre-release/);
  bad((a) => delete a.prerelease, /pre-release/);
  // Published by hand while the job validated: say so, and do not say delete it.
  const pub = copy();
  pub.draft = false;
  let err;
  try {
    m.sameSnapshot(base, pub);
  } catch (e) {
    err = e;
  }
  assert.ok(err, "expected a refusal");
  assert.match(err.message, /already public.*published outside this workflow/);
  assert.match(err.message, /Do not delete it or its tag/);
  assert.match(err.message, /Pulling a bad release/);
  assert.doesNotMatch(err.message, /run Prepare release again|never published/);
  // A pre-release at the first read is not publishable either.
  assert.throws(() => m.sameSnapshot({ ...base, prerelease: true }, copy()), /pre-release/);
  bad((a) => (a.id = 8), /release id/);
  bad((a) => (a.body = "edited"), /release notes/);
  assert.throws(() => m.sameSnapshot({ ...base, draft: false }, copy()), /no longer a draft/);
});

test("CLI: one run per subcommand", async (t) => {
  const d = tmp(t);
  const cl = path.join(d, "CHANGELOG.md");
  const tags = path.join(d, "tags.txt");
  const bin = path.join(d, "app.bin");
  const assets = path.join(d, "assets");
  const out = path.join(d, "notes.md");
  const rel = path.join(d, "release.json");
  const restPath = path.join(d, "draft.json");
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
  r = cli("check", "--stage", "published", "--release", rel, "--tag", "v0.2.0", "--tag-commit", COMMIT);
  assert.equal(r.status, 0, r.stderr);
  r = cli("check", "--stage", "published", "--release", rel, "--tag", "v0.2.0", "--tag-commit", OTHER);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /built from/);
  r = cli("check", "--stage", "published", "--release", rel, "--tag", "v0.2.0");
  assert.equal(r.status, 1);
  assert.match(r.stderr, /missing --tag-commit/);
  r = cli("check", "--release", rel, "--tag", "v0.2.0", "--tag-commit", COMMIT);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /missing --stage/);

  // A draft read through the REST API: no --tag-commit, the target is compared.
  const rest = {
    id: 1,
    tag_name: "v0.2.0",
    draft: true,
    prerelease: false,
    target_commitish: COMMIT,
    body: notes,
    assets: release.assets,
  };
  fs.writeFileSync(restPath, JSON.stringify(rest));
  r = cli("check", "--stage", "draft", "--release", restPath, "--tag", "v0.2.0");
  assert.equal(r.status, 0, r.stderr);
  fs.writeFileSync(restPath, JSON.stringify({ ...rest, target_commitish: OTHER }));
  r = cli("check", "--stage", "draft", "--release", restPath, "--tag", "v0.2.0");
  assert.equal(r.status, 1);
  assert.match(r.stderr, /delete it and run Prepare release again/);

  fs.writeFileSync(tags, "v0.1.1\nv0.3.0\n");
  r = cli("newer-release", "--tag", "v0.2.0", "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(r.stdout.trim(), "v0.3.0");
  r = cli("newer-release", "--tag", "v0.3.0", "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(r.stdout.trim(), "");

  r = cli("previous-release", "--tag", "v0.3.0", "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(r.stdout.trim(), "v0.1.1");
  r = cli("previous-release", "--tag", "v0.1.1", "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(r.stdout.trim(), "");

  r = cli("latest-release", "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(r.stdout.trim(), "v0.3.0");
  fs.writeFileSync(tags, "");
  r = cli("latest-release", "--tags", tags);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(r.stdout.trim(), "");

  const bodyIn = path.join(d, "draft_body.json");
  const bodyOut = path.join(d, "body.md");
  fs.writeFileSync(bodyIn, JSON.stringify({ body: notes }));
  r = cli("fill-release-id", "--release", bodyIn, "--id", "202", "--out", bodyOut);
  assert.equal(r.status, 0, r.stderr);
  assert.equal(fs.readFileSync(bodyOut, "utf8"), notes.replace(m.RELEASE_ID_PLACEHOLDER, "202"));
  r = cli("fill-release-id", "--release", bodyIn, "--id", "abc", "--out", bodyOut);
  assert.equal(r.status, 1);
  r = cli("live-is-newer", "--tag", "v0.2.0", "--feed", bodyIn);
  assert.equal(r.status, 1);

  const snapA = path.join(d, "a.json");
  const snapB = path.join(d, "b.json");
  const snap = { id: 1, tag_name: "v0.2.0", draft: true, prerelease: false, target_commitish: COMMIT, body: "n", assets: [{ id: 5, name: "x", size: 1 }] };
  fs.writeFileSync(snapA, JSON.stringify(snap));
  fs.writeFileSync(snapB, JSON.stringify(snap));
  r = cli("same-snapshot", "--before", snapA, "--after", snapB);
  assert.equal(r.status, 0, r.stderr);
  // One asset id changed after the download: the draft stays private.
  fs.writeFileSync(snapB, JSON.stringify({ ...snap, assets: [{ id: 6, name: "x", size: 1 }] }));
  r = cli("same-snapshot", "--before", snapA, "--after", snapB);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /replaced or removed/);

  r = cli("bogus");
  assert.equal(r.status, 1);
  r = cli("notes", "--version", "0.2.0");
  assert.equal(r.status, 1);
  assert.match(r.stderr, /missing --/);
});

test("check with downloaded files: local hashes decide when GitHub reports no digest", async () => {
  const { checkRelease } = await load();
  const commit = "a".repeat(40);
  const rec = { size: 3, sha256: "b".repeat(64) };
  const body = `notes
<!-- omega-release-signoff v1 ${JSON.stringify({ version: "0.2.0", commit, assets: { "x.bin": rec } })} -->`;
  const release = {
    tag_name: "v0.2.0", draft: true, prerelease: false, target_commitish: commit, body, id: 1,
    assets: [{ name: "x.bin", size: 3 }],
  };
  const ok = new Map([["x.bin", { ...rec }]]);
  assert.match(checkRelease(release, { tag: "v0.2.0", stage: "draft", commit, local: ok }).summary, /matches/);
  // Without the downloaded files, a missing digest is refused.
  assert.throws(() => checkRelease(release, { tag: "v0.2.0", stage: "draft", commit }), /digest undefined/);
  // A downloaded file that differs is refused even though GitHub reports no digest.
  const bad = new Map([["x.bin", { size: 3, sha256: "c".repeat(64) }]]);
  assert.throws(() => checkRelease(release, { tag: "v0.2.0", stage: "draft", commit, local: bad }), /as downloaded/);
  // A file not downloaded is refused.
  assert.throws(() => checkRelease(release, { tag: "v0.2.0", stage: "draft", commit, local: new Map() }), /not downloaded/);
  // Where GitHub does report a digest, it must match as well.
  const withDigest = { ...release, assets: [{ name: "x.bin", size: 3, digest: `sha256:${"d".repeat(64)}` }] };
  assert.throws(() => checkRelease(withDigest, { tag: "v0.2.0", stage: "draft", commit, local: ok }), /has digest/);
});
