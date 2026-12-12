#!/usr/bin/env node
/*
  Run the SDLop web module in a real browser.

  Usage: tests/web/run_browser_test.mjs [build-dir] [--module test_web.wasm]
                                        [--keep-open] [--verbose]
                                        [--alive <seconds>] [--finish] [--jspi <0|1>]
                                        [--scale <factor>]
                                        [--forbid-log <text>] [--require-log <text>]

  --jspi 0 runs with the spin path even in a browser that has JSPI (and
  --jspi 1 asks for it); the default is to use it when available.

  --scale 2 runs the page with devicePixelRatio 2 (a puppeteer viewport
  override), which is how the HiDPI test sees the high-density path on a machine
  whose own screen is 1x. It is not --force-device-scale-factor: headless
  Chromium ignores that flag, which used to make --scale 2 a second 1x run.

  With --alive the module is not expected to exit: after that many seconds the
  runner asks the page to evaluate an expression. A blocking while() loop in a
  wasm module freezes the tab, so an answer proves the app yielded to the
  browser - that is how the examples (which run until the tab is closed) are
  checked. The module also has to be *still running* then: an app that died or
  finished during startup answers just as well, and used to pass. --finish adds "and then it still exits cleanly" (used by the
  blocking-loop test, which yields through SDL_Delay and ends on its own).

  --forbid-log and --require-log check the module's log (both the runtime's
  own diagnostics and the C code's SDL_Log lines) for substrings. --forbid-log
  is how a test asserts that a warning is NOT emitted: a diagnostic aimed at a
  case that works is a defect that otherwise looks like a helpful message.

  What it does:

    1. serves the build directory over HTTP (wasm cannot be fetched from
       file:// URLs);
    2. launches headless Chromium through puppeteer-core and opens
       shell.html?wasm=<module>;
    3. waits for the module to exit (window.sdlopTest.done), prints its log
       (which contains the C test's PASS/FAIL lines) and exits non-zero when
       the test failed, timed out, the page raised an uncaught error, or (with
       --alive) the module stopped instead of keeping running.

  A browser is required; there is no Emscripten and nothing is downloaded:

    CHROME_PATH=/usr/bin/google-chrome tests/web/run_browser_test.mjs build-web
    CHROME_PATH=... PUPPETEER_PACKAGE=/path/to/puppeteer-core/... ...

  CHROME_PATH (or CHROMIUM_PATH) names the browser binary; without it the
  usual names on PATH plus puppeteer's cache are tried. puppeteer-core is
  resolved from tests/web/node_modules, then from the working directory, then
  from $PUPPETEER_CORE (a path to the package directory). WebGL must work in
  the browser (headless Chromium uses SwiftShader when there is no GPU:
  --enable-unsafe-swiftshader is passed for that reason).
*/

import http from "node:http";
import { createReadStream, existsSync, statSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { execFileSync } from "node:child_process";
import { extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = resolve(fileURLToPath(import.meta.url), "..");

const MIME = {
    ".html": "text/html; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".wasm": "application/wasm",
    ".json": "application/json",
    ".png": "image/png",
    ".css": "text/css",
};

function parseArgs(argv) {
    const options = { dir: "build-web", module: "test_web.wasm", verbose: false,
                      timeout: 120, forbidLog: [], requireLog: [] };
    const rest = [];
    for (let i = 2; i < argv.length; i++) {
        const arg = argv[i];
        if (arg === "--module") {
            options.module = argv[++i];
        } else if (arg === "--timeout") {
            options.timeout = parseInt(argv[++i], 10);
        } else if (arg === "--alive") {
            options.alive = parseFloat(argv[++i]);
        } else if (arg === "--finish") {
            options.finish = true;
        } else if (arg === "--jspi") {
            options.jspi = argv[++i] !== "0";
        } else if (arg === "--threads") {
            /* Serve with Cross-Origin-Embedder-Policy so the page becomes
             * cross-origin isolated: a threaded wasm module needs
             * SharedArrayBuffer, which needs that (measured, Phase 0). */
            options.threads = true;
        } else if (arg === "--no-isolation") {
            /* Serve with neither COOP nor COEP: the page must NOT be
             * cross-origin isolated. Paired with --expect-error to check the
             * refusal of a threaded module. */
            options.noIsolation = true;
        } else if (arg === "--expect-error") {
            /* Success is a page error whose text contains this substring
             * (e.g. a threaded module refused on a non-isolated page). */
            options.expectError = argv[++i];
        } else if (arg === "--scale") {
            options.scale = parseFloat(argv[++i]);
        } else if (arg === "--forbid-log") {
            /* A log line that must NOT appear. Diagnostics have to be tested
             * for their absence as well as their presence: a warning about a
             * pass that works is a bug the run would otherwise call a pass. */
            options.forbidLog.push(argv[++i]);
        } else if (arg === "--require-log") {
            /* A log line that must appear. */
            options.requireLog.push(argv[++i]);
        } else if (arg === "--verbose") {
            options.verbose = true;
        } else if (arg.startsWith("-")) {
            throw new Error(`unknown option ${arg}`);
        } else {
            rest.push(arg);
        }
    }
    if (rest.length) {
        options.dir = rest[0];
    }
    return options;
}

function serve(root, options) {
    const server = http.createServer((request, response) => {
        const url = new URL(request.url, "http://127.0.0.1");
        let path = decodeURIComponent(url.pathname);
        if (path === "/") {
            path = "/shell.html";
        }
        const file = join(root, path);
        if (!file.startsWith(root) || !existsSync(file) || statSync(file).isDirectory()) {
            response.writeHead(404, { "content-type": "text/plain" });
            response.end("not found");
            return;
        }
        const headers = {
            /* wasm streaming compilation is happy without these, but browsers
             * warn; be explicit */
            "content-type": MIME[extname(file)] || "application/octet-stream",
        };
        if (!options.noIsolation) {
            /* COOP is what every test has always been served with */
            headers["cross-origin-opener-policy"] = "same-origin";
            if (options.threads) {
                /* cross-origin isolation (needed for SharedArrayBuffer) is
                 * COOP + COEP together; --threads adds the missing half */
                headers["cross-origin-embedder-policy"] = "require-corp";
            }
        }
        response.writeHead(200, headers);
        createReadStream(file).pipe(response);
    });
    return new Promise((resolveServer) => {
        server.listen(0, "127.0.0.1", () => resolveServer(server));
    });
}

function findChrome() {
    const candidates = [
        process.env.CHROME_PATH,
        process.env.CHROMIUM_PATH,
        "/usr/bin/google-chrome",
        "/usr/bin/google-chrome-stable",
        "/usr/bin/chromium",
        "/usr/bin/chromium-browser",
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    ].filter(Boolean);
    for (const candidate of candidates) {
        if (existsSync(candidate)) {
            return candidate;
        }
    }
    for (const name of ["google-chrome", "chromium", "chromium-browser", "chrome"]) {
        try {
            const found = execFileSync("sh", ["-c", `command -v ${name}`], { encoding: "utf8" }).trim();
            if (found) {
                return found;
            }
        } catch (error) {
            /* keep looking */
        }
    }
    return null;
}

async function loadPuppeteer() {
    const candidates = [
        process.env.PUPPETEER_CORE,
        /* puppeteer-core 22+ package layout ("main" in its package.json) */
        resolve(here, "node_modules/puppeteer-core/lib/puppeteer/puppeteer-core.js"),
        resolve(here, "node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js"),
        "puppeteer-core",
        "puppeteer",
    ].filter(Boolean);
    let lastError = null;
    for (const candidate of candidates) {
        try {
            const module = await import(candidate.startsWith("/") ? `file://${candidate}` : candidate);
            return module.default || module;
        } catch (error) {
            lastError = error;
        }
    }
    throw new Error(
        "puppeteer-core is not installed: run `npm install` in tests/web " +
        `(last error: ${lastError && lastError.message})`);
}

async function main() {
    const options = parseArgs(process.argv);
    const root = resolve(process.cwd(), options.dir);
    if (!existsSync(root)) {
        console.error(`no such build directory: ${root}`);
        return 2;
    }
    if (!existsSync(join(root, options.module))) {
        console.error(`no ${options.module} in ${root} (build the web target first)`);
        return 2;
    }
    const chrome = findChrome();
    if (!chrome) {
        console.error("no Chromium/Chrome found: set CHROME_PATH");
        return 2;
    }
    const puppeteer = await loadPuppeteer();
    const server = await serve(root, options);
    const port = server.address().port;
    /* --jspi forces the runtime's stack-switching switch either way; unset
     * leaves it at "use it when the browser has WebAssembly.Suspending" */
    const jspiQuery = typeof options.jspi === "boolean"
        ? `&jspi=${options.jspi ? "1" : "0"}`
        : "";
    const url = `http://127.0.0.1:${port}/shell.html?wasm=${encodeURIComponent(options.module)}${jspiQuery}`;

    const browserArgs = [
        "--no-sandbox",
        "--disable-setuid-sandbox",
        "--disable-dev-shm-usage",
        "--enable-unsafe-swiftshader",
        "--enable-unsafe-webgpu",
        "--use-gl=angle",
        "--use-angle=swiftshader",
        /* --use-gl/--use-angle steer *OpenGL*. WebGPU has its own adapter
         * selection (Dawn), and without the flag below a GPU-less Linux host
         * either offers no adapter at all or depends on whatever Dawn happens
         * to find. Naming SwiftShader's software Vulkan adapter makes the
         * WebGPU tests deterministic on a machine with no GPU. */
        "--enable-features=Vulkan",
        "--use-vulkan=swiftshader",
        "--use-webgpu-adapter=swiftshader",
        "--disable-vulkan-surface",
        "--no-first-run",
        "--disable-extensions",
    ];
    const browser = await puppeteer.launch({
        executablePath: chrome,
        headless: true,
        args: browserArgs,
    });

    let code = 1;
    const buffered = [];
    /* Uncaught page errors (a trap thrown out of a DOM handler, a runtime that
     * failed to load) are failures: printing them and staying green is how a
     * handler that dies half-way goes unnoticed. */
    const pageErrors = [];
    try {
        const page = await browser.newPage();
        if (options.scale > 0) {
            /* a device pixel ratio the test can count on: the C side reads the
             * same number back through sdlop_host_device_pixel_ratio(). This is
             * the only thing that moves window.devicePixelRatio in headless
             * Chromium - --force-device-scale-factor is ignored there, so the 2x
             * run used to be a copy of the 1x one. */
            await page.setViewport({ width: 800, height: 600, deviceScaleFactor: options.scale });
        }
        page.on("console", (message) => {
            buffered.push(message.text());
            if (options.verbose) {
                console.log(`[browser] ${message.text()}`);
            }
        });
        page.on("pageerror", (error) => {
            pageErrors.push(error.message);
            console.error(`[browser error] ${error.message}`);
        });
        if (options.module === "webgpu_triangle.wasm") {
            /* ---- visible-pixel assertion ----------------------------------
             * "ready == 1 and frames > 0" only proves the app *submitted*.
             * It says nothing about what ended up in the canvas, which is how
             * a blank window could still pass.
             *
             * Snapshotting the canvas (drawImage/screenshot) is not usable
             * here: canvas presentation never reaches the headless
             * compositor, so that path reads transparent black on a renderer
             * that works perfectly.
             *
             * So read the pixels the only way that is reliable in every mode:
             * copy the canvas texture back inside the frame. The shim adds
             * COPY_SRC to the app's own configure() usage, then copies the
             * texture once, right after the app's own submit and before the
             * rAF callback returns - after that the browser has destroyed the
             * texture as part of presenting it.
             */
            await page.evaluateOnNewDocument(() => {
                const probe = { done: false, result: null, error: null };
                window.__sdlopWebgpuProbe = probe;
                const addUsage = GPUTextureUsage.COPY_SRC;
                let current = null;
                let device = null;

                const origRequestDevice = GPUAdapter.prototype.requestDevice;
                GPUAdapter.prototype.requestDevice = async function (...args) {
                    const dev = await origRequestDevice.apply(this, args);
                    device = dev;
                    return dev;
                };
                const origConfigure = GPUCanvasContext.prototype.configure;
                GPUCanvasContext.prototype.configure = function (cfg) {
                    return origConfigure.call(this, { ...cfg, usage: (cfg.usage | addUsage) });
                };
                const origGet = GPUCanvasContext.prototype.getCurrentTexture;
                GPUCanvasContext.prototype.getCurrentTexture = function () {
                    current = origGet.call(this);
                    return current;
                };
                const origSubmit = GPUQueue.prototype.submit;
                let submits = 0;
                GPUQueue.prototype.submit = function (cmds) {
                    const r = origSubmit.call(this, cmds);
                    submits++;
                    /* sample once, after the pipeline has had time to spin up */
                    if (current && device && submits === 30 && !probe.done) {
                        probe.done = true;
                        try {
                            const W = current.width, H = current.height;
                            const bytesPerRow = Math.ceil(W * 4 / 256) * 256;
                            const buf = device.createBuffer({
                                size: bytesPerRow * H,
                                usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
                            });
                            const enc = device.createCommandEncoder();
                            enc.copyTextureToBuffer({ texture: current },
                                { buffer: buf, bytesPerRow }, [W, H]);
                            origSubmit.call(this, [enc.finish()]);
                            buf.mapAsync(GPUMapMode.READ).then(() => {
                                const px = new Uint8Array(buf.getMappedRange());
                                const at = (x, y) => {
                                    const o = y * bytesPerRow + x * 4;
                                    return [px[o], px[o + 1], px[o + 2], px[o + 3]];
                                };
                                probe.result = {
                                    size: [W, H],
                                    centre: at(W >> 1, H >> 1),
                                    /* a point well outside the triangle: the clear colour */
                                    corner: at(4, 4),
                                };
                                buf.unmap();
                            }, (err) => { probe.error = String(err.message || err); });
                        } catch (error) {
                            probe.error = String(error.message || error);
                        }
                    }
                    return r;
                };
            });
        }
        await page.goto(url, { waitUntil: "load", timeout: 30000 });
        if (options.scale > 0) {
            /* --scale is only worth anything if the page really runs at that
             * ratio. Say the number out loud - it is the only line in the log
             * that proves the high-density test saw a high-density page - and
             * fail when the override did not take, rather than running the 1x
             * checks twice. */
            const ratio = Number(await page.evaluate(() => window.devicePixelRatio));
            console.log(`devicePixelRatio = ${ratio.toFixed(3)} (asked for ${options.scale})`);
            if (!(Math.abs(ratio - options.scale) < 0.001)) {
                throw new Error(`--scale ${options.scale} did not take effect: ` +
                                `the page reports devicePixelRatio ${ratio}`);
            }
        }
        let alive = null;
        if (options.alive) {
            /* an app that keeps running (an example): give it that long, then
             * ask the page something. A blocked wasm call never answers, which
             * is exactly the failure this mode looks for. */
            await new Promise((resolveWait) => setTimeout(resolveWait, options.alive * 1000));
            /* --finish means "and the app is still running at this point, then it
             * ends by itself": the answer has to come back promptly. Plain
             * --alive covers apps that never exit, where the only question is
             * whether the page answers at all (a frozen tab never does). */
            const answerBudget = options.finish ? 1000 : 8000;
            alive = await Promise.race([
                /* "still there" is not enough: an app that died during startup
                 * answers just as well as one that is running */
                page.evaluate((moduleName) => {
                    const test = window.sdlopTest;
                    const exports = window.__sdlop && window.__sdlop.instance && window.__sdlop.instance.exports;
                    const webgpuTriangle = moduleName === "webgpu_triangle.wasm" && exports
                        ? {
                            ready: typeof exports.webgpu_triangle_ready === "function"
                                ? exports.webgpu_triangle_ready() : 0,
                            frames: typeof exports.webgpu_triangle_submitted_frames === "function"
                                ? exports.webgpu_triangle_submitted_frames() : 0,
                        }
                        : null;
                    return {
                        done: !!(test && test.done),
                        exitCode: test ? test.exitCode : null,
                        webgpuTriangle,
                        /* the pixels the canvas actually held, read in-frame */
                        webgpuPixels: window.__sdlopWebgpuProbe
                            ? { result: window.__sdlopWebgpuProbe.result,
                                error: window.__sdlopWebgpuProbe.error,
                                sampled: window.__sdlopWebgpuProbe.done }
                            : null,
                    };
                }, options.module),
                new Promise((resolveWait) => setTimeout(() => resolveWait("timeout"), answerBudget)),
            ]);
            if (alive !== "timeout" && alive && (alive.done || alive.exitCode !== null)) {
                /* it started and then stopped (or failed to start): --alive
                 * wants an app that is still running, since an example does not
                 * exit on its own */
                for (const line of buffered) {
                    console.log(line);
                }
                console.log(`FAIL the module was not running after ${options.alive}s: ` +
                            `it ${alive.done ? "finished" : "exited"} with code ${alive.exitCode}`);
                console.log("     (an example that cannot create its window exits here)");
                try {
                    browser.process().kill("SIGKILL");
                } catch (error) {
                    /* already gone */
                }
                server.close();
                process.exit(1);
            }
            if (alive === "timeout") {
                /* The renderer is blocked inside wasm: it cannot answer, and it
                 * cannot tear down either, so report and leave. */
                for (const line of buffered) {
                    console.log(line);
                }
                console.log(`FAIL the page did not respond after ${options.alive}s: ` +
                            "the module blocked the tab (a blocking main() loop?)");
                try {
                    browser.process().kill("SIGKILL");
                } catch (error) {
                    /* already gone */
                }
                server.close();
                process.exit(1);
            }
        }
        if (!options.alive || options.finish) {
            await page.waitForFunction("window.sdlopTest && window.sdlopTest.done", {
                timeout: options.timeout * 1000,
                polling: 50,
            });
        }
        const result = await page.evaluate(() => ({
            log: window.sdlopTest.log,
            exitCode: window.sdlopTest.exitCode,
            error: window.sdlopTest.error,
            jspi: window.sdlopTest.jspi,
            webgl2: (() => {
                try {
                    const canvas = document.createElement("canvas");
                    return !!canvas.getContext("webgl2");
                } catch (error) {
                    return false;
                }
            })(),
            webgpu: !!(navigator.gpu && typeof navigator.gpu.requestAdapter === "function"),
            userAgent: navigator.userAgent,
        }));
        for (const line of result.log) {
            console.log(line);
        }
        if (result.error) {
            console.error(result.error);
        }
        const failedLog = result.log.some((line) => line.startsWith("FAIL"));
        /* ---- log assertions ---------------------------------------------
         * Diagnostics are behaviour: a warning about a pass that works is a
         * bug, and "the pass was not rejected" cannot prove its absence. Both
         * directions are collected here and folded into `passed` below. */
        const logFailures = [];
        for (const needle of options.requireLog) {
            if (!result.log.some((line) => line.includes(needle))) {
                logFailures.push(`the log was expected to mention '${needle}' and did not`);
            }
        }
        for (const needle of options.forbidLog) {
            const hit = result.log.find((line) => line.includes(needle));
            if (hit !== undefined) {
                logFailures.push(`the log mentioned '${needle}', which it must not: ${hit}`);
            }
        }
        for (const failure of logFailures) {
            console.log(`FAIL ${failure}`);
        }
        const exitedCleanly = result.exitCode === 0 && result.log.some((line) => line.includes("PASS"));
        /* --alive: the page answered *and* the module was still running when it
         * did (an app that died at startup answers just as well) */
        const aliveOk = typeof alive === "object" && alive !== null &&
            !alive.done && alive.exitCode === null;
        const webgpuTriangleOk = options.module !== "webgpu_triangle.wasm" ||
            (alive && alive.webgpuTriangle && alive.webgpuTriangle.ready === 1 &&
             alive.webgpuTriangle.frames > 0);

        /* ---- the visible-pixel check ------------------------------------
         * examples/webgpu_triangle.c clears to (0.025, 0.035, 0.08), which is
         * (6, 9, 20) in 8 bits, and draws a solid triangle of
         * vec4f(0.12, 0.72, 0.94, 1.0) = (31, 184, 240). Each channel is
         * checked with a tolerance wide enough for a rounding difference and
         * far too narrow to accept a blank canvas (which reads 0,0,0,0) or the
         * page background (16,16,20).
         *
         * A canvas texture that was never rendered into reads all zeroes, so
         * "alpha != 0" alone already rules out the blank-canvas failure this
         * check exists to catch. */
        const NEAR = (got, want, tol = 3) =>
            Array.isArray(got) && got.length >= 3 &&
            Math.abs(got[0] - want[0]) <= tol &&
            Math.abs(got[1] - want[1]) <= tol &&
            Math.abs(got[2] - want[2]) <= tol;
        const pixels = alive && alive.webgpuPixels;
        const px = pixels && pixels.result;
        const webgpuPixelsOk = options.module !== "webgpu_triangle.wasm" ||
            (!!px && NEAR(px.centre, [31, 184, 240]) && NEAR(px.corner, [6, 9, 20]));

        const logOk = logFailures.length === 0;
        const passed = options.alive
            ? aliveOk && webgpuTriangleOk && webgpuPixelsOk && !failedLog && !result.error &&
              pageErrors.length === 0 && logOk && (!options.finish || exitedCleanly)
            : exitedCleanly && !failedLog && !result.error && pageErrors.length === 0 && logOk;
        console.log(`browser: ${result.userAgent}`);
        console.log(`webgl2: ${result.webgl2 ? "yes" : "no"}, webgpu: ${result.webgpu ? "yes" : "no"}, ` +
                    `exit code: ${result.exitCode}, jspi: ${result.jspi ? "on" : "off"}`);
        if (options.alive) {
            console.log(aliveOk
                ? `the page is still responsive after ${options.alive}s and the app is still running`
                : `FAIL the module was not running after ${options.alive}s`);
            if (options.module === "webgpu_triangle.wasm") {
                const triangle = alive && alive.webgpuTriangle;
                console.log(`WebGPU triangle: ready=${triangle ? triangle.ready : 0}, submitted frames=${triangle ? triangle.frames : 0}`);
                if (!webgpuTriangleOk) console.log("FAIL the WebGPU triangle did not submit a frame");
                if (pixels && pixels.error) {
                    console.log(`FAIL could not read the canvas pixels back: ${pixels.error}`);
                } else if (px) {
                    console.log(`WebGPU pixels: centre=[${px.centre}] (want 31,184,240), ` +
                                `corner=[${px.corner}] (want 6,9,20), canvas=${px.size}`);
                    if (!webgpuPixelsOk) {
                        console.log("FAIL the canvas did not hold the expected picture " +
                                    "(a blank canvas reads 0,0,0,0)");
                    }
                } else if (webgpuTriangleOk) {
                    console.log("FAIL the canvas pixels were never sampled");
                }
            }
        }
        if (pageErrors.length > 0) {
            console.log(`FAIL ${pageErrors.length} uncaught error(s) in the page, first: ${pageErrors[0]}`);
        }
        if (options.expectError) {
            /* The page is *expected* to fail - loadSDLop refused the module
             * (e.g. a threaded artifact on a page without isolation headers)
             * and shell.html recorded the message. Success is the message
             * itself, not a crash: match it and exit 0; anything else fails. */
            const seen = [result.error || ""].concat(pageErrors).join("\n");
            const ok = seen.includes(options.expectError);
            console.log(ok
                ? `the page failed as expected: ${seen.split("\n").filter(Boolean)[0] || seen}`
                : `FAIL expected an error containing '${options.expectError}', got: ${seen || "(no error)"}`);
            code = ok ? 0 : 1;
        } else {
            code = passed ? 0 : 1;
        }
    } catch (error) {
        console.error(`browser test failed: ${error.message}`);
        /* A timeout usually means the page hung: the console and any uncaught
         * errors are the only clues about where (a worker that never booted,
         * a join that never woke, ...). Print them instead of exiting silent. */
        if (buffered.length) {
            console.error(`--- page console (${buffered.length} lines) ---`);
            for (const line of buffered) {
                console.error(line);
            }
        }
        if (pageErrors.length) {
            console.error(`--- page errors (${pageErrors.length}) ---`);
            for (const line of pageErrors) {
                console.error(line);
            }
        }
        code = 1;
    } finally {
        await browser.close();
        /* browser.close() ends the session but leaves the Chromium child's
         * stdio pipes open, and those two handles keep the Node event loop
         * alive for several more seconds after the work is done. Nothing is
         * left to print, so release them. */
        const child = browser.process && browser.process();
        if (child) {
            for (const stream of [child.stdin, child.stdout, child.stderr]) {
                if (stream && typeof stream.destroy === "function") stream.destroy();
            }
            if (typeof child.unref === "function") child.unref();
        }
        server.close();
    }
    return code;
}

/* Once the browser is closed and the verdict is printed there is nothing left
 * to wait for, but Node keeps the loop alive for several more seconds on the
 * Chromium child's pipe handles. That had every browser test in the suite
 * paying an extra ~8 s of idle time. Flush stdout, then exit on purpose. */
const exitAfterFlush = (code) => {
    let pending = 2;
    const done = () => { if (--pending === 0) process.exit(code); };
    process.stdout.write("", done);
    process.stderr.write("", done);
};

main().then((code) => {
    process.exitCode = code;
    exitAfterFlush(code);
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
    exitAfterFlush(2);
});
