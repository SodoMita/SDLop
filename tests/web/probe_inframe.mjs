#!/usr/bin/env node
/*
 * Read the REAL webgpu_triangle.wasm's canvas texture back INSIDE the frame.
 *
 * A canvas texture is destroyed by the browser when it is presented, so it can
 * only be read back between the app's submit and the end of the rAF callback.
 * This shims GPUQueue.prototype.submit: right after the app submits, it appends
 * its own copyTextureToBuffer of the current canvas texture, and reports what
 * the app actually drew.
 *
 * No SDLop source is modified.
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

const headed = !process.argv.includes("--headless");
const args = ["--no-sandbox", "--disable-setuid-sandbox", "--disable-dev-shm-usage",
    "--enable-unsafe-webgpu", "--enable-unsafe-swiftshader",
    "--enable-features=Vulkan", "--use-vulkan=swiftshader",
    "--use-webgpu-adapter=swiftshader", "--disable-vulkan-surface",
    "--no-first-run", "--window-size=800,600"];
if (headed) args.push("--ozone-platform=wayland");

const browser = await puppeteer.launch({
    executablePath: "/usr/bin/chromium", headless: !headed, args,
    env: { ...process.env, XDG_RUNTIME_DIR: "/tmp/xdg", WAYLAND_DISPLAY: "wayland-1" },
});
const page = await browser.newPage();
await page.setViewport({ width: 800, height: 600 });

await page.evaluateOnNewDocument(() => {
    window.__shim = { frames: [], submits: 0, done: false, error: null, cfg: null };

    const origConfigure = GPUCanvasContext.prototype.configure;
    GPUCanvasContext.prototype.configure = function (cfg) {
        window.__shim.cfg = { format: cfg.format, usage: cfg.usage, alphaMode: cfg.alphaMode };
        /* COPY_SRC so we can read the canvas texture without touching the app */
        return origConfigure.call(this, { ...cfg, usage: cfg.usage | GPUTextureUsage.COPY_SRC });
    };

    /* track the texture the app is drawing into for the current frame */
    let current = null;
    const origGet = GPUCanvasContext.prototype.getCurrentTexture;
    GPUCanvasContext.prototype.getCurrentTexture = function () {
        current = origGet.call(this);
        return current;
    };

    const origRequestDevice = GPUAdapter.prototype.requestDevice;
    GPUAdapter.prototype.requestDevice = async function (...a) {
        const d = await origRequestDevice.apply(this, a);
        window.__shimDev = d;
        return d;
    };

    const origSubmit = GPUQueue.prototype.submit;
    GPUQueue.prototype.submit = function (cmds) {
        const r = origSubmit.call(this, cmds);
        window.__shim.submits++;
        const tex = current;
        /* sample a few frames, spread out */
        if (tex && window.__shim.submits === 30 && !window.__shim.done) {
            window.__shim.done = true;
            try {
                const W = tex.width, H = tex.height;
                const rowBytes = Math.ceil(W * 4 / 256) * 256;
                const buf = window.__shimDev.createBuffer({
                    size: rowBytes * H,
                    usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
                });
                const e = window.__shimDev.createCommandEncoder();
                e.copyTextureToBuffer({ texture: tex }, { buffer: buf, bytesPerRow: rowBytes }, [W, H]);
                origSubmit.call(this, [e.finish()]);
                buf.mapAsync(GPUMapMode.READ).then(() => {
                    const all = new Uint8Array(buf.getMappedRange());
                    const at = (x, y) => { const o = y * rowBytes + x * 4; return [all[o], all[o + 1], all[o + 2], all[o + 3]]; };
                    window.__shim.result = {
                        size: `${W}x${H}`, format: tex.format,
                        centre: at(W >> 1, H >> 1),
                        top: at(W >> 1, 60),
                        corner: at(4, 4),
                    };
                    buf.unmap();
                }, (err) => { window.__shim.error = `mapAsync: ${err.message}`; });
            } catch (e) {
                window.__shim.error = String(e.message || e);
            }
        }
        return r;
    };
});

await page.goto(url, { waitUntil: "load" });
await new Promise((r) => setTimeout(r, 7000));

const info = await page.evaluate(() => ({
    cfg: window.__shim.cfg,
    submits: window.__shim.submits,
    result: window.__shim.result,
    error: window.__shim.error,
    ready: window.__sdlop?.instance?.exports?.webgpu_triangle_ready?.(),
    frames: window.__sdlop?.instance?.exports?.webgpu_triangle_submitted_frames?.(),
}));

console.log(`=== ${headed ? "HEADED (sway)" : "HEADLESS"} — real webgpu_triangle.wasm ===`);
console.log(JSON.stringify(info, null, 2));

await browser.close();
server.close();
