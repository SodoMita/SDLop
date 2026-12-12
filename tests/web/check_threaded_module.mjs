#!/usr/bin/env node
/*
  SDLop test: the threaded web artifact really uses the mechanism it claims.

  Usage: tests/web/check_threaded_module.mjs <build-dir>

  A module built with -DSDLOP_WEB_THREADS=ON must:
    1. import env.memory with the shared flag set (wasm threads proposal:
       a plain memory cannot be given to a worker; wasm-ld only allows a
       shared memory when the link asked for atomics+bulk-memory);
    2. import sdlop_host_thread_spawn (one of the two things the loader
       auto-detects - shared memory is the other).
  And the default test_web.wasm must do none of this - that is the threadless
  contract, checked from the binary rather than from the build flags.

  Pure node: reads the wasm files, no browser, no wasm instantiation.
*/

import { readFile } from "node:fs/promises";
import { join, resolve } from "node:path";

function decodeName(view, state) {
    let length = 0;
    let shift = 0;
    for (;;) {
        const byte = view.getUint8(state.offset++);
        length += (byte & 0x7f) * Math.pow(2, shift);
        if (!(byte & 0x80)) {
            break;
        }
        shift += 7;
    }
    const bytes = new Uint8Array(view.buffer, view.byteOffset + state.offset, length);
    state.offset += length;
    return new TextDecoder().decode(bytes);
}

function u32(view, state) {
    let result = 0;
    let shift = 0;
    for (;;) {
        const byte = view.getUint8(state.offset++);
        result += (byte & 0x7f) * Math.pow(2, shift);
        if (!(byte & 0x80)) {
            return result >>> 0;
        }
        shift += 7;
    }
}

function analyse(bytes) {
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const state = { offset: 8 };
    const info = {
        imports: [],          /* [{ module, name }] */
        memoryImport: null,   /* { shared } for env.memory, else null */
        atomicsFeature: false,
    };
    while (state.offset < view.byteLength) {
        const id = view.getUint8(state.offset++);
        const size = u32(view, state);
        const end = state.offset + size;
        if (id === 2) { /* import */
            const count = u32(view, state);
            for (let i = 0; i < count; i++) {
                const moduleName = decodeName(view, state);
                const fieldName = decodeName(view, state);
                const kind = view.getUint8(state.offset++);
                info.imports.push({ module: moduleName, name: fieldName });
                if (kind === 2) {
                    const flags = u32(view, state);
                    u32(view, state); /* min */
                    if (flags & 1) {
                        u32(view, state); /* max */
                    }
                    if (moduleName === "env" && fieldName === "memory") {
                        info.memoryImport = { shared: !!(flags & 2) };
                    }
                } else if (kind === 0) {
                    u32(view, state);
                } else if (kind === 1) {
                    state.offset += 1;
                    const tflags = u32(view, state);
                    u32(view, state);
                    if (tflags & 1) {
                        u32(view, state);
                    }
                } else if (kind === 3) {
                    state.offset += 2;
                } else if (kind === 4) {
                    state.offset += 1;
                    u32(view, state);
                } else {
                    throw new Error(`unknown import kind ${kind}`);
                }
            }
        } else if (id === 0) { /* custom section */
            const name = decodeName(view, state);
            if (name === "target_features") {
                const count = view.getUint8(state.offset++);
                for (let i = 0; i < count; i++) {
                    const prefix = String.fromCharCode(view.getUint8(state.offset++));
                    const feature = decodeName(view, state);
                    if (prefix === "+" && feature === "atomics") {
                        info.atomicsFeature = true;
                    }
                }
            }
        }
        state.offset = end;
    }
    return info;
}

function hasImport(info, moduleName, fieldName) {
    return info.imports.some((entry) => entry.module === moduleName && entry.name === fieldName);
}

async function main(argv) {
    const dir = resolve(argv[2] || ".");
    const failures = [];
    const fail = (message) => failures.push(message);

    const threaded = analyse(await readFile(join(dir, "test_threads_web.wasm")));
    if (!threaded.memoryImport) {
        fail("test_threads_web.wasm does not import env.memory");
    } else if (!threaded.memoryImport.shared) {
        fail("test_threads_web.wasm imports env.memory, but not as a shared memory");
    }
    if (!hasImport(threaded, "sdlop_web", "sdlop_host_thread_spawn")) {
        fail("test_threads_web.wasm does not import sdlop_host_thread_spawn");
    }
    /* No target_features assertion: Release links with --strip-debug, which
     * removes every custom section (measured: test_threads_web.wasm has
     * none). The atomics requirement is already proven by the import itself:
     * wasm-ld refuses a shared memory without the atomics+bulk-memory CPU
     * features ("shared memory requires atomics and bulk_memory CPU
     * features" - the error this build produced before -pthread
     * -matomics -mbulk-memory were added to the link line). */

    const plain = analyse(await readFile(join(dir, "test_web.wasm")));
    if (plain.memoryImport) {
        fail("test_web.wasm imports env.memory (the default build must not)");
    }
    if (hasImport(plain, "sdlop_web", "sdlop_host_thread_spawn")) {
        fail("test_web.wasm imports sdlop_host_thread_spawn (the default build must not)");
    }

    for (const message of failures) {
        console.log(`FAIL ${message}`);
    }
    if (failures.length === 0) {
        console.log("check_threaded_module: OK (test_threads_web.wasm is threaded, test_web.wasm is not)");
    }
    return failures.length ? 1 : 0;
}

main(process.argv).then((code) => {
    process.exitCode = code;
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
});
