#!/usr/bin/env node
/*
  Run a SDLop web module under node (no DOM).

  Usage: tests/web/run_node_test.mjs module.wasm [--verbose]

  The library's web driver needs a canvas, so without a DOM it falls back to
  the dummy driver - which is exactly what the node half of test_web checks.
  The same runtime (web/sdlop.mjs) is used by the browser runner, so anything
  that passes here exercises the wasi shim and the module the browser runs.

  Exit code: the module's exit code.
*/

import { readFile } from "node:fs/promises";
import { fileURLToPath } from "node:url";
import { dirname, resolve } from "node:path";

const here = dirname(fileURLToPath(import.meta.url));

async function main(argv) {
    const wasm = argv[2];
    if (!wasm) {
        console.error("usage: run_node_test.mjs module.wasm [--verbose]");
        return 2;
    }
    const path = resolve(process.cwd(), wasm);
    const runtimePath = resolve(process.cwd(), "web/sdlop.mjs");
    let runtime;
    try {
        runtime = await import(runtimePath);
    } catch (error) {
        console.error(`cannot load ${runtimePath}: ${error.message}`);
        return 2;
    }
    const bytes = await readFile(path);
    /* the tests use sdlop_host_eval() to fake DOM events */
    const app = await runtime.loadSDLop({ wasm: bytes, allowEval: true });
    const code = await app.start();
    if (app.error) {
        console.error(app.error);
        return 2;
    }
    return code;
}

main(process.argv).then((code) => {
    process.exitCode = code;
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
});
