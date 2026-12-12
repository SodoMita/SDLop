/*
 * SDLop threaded-web worker bootstrap (SDLOP_WEB_THREADS builds only).
 *
 * The host (web/sdlop.mjs) creates this worker through
 * sdlop_host_thread_spawn and hands it, in one message:
 *
 *   bytes      the module's bytes (main compiled them; workers instantiate
 *              against the SAME WebAssembly.Memory - Phase 0 proved that
 *              works and that a later instantiation does not clobber data)
 *   memory     that shared WebAssembly.Memory
 *   tid        the host-assigned thread id (>= 2; 1 is the main instance)
 *   startArg   the SDL_Thread* record as an i32 (wasm pointers are 32-bit)
 *   stackTop   value for this instance's __stack_pointer global
 *   tlsBase    value for this instance's __tls_base global
 *   tlsImage   the pristine TLS segment, restored before any C runs
 *
 * then it compiles the module, instantiates it, sets the per-instance
 * globals, restores TLS, and calls the exported sdlop_web_thread_start(),
 * which is run_thread() from src/SDL_thread.c.
 *
 * The browser message listener is registered SYNCHRONOUSLY, before any
 * await: the host posts immediately after constructing the Worker, and a
 * message that is dispatched while this script is still suspended on its
 * top-level import() finds no handler and is dropped - which hangs the
 * main thread's join forever (observed in testing). Node has no such race:
 * workerData persists until it is read.
 *
 * The import object is built here rather than shared with the main runtime
 * on purpose: a worker has no DOM (document/window are undefined - measured
 * in Phase 0), so the DOM/GL host imports are safe stubs that return 0 and
 * never throw (an exception out of a wasm import aborts the module), the
 * futex/sleep imports block with Atomics.wait (legal in any worker), and
 * WASI is a minimal console/clock subset.
 *
 * Works both as a browser dedicated Worker (classic script: only dynamic
 * import()) and as a Node worker_threads Worker (.mjs).
 */
(function bootstrap() {
    "use strict";

    let post = null;          /* (message) => void, back to the host */
    let nodePort = null;
    /* The payload last seen here: a failure before or during start() still
     * has to complete the main thread's join (see completeJoin). */
    let activePayload = null;

    /* run_thread never ran, so its completion CAS + wake will not happen:
     * SDL_WaitThread on the main thread would block forever (in node it is a
     * synchronous Atomics.wait, so a message handler there cannot help). Do
     * the same atomic transition directly on the shared memory. The values
     * come from the payload (exported by src/SDL_thread.c), so this needs no
     * wasm instantiation - instantiation may be exactly what failed.
     *
     * compare-exchange, not a store: a record that was detached meanwhile
     * must stay detached (the CAS refuses it), and an already-completed one
     * needs no second wake. Call this BEFORE posting the error - once the
     * main thread is awake it may free the record and reuse the address. */
    function completeJoin() {
        const payload = activePayload;
        try {
            if (!payload || !payload.memory || !payload.stateOffset ||
                !(payload.startArg > 0) || !(payload.aliveValue > 0)) {
                return;
            }
            const state = new Int32Array(payload.memory.buffer,
                                         (payload.startArg + payload.stateOffset) >>> 0,
                                         1);
            const previous = Atomics.compareExchange(state, 0,
                                                     payload.aliveValue | 0,
                                                     payload.completeValue | 0);
            if (previous === (payload.aliveValue | 0)) {
                Atomics.notify(state, 0, 1);
            }
        } catch (error) {
            if (typeof console === "object" && console && typeof console.error === "function") {
                console.error("SDLop thread worker: join completion failed:", error);
            }
        }
    }

    /* Browser side, synchronous: queue the payload until the async part
     * below is ready to consume it. */
    const haveSelf = typeof self === "object" && self !== null &&
        typeof self.postMessage === "function";
    let queuedPayload;
    let hasQueuedPayload = false;
    let deliverPayload = null;
    if (haveSelf) {
        self.addEventListener("message", (event) => {
            if (deliverPayload) {
                const deliver = deliverPayload;
                deliverPayload = null;
                deliver(event.data);
            } else {
                queuedPayload = event.data;
                hasQueuedPayload = true;
                activePayload = event.data;
            }
        });
    }

    function start(payload) {
        activePayload = payload;
        try {
            run(payload);
            post({ type: "done", tid: payload && payload.tid });
        } catch (error) {
            /* completeJoin BEFORE post: the parent may act on the message
             * immediately (browser, JSPI) and free the record, and this
             * worker's write must land while the record is still ours. */
            completeJoin();
            post({ type: "error", message: String((error && error.stack) || error) });
        }
        try {
            if (nodePort) {
                nodePort.close();
            } else if (haveSelf && typeof self.close === "function") {
                self.close();
            }
        } catch (gone) {
            /* closing the channel must not turn a finished thread into a
             * reported failure */
            void gone;
        }
    }

    (async () => {
        const node = await import("node:worker_threads").catch(() => null);
        if (node && node.parentPort) {
            nodePort = node.parentPort;
            post = (message) => nodePort.postMessage(message);
            /* workerData persists: nothing can race it */
            activePayload = node.workerData;
            start(node.workerData);
        } else if (haveSelf) {
            post = (message) => self.postMessage(message);
            if (hasQueuedPayload) {
                const payload = queuedPayload;
                hasQueuedPayload = false;
                start(payload);
            } else {
                deliverPayload = start;
            }
        }
        /* neither environment: a script that is not in a worker - nothing
         * to do, and nothing to report to */
    })().catch((error) => {
        if (typeof console === "object" && console && typeof console.error === "function") {
            console.error("SDLop thread worker failed to start:", error);
        }
        /* run_thread never ran, so nothing will wake SDL_WaitThread on its
         * own. completeJoin first (same ordering rule as start(): the write
         * must precede any wake the message can trigger), then report - a
         * failure this early means post is already set, it is installed
         * before any step that can throw. */
        completeJoin();
        if (post) {
            try {
                post({ type: "error", message: String((error && error.stack) || error) });
            } catch (gone) {
                void gone;
            }
        }
    });
})();

function run(payload) {
    const { bytes, memory, tid, startArg, stackTop, tlsBase, tlsImage } = payload;
    if (!(bytes && memory && tid > 0)) {
        throw new Error("thread worker: incomplete payload");
    }
    const module = new WebAssembly.Module(bytes);
    const instance = new WebAssembly.Instance(module, buildImports(module, memory));
    const exports = instance.exports;
    if (typeof exports.__stack_pointer !== "object" ||
        typeof exports.__tls_base !== "object" ||
        typeof exports.sdlop_web_thread_start !== "function") {
        throw new Error("thread worker: the module must export __stack_pointer, __tls_base " +
                        "and sdlop_web_thread_start (link with -Wl,--export=__stack_pointer and friends)");
    }
    /* Per-instance bootstrap, the protocol Phase 0 verified: the instance's
     * own stack and TLS regions, then the TLS image (the winner instance's
     * __wasm_init_memory left this one with __tls_base = 0). */
    exports.__stack_pointer.value = stackTop;
    exports.__tls_base.value = tlsBase;
    if (tlsImage && tlsImage.length) {
        new Uint8Array(memory.buffer, tlsBase, tlsImage.length).set(tlsImage);
    }
    exports.sdlop_web_thread_start(tid, startArg);
}

function buildImports(module, memory) {
    const out = { env: { memory } };

    /* Views must be rebuilt when shared memory grows (identity is stable,
     * byteLength is not). */
    let intView = null;
    const futexView = () => {
        const buffer = memory.buffer;
        if (!intView || intView.length * 4 < buffer.byteLength) {
            intView = new Int32Array(buffer, 0, buffer.byteLength >> 2);
        }
        return intView;
    };
    const u8 = (ptr, len) => new Uint8Array(memory.buffer, ptr >>> 0, len >>> 0);
    const dv = () => new DataView(memory.buffer);
    const write32 = (ptr, value) => dv().setUint32(ptr >>> 0, value, true);
    const write64 = (ptr, value) => dv().setBigUint64(ptr >>> 0, BigInt(value), true);

    /* --- wasi_snapshot_preview1: the subset a thread actually reaches --- */
    const wasi = {
        environ_sizes_get(countPtr, sizePtr) {
            write32(countPtr, 0);
            write32(sizePtr, 0);
            return 0;
        },
        environ_get() {
            return 0;
        },
        clock_time_get(clockId, precision, outPtr) {
            void precision;
            const ns = clockId === 1 /* CLOCK_MONOTONIC */
                ? BigInt(Math.round((typeof performance === "object" ? performance.now() : Date.now()) * 1e6))
                : BigInt(Date.now()) * 1000000n;
            write64(outPtr, ns);
            return 0;
        },
        fd_write(fd, iovsPtr, iovsLen, nwrittenPtr) {
            void fd;
            let written = 0;
            let text = "";
            for (let i = 0; i < iovsLen; i++) {
                const base = (iovsPtr >>> 0) + i * 8;
                const ptr = dv().getUint32(base, true);
                const len = dv().getUint32(base + 4, true);
                /* decode() refuses a view backed by a SharedArrayBuffer:
                 * copy into a normal buffer first */
                text += new TextDecoder().decode(new Uint8Array(u8(ptr, len)));
                written += len;
            }
            if (text) {
                const line = text.endsWith("\n") ? text.slice(0, -1) : text;
                if (line) {
                    console.log(line);
                }
            }
            write32(nwrittenPtr, written);
            return 0;
        },
        fd_close() {
            return 0;
        },
        fd_fdstat_get(fd, outPtr) {
            void fd;
            new Uint8Array(memory.buffer, outPtr >>> 0, 16).fill(0);
            return 0;
        },
        fd_read() {
            return 52; /* ENOSYS: a thread never reads files here */
        },
        fd_seek(fd, offset, whence, newposPtr) {
            void fd;
            void offset;
            void whence;
            write64(newposPtr, 0);
            return 52;
        },
        fd_tell(fd, outPtr) {
            void fd;
            write64(outPtr, 0);
            return 52;
        },
        proc_exit(code) {
            throw new Error(`thread worker: proc_exit(${code})`);
        },
    };

    /* --- sdlop_web: futex + sleep are real; everything DOM is a stub --- */
    const blockFor = (ns) => {
        const ms = ns > 0 ? ns / 1e6 : 0;
        /* a dummy SAB is enough: this blocks the worker thread, which is
         * legal everywhere (Phase 0 wait matrix) */
        Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
    };
    const host = {
        sdlop_host_futex_wait(addr, expected, timeoutNs) {
            const view = futexView();
            const index = addr >>> 2;
            if (view[index] !== expected) {
                return 0; /* changed: the caller rechecks */
            }
            const infinite = !(timeoutNs >= 0);
            const how = Atomics.wait(view, index, expected,
                                     infinite ? undefined : Math.max(0, timeoutNs / 1e6));
            return how === "timed-out" ? 1 : 0;
        },
        sdlop_host_futex_wake(addr, n) {
            return Atomics.notify(futexView(), addr >>> 2, n < 0 ? Infinity : n);
        },
        sdlop_host_can_suspend() {
            return 1; /* blocking waits are legal in a worker: no spinning */
        },
        sdlop_host_sleep_ns(ns) {
            blockFor(ns);
        },
        sdlop_host_sleep_spin_ns(ns) {
            blockFor(ns);
        },
        sdlop_host_thread_spawn() {
            return -1; /* nested spawns are out of scope; C rejects it first */
        },
    };

    out.wasi_snapshot_preview1 = wasi;
    out.sdlop_web = host;

    /* Every other import (gl, wgpu, anything a future section adds): a
     * function that returns 0 and never throws. An exception out of an import
     * aborts the whole module, and a worker must fail with an SDL error on
     * the C side, not with a trap here. */
    for (const entry of WebAssembly.Module.imports(module)) {
        if (entry.module === "env" && entry.name === "memory") {
            continue;
        }
        const table = out[entry.module] || (out[entry.module] = {});
        if (typeof table[entry.name] !== "function") {
            table[entry.name] = () => 0;
        }
    }
    return out;
}
