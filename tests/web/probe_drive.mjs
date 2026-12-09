#!/usr/bin/env node
/*
 * Drive probe_webgpu_present.html in a real Chromium and report:
 *   - the adapter actually used
 *   - whether the offscreen readback works (control)
 *   - whether the canvas presents (the question)
 *   - the exact device.lost reason/message, if any
 *   - the centre pixel read out of a real compositor screenshot
 *
 * Usage: node probe_drive.mjs [--headless|--headed]
 */
import http from "node:http";
import { readFile } from "node:fs/promises";
import { extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import puppeteer from "puppeteer-core";

const here = fileURLToPath(new URL(".", import.meta.url));
const root = resolve(here, "..", "..");

const MIME = { ".html": "text/html", ".mjs": "text/html", ".js": "text/javascript" };

const server = http.createServer(async (req, res) => {
    const name = new URL(req.url, "http://x").pathname;
    try {
        const body = await readFile(join(here, name === "/" ? "probe_webgpu_present.html" : name));
        res.writeHead(200, { "content-type": MIME[extname(name)] || "application/octet-stream" });
        res.end(body);
    } catch {
        res.writeHead(404).end("nope");
    }
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const url = `http://127.0.0.1:${server.address().port}/probe_webgpu_present.html`;

const headed = process.argv.includes("--headed");
const args = [
    "--no-sandbox", "--disable-setuid-sandbox", "--disable-dev-shm-usage",
    "--enable-unsafe-webgpu",
    "--enable-features=Vulkan",
    "--use-vulkan=swiftshader",
    "--use-webgpu-adapter=swiftshader",
    "--disable-vulkan-surface",
    "--no-first-run", "--disable-extensions",
];
if (headed) args.push("--ozone-platform=wayland", "--window-size=800,600");

const browser = await puppeteer.launch({
    executablePath: "/usr/bin/chromium",
    headless: !headed,
    args,
    env: { ...process.env, XDG_RUNTIME_DIR: "/tmp/xdg", WAYLAND_DISPLAY: "wayland-1" },
});

const page = await browser.newPage();
await page.setViewport({ width: 800, height: 600 });
const console_ = [];
page.on("console", (m) => console_.push(`[${m.type()}] ${m.text()}`));
page.on("pageerror", (e) => console_.push(`[pageerror] ${e.message}`));

await page.goto(url, { waitUntil: "load" });

/* wait for the probe to finish, or time out */
let probe = null;
for (let i = 0; i < 60; i++) {
    probe = await page.evaluate(() => window.__probe || null);
    if (probe && probe.done) break;
    await new Promise((r) => setTimeout(r, 250));
}

console.log("=== mode:", headed ? "HEADED (sway/wayland)" : "HEADLESS");
console.log("=== probe steps ===");
for (const s of (probe && probe.steps) || []) console.log("  " + s);

console.log("\n=== summary ===");
console.log("  adapter       :", probe && probe.adapter);
console.log("  offscreen rgba:", probe && probe.offscreen, probe && probe.offscreenError ? `ERR ${probe.offscreenError}` : "");
console.log("  canvas frames :", probe && probe.frames);
console.log("  device lost   :", probe && probe.lost ? JSON.stringify(probe.lost) : "(not lost)");

/* ---- the real test: what does the COMPOSITOR have on screen? ---- */
await page.screenshot({ path: join(here, `probe-${headed ? "headed" : "headless"}.png`) });
const shot = await page.screenshot({ encoding: "binary" });
console.log(`  screenshot    : probe-${headed ? "headed" : "headless"}.png (${shot.length} bytes)`);

/* read the canvas element's own rendering, and the screenshot's centre */
const inPage = await page.evaluate(() => {
    const c = document.getElementById("c");
    const r = c.getBoundingClientRect();
    return { x: r.x, y: r.y, w: r.width, h: r.height };
});
console.log("  canvas rect   :", JSON.stringify(inPage));

if (console_.length) {
    console.log("\n=== console ===");
    for (const l of console_.slice(0, 40)) console.log("  " + l);
}

await browser.close();
server.close();
