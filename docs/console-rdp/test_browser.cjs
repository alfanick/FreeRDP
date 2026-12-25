// SPDX-License-Identifier: Apache-2.0
// Optional visual check with Node.js and Playwright. Pass an output directory
// to retain synthetic screenshots, or set BROWSER=webkit to test iPad layouts.
const assert = require("node:assert/strict");
const path = require("node:path");
const fs = require("node:fs");
const playwright = require("playwright");

async function check() {
  const base = "https://alfanick.github.io/FreeRDP/";
  const root = path.resolve(__dirname, "../../web");
  const version = fs.readFileSync(path.resolve(root, "../packaging/console-rdp/VERSION"), "utf8").trim();
  const engine = process.env.BROWSER || "chromium";
  const browser = await playwright[engine].launch();
  const output = process.argv[2];
  if (output) fs.mkdirSync(output, { recursive: true });
  try {
    const page = await browser.newPage({ reducedMotion: "reduce" });
    // Exercise the copy button without accessing the system clipboard.
    await page.addInitScript(() => Object.defineProperty(navigator, "clipboard", {
      value: { writeText: async s => { window.copied = s; } },
    }));
    const errors = [];
    page.on("pageerror", e => errors.push(e.message));
    await page.route("**/*", async route => {
      const url = route.request().url();
      if (!url.startsWith(base)) {
        errors.push(url);
        return route.abort();
      }
      const relative = url.slice(base.length) || "index.html";
      const file = path.resolve(root, relative);
      assert.ok(file.startsWith(root + path.sep));
      if (relative !== "index.html") return route.fulfill({ path: file });
      const html = fs.readFileSync(file, "utf8").replaceAll("@VERSION@", version)
                     .replaceAll("@FINGERPRINT@", "ABCD".repeat(10));
      return route.fulfill({ contentType: "text/html", body: html });
    });
    for (const [width, height] of [[1440, 960], [1180, 820], [1024, 768], [820, 1180], [768, 1024], [390, 844], [320, 640]]) {
      await page.setViewportSize({ width, height });
      await page.goto(base);
      await page.evaluate(() => document.fonts.ready);
      assert.equal(await page.locator(".meta a").textContent(), "v" + version);
      assert.equal(await page.locator(".platforms img").count(), 8);
      const pi = page.locator(".platforms a", { hasText: "Raspberry Pi OS" });
      assert.equal(await pi.getAttribute("href"), "https://github.com/alfanick/FreeRDP/blob/x11-console/docs/console-rdp/raspberry-pi.md");
      assert.ok(await pi.locator('img[src="assets/processor.svg"]').isVisible());
      const rows = await page.locator(".platforms li").evaluateAll(items =>
        new Set(items.map(item => Math.round(item.getBoundingClientRect().top))).size);
      assert.equal(rows, width <= 600 ? 4 : width <= 1060 ? 2 : 1, "platform rows at " + width);
      await page.locator(".preview").scrollIntoViewIfNeeded();
      await page.evaluate(() => Promise.all([...document.images].map(i => i.decode())));
      await page.evaluate(() => window.scrollTo(0, 0));
      assert.equal(await page.evaluate(() => document.documentElement.scrollWidth), width);
      if (output) {
        await page.screenshot({ path: path.join(output, engine + "-" + width + ".png"), fullPage: true });
        await page.screenshot({ path: path.join(output, engine + "-" + width + "-hero.png") });
      }
      await page.locator(".preview").click();
      assert.ok(await page.locator("dialog").isVisible());
      await page.keyboard.press("Escape");
      await page.locator(".terminal button").click();
      assert.equal(await page.evaluate(() => window.copied), "curl -fsSL " + base + "setup.sh | bash");
      await page.locator('a[href="#packages"]').click();
      await page.locator("#packages p").first().waitFor({ timeout: 2000 });
      await page.locator('a[href="#desktops"]').click();
      await page.locator("#desktops table").waitFor({ timeout: 2000 });
      await page.locator("#security summary").click();
      assert.ok(await page.locator("#security p").first().isVisible());
      await page.evaluate(() => document.querySelectorAll("details").forEach(d => d.open = true));
      assert.equal(await page.evaluate(() => document.documentElement.scrollWidth), width);
      console.log(engine, width, "OK");
    }
    assert.deepEqual(errors, []);
  } finally {
    await browser.close();
  }
}
check().catch(error => { console.error(error); process.exitCode = 1; });
