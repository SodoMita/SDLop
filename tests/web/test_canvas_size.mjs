#!/usr/bin/env node
/*
  Canvas sizing and pixel density, checked without a browser.

  Usage: tests/web/test_canvas_size.mjs [build-dir]

  The page's devicePixelRatio decides the size of a canvas' backing store and
  the unit SDL is told about, and the same numbers decide whether mouse input
  lands where the user clicked. Both happen in web/sdlop.mjs, so both can be
  checked here against a stub DOM - no browser, no wasm module:

    * sdlop_host_device_pixel_ratio() reports the page's ratio;
    * sdlop_host_win_set_size(w, h, ratio) makes the backing store w*ratio x
      h*ratio and leaves the CSS box at w x h (what SDL3's emscripten backend
      does), and sdlop_host_canvas_width()/height() report the logical size;
    * a mouse event in CSS pixels is reported in logical units, not in backing
      store pixels - at ratio 2 a click at 100,50 must not arrive as 200,100;
    * a page that lays the canvas out itself (`#canvas { width: 100% }`) keeps
      that layout: SDL sizes the backing store and leaves the CSS box alone
      (SDL3's `external_size`), while a canvas nobody styles is SDL's to size.

  The runtime is loaded from the build directory (webgl_glue.mjs is generated
  there; the source tree has no copy).

  Exit code: 0 when every check passes.
*/

import { fileURLToPath } from "node:url";
import { dirname, resolve } from "node:path";

const here = dirname(fileURLToPath(import.meta.url));

let failures = 0;

function check(ok, what, ...detail) {
    if (ok) {
        console.log("ok   " + what);
    } else {
        failures++;
        console.log("FAIL " + what + (detail.length ? ": " + detail.join(" ") : ""));
    }
}

/* A canvas laid out the way a browser does it: `cssWidth`/`cssHeight` stand for
 * the page's own stylesheet rule (the page owns the box), `style.width` is what
 * SDL writes for a high-density buffer, and with neither the element measures
 * its width/height attributes. That difference is what tells SDL whether it may
 * touch the CSS at all. */
function makeCanvas({ width = 640, height = 480, cssWidth = 320, cssHeight = 240 } = {}) {
    const pixels = (value) => {
        const n = parseFloat(value);
        return Number.isFinite(n) && n > 0 ? n : null;
    };
    return {
        id: "canvas",
        width,
        height,
        cssWidth,
        cssHeight,
        style: {},
        get clientWidth() {
            if (this.cssWidth !== null) {
                return this.cssWidth;
            }
            const inline = pixels(this.style && this.style.width);
            return inline !== null ? inline : this.width;
        },
        get clientHeight() {
            if (this.cssHeight !== null) {
                return this.cssHeight;
            }
            const inline = pixels(this.style && this.style.height);
            return inline !== null ? inline : this.height;
        },
        handlers: Object.create(null),
        addEventListener(type, fn) {
            (this.handlers[type] || (this.handlers[type] = [])).push(fn);
        },
        removeEventListener(type, fn) {
            const list = this.handlers[type] || [];
            const i = list.indexOf(fn);
            if (i >= 0) {
                list.splice(i, 1);
            }
        },
        getBoundingClientRect() {
            return { left: 0, top: 0, width: this.clientWidth, height: this.clientHeight };
        },
        remove() {},
    };
}

async function main() {
    const buildDir = resolve(process.argv[2] || process.cwd());
    const runtimePath = resolve(buildDir, "web/sdlop.mjs");
    let runtime;
    try {
        runtime = await import(runtimePath);
    } catch (error) {
        console.error(`cannot load ${runtimePath}: ${error.message}`);
        return 2;
    }

    const canvas = makeCanvas();
    const created = [];
    globalThis.document = {
        getElementById: (id) => (id === "canvas" ? canvas : null),
        createElement: () => {
            const element = makeCanvas({ width: 1280, height: 720, cssWidth: null, cssHeight: null });
            created.push(element);
            return element;
        },
        addEventListener() {},
        removeEventListener() {},
        documentElement: { appendChild() {} },
        body: { appendChild() {} },
        pointerLockElement: null,
    };
    globalThis.window = {
        devicePixelRatio: 2,
        addEventListener() {},
        removeEventListener() {},
    };
    globalThis.location = { href: "https://example.com/app/index.html" };

    const host = new runtime.SDLopHost({});
    const imports = host.makeHostModule();

    /* ---------- the ratio and the logical size ---------- */
    check(imports.sdlop_host_available() === 1, "a canvas is there");
    check(imports.sdlop_host_device_pixel_ratio() === 2,
          "the runtime reports the page's devicePixelRatio (2)", String(imports.sdlop_host_device_pixel_ratio()));
    check(imports.sdlop_host_canvas_width() === 320 && imports.sdlop_host_canvas_height() === 240,
          "the canvas' logical size is reported, not its backing store",
          `${imports.sdlop_host_canvas_width()}x${imports.sdlop_host_canvas_height()}`);

    globalThis.window.devicePixelRatio = undefined;
    check(imports.sdlop_host_device_pixel_ratio() === 1,
          "a browser without devicePixelRatio is 1x", String(imports.sdlop_host_device_pixel_ratio()));
    globalThis.window.devicePixelRatio = 2;

    /* ---------- sizing a high-density canvas ---------- */
    /* a canvas the page does not style: its box follows the attributes until SDL
     * writes one. That is shell.html (#canvas { display: block }), and it is what
     * makes SDL the owner of the box. */
    canvas.cssWidth = canvas.cssHeight = null;
    const handle = imports.sdlop_host_win_create();
    check(handle === 0, "the first window is the page's #canvas", String(handle));

    imports.sdlop_host_win_set_size(handle, 320, 240, 2);
    check(canvas.width === 640 && canvas.height === 480,
          "the backing store is the logical size times the ratio", `${canvas.width}x${canvas.height}`);
    check(canvas.style.width === "320px" && canvas.style.height === "240px",
          "the CSS box stays the logical size", `${canvas.style.width}x${canvas.style.height}`);
    check(imports.sdlop_host_canvas_width() === 320 && imports.sdlop_host_canvas_height() === 240,
          "and the canvas still measures as 320x240 logically");

    imports.sdlop_host_win_set_size(handle, 200, 150, 1);
    check(canvas.width === 200 && canvas.height === 150,
          "a 1x window gets a 1:1 backing store", `${canvas.width}x${canvas.height}`);
    check(canvas.style.width === "" && canvas.style.height === "",
          "and the CSS size is left to the page, as SDL3 leaves it at 1x",
          `${canvas.style.width}x${canvas.style.height}`);

    /* ---------- input: CSS pixels in, logical units out ---------- */
    const reported = [];
    host.callHandler = (...args) => reported.push(args);
    imports.sdlop_host_win_set_size(handle, 320, 240, 2);
    imports.sdlop_host_win_listen(handle);
    const move = (canvas.handlers.mousemove || [])[0];
    check(typeof move === "function", "#canvas got a mousemove listener");
    reported.length = 0;
    if (move) {
        /* the canvas is 640x480 backing store over a 320x240 CSS box */
        move({ clientX: 100, clientY: 50, movementX: 0, movementY: 0 });
        const [, , x, y] = reported[0] || [];
        check(x === 100 && y === 50,
              "a click at CSS 100,50 is reported as 100,50 (logical), not 200,100", `${x},${y}`);
    }
    /* a page that displays the canvas at another CSS size still maps back to
     * logical units: 160 CSS pixels wide for a 320-wide window doubles it */
    canvas.cssWidth = 160;
    canvas.cssHeight = 120;
    reported.length = 0;
    if (move) {
        move({ clientX: 80, clientY: 40, movementX: 0, movementY: 0 });
        const [, , x, y] = reported[0] || [];
        check(x === 160 && y === 80, "a canvas displayed at half size doubles the position", `${x},${y}`);
    }
    canvas.cssWidth = canvas.cssHeight = null;

    /* ---------- a page that styles the canvas keeps its own layout ---------- */
    /* #canvas { width: 100% } at devicePixelRatio 2: SDL must size the backing
     * store and leave the page's box alone, or an embedded game jumps from full
     * width to a fixed 320px. SDL3 asks the same question at window creation
     * (wdata->external_size) by giving the element a 1x1 backing store and
     * reading its CSS size back. */
    const pageCanvas = makeCanvas({ width: 640, height: 480, cssWidth: 800, cssHeight: 600 });
    globalThis.document.getElementById = (id) => (id === "canvas" ? pageCanvas : null);
    const pageHost = new runtime.SDLopHost({});
    const pageImports = pageHost.makeHostModule();
    const pageHandle = pageImports.sdlop_host_win_create();
    check(pageHandle === 0, "the styled canvas is still the page's #canvas", String(pageHandle));
    check(pageCanvas.width === 640 && pageCanvas.height === 480,
          "probing for a page-owned box leaves the canvas as it found it",
          `${pageCanvas.width}x${pageCanvas.height}`);
    pageImports.sdlop_host_win_set_size(pageHandle, 320, 240, 2);
    check(pageCanvas.width === 640 && pageCanvas.height === 480,
          "a high-density window still gets w*ratio x h*ratio", `${pageCanvas.width}x${pageCanvas.height}`);
    check(pageCanvas.style.width === undefined && pageCanvas.style.height === undefined,
          "and the page's CSS box is left alone", `${pageCanvas.style.width}x${pageCanvas.style.height}`);
    check(pageImports.sdlop_host_canvas_width() === 800 && pageImports.sdlop_host_canvas_height() === 600,
          "the display still measures the canvas in the page's CSS pixels",
          `${pageImports.sdlop_host_canvas_width()}x${pageImports.sdlop_host_canvas_height()}`);

    console.log(failures === 0 ? "test_canvas_size: PASS" : `test_canvas_size: FAIL (${failures} checks)`);
    return failures === 0 ? 0 : 1;
}

main().then((code) => {
    process.exitCode = code;
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
});
