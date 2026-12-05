"use strict";
// Tests for the choice between the latest and the previous release on
// site/flash.html. The page's inline script runs in a vm against a tiny fake
// DOM, so no browser is needed.

const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const html = fs.readFileSync(path.join(__dirname, "..", "..", "site", "flash.html"), "utf8");
const script = /<script>([\s\S]*?)<\/script>/.exec(html)[1];

function el() {
  const listeners = {};
  const attrs = {};
  return {
    _text: "",
    get textContent() { return this._text; },
    set textContent(t) { this._text = t; this.children = []; },
    href: "",
    manifest: undefined,
    checked: false,
    value: "",
    children: [],
    classes: new Set(),
    classList: null,
    appendChild(c) { this.children.push(c); },
    setAttribute(k, v) { attrs[k] = v; },
    getAttribute(k) { return attrs[k]; },
    addEventListener(type, fn) { listeners[type] = fn; },
    fire(type) { listeners[type].call(this); },
  };
}

// feeds: URL -> object (served) or undefined (404).
async function loadPage(feeds) {
  const nodes = {};
  for (const id of ["version", "notes", "choice-latest", "choice-previous", "version-choice", "console-link"]) {
    nodes[id] = el();
    nodes[id].classList = { add: (c) => nodes[id].classes.add(c) };
  }
  const button = el();
  const latest = el();
  latest.value = "latest";
  latest.checked = true;
  const previous = el();
  previous.value = "previous";
  const doc = {
    documentElement: { classList: { add() {} } },
    getElementById: (id) => nodes[id],
    querySelector: (q) =>
      q === "esp-web-install-button" ? button : [previous, latest].find((r) => r.checked),
    querySelectorAll: () => [latest, previous],
    createElement: () => el(),
    createTextNode: (t) => ({ text: t }),
  };
  const fetch = async (url) => {
    const body = feeds[url];
    return { ok: body !== undefined, status: body === undefined ? 404 : 200, json: async () => body };
  };
  vm.runInNewContext(script, { document: doc, navigator: { serial: {} }, fetch, console });
  await new Promise((r) => setTimeout(r, 20));
  const choose = (which) => {
    latest.checked = which === "latest";
    previous.checked = which === "previous";
    (which === "latest" ? latest : previous).fire("change");
  };
  return { nodes, button, choose };
}

const feed = (version) => ({
  version,
  tag: `v${version}`,
  notes_url: `https://example.test/notes/${version}`,
});

test("without a previous release there is no choice and the latest is installed", async () => {
  const p = await loadPage({ "firmware/latest.json": feed("0.2.0") });
  assert.equal(p.nodes["version-choice"].classes.has("shown"), false);
  assert.equal(p.nodes.version.textContent, "version 0.2.0");
  assert.equal(p.button.getAttribute("manifest"), "firmware/manifest.json");
  assert.equal(p.nodes["console-link"].href, "console/");
});

test("a previous feed without a version is ignored", async () => {
  const p = await loadPage({ "firmware/latest.json": feed("0.2.0"), "previous/firmware/latest.json": {} });
  assert.equal(p.nodes["version-choice"].classes.has("shown"), false);
});

test("with a previous release the choice is shown, latest first and recommended", async () => {
  const p = await loadPage({
    "firmware/latest.json": feed("0.2.0"),
    "previous/firmware/latest.json": feed("0.1.1"),
  });
  assert.equal(p.nodes["version-choice"].classes.has("shown"), true);
  assert.equal(p.nodes["choice-latest"].textContent, "Latest: version 0.2.0 (recommended)");
  assert.equal(p.nodes["choice-previous"].textContent, "Previous: version 0.1.1");
  assert.equal(p.button.getAttribute("manifest"), "firmware/manifest.json");
});

test("choosing the previous release switches manifest, chip, notes and console link", async () => {
  const p = await loadPage({
    "firmware/latest.json": feed("0.2.0"),
    "previous/firmware/latest.json": feed("0.1.1"),
  });
  p.choose("previous");
  assert.equal(p.button.manifest, "previous/firmware/manifest.json");
  assert.equal(p.button.getAttribute("manifest"), "previous/firmware/manifest.json");
  assert.equal(p.nodes.version.textContent, "version 0.1.1");
  assert.equal(p.nodes.notes.children[1].href, "https://example.test/notes/0.1.1");
  assert.equal(p.nodes["console-link"].href, "previous/console/");
  assert.match(p.nodes["console-link"].textContent, /0\.1\.1/);
  p.choose("latest");
  assert.equal(p.button.getAttribute("manifest"), "firmware/manifest.json");
  assert.equal(p.nodes.version.textContent, "version 0.2.0");
  assert.equal(p.nodes["console-link"].href, "console/");
  assert.equal(p.nodes["console-link"].textContent, "console");
});

test("the previous release is still offered when the latest feed cannot be read", async () => {
  const p = await loadPage({ "previous/firmware/latest.json": feed("0.1.1") });
  assert.equal(p.nodes["version-choice"].classes.has("shown"), true);
  assert.equal(p.nodes["choice-latest"].textContent, "Latest (recommended)");
  assert.match(p.nodes.version.textContent, /version unknown/);
  assert.equal(p.button.getAttribute("manifest"), "firmware/manifest.json");
  p.choose("previous");
  assert.equal(p.button.getAttribute("manifest"), "previous/firmware/manifest.json");
  assert.equal(p.nodes["console-link"].href, "previous/console/");
  p.choose("latest");
  assert.equal(p.button.getAttribute("manifest"), "firmware/manifest.json");
  assert.match(p.nodes.version.textContent, /version unknown/);
  assert.equal(p.nodes.notes.children.length, 0);
});

test("the markup: radios wrapped in labels, latest checked, no em dashes", () => {
  assert.match(html, /<label><input type="radio" name="fw" value="latest" checked>/);
  assert.match(html, /<label><input type="radio" name="fw" value="previous">/);
  assert.match(html, /id="console-link"/);
  assert.equal(html.includes("—"), false);
});
