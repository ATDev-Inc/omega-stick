#!/usr/bin/env node
// release_signoff.mjs: the logic behind the draft-release sign-off flow
// (issue #143). "Prepare release" builds the firmware from main, creates a
// draft GitHub release and records what it attached; a person flashes those
// exact files; the "Publish release" workflow (run by that person, which is the
// sign-off) checks the draft still carries exactly the recorded files, then
// publishes it. Every Pages deploy checks the published release against the
// same record again. The workflows only call this script.
//
// No dependencies (Node 22 or newer). The pure functions are exported so
// tests/web/release_signoff.test.js can check them; file I/O is in run().
// Subcommand first, then --key value pairs. Exit 0 with a summary on stdout,
// or exit 1 with one line on stderr.
//
//   preflight   --version 0.2.0 --changelog CHANGELOG.md --tags tags.txt
//   app-version --bin build/omega_stick.bin --expect 0.2.0
//   notes       --version 0.2.0 --changelog CHANGELOG.md --commit <40 hex> \
//               --repo owner/name --assets dist --out notes.md
//   check       --stage draft|published --release release.json --tag v0.2.0 \
//               [--tag-commit <40 hex>]   (required for --stage published)
//               [--files <dir>]   (the release's files as downloaded: checked
//               against the record, so the check does not rely on GitHub's
//               digests alone)
//   newer-release --tag v0.2.0 --tags tags.txt   (prints a newer full release, or nothing)
//   previous-release --tag v0.2.0 --tags tags.txt  (prints the newest full release below it, or nothing)
//   latest-release --tags tags.txt                (prints the newest full release, or nothing)
//   same-snapshot --before a.json --after b.json   (the draft read twice: exits 1
//               unless the files, target commit, draft and pre-release state are
//               unchanged)
//   fill-release-id --release draft.json --id 202 --out body.md   (the draft's
//               notes with the id written into the placeholder line)
//
// `check` reads either the output of
//   gh release view TAG --json tagName,databaseId,isDraft,isPrerelease,body,assets,targetCommitish
// or one release object of the REST API (tag_name, id, draft, prerelease,
// target_commitish, body, assets[].name/size/digest), which is how a draft is
// read (by id, since a draft has no tag).

import { readFileSync, readdirSync, statSync, writeFileSync } from "node:fs";
import { basename, join } from "node:path";
import { fileURLToPath } from "node:url";
import { sha256Hex } from "./release_feed.mjs";

const VERSION_RE = /^\d+\.\d+\.\d+$/;
const RELEASE_TAG_RE = /^v\d+\.\d+\.\d+$/;
const COMMIT_RE = /^[0-9a-f]{40}$/;
const REPO_RE = /^[A-Za-z0-9_.-]+\/[A-Za-z0-9_.-]+$/;
const MARKER_NAME = "omega-release-signoff";
const MARKER_VERSION = "v1";
// Releases made before the sign-off flow existed have no record to check
// against. Only these tags are accepted without one.
export const LEGACY_RELEASES = ["v0.1.0", "v0.1.1"];
// The notes are written before the draft exists, so before its id does. They
// carry this placeholder, and "Prepare release" replaces it once with the id
// (fillReleaseId), so the person publishing can paste the id of the draft they
// tested.
export const RELEASE_ID_PLACEHOLDER = "RELEASE_ID_PLACEHOLDER";

// esp_image_header_t (24 bytes) + first esp_image_segment_header_t (8 bytes),
// then esp_app_desc_t: magic u32, secure_version u32, reserv1 u32[2], version
// char[32]. Checked against the real v0.1.1 omega_stick.bin ("0.1.1").
const APP_DESC_OFFSET = 32;
const APP_DESC_MAGIC = 0xabcd5432;
const APP_VERSION_OFFSET = APP_DESC_OFFSET + 16;
const APP_VERSION_LEN = 32;

function checkSemver(version) {
  if (!VERSION_RE.test(version || "")) {
    throw new Error(`version must be MAJOR.MINOR.PATCH, got '${version}'`);
  }
}

function checkCommit(commit) {
  if (!COMMIT_RE.test(commit || "")) {
    throw new Error(`commit must be 40 lowercase hex characters, got '${commit}'`);
  }
}

export function compareVersions(a, b) {
  const pa = a.split(".").map(Number);
  const pb = b.split(".").map(Number);
  for (let i = 0; i < 3; i++) {
    if (pa[i] !== pb[i]) return pa[i] < pb[i] ? -1 : 1;
  }
  return 0;
}

// The text of the CHANGELOG section for `version`, trimmed, without its
// heading. Throws when the section is missing or has no content.
export function changelogSection(text, version) {
  checkSemver(version);
  const lines = text.split(/\r?\n/);
  const escaped = version.replace(/\./g, "\\.");
  const heading = new RegExp(`^## \\[${escaped}\\](?: - .*)?\\s*$`);
  const start = lines.findIndex((l) => heading.test(l));
  const fix = `add a '## [${version}] - YYYY-MM-DD' section to CHANGELOG.md in a PR first`;
  if (start < 0) throw new Error(`CHANGELOG.md has no section for ${version}: ${fix}`);
  let end = lines.length;
  for (let i = start + 1; i < lines.length; i++) {
    if (/^## /.test(lines[i]) || /^\[[^\]]+\]:\s/.test(lines[i])) {
      end = i;
      break;
    }
  }
  const body = lines.slice(start + 1, end);
  if (!body.some((l) => l.trim() !== "" && !/^###/.test(l))) {
    throw new Error(`CHANGELOG.md section for ${version} is empty: ${fix}`);
  }
  return body.join("\n").trim();
}

export function preflight({ version, changelog, tags }) {
  checkSemver(version);
  const tag = `v${version}`;
  const existing = tags
    .split(/\r?\n/)
    .map((t) => t.trim())
    .filter(Boolean);
  if (existing.includes(tag)) {
    throw new Error(`tag ${tag} already exists: pick a new version in version.txt`);
  }
  for (const t of existing) {
    if (!RELEASE_TAG_RE.test(t)) continue;
    if (compareVersions(version, t.slice(1)) <= 0) {
      throw new Error(`version ${version} is not greater than the existing release ${t}`);
    }
  }
  const section = changelogSection(changelog, version);
  return { version, sectionLines: section.split("\n").length };
}

// Returns the version string embedded in an ESP32 app image.
export function parseAppVersion(buf) {
  if (buf.length < APP_VERSION_OFFSET + APP_VERSION_LEN) {
    throw new Error(`app image is too short (${buf.length} bytes) to hold a version`);
  }
  const magic = buf.readUInt32LE(APP_DESC_OFFSET);
  if (magic !== APP_DESC_MAGIC) {
    throw new Error(
      `app image has no app descriptor (magic 0x${magic.toString(16)} at byte ${APP_DESC_OFFSET}, expected 0x${APP_DESC_MAGIC.toString(16)})`
    );
  }
  const raw = buf.subarray(APP_VERSION_OFFSET, APP_VERSION_OFFSET + APP_VERSION_LEN);
  const nul = raw.indexOf(0);
  return raw.subarray(0, nul < 0 ? raw.length : nul).toString("latin1");
}

export function checkAppVersion(buf, expect) {
  const got = parseAppVersion(buf);
  if (got !== expect) {
    throw new Error(
      `firmware embeds version '${got}' but the release is ${expect}: build from a clean checkout of main with version.txt at ${expect}`
    );
  }
  return got;
}

// assets: [{ name, size, sha256 }]
export function renderNotes({ version, section, commit, repo, assets }) {
  checkSemver(version);
  checkCommit(commit);
  if (!REPO_RE.test(repo || "")) throw new Error(`repo must be owner/name, got '${repo}'`);
  if (!assets || assets.length === 0) throw new Error("no assets to record");
  const sorted = [...assets].sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));
  // No prototype, so an asset named like an inherited property is still just a key.
  const recorded = Object.create(null);
  for (const a of sorted) recorded[a.name] = { size: a.size, sha256: a.sha256 };
  const marker = `<!-- ${MARKER_NAME} ${MARKER_VERSION} ${JSON.stringify({ version, commit, assets: recorded })} -->`;
  const rows = sorted.map((a) => `| ${a.name} | ${a.size} | ${a.sha256} |`);
  return (
    [
      section.trim(),
      "",
      "## Hardware sign-off",
      "",
      `To publish after testing: Actions, Publish release, Run workflow, release id ${RELEASE_ID_PLACEHOLDER}.`,
      "",
      "This is a draft. Running the \"Publish release\" workflow (Actions) after testing is the sign-off that the files below were flashed and tested on a stick. Do not click \"Publish release\" on this page: the files would be public before they are checked.",
      "",
      `- [ ] First flash of \`omega_stick-${version}-full.bin\` from this release (calibrate afterwards)`,
      `- [ ] Update over USB from the previous release, using the console's file picker with \`omega_stick-${version}.bin\``,
      "- [ ] Slow movements, held positions and rapid direction changes",
      "- [ ] With USB unplugged, disconnect the sensor cable, then plug USB in: no cursor or gamepad input at all (the stick does not start, so the console cannot connect either). Unplug USB, reconnect the sensor cable, plug USB in: the stick works normally. Never plug or unplug the sensor cable while USB is connected. The sensor failing during a session is covered by the simulator scenario `sensor_fault_recovers`, not tested on hardware",
      "- [ ] Mouse mode and XAC mode",
      '- [ ] The console\'s "Revert to previous firmware"',
      "",
      "If anything fails, delete this draft (it was never published and has no tag), fix it on main, and run Prepare release again. Only one draft can exist at a time.",
      "",
      `Commit: [${commit}](https://github.com/${repo}/commit/${commit})`,
      "",
      "| File | Size | SHA-256 |",
      "| --- | --- | --- |",
      ...rows,
      "",
      marker,
    ].join("\n") + "\n"
  );
}

// `body` with the placeholder replaced by the numeric release id. The
// placeholder must be there exactly once; nothing else in the body changes.
export function fillReleaseId(body, id) {
  if (!/^[1-9][0-9]*$/.test(String(id))) throw new Error(`release id must be a number, got '${id}'`);
  const parts = (body || "").split(RELEASE_ID_PLACEHOLDER);
  if (parts.length !== 2) {
    throw new Error(`release notes must contain ${RELEASE_ID_PLACEHOLDER} exactly once, found ${parts.length - 1}`);
  }
  return parts.join(String(id));
}

// The recorded sign-off in a release body. Throws unless there is exactly one.
export function parseMarker(body) {
  const found = [...(body || "").matchAll(new RegExp(`<!--\\s*${MARKER_NAME}\\b[\\s\\S]*?-->`, "g"))];
  if (found.length === 0) {
    throw new Error("release notes have no sign-off record: this release was not made by Prepare release");
  }
  if (found.length > 1) {
    throw new Error("release notes have more than one sign-off record");
  }
  const m = found[0][0].match(
    new RegExp(`^<!--\\s*${MARKER_NAME} ${MARKER_VERSION} (\\{.*\\})\\s*-->$`, "s")
  );
  if (!m) throw new Error("the sign-off record in the release notes is malformed or has an unknown version");
  let data;
  try {
    data = JSON.parse(m[1]);
  } catch (e) {
    throw new Error(`the sign-off record is not valid JSON: ${e.message}`);
  }
  if (
    !data ||
    typeof data.version !== "string" ||
    typeof data.commit !== "string" ||
    !data.assets ||
    typeof data.assets !== "object" ||
    Object.keys(data.assets).length === 0
  ) {
    throw new Error("the sign-off record is missing its version, commit or assets");
  }
  return data;
}

const STAGES = ["draft", "published"];

// One shape for the two ways a release is read: `gh release view --json`
// (camelCase) and the REST API (snake_case).
export function normalizeRelease(r) {
  if (!r || typeof r !== "object") throw new Error("release JSON is not an object");
  const pick = (a, b) => (r[a] !== undefined ? r[a] : r[b]);
  return {
    tagName: pick("tagName", "tag_name"),
    id: pick("databaseId", "id"),
    isDraft: pick("isDraft", "draft"),
    isPrerelease: pick("isPrerelease", "prerelease"),
    targetCommitish: pick("targetCommitish", "target_commitish"),
    body: r.body,
    assets: (Array.isArray(r.assets) ? r.assets : []).map((a) => ({
      id: a.id,
      name: a.name,
      size: a.size,
      digest: a.digest,
    })),
  };
}

// What to do about a failed check, by stage.
function advice(stage) {
  return stage === "draft"
    ? "the draft was not published: delete it and run Prepare release again, then test again"
    : 'do not delete the release or its tag: follow "Pulling a bad release" in docs/firmware-updates.md (mark it as a pre-release) and prepare a new patch version';
}

// Checks a release against its sign-off record. stage "draft": the release must
// be a draft and its target commit (targetCommitish) is the commit compared.
// stage "published": a full release whose tag points at `commit`. Releases in
// LEGACY_RELEASES are accepted without a record at the published stage.
// `local` (optional): Map of file name -> { size, sha256 } computed from the
// release's files as downloaded. When given, every recorded file must match it,
// and GitHub's own digest must match too where GitHub reports one, so the check
// does not depend on GitHub reporting digests for draft assets.
export function checkRelease(input, { tag, stage, commit, local }) {
  if (!STAGES.includes(stage)) throw new Error(`stage must be draft or published, got '${stage}'`);
  if (!RELEASE_TAG_RE.test(tag || "")) throw new Error(`tag must be vMAJOR.MINOR.PATCH, got '${tag}'`);
  const release = normalizeRelease(input);
  const fail = (msg) => {
    throw new Error(`${msg}: ${advice(stage)}`);
  };
  if (release.tagName !== tag) {
    throw new Error(`release tag is '${release.tagName}', expected '${tag}'`);
  }
  if (stage === "draft") {
    if (release.isDraft !== true) {
      throw new Error(`release ${tag} is not a draft: only the draft made by Prepare release is published by this workflow`);
    }
    if (release.isPrerelease !== false) {
      throw new Error(`release ${tag} is marked as a pre-release: it is not published (${advice(stage)})`);
    }
  } else {
    if (release.isDraft !== false) {
      throw new Error(`release ${tag} is still a draft: only a published release deploys the site`);
    }
    if (release.isPrerelease !== false) {
      throw new Error(`release ${tag} is marked as a pre-release: only a full release deploys the site`);
    }
  }
  if (stage === "published" && LEGACY_RELEASES.includes(tag)) {
    const n = (release.assets || []).length;
    return {
      version: tag.slice(1),
      commit: null,
      files: n,
      legacy: true,
      summary: `release ${tag} predates the sign-off flow (allowed by LEGACY_RELEASES): sign-off record and digest check skipped, ${n} files`,
    };
  }
  let marker;
  try {
    marker = parseMarker(release.body);
  } catch (e) {
    fail(e.message);
  }
  if (marker.version !== tag.slice(1)) {
    fail(`sign-off record is for ${marker.version}, not ${tag}`);
  }
  if (!COMMIT_RE.test(commit || "")) {
    throw new Error(`${stage === "draft" ? "the draft's target_commitish" : "the tag's commit"} is not a 40 character commit id: '${commit}'`);
  }
  if (commit !== marker.commit) {
    fail(
      stage === "draft"
        ? `draft ${tag} targets ${commit} but was built from ${marker.commit}`
        : `tag ${tag} points at ${commit} but the release was built from ${marker.commit}`
    );
  }
  const have = new Map(release.assets.map((a) => [a.name, a]));
  for (const [name, rec] of Object.entries(marker.assets)) {
    const a = have.get(name);
    if (!a) fail(`file ${name} is missing from the release`);
    if (local) {
      const l = local.get(name);
      if (!l) fail(`file ${name} was not downloaded from the release`);
      if (l.sha256 !== rec.sha256) {
        fail(`file ${name} as downloaded has sha256 ${l.sha256}, recorded ${rec.sha256}`);
      }
      if (l.size !== rec.size) fail(`file ${name} as downloaded has size ${l.size}, recorded ${rec.size}`);
    }
    if (!local || (a.digest !== undefined && a.digest !== null)) {
      if (a.digest !== `sha256:${rec.sha256}`) {
        fail(`file ${name} has digest ${a.digest}, recorded sha256:${rec.sha256}`);
      }
    }
    if (a.size !== rec.size) fail(`file ${name} has size ${a.size}, recorded ${rec.size}`);
  }
  for (const name of have.keys()) {
    if (!Object.hasOwn(marker.assets, name)) fail(`file ${name} was added to the release after it was prepared`);
  }
  return {
    version: marker.version,
    commit: marker.commit,
    files: Object.keys(marker.assets).length,
    summary: `${stage} release ${tag} matches its sign-off (${Object.keys(marker.assets).length} files, commit ${marker.commit})`,
  };
}

// The newest full release tag in `tags` (one per line) that is newer than
// `tag`, or "" when there is none. Other tags are ignored.
export function newerRelease({ tag, tags }) {
  if (!RELEASE_TAG_RE.test(tag || "")) throw new Error(`tag must be vMAJOR.MINOR.PATCH, got '${tag}'`);
  let newest = "";
  for (const t of tags.split(/\r?\n/).map((x) => x.trim())) {
    if (!RELEASE_TAG_RE.test(t)) continue;
    if (compareVersions(t.slice(1), tag.slice(1)) <= 0) continue;
    if (!newest || compareVersions(t.slice(1), newest.slice(1)) > 0) newest = t;
  }
  return newest;
}

// The newest full release tag in `tags` (one per line) that is older than
// `tag`, or "" when there is none. Other tags are ignored. The first-flash
// page offers it as the version to fall back to.
export function previousRelease({ tag, tags }) {
  if (!RELEASE_TAG_RE.test(tag || "")) throw new Error(`tag must be vMAJOR.MINOR.PATCH, got '${tag}'`);
  let best = "";
  for (const t of tags.split(/\r?\n/).map((x) => x.trim())) {
    if (!RELEASE_TAG_RE.test(t)) continue;
    if (compareVersions(t.slice(1), tag.slice(1)) >= 0) continue;
    if (!best || compareVersions(t.slice(1), best.slice(1)) > 0) best = t;
  }
  return best;
}

// The newest release tag in `tags` (one per line), or "" when there is none.
// Other lines are ignored.
export function latestRelease({ tags }) {
  let newest = "";
  for (const t of tags.split(/\r?\n/).map((x) => x.trim())) {
    if (!RELEASE_TAG_RE.test(t)) continue;
    if (!newest || compareVersions(t.slice(1), newest.slice(1)) > 0) newest = t;
  }
  return newest;
}

// Throws unless `after` (the draft read again just before publishing) is the
// draft that was downloaded and checked (`before`): same release, still a draft
// and not a pre-release, same target commit and notes, same files (id, name, size, and digest where
// GitHub reports one; a digest that appears only later is accepted, one that
// changes or disappears is not).
export function sameSnapshot(before, after) {
  const b = normalizeRelease(before);
  const a = normalizeRelease(after);
  const differ = (what) => {
    throw new Error(`the draft changed after it was checked (${what}): it was not published, delete it and run Prepare release again`);
  };
  if (b.isDraft !== true) differ("it is no longer a draft");
  if (a.isDraft === false) {
    // Someone clicked Publish on the release page while the job was checking.
    throw new Error(
      "the release is already public: it was published outside this workflow while it was being checked, so this run did not publish it. Do not delete it or its tag. The deploy that its publication starts checks its files against the record and will say if they differ; if they do, follow \"Pulling a bad release\" in docs/firmware-updates.md"
    );
  }
  if (a.isDraft !== true) differ("it is no longer a draft");
  if (b.isPrerelease !== false || a.isPrerelease !== false) differ("it is marked as a pre-release");
  if (a.id !== b.id) differ("release id");
  if (a.tagName !== b.tagName) differ("tag name");
  if (a.targetCommitish !== b.targetCommitish) differ("target commit");
  if (a.body !== b.body) differ("release notes");
  if (a.assets.length !== b.assets.length) differ("number of files");
  const byId = new Map(a.assets.map((x) => [x.id, x]));
  for (const x of b.assets) {
    const y = byId.get(x.id);
    if (!y) differ(`file ${x.name} (asset ${x.id}) was replaced or removed`);
    if (y.name !== x.name) differ(`file ${x.name} was renamed`);
    if (y.size !== x.size) differ(`file ${x.name} size`);
    const had = x.digest !== undefined && x.digest !== null;
    if (had && y.digest !== x.digest) differ(`file ${x.name} digest`);
  }
}

export function parseArgs(argv) {
  const [command, ...rest] = argv;
  const args = {};
  for (let i = 0; i < rest.length; i += 2) {
    const k = rest[i];
    if (!k.startsWith("--") || i + 1 >= rest.length) throw new Error(`bad argument '${k}'`);
    args[k.slice(2)] = rest[i + 1];
  }
  const required = {
    preflight: ["version", "changelog", "tags"],
    "app-version": ["bin", "expect"],
    notes: ["version", "changelog", "commit", "repo", "assets", "out"],
    check: ["stage", "release", "tag"],
    "newer-release": ["tag", "tags"],
    "previous-release": ["tag", "tags"],
    "latest-release": ["tags"],
    "fill-release-id": ["release", "id", "out"],
    "same-snapshot": ["before", "after"],
  }[command];
  if (!required) {
    throw new Error(`unknown subcommand '${command}' (preflight, app-version, notes, check, newer-release, previous-release, latest-release, same-snapshot, fill-release-id)`);
  }
  for (const req of required) {
    if (!args[req]) throw new Error(`missing --${req}`);
  }
  if (command === "check") {
    if (!STAGES.includes(args.stage)) throw new Error(`--stage must be draft or published, got '${args.stage}'`);
    if (args.stage === "published" && !args["tag-commit"]) throw new Error("missing --tag-commit");
  }
  return { command, args };
}

export function run({ command, args }) {
  switch (command) {
    case "preflight": {
      const r = preflight({
        version: args.version,
        changelog: readFileSync(args.changelog, "utf8"),
        tags: readFileSync(args.tags, "utf8"),
      });
      return `version ${r.version} ok, CHANGELOG section has ${r.sectionLines} lines`;
    }
    case "app-version": {
      const got = checkAppVersion(readFileSync(args.bin), args.expect);
      return `${basename(args.bin)} embeds version ${got}`;
    }
    case "notes": {
      checkSemver(args.version);
      checkCommit(args.commit);
      const section = changelogSection(readFileSync(args.changelog, "utf8"), args.version);
      const names = readdirSync(args.assets)
        .filter((n) => statSync(join(args.assets, n)).isFile())
        .sort();
      const assets = names.map((name) => {
        const bytes = readFileSync(join(args.assets, name));
        return { name, size: bytes.length, sha256: sha256Hex(bytes) };
      });
      writeFileSync(
        args.out,
        renderNotes({ version: args.version, section, commit: args.commit, repo: args.repo, assets })
      );
      return `wrote ${args.out} recording ${assets.length} files`;
    }
    case "check": {
      const release = JSON.parse(readFileSync(args.release, "utf8"));
      const commit =
        args.stage === "draft" ? normalizeRelease(release).targetCommitish : args["tag-commit"];
      let local;
      if (args.files) {
        local = new Map();
        for (const n of readdirSync(args.files)) {
          if (!statSync(join(args.files, n)).isFile()) continue;
          const bytes = readFileSync(join(args.files, n));
          local.set(n, { size: bytes.length, sha256: sha256Hex(bytes) });
        }
      }
      return checkRelease(release, { tag: args.tag, stage: args.stage, commit, local }).summary;
    }
    case "newer-release":
      return newerRelease({ tag: args.tag, tags: readFileSync(args.tags, "utf8") });
    case "previous-release":
      return previousRelease({ tag: args.tag, tags: readFileSync(args.tags, "utf8") });
    case "latest-release":
      return latestRelease({ tags: readFileSync(args.tags, "utf8") });
    case "fill-release-id": {
      const body = fillReleaseId(JSON.parse(readFileSync(args.release, "utf8")).body, args.id);
      writeFileSync(args.out, body);
      return `wrote ${args.out} with release id ${args.id}`;
    }
    case "same-snapshot":
      sameSnapshot(
        JSON.parse(readFileSync(args.before, "utf8")),
        JSON.parse(readFileSync(args.after, "utf8"))
      );
      return "the draft is unchanged since it was checked";
  }
  throw new Error(`unknown subcommand '${command}'`);
}

if (process.argv[1] && fileURLToPath(import.meta.url) === process.argv[1]) {
  try {
    console.log(run(parseArgs(process.argv.slice(2))));
  } catch (e) {
    console.error(`${basename(process.argv[1])}: ${e.message}`);
    process.exit(1);
  }
}
