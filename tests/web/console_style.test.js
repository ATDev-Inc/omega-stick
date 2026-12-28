"use strict";
// Links in the console page must stay readable in both themes. Without a rule
// of their own they fall back to the browser's dark blue, which nearly
// disappears on the dark background.

const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");

const html = fs.readFileSync(
  path.join(__dirname, "..", "..", "components", "omega_calibration", "web", "calibration_console.html"), "utf8");
const css = /<style>([\s\S]*?)<\/style>/.exec(html)[1];

// The variables of every theme block: light and dark defaults, then the two
// the theme button sets.
const themes = [...css.matchAll(/:root(\[data-theme="\w+"\])?\s*\{([^}]*--accent:[^}]*)\}/g)].map((m) =>
  Object.fromEntries([...m[2].matchAll(/--([\w-]+):\s*(#[0-9a-f]{6});/g)].map((v) => [v[1], v[2]])));

function luminance(hex) {
  const [r, g, b] = [1, 3, 5].map((i) => parseInt(hex.slice(i, i + 2), 16) / 255)
    .map((c) => (c <= 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055) ** 2.4));
  return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}
function contrast(a, b) {
  const [hi, lo] = [luminance(a), luminance(b)].sort((x, y) => y - x);
  return (hi + 0.05) / (lo + 0.05);
}

test("links use the theme's accent color", () => {
  assert.match(css, /^\s*a \{ color: var\(--accent\); \}/m);
  assert.match(css, /^\s*a:hover \{ color: var\(--accent-hover\); \}/m);
});

test("the link colors are readable on the page and panels in every theme", () => {
  assert.equal(themes.length, 4);
  for (const t of themes) {
    for (const color of ["accent", "accent-hover"]) {
      for (const bg of ["bg", "panel-bg"]) {
        const c = contrast(t[color], t[bg]);
        assert.ok(c >= 4.5, `${color} ${t[color]} on ${bg} ${t[bg]}: ${c.toFixed(2)}`);
      }
    }
  }
});
