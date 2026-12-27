#!/usr/bin/env node
// assemble_site.mjs: lays out the GitHub Pages site (web console, firmware
// update feed, first-flash page) for one full release, after validating every
// input. The release path and the redeploy path (rebuild the site for an
// earlier release, so a bad release can be pulled) both go through here.
//
// No dependencies (Node 22 or newer). The pure checks are exported so
// tests/web/assemble_site.test.js can exercise them; the file I/O is in run().
//
//   node scripts/assemble_site.mjs \
//     --tree <checkout of the tag> --firmware <dir with the release files> \
//     --release release.json --tag v0.2.0 --out site-out [--release-id 123]
//     [--next-tree <checkout of the default branch> --next-commit <40 hex>]
//
// With --next-tree, the console from that tree (the newest main, not the
// release) is also copied to next/index.html, for development builds. It has
// no service worker, and it reads the release feed under firmware/.
//
// release.json is
// `gh release view TAG --json tagName,databaseId,isDraft,isPrerelease,assets`.
// With --release-id, the release's databaseId must equal it (the release run
// that started this deploy is for that release, not one recreated later).
//
// Optionally the site also carries the previous full release as a small site
// of its own, so a bad latest release can be recovered from without it:
//   [--previous-tag v0.1.1 --previous-tree <checkout of that tag> //    --previous-firmware <dir> --previous-release previous.json]
// All four or none. The previous release gets the same checks as the main one,
// and its version must be lower than --tag. It is laid out under
// previous/<tag>/ (the tag is in the path, so an open tab can never get a
// different version behind the same URL) as that tag's own index.html,
// flash.html, site.css, console/index.html and the five firmware files, never
// its service worker (only the console at console/ registers one). The one
// fixed path is previous/latest.json, a byte copy of that release's
// firmware/latest.json: the latest first-flash page reads it to link
// previous/<tag>/flash.html. That older page installs its own image and links
// its own console, with relative paths, for every tag.
//
// Nothing is written to --out unless every check passes. Files are copied byte
// for byte, never rewritten.

import {
  existsSync,
  mkdirSync,
  readFileSync,
  readdirSync,
  statSync,
  writeFileSync,
} from "node:fs";
import { basename, dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { PROJECT, checkVersion, fileNames, sha256Hex } from "./release_feed.mjs";
import { compareVersions } from "./release_signoff.mjs";

const TAG_RE = /^v\d+\.\d+\.\d+$/;
const SUMS_LINE_RE = /^([0-9a-f]{64}) {2}(\S+)$/;
const DIGEST_RE = /^sha256:([0-9a-f]{64})$/;

// Source file in the tag's tree -> path in the site. Tags v0.1.0 and v0.1.1
// predate the console's service worker, so that one is optional.
export const TREE_FILES = [
  { src: "site/index.html", dest: "index.html", required: true },
  { src: "site/flash.html", dest: "flash.html", required: true },
  { src: "site/site.css", dest: "site.css", required: true },
  {
    src: "components/omega_calibration/web/calibration_console.html",
    dest: "console/index.html",
    required: true,
  },
  { src: "site/console-sw.js", dest: "console/sw.js", required: false },
];

// The development console, taken from a different tree than the release.
export const NEXT_FILE = {
  src: "components/omega_calibration/web/calibration_console.html",
  dest: "next/index.html",
};
const COMMIT_RE = /^[0-9a-f]{40}$/;

export function checkTag(tag) {
  if (!TAG_RE.test(tag)) throw new Error(`--tag must look like v1.2.3, got '${tag}'`);
}

// A queued deploy must not be able to restore a withdrawn release: a release
// that was turned back into a draft or a pre-release is refused here, so only
// a full, published release can ever reach the Pages site.
//
// releaseId (optional) is the id of the release that started this run: when
// given, the release found for the tag must be that same one, so a release
// that was deleted and recreated from its tag is refused.
export function checkRelease(release, tag, releaseId) {
  if (!release || typeof release !== "object") throw new Error("release JSON is not an object");
  if (release.tagName !== tag) {
    throw new Error(`release JSON is for '${release.tagName}', not '${tag}'`);
  }
  if (release.isDraft !== false) {
    throw new Error(`${tag} is a draft: only a full release can go on the Pages site`);
  }
  if (release.isPrerelease !== false) {
    throw new Error(`${tag} is a pre-release: only a full release can go on the Pages site`);
  }
  if (releaseId !== undefined) {
    if (!/^[0-9]+$/.test(String(releaseId))) {
      throw new Error(`--release-id must be a number, got '${releaseId}'`);
    }
    if (String(release.databaseId) !== String(releaseId)) {
      throw new Error(
        `the release for ${tag} (id ${release.databaseId}) is not the one that started this run ` +
          `(id ${releaseId}); it may have been deleted and recreated`
      );
    }
  }
}

// The five files the site serves from firmware/.
export function firmwareFileNames(version) {
  const names = fileNames(version);
  return ["latest.json", "manifest.json", "SHA256SUMS", names.app, names.full];
}

export function parseSums(text) {
  const map = new Map();
  for (const line of text.split("\n")) {
    if (line === "") continue;
    const m = SUMS_LINE_RE.exec(line);
    if (!m) throw new Error(`SHA256SUMS has a malformed line: '${line}'`);
    if (map.has(m[2])) throw new Error(`SHA256SUMS lists ${m[2]} twice`);
    map.set(m[2], m[1]);
  }
  return map;
}

function parseJsonFile(name, bytes) {
  try {
    return JSON.parse(bytes.toString("utf8"));
  } catch (e) {
    throw new Error(`${name} is not valid JSON: ${e.message}`);
  }
}

// files: Map of file name -> Buffer for the firmware directory (extra files
// are ignored). Throws on the first failed check.
export function checkFirmware(files, release, tag) {
  checkTag(tag);
  const version = tag.slice(1);
  checkVersion(version, tag);
  const names = fileNames(version);
  const required = firmwareFileNames(version);
  for (const name of required) {
    if (!files.has(name)) throw new Error(`firmware directory is missing ${name}`);
    if (files.get(name).length === 0) throw new Error(`${name} is empty`);
  }
  const sha = (name) => sha256Hex(files.get(name));

  // SHA256SUMS covers exactly the four other files.
  const sums = parseSums(files.get("SHA256SUMS").toString("utf8"));
  const expected = required.filter((n) => n !== "SHA256SUMS");
  for (const name of sums.keys()) {
    if (!expected.includes(name)) throw new Error(`SHA256SUMS lists unexpected file ${name}`);
  }
  for (const name of expected) {
    if (!sums.has(name)) throw new Error(`SHA256SUMS does not list ${name}`);
    if (sums.get(name) !== sha(name)) {
      throw new Error(`${name} does not match its SHA256SUMS entry`);
    }
  }

  // Independent reference: the site must only ever serve bytes the GitHub
  // release carries. The feed's own checksums are written by the same run as
  // the files, so they cannot catch a wrongly labelled binary; the release's
  // asset digests (computed by GitHub) can.
  const assets = Array.isArray(release.assets) ? release.assets : [];
  for (const name of required) {
    const asset = assets.find((a) => a && a.name === name);
    if (!asset) throw new Error(`release ${tag} has no asset named ${name}`);
    const m = typeof asset.digest === "string" ? DIGEST_RE.exec(asset.digest) : null;
    if (!m) throw new Error(`release asset ${name} has no sha256 digest`);
    if (m[1] !== sha(name)) {
      throw new Error(`${name} does not match the release asset digest`);
    }
    if (asset.size !== files.get(name).length) {
      throw new Error(`${name} size ${files.get(name).length} does not match the release asset size`);
    }
  }

  // latest.json: what the console's update check reads.
  const latest = parseJsonFile("latest.json", files.get("latest.json"));
  if (latest.version !== version) {
    throw new Error(`latest.json version is '${latest.version}', expected '${version}'`);
  }
  if (latest.tag !== tag) throw new Error(`latest.json tag is '${latest.tag}', expected '${tag}'`);
  for (const key of ["app", "full"]) {
    const entry = latest[key];
    if (!entry || entry.path !== names[key]) {
      throw new Error(`latest.json ${key}.path is '${entry && entry.path}', expected '${names[key]}'`);
    }
    if (entry.size !== files.get(names[key]).length) {
      throw new Error(`latest.json ${key}.size does not match ${names[key]}`);
    }
    if (entry.sha256 !== sha(names[key])) {
      throw new Error(`latest.json ${key}.sha256 does not match ${names[key]}`);
    }
  }

  // manifest.json: the first-flash page installs whatever this selects, so it
  // must be the merged full image and nothing else.
  const manifest = parseJsonFile("manifest.json", files.get("manifest.json"));
  if (manifest.version !== version) {
    throw new Error(`manifest.json version is '${manifest.version}', expected '${version}'`);
  }
  if (!Array.isArray(manifest.builds) || manifest.builds.length === 0) {
    throw new Error("manifest.json has no builds");
  }
  for (const build of manifest.builds) {
    if (!build || !Array.isArray(build.parts) || build.parts.length === 0) {
      throw new Error("manifest.json has a build without parts");
    }
    for (const part of build.parts) {
      if (!part || part.path !== names.full) {
        throw new Error(
          `manifest.json part path is '${part && part.path}', expected the full image '${names.full}'`
        );
      }
    }
  }
  return { version, names: required };
}

// Returns the copy plan: [{ src, dest }] with absolute src paths, plus the
// optional files this tree lacks. `exists` is injectable for tests.
export function planTree(treeDir, exists = existsSync, files = TREE_FILES) {
  const copies = [];
  const missingOptional = [];
  for (const f of files) {
    const src = join(treeDir, ...f.src.split("/"));
    if (exists(src)) {
      copies.push({ src, dest: f.dest });
    } else if (f.required) {
      throw new Error(`source tree is missing ${f.src}`);
    } else {
      missingOptional.push(f.src);
    }
  }
  return { copies, missingOptional };
}

// Validates --next-tree / --next-commit (both or neither) and returns the copy
// to make, or null. `exists` is injectable for tests.
export function planNext(args, exists = existsSync) {
  const tree = args["next-tree"];
  const commit = args["next-commit"];
  if (tree === undefined && commit === undefined) return null;
  if (!tree) throw new Error("--next-commit needs --next-tree");
  if (!COMMIT_RE.test(commit || "")) {
    throw new Error(`--next-commit must be 40 lowercase hex characters, got '${commit}'`);
  }
  const src = join(tree, ...NEXT_FILE.src.split("/"));
  if (!exists(src)) throw new Error(`next tree is missing ${NEXT_FILE.src}`);
  return { src, dest: NEXT_FILE.dest, commit };
}

export function checkOut(out) {
  if (!existsSync(out)) return;
  if (!statSync(out).isDirectory()) throw new Error(`--out ${out} exists and is not a directory`);
  if (readdirSync(out).length > 0) throw new Error(`--out ${out} is not empty`);
}

export function parseArgs(argv) {
  const out = {};
  for (let i = 0; i < argv.length; i += 2) {
    const k = argv[i];
    if (!k.startsWith("--") || i + 1 >= argv.length) throw new Error(`bad argument '${k}'`);
    out[k.slice(2)] = argv[i + 1];
  }
  for (const req of ["tree", "firmware", "release", "tag", "out"]) {
    if (!out[req]) throw new Error(`missing --${req}`);
  }
  const given = PREVIOUS_ARGS.filter((k) => out[k]);
  if (given.length !== 0 && given.length !== PREVIOUS_ARGS.length) {
    throw new Error(`the --previous-* arguments go together: missing --${PREVIOUS_ARGS.find((k) => !out[k])}`);
  }
  return out;
}

const PREVIOUS_ARGS = ["previous-tag", "previous-tree", "previous-firmware", "previous-release"];

// The previous release's site is its tree's pages and console, not its service
// worker.
const PREVIOUS_TREE_FILES = TREE_FILES.filter((f) => f.dest !== "console/sw.js");

function readFirmwareDir(dir, names) {
  const files = new Map();
  for (const name of names) {
    const p = join(dir, name);
    if (existsSync(p) && statSync(p).isFile()) files.set(name, readFileSync(p));
  }
  return files;
}

// Reads and checks one release's JSON and firmware directory. Returns the
// firmware files as a Map.
function loadRelease(tag, releasePath, firmwareDir, releaseId) {
  checkTag(tag);
  let release;
  try {
    release = JSON.parse(readFileSync(releasePath, "utf8"));
  } catch (e) {
    throw new Error(`cannot read release JSON ${releasePath}: ${e.message}`);
  }
  checkRelease(release, tag, releaseId);
  const files = readFirmwareDir(firmwareDir, firmwareFileNames(tag.slice(1)));
  checkFirmware(files, release, tag);
  return files;
}

export function run(args) {
  const version = args.tag.slice(1);
  const files = loadRelease(args.tag, args.release, args.firmware, args["release-id"]);
  const plan = planTree(args.tree);

  // The previous release, if any: the same checks, no release id (it did not
  // start this run), and it must be older than the one being deployed.
  let prev = null;
  if (PREVIOUS_ARGS.some((k) => args[k])) {
    const missing = PREVIOUS_ARGS.find((k) => !args[k]);
    if (missing) throw new Error(`the --previous-* arguments go together: missing --${missing}`);
    const ptag = args["previous-tag"];
    const pfiles = loadRelease(ptag, args["previous-release"], args["previous-firmware"]);
    if (compareVersions(ptag.slice(1), version) >= 0) {
      throw new Error(`the previous release ${ptag} must be older than ${args.tag}`);
    }
    const pplan = planTree(args["previous-tree"], existsSync, PREVIOUS_TREE_FILES);
    prev = { tag: ptag, version: ptag.slice(1), files: pfiles, plan: pplan };
  }
  const next = planNext(args);
  checkOut(args.out);

  // Every check has passed: only now touch the output directory.
  const written = [];
  const put = (dest, bytes) => {
    const p = join(args.out, ...dest.split("/"));
    mkdirSync(dirname(p), { recursive: true });
    writeFileSync(p, bytes);
    written.push({ path: dest, size: bytes.length, sha256: sha256Hex(bytes) });
  };
  mkdirSync(args.out, { recursive: true });
  put(".nojekyll", Buffer.alloc(0));
  for (const c of plan.copies) put(c.dest, readFileSync(c.src));
  for (const name of firmwareFileNames(version)) put(`firmware/${name}`, files.get(name));
  if (prev) {
    const base = `previous/${prev.tag}`;
    for (const c of prev.plan.copies) put(`${base}/${c.dest}`, readFileSync(c.src));
    for (const name of firmwareFileNames(prev.version)) {
      put(`${base}/firmware/${name}`, prev.files.get(name));
    }
    put("previous/latest.json", prev.files.get("latest.json"));
  }
  if (next) put(next.dest, readFileSync(next.src));
  return {
    version,
    previousVersion: prev ? prev.version : null,
    project: PROJECT,
    written,
    missingOptional: plan.missingOptional,
    next: next ? { commit: next.commit } : null,
  };
}

if (process.argv[1] && fileURLToPath(import.meta.url) === process.argv[1]) {
  try {
    const { written, missingOptional, next } = run(parseArgs(process.argv.slice(2)));
    for (const w of written) console.log(`${w.path}  ${w.size} bytes  ${w.sha256}`);
    if (next) console.log(`next/ is the console from commit ${next.commit}`);
    for (const m of missingOptional) console.log(`not in this tag (optional): ${m}`);
  } catch (e) {
    console.error(`${basename(process.argv[1])}: ${e.message}`);
    process.exit(1);
  }
}
