/* Every object in the web build must be free of pthread references.
 *
 * A wasm module runs one thread, so SDLop compiles its mutex/once/rwlock/cond/
 * TLS primitives to plain code (src/internal/sdlop_platform.h, src/SDL_thread.c)
 * and SDL_CreateThread() fails. That is also what makes the build independent of
 * wasi-libc's optional single-threaded pthread shims: a toolchain whose libc
 * does not define pthread_mutex_init()/pthread_once()/pthread_key_create() still
 * links, because nothing asks for them.
 *
 * The check reads the compiler's object files rather than the final .wasm: the
 * linker's archive resolution would hide a reference that a more complete
 * wasi-libc satisfied, which is exactly the case that has to stay caught.
 *
 * Usage: node tests/web/check_no_pthread.mjs [build-dir]   (default: .)
 */
import { readdirSync, readFileSync } from "node:fs";
import { join, extname } from "node:path";

const root = process.argv[2] || ".";
const objects = [];

function walk(dir) {
    for (const entry of readdirSync(dir, { withFileTypes: true })) {
        const path = join(dir, entry.name);
        if (entry.isDirectory()) {
            walk(path);
        } else if (extname(entry.name) === ".obj" || extname(entry.name) === ".o") {
            objects.push(path);
        }
    }
}

walk(root);

if (objects.length === 0) {
    console.error(`check_no_pthread: no object files under ${root} (is this a build dir?)`);
    process.exit(1);
}

let failures = 0;
for (const path of objects) {
    const text = readFileSync(path).toString("latin1");
    const hits = new Set(text.match(/pthread_[a-z_0-9]+/g) || []);
    for (const hit of hits) {
        console.error(`${path}: references ${hit}`);
        failures++;
    }
}

if (failures > 0) {
    console.error(`check_no_pthread: ${failures} pthread reference(s) in the web build`);
    process.exit(1);
}
console.log(`check_no_pthread: ${objects.length} objects, no pthread references`);
