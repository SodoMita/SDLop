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
      store pixels - at ratio 2 a click at 100,50 must not arrive as 200,100.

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

function makeCanvas({ width = 640, height = 480, cssWidth = 320, cssHeight = 240 } = {}) {
    return {
        id: "canvas",
        width,
        height,
        clientWidth: cssWidth,
        clientHeight: cssHeight,
        style: {},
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
            const element = makeCanvas({ width: 1280, height: 720, cssWidth: 1280, cssHeight: 720 });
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
    canvas.clientWidth = 160;
    canvas.clientHeight = 120;
    reported.length = 0;
    if (move) {
        move({ clientX: 80, clientY: 40, movementX: 0, movementY: 0 });
        const [, , x, y] = reported[0] || [];
        check(x === 160 && y === 80, "a canvas displayed at half size doubles the position", `${x},${y}`);
    }
    canvas.clientWidth = 320;
    canvas.clientHeight = 240;

    console.log(failures === 0 ? "test_canvas_size: PASS" : `test_canvas_size: FAIL (${failures} checks)`);
    return failures === 0 ? 0 : 1;
}

main().then((code) => {
    process.exitCode = code;
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
});
