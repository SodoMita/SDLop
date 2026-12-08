#!/usr/bin/env node
/*
 * Runs the REAL webgpu_triangle.wasm and inspects its canvas texture directly,
 * by shimming GPUCanvasContext.configure/prototype on the page BEFORE the app
 * boots. This is non-invasive: no SDLop source is modified.
 *
 * It answers: is the canvas texture the app renders into EMPTY (an SDLop bug),
 * or does it hold the triangle while the compositor shows black (a Chrome
 * presentation limitation)?
 */
import http from "node:http";
import { readFile } from "node:fs/promises";
import { extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import puppeteer from "puppeteer-core";

const here = fileURLToPath(new URL(".", import.meta.url));
const root = resolve(here, "..", "..");
const build = resolve(root, "build-web");
const MIME = { ".html": "text/html", ".mjs": "text/javascript", ".wasm": "application/wasm" };

const server = http.createServer(async (req, res) => {
    const p = new URL(req.url, "http://x").pathname;
    for (const dir of [here, build, root]) {
        try {
            const body = await readFile(join(dir, p));
            res.writeHead(200, { "content-type": MIME[extname(p)] || "application/octet-stream" });
            return res.end(body);
        } catch {}
    }
    res.writeHead(404).end();
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const url = `http://127.0.0.1:${server.address().port}/shell.html?wasm=webgpu_triangle.wasm`;

const browser = await puppeteer.launch({
    executablePath: "/usr/bin/chromium",
    headless: false,
    args: ["--no-sandbox", "--disable-setuid-sandbox", "--disable-dev-shm-usage",
           "--enable-unsafe-webgpu", "--enable-unsafe-swiftshader",
           "--enable-features=Vulkan", "--use-vulkan=swiftshader",
           "--use-webgpu-adapter=swiftshader", "--disable-vulkan-surface",
           "--no-first-run", "--window-size=800,600", "--ozone-platform=wayland"],
    env: { ...process.env, XDG_RUNTIME_DIR: "/tmp/xdg", WAYLAND_DISPLAY: "wayland-1" },
});
const page = await browser.newPage();
await page.setViewport({ width: 800, height: 600 });

/* install the shim before any app script runs */
await page.evaluateOnNewDocument(() => {
    window.__shim = { configures: [], textures: 0, lastTex: null, error: null };
    const origConfigure = GPUCanvasContext.prototype.configure;
    GPUCanvasContext.prototype.configure = function (cfg) {
        window.__shim.configures.push({
            format: cfg.format, usage: cfg.usage, alphaMode: cfg.alphaMode,
            hasDevice: !!cfg.device,
        });
        /* add COPY_SRC so we can read the canvas texture back ourselves */
        try {
            return origConfigure.call(this, {
                ...cfg,
                usage: (cfg.usage | GPUTextureUsage.COPY_SRC),
            });
        } catch (e) {
            window.__shim.error = String(e.message || e);
            return origConfigure.call(this, cfg);
        }
    };
    const origGet = GPUCanvasContext.prototype.getCurrentTexture;
    GPUCanvasContext.prototype.getCurrentTexture = function () {
        const t = origGet.call(this);
        window.__shim.textures++;
        window.__shim.lastTex = t;
        window.__shim.ctx = this;
        return t;
    };
});

await page.goto(url, { waitUntil: "load" });
await new Promise((r) => setTimeout(r, 6000));

const info = await page.evaluate(async () => {
    const out = { configures: window.__shim.configures, textures: window.__shim.textures,
                  error: window.__shim.error };
    const s = window.__sdlop;
    const ex = s && s.instance && s.instance.exports;
    out.ready = ex && ex.webgpu_triangle_ready ? ex.webgpu_triangle_ready() : null;
    out.frames = ex && ex.webgpu_triangle_submitted_frames ? ex.webgpu_triangle_submitted_frames() : null;

    /* read the canvas texture back */
    const tex = window.__shim.lastTex;
    const ctx = window.__shim.ctx;
    if (!tex || !ctx) { out.readback = "no texture captured"; return out; }
    try {
        const device = ctx.getConfiguration ? null : null;
        /* reuse the device the app configured: getConfiguration gives it back */
        const cfg = ctx.getConfiguration ? ctx.getConfiguration() : null;
        out.texSize = `${tex.width}x${tex.height}`;
        out.texUsage = tex.usage;
        out.texFormat = tex.format;

        /* a fresh texture + copy needs a device; grab it off the texture's queue via
         * the app's own device handle is not exposed, so use getConfiguration().device */
        const dev = cfg && cfg.device;
        if (!dev) { out.readback = "no device in getConfiguration()"; return out; }
        dev.pushErrorScope("validation");
        const W = tex.width, H = tex.height;
        const rowBytes = Math.ceil(W * 4 / 256) * 256;
        const rb = dev.createBuffer({ size: rowBytes * H, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
        const e = dev.createCommandEncoder();
        e.copyTextureToBuffer({ texture: tex }, { buffer: rb, bytesPerRow: rowBytes }, [W, H]);
        dev.queue.submit([e.finish()]);
        await rb.mapAsync(GPUMapMode.READ);
        const all = new Uint8Array(rb.getMappedRange());
        const at = (x, y) => { const o = y * rowBytes + x * 4; return [all[o], all[o+1], all[o+2], all[o+3]]; };
        out.readback = {
            centre: at(W >> 1, H >> 1),
            corner: at(4, 4),
            quarter: at(W >> 2, (H * 3) >> 2),
        };
        rb.unmap();
        const sc = await dev.popErrorScope();
        if (sc) out.readbackError = sc.message;
    } catch (e) {
        out.readback = `FAILED: ${e.message}`;
    }
    return out;
});

console.log("=== webgpu_triangle.wasm instrumentation ===");
console.log(JSON.stringify(info, null, 2));

await browser.close();
server.close();
