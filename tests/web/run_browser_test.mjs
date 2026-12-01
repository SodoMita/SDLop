#!/usr/bin/env node
/*
  Run the SDLop web module in a real browser.

  Usage: tests/web/run_browser_test.mjs [build-dir] [--module test_web.wasm]
                                        [--keep-open] [--verbose]

  What it does:

    1. serves the build directory over HTTP (wasm cannot be fetched from
       file:// URLs);
    2. launches headless Chromium through puppeteer-core and opens
       shell.html?wasm=<module>;
    3. waits for the module to exit (window.sdlopTest.done), prints its log
       (which contains the C test's PASS/FAIL lines) and exits non-zero when
       the test failed, timed out, or the page raised an error.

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
    const options = { dir: "build-web", module: "test_web.wasm", verbose: false, timeout: 120 };
    const rest = [];
    for (let i = 2; i < argv.length; i++) {
        const arg = argv[i];
        if (arg === "--module") {
            options.module = argv[++i];
        } else if (arg === "--timeout") {
            options.timeout = parseInt(argv[++i], 10);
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

function serve(root) {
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
        response.writeHead(200, {
            "content-type": MIME[extname(file)] || "application/octet-stream",
            /* wasm streaming compilation is happy without these, but browsers
             * warn; be explicit */
            "cross-origin-opener-policy": "same-origin",
        });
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
    const server = await serve(root);
    const port = server.address().port;
    const url = `http://127.0.0.1:${port}/shell.html?wasm=${encodeURIComponent(options.module)}`;

    const browser = await puppeteer.launch({
        executablePath: chrome,
        headless: true,
        args: [
            "--no-sandbox",
            "--disable-setuid-sandbox",
            "--disable-dev-shm-usage",
            "--enable-unsafe-swiftshader",
            "--use-gl=angle",
            "--use-angle=swiftshader",
            "--no-first-run",
            "--disable-extensions",
        ],
    });

    let code = 1;
    try {
        const page = await browser.newPage();
        page.on("console", (message) => {
            if (options.verbose) {
                console.log(`[browser] ${message.text()}`);
            }
        });
        page.on("pageerror", (error) => {
            console.error(`[browser error] ${error.message}`);
        });
        await page.goto(url, { waitUntil: "load", timeout: 30000 });
        await page.waitForFunction("window.sdlopTest && window.sdlopTest.done", {
            timeout: options.timeout * 1000,
            polling: 50,
        });
        const result = await page.evaluate(() => ({
            log: window.sdlopTest.log,
            exitCode: window.sdlopTest.exitCode,
            error: window.sdlopTest.error,
            webgl2: (() => {
                try {
                    const canvas = document.createElement("canvas");
                    return !!canvas.getContext("webgl2");
                } catch (error) {
                    return false;
                }
            })(),
            userAgent: navigator.userAgent,
        }));
        for (const line of result.log) {
            console.log(line);
        }
        if (result.error) {
            console.error(result.error);
        }
        const passed = result.exitCode === 0 && result.log.some((line) => line.includes("PASS")) &&
            !result.log.some((line) => line.startsWith("FAIL"));
        console.log(`browser: ${result.userAgent}`);
        console.log(`webgl2: ${result.webgl2 ? "yes" : "no"}, exit code: ${result.exitCode}`);
        code = passed ? 0 : 1;
    } catch (error) {
        console.error(`browser test failed: ${error.message}`);
        code = 1;
    } finally {
        await browser.close();
        server.close();
    }
    return code;
}

main().then((code) => {
    process.exitCode = code;
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
});
