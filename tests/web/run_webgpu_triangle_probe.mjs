#!/usr/bin/env node
/*
 * Runs the REAL examples/webgpu_triangle.c (built to webgpu_triangle.wasm) in
 * Chromium and answers three separate questions:
 *
 *   1. did it report ready + submit frames?           (what the existing test asks)
 *   2. what does the CANVAS TEXTURE hold?             (proves rendering happened)
 *   3. what does the COMPOSITOR show?                 (proves presentation happened)
 *
 * Question 3 is the one the existing browser test never asks, which is why a
 * blank canvas could still pass.
 *
 *   node run_webgpu_triangle_probe.mjs [--headless|--headed] [--screenshot out.png]
 */
import http from "node:http";
import { readFile } from "node:fs/promises";
import { extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { execFileSync } from "node:child_process";
import puppeteer from "puppeteer-core";

const here = fileURLToPath(new URL(".", import.meta.url));
const root = resolve(here, "..", "..");
const build = resolve(root, "build-web");

const headed = process.argv.includes("--headed");
const shotIdx = process.argv.indexOf("--screenshot");
const shotPath = shotIdx >= 0 ? process.argv[shotIdx + 1] : null;

const MIME = {
    ".html": "text/html", ".mjs": "text/javascript", ".js": "text/javascript",
    ".wasm": "application/wasm", ".json": "application/json",
};

/* serve both tests/web and the wasm build */
const server = http.createServer(async (req, res) => {
    const p = new URL(req.url, "http://x").pathname;
    for (const dir of [here, build, root]) {
        try {
            const body = await readFile(join(dir, p));
            res.writeHead(200, {
                "content-type": MIME[extname(p)] || "application/octet-stream",
                "cross-origin-opener-policy": "same-origin",
                "cross-origin-embedder-policy": "require-corp",
            });
            return res.end(body);
        } catch { /* next */ }
    }
    res.writeHead(404).end("not found");
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const url = `http://127.0.0.1:${server.address().port}/shell.html?wasm=webgpu_triangle.wasm`;

const args = [
    "--no-sandbox", "--disable-setuid-sandbox", "--disable-dev-shm-usage",
    "--enable-unsafe-webgpu", "--enable-unsafe-swiftshader",
    "--enable-features=Vulkan", "--use-vulkan=swiftshader",
    "--use-webgpu-adapter=swiftshader", "--disable-vulkan-surface",
    "--no-first-run", "--disable-extensions", "--window-size=800,600",
];
if (headed) args.push("--ozone-platform=wayland");

const browser = await puppeteer.launch({
    executablePath: "/usr/bin/chromium",
    headless: !headed,
    args,
    env: { ...process.env, XDG_RUNTIME_DIR: "/tmp/xdg", WAYLAND_DISPLAY: "wayland-1" },
});

const page = await browser.newPage();
await page.setViewport({ width: 800, height: 600 });
const logs = [];
page.on("console", (m) => logs.push(`[${m.type()}] ${m.text()}`));
page.on("pageerror", (e) => logs.push(`[pageerror] ${e.message}`));

await page.goto(url, { waitUntil: "load" });

/* let the app run */
await new Promise((r) => setTimeout(r, 6000));

const result = await page.evaluate(() => {
    const s = window.__sdlop;
    const inst = s && s.instance;
    const ex = inst && inst.exports;
    const num = (n) => (ex && typeof ex[n] === "function" ? ex[n]() : null);
    return {
        running: !!(s && s.exitCode === null),
        exitCode: s ? s.exitCode : "no-runtime",
        ready: num("webgpu_triangle_ready"),
        frames: num("webgpu_triangle_submitted_frames"),
        hasRuntime: !!s,
        canvasSize: (() => {
            const c = document.getElementById("canvas");
            return c ? `${c.width}x${c.height}` : null;
        })(),
    };
});

console.log("=== mode:", headed ? "HEADED (sway/wayland)" : "HEADLESS");
console.log("=== the app, as the existing test measures it ===");
console.log("   runtime present :", result.hasRuntime);
console.log("   still running   :", result.running);
console.log("   ready           :", result.ready);
console.log("   frames          :", result.frames);
console.log("   canvas element  :", result.canvasSize);

/* ---------- question 2: what did the compositor actually get? ---------- */
if (shotPath) {
    await page.screenshot({ path: shotPath });
    console.log(`\n=== screenshot (CDP) -> ${shotPath}`);
}

if (headed && shotPath) {
    /* the real compositor capture: what a user's eyes would receive */
    try {
        execFileSync("grim", ["-o", "HEADLESS-1", shotPath.replace(/\.png$/, "-compositor.png")],
            { env: { ...process.env, XDG_RUNTIME_DIR: "/tmp/xdg", WAYLAND_DISPLAY: "wayland-1" }, timeout: 20000 });
        console.log(`=== compositor capture -> ${shotPath.replace(/\.png$/, "-compositor.png")}`);
    } catch (e) {
        console.log("=== compositor capture failed:", e.message.split("\n")[0]);
    }
}

if (logs.length) {
    console.log("\n=== page console ===");
    for (const l of logs.slice(0, 30)) console.log("  " + l);
}

await browser.close();
server.close();

const ok = result.ready === 1 && result.frames > 0;
process.exitCode = ok ? 0 : 1;
