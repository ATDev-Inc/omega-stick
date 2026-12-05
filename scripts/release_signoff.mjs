#!/usr/bin/env node
// release_signoff.mjs: the logic behind the draft-release sign-off flow
// (issue #143). "Prepare release" builds the firmware from main, creates a
// draft GitHub release and records what it attached; a person flashes those
// exact files; publishing the draft is the sign-off; "Publish release" then
// checks the release still carries exactly the recorded files before the
// Pages site is deployed. The workflows only call this script.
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
//   check       --release release.json --tag v0.2.0 --tag-commit <40 hex>
//
// `check` reads the output of
//   gh release view TAG --json tagName,databaseId,isDraft,isPrerelease,body,assets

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
  const recorded = {};
  for (const a of sorted) recorded[a.name] = { size: a.size, sha256: a.sha256 };
  const marker = `<!-- ${MARKER_NAME} ${MARKER_VERSION} ${JSON.stringify({ version, commit, assets: recorded })} -->`;
  const rows = sorted.map((a) => `| ${a.name} | ${a.size} | ${a.sha256} |`);
  return (
    [
      section.trim(),
      "",
      "## Hardware sign-off",
      "",
      "This is a draft. Publishing it is the sign-off that the files below were flashed and tested on a stick.",
      "",
      `- [ ] First flash of \`omega_stick-${version}-full.bin\` from this release (calibrate afterwards)`,
      `- [ ] Update over USB from the previous release, using the console's file picker with \`omega_stick-${version}.bin\``,
      "- [ ] Slow movements, held positions and rapid direction changes",
      "- [ ] Sensor unplugged mid-session",
      "- [ ] Mouse mode and XAC mode",
      '- [ ] The console\'s "Revert to previous firmware"',
      "",
      "If anything fails, delete this draft (it was never published and has no tag), fix it on main, and run Prepare release again.",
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

// The recorded sign-off in a release body. Throws unless there is exactly one.
export function parseMarker(body) {
  const found = [...(body || "").matchAll(new RegExp(`<!--\\s*${MARKER_NAME}\\b[\\s\\S]*?-->`, "g"))];
  if (found.length === 0) {
    throw new Error("release notes have no sign-off record: this release was not made by Prepare release");
  }
  if (found.length > 1) {
    throw new Error("release notes have more than one sign-off record: delete the release and run Prepare release again");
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

const CHANGED = "the release's files changed after it was prepared: delete it and run Prepare release again";

export function checkRelease(release, tag, tagCommit) {
  if (release.tagName !== tag) {
    throw new Error(`release tag is '${release.tagName}', expected '${tag}'`);
  }
  if (release.isDraft !== false) {
    throw new Error(`release ${tag} is still a draft: publish it first (that is the sign-off)`);
  }
  if (release.isPrerelease !== false) {
    throw new Error(`release ${tag} is marked as a pre-release: only a full release deploys the site`);
  }
  const marker = parseMarker(release.body);
  if (marker.version !== tag.replace(/^v/, "")) {
    throw new Error(`sign-off record is for ${marker.version}, not ${tag}: ${CHANGED}`);
  }
  if (tagCommit !== marker.commit) {
    throw new Error(
      `tag ${tag} points at ${tagCommit} but the release was built from ${marker.commit}: delete the release and tag and run Prepare release again`
    );
  }
  const have = new Map((release.assets || []).map((a) => [a.name, a]));
  for (const [name, rec] of Object.entries(marker.assets)) {
    const a = have.get(name);
    if (!a) throw new Error(`file ${name} is missing from the release: ${CHANGED}`);
    if (a.digest !== `sha256:${rec.sha256}`) {
      throw new Error(`file ${name} has digest ${a.digest}, recorded sha256:${rec.sha256}: ${CHANGED}`);
    }
    if (a.size !== rec.size) {
      throw new Error(`file ${name} has size ${a.size}, recorded ${rec.size}: ${CHANGED}`);
    }
  }
  for (const name of have.keys()) {
    if (!(name in marker.assets)) {
      throw new Error(`file ${name} was added to the release after it was prepared: ${CHANGED}`);
    }
  }
  return { version: marker.version, commit: marker.commit, files: Object.keys(marker.assets).length };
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
    check: ["release", "tag", "tag-commit"],
  }[command];
  if (!required) throw new Error(`unknown subcommand '${command}' (preflight, app-version, notes, check)`);
  for (const req of required) {
    if (!args[req]) throw new Error(`missing --${req}`);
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
      checkCommit(args["tag-commit"]);
      const release = JSON.parse(readFileSync(args.release, "utf8"));
      const r = checkRelease(release, args.tag, args["tag-commit"]);
      return `release ${args.tag} matches its sign-off (${r.files} files, commit ${r.commit})`;
    }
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
