"use strict";
// Tests for the first-flash page's offer of the previous release
// (site/flash.html). The page's inline script runs in a vm against a tiny fake
// DOM, so no browser is needed.

const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const html = fs.readFileSync(path.join(__dirname, "..", "..", "site", "flash.html"), "utf8");
const script = /<script>([\s\S]*?)<\/script>/.exec(html)[1];

const PENDING = Symbol("pending");

function el() {
  const attrs = {};
  return {
    _text: "",
    get textContent() { return this._text; },
    set textContent(t) { this._text = t; this.children = []; },
    href: "",
    children: [],
    classes: new Set(),
    classList: null,
    appendChild(c) { this.children.push(c); },
    setAttribute(k, v) { attrs[k] = v; },
    getAttribute(k) { return attrs[k]; },
  };
}

// feeds: URL -> object (served), undefined (404), PENDING (never answers) or
// an Error (the request fails).
async function loadPage(feeds, protocol = "https:") {
  const nodes = {};
  for (const id of ["version", "notes", "previous-offer", "previous-link"]) {
    nodes[id] = el();
    nodes[id].classList = { add: (c) => nodes[id].classes.add(c) };
  }
  const rootClasses = new Set();
  const doc = {
    documentElement: { classList: { add: (c) => rootClasses.add(c) } },
    getElementById: (id) => nodes[id],
    createElement: () => el(),
    createTextNode: (t) => ({ text: t }),
  };
  const requested = [];
  const fetch = (url) => {
    requested.push(url);
    const body = feeds[url];
    if (body === PENDING) return new Promise(() => {});
    if (body instanceof Error) return Promise.reject(body);
    return Promise.resolve({
      ok: body !== undefined,
      status: body === undefined ? 404 : 200,
      json: async () => body,
    });
  };
  vm.runInNewContext(script, { document: doc, navigator: { serial: {} }, location: { protocol }, fetch, console });
  await new Promise((r) => setTimeout(r, 20));
  return {
    nodes,
    requested,
    shown: () => nodes["previous-offer"].classes.has("shown"),
    noFirmware: () => rootClasses.has("no-firmware"),
  };
}

const latest = { version: "0.2.0", tag: "v0.2.0", notes_url: "https://example.test/notes/0.2.0" };
const previous = { version: "0.1.1", tag: "v0.1.1", notes_url: "https://example.test/notes/0.1.1" };

test("without a previous pointer the offer stays hidden and the latest chip renders", async () => {
  const p = await loadPage({ "firmware/latest.json": latest });
  assert.equal(p.shown(), false);
  assert.equal(p.nodes.version.textContent, "version 0.2.0");
  assert.equal(p.nodes.notes.children[1].href, "https://example.test/notes/0.2.0");
});

test("a valid previous pointer shows a link to that tag's own first-flash page", async () => {
  const p = await loadPage({ "firmware/latest.json": latest, "previous/latest.json": previous });
  assert.equal(p.shown(), true);
  assert.equal(p.nodes["previous-link"].href, "previous/v0.1.1/flash.html");
  assert.match(p.nodes["previous-link"].textContent, /0\.1\.1/);
  assert.equal(p.nodes.version.textContent, "version 0.2.0");
  assert.ok(p.requested.includes("previous/latest.json"));
});

test("a pointer with a missing version or a malformed tag is ignored", async () => {
  for (const bad of [
    {},
    { version: "0.1.1" },
    { version: "0.1.1", tag: "latest" },
    { version: "0.1.1", tag: "v0.1" },
    { version: "0.1.1", tag: "v0.1.1/../../x" },
    { version: "0.1.1", tag: "../v0.1.1" },
    { version: "", tag: "v0.1.1" },
    { version: 1, tag: "v0.1.1" },
    null,
  ]) {
    const p = await loadPage({ "firmware/latest.json": latest, "previous/latest.json": bad });
    assert.equal(p.shown(), false, JSON.stringify(bad));
  }
});

test("a 404 for the pointer leaves the page as before", async () => {
  const p = await loadPage({ "firmware/latest.json": latest });
  assert.equal(p.shown(), false);
  assert.equal(p.nodes.version.textContent, "version 0.2.0");
});

test("a 404 for the latest feed still shows the previous link", async () => {
  const p = await loadPage({ "previous/latest.json": previous });
  assert.equal(p.shown(), true);
  assert.match(p.nodes.version.textContent, /version unknown/);
});

test("a latest feed that never answers still shows the previous link", async () => {
  const p = await loadPage({ "firmware/latest.json": PENDING, "previous/latest.json": previous });
  assert.equal(p.shown(), true);
  // The chip keeps its "checking" text from the markup while the request is out.
  assert.doesNotMatch(p.nodes.version.textContent, /unknown|version 0/);
});

test("a previous pointer that never answers still renders the latest chip", async () => {
  const p = await loadPage({ "firmware/latest.json": latest, "previous/latest.json": PENDING });
  assert.equal(p.shown(), false);
  assert.equal(p.nodes.version.textContent, "version 0.2.0");
});

test("a page with no firmware beside it says so instead of offering an install that fails", async () => {
  // Served from a copy of site/: the feed is a 404.
  assert.equal((await loadPage({})).noFirmware(), true);
  // Opened from disk: the request itself fails.
  const failed = { "firmware/latest.json": new TypeError("Failed to fetch") };
  assert.equal((await loadPage(failed, "file:")).noFirmware(), true);
});

test("the install button stays when the firmware is there or the feed only failed to load", async () => {
  assert.equal((await loadPage({ "firmware/latest.json": latest })).noFirmware(), false);
  assert.equal((await loadPage({ "firmware/latest.json": PENDING })).noFirmware(), false);
  const p = await loadPage({ "firmware/latest.json": new TypeError("Failed to fetch") });
  assert.equal(p.noFirmware(), false);
  assert.match(p.nodes.version.textContent, /version unknown/);
});

test("the no-firmware note hides the installer and links the published page", () => {
  assert.match(html, /\.no-firmware #version-line, \.no-firmware esp-web-install-button \{ display: none; \}/);
  const note = /<div id="no-firmware" role="alert">([\s\S]*?)<\/div>/.exec(html)[1];
  assert.match(note, /no firmware to install/);
  assert.match(note, /href="https:\/\/atdev-inc\.github\.io\/omega-stick\/flash\.html"/);
});

test("the markup: no radio choice, a large link, latest manifest, no em dashes", () => {
  assert.equal(/type="radio"/.test(html), false);
  assert.match(html, /<esp-web-install-button manifest="firmware\/manifest\.json">/);
  assert.match(html, /<a id="previous-link"/);
  assert.match(html, /#previous-offer a \{[^}]*padding: 14px/);
  assert.equal(html.includes("—"), false);
});
