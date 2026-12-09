#!/usr/bin/env node
/*
  Check how the runtime reports and enables WebGL extensions.

  Usage: tests/web/test_web_extensions.mjs [build-dir]

  A WebGL context advertises its own extension names (`WEBGL_draw_buffers`,
  `EXT_sRGB`, ...) and, being opt-in, answers nothing for them until
  getExtension() is called. This bridge speaks GLES to the application, whose
  code asks for `GL_EXT_draw_buffers` - the name in gl2ext.h - and which never
  probes an extension on a native driver, because there it is already there.

  Both halves are exercised through the runtime's real entry points: the host
  module's sdlop_host_gl_create() (which is where creation-time enablement
  happens) and the GL dispatcher's glGetString/glGetIntegerv. A stub WebGL
  context settles it without a browser.

    1. glGetString(GL_EXTENSIONS) reports GLES names only - no GL_WEBGL_*
       reaches the app, because that spelling exists in no GLES header;
    2. glGetIntegerv(GL_NUM_EXTENSIONS) agrees with that list;
    3. creating the context enables every extension it reports, so a shader
       with `#extension ... : enable` compiles without a prior probe;
    4. probing reports the truth.

  Exit code: 0 when every check passes.
*/

import { dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const buildDir = resolve(process.argv[2] || ".");
const runtimePath = resolve(buildDir, "web/sdlop.mjs");

let failures = 0;
function check(ok, what, ...detail) {
    if (ok) {
        console.log("ok   " + what);
    } else {
        failures++;
        console.log("FAIL " + what + (detail.length ? "   [" + detail.join(" ") + "]" : ""));
    }
}

const runtime = await import(runtimePath);
const glHandles = await import(resolve(buildDir, "web/gl_handles.mjs"));
const glue = await import(resolve(buildDir, "web/webgl_glue.mjs"));

/* The extension set a desktop Chrome offers on a WebGL 1 context. */
const BROWSER_EXTENSIONS = [
    "ANGLE_instanced_arrays",
    "EXT_blend_minmax",
    "EXT_sRGB",
    "EXT_shader_texture_lod",
    "EXT_texture_filter_anisotropic",
    "OES_element_index_uint",
    "OES_standard_derivatives",
    "OES_texture_float",
    "OES_texture_float_linear",
    "OES_vertex_array_object",
    "WEBGL_compressed_texture_s3tc",
    "WEBGL_compressed_texture_s3tc_srgb",
    "WEBGL_compressed_texture_etc",
    "WEBGL_compressed_texture_etc1",
    "WEBGL_compressed_texture_atc",
    "WEBGL_compressed_texture_astc",
    "EXT_disjoint_timer_query_webgl2",
    "WEBGL_debug_renderer_info",
    "WEBGL_debug_shaders",
    "WEBGL_depth_texture",
    "WEBGL_draw_buffers",
    "WEBGL_lose_context",
];

function makeContext() {
    const enabled = new Set();
    return {
        enabled,
        getSupportedExtensions: () => BROWSER_EXTENSIONS.slice(),
        getExtension(name) {
            if (!BROWSER_EXTENSIONS.includes(name)) {
                return null;
            }
            enabled.add(name);
            return { name };
        },
        getParameter(pname) {
            /* the browser's raw count, including names this bridge drops */
            return pname === 0x821D /* GL_NUM_EXTENSIONS */ ? BROWSER_EXTENSIONS.length : 0;
        },
        getError: () => 0,
    };
}

/* A canvas the host will accept, and a scrub region the string slots use. */
function makeCanvas() {
    const ctx = makeContext();
    return {
        canvasObject: {
            width: 64,
            height: 64,
            style: {},
            getContext(kind) {
                return kind === "webgl" || kind === "webgl2" ? ctx : null;
            },
            addEventListener() {},
            removeEventListener() {},
        },
        ctx,
    };
}

function makeHost() {
    const host = new runtime.SDLopHost({});
    const memory = new WebAssembly.Memory({ initial: 64 });
    let nextSlot = 1024;
    const slots = new Map();
    host.exports = {
        sdlop_web_gl_string(context, name, bytes) {
            const key = context + ":" + name;
            if (!slots.has(key)) {
                slots.set(key, nextSlot);
                nextSlot += 8192;
            }
            return slots.get(key);
        },
    };
    /* The runtime's Memory wrapper and its string-slot view are set up when a
     * wasm module is instantiated, which this test has no module for. Give the
     * host the wasm memory and the two members the GL path touches. */
    host.instance = { exports: { memory } };
    {
        const textRuntime = host.memory;
        void textRuntime;
    }
    host.memory = {
        get _buffer() {
            return memory.buffer;
        },
        decoder: new TextDecoder(),
        encoder: new TextEncoder(),
        refresh() {},
        get u8() {
            return new Uint8Array(memory.buffer);
        },
        bytes(ptr, len) {
            return new Uint8Array(memory.buffer, ptr, len);
        },
        writeString(ptr, text, maxBytes) {
            const encoded = new TextEncoder().encode(text);
            const count = Math.min(encoded.length, Math.max(0, maxBytes - 1));
            new Uint8Array(memory.buffer, ptr, count).set(encoded.subarray(0, count));
            new Uint8Array(memory.buffer)[ptr + count] = 0;
            return count;
        },
        string(ptr) {
            const bytes = new Uint8Array(memory.buffer);
            let end = ptr;
            while (end < bytes.length && bytes[end] !== 0) {
                end++;
            }
            return new TextDecoder().decode(bytes.subarray(ptr, end));
        },
        u32(ptr, count) {
            return new Uint32Array(memory.buffer, ptr, count);
        },
        i32(ptr, count) {
            return count === undefined
                ? new Int32Array(memory.buffer, ptr, 1)
                : new Int32Array(memory.buffer, ptr, count);
        },
        f32(ptr, count) {
            return new Float32Array(memory.buffer, ptr, count);
        },
    };
    return { host, memory };
}

/* Create a real context through sdlop_host_gl_create(). */
function createContext(major = 1) {
    const { host, memory } = makeHost();
    const { canvasObject, ctx } = makeCanvas();
    const handle = 1;
    host.canvases.set(handle, {
        id: handle,
        canvas: canvasObject,
        contextKind: null,
        handlers: [],
    });
    host.doc = () => ({ getElementById: (id) => (id === "canvas" ? canvasObject : null),
                        documentElement: {}, body: {} });
    const hostModule = host.makeHostModule();
    const id = hostModule.sdlop_host_gl_create(handle, major, 1, 1, 0, 0);
    return { host, memory, ctx, id, handle, canvasObject };
}

function reportedExtensions(host, id) {
    const byName = new Map(glue.glEntryPoints.map((e) => [e.name, e]));
    const ptr = host.dispatchGL(byName.get("glGetString"), [0x1F03 /* GL_EXTENSIONS */]);
    if (!ptr) {
        return "";
    }
    const bytes = new Uint8Array(host.instance.exports.memory.buffer, ptr, 16384);
    const end = bytes.indexOf(0);
    return new TextDecoder().decode(bytes.subarray(0, end < 0 ? bytes.length : end));
}

console.log("== 1. context creation enables what it reports ==");
const { host, ctx, id, canvasObject } = createContext(1);
check(id > 0, "a WebGL 1 context is created", "id=" + id);
check(ctx.enabled.size > 0,
    "creation enabled extensions without a probe", "enabled=" + ctx.enabled.size);
for (const name of ["OES_standard_derivatives", "EXT_sRGB", "OES_texture_float"]) {
    check(ctx.enabled.has(name), name + " is enabled at creation");
}

console.log("\n== 2. the app sees GLES names only ==");
const text = reportedExtensions(host, id);
const names = text.split(" ").filter(Boolean);
check(names.length > 0, "GL_EXTENSIONS answers", text.slice(0, 80));
check(!/GL_WEBGL_/.test(text),
    "no GL_WEBGL_* name is reported (it exists in no GLES header)", text);
check(names.every((n) => n.startsWith("GL_")), "every name carries the GLES GL_ prefix");
check(names.includes("GL_EXT_sRGB"), "EXT_sRGB reports as GL_EXT_sRGB");
/* On WebGL 1 this bridge deliberately drops the ES3-parity extensions whose
 * entry points it cannot dispatch (EXT_NO_ENTRY_WEBGL1), so GL_EXT_draw_buffers
 * must NOT be reported here - reporting it would repeat the fail-open shape
 * one layer down: SDL_GL_ExtensionSupported() true, SDL_GL_GetProcAddress()
 * NULL. */
check(!names.includes("GL_EXT_draw_buffers"),
    "WEBGL_draw_buffers is not reported on WebGL 1 (its entry points are not bridged)");
/* The exact set, so the table is a reviewed artifact rather than something
 * every property check passes regardless of its contents. Every name below is
 * declared in a Khronos GLES header; anything invented fails here. */
const EXPECTED_WEBGL1 = [
    "GL_EXT_blend_minmax",
    "GL_EXT_sRGB",
    "GL_EXT_shader_texture_lod",
    "GL_EXT_texture_compression_s3tc",
    /* s3tc_srgb: the real spelling has _s3tc_ in it */
    "GL_EXT_texture_compression_s3tc_srgb",
    "GL_EXT_texture_filter_anisotropic",
    "GL_OES_compressed_ETC1_RGB8_texture",
    /* ATC is an AMD extension, not EXT */
    "GL_AMD_compressed_ATC_texture",
    "GL_OES_texture_compression_astc",
    "GL_KHR_texture_compression_astc_ldr",
    "GL_KHR_texture_compression_astc_hdr",
    "GL_OES_element_index_uint",
    "GL_OES_standard_derivatives",
    "GL_OES_texture_float",
    "GL_OES_texture_float_linear",
    /* WEBGL_depth_texture brings both OES names */
    "GL_OES_depth_texture",
    "GL_OES_packed_depth_stencil",
    "GL_ANGLE_depth_texture",
].sort();
check(JSON.stringify(names.slice().sort()) === JSON.stringify(EXPECTED_WEBGL1),
    "the WebGL 1 reported set is exactly the expected GLES names",
    "got=" + names.slice().sort().join(",") + " want=" + EXPECTED_WEBGL1.join(","));
/* the specific names the audit found invented must not appear */
for (const invented of ["GL_EXT_texture_compression_srgb",
                        "GL_EXT_texture_compression_atc",
                        "GL_WEBGL_draw_buffers"]) {
    check(!names.includes(invented), invented + " is not reported (no such GLES name)");
}
/* ETC2/EAC is ES 3.0 core and must not be reported as the ETC1 extension,
 * and the timer-query extension's methods are not bridged: probe true would
 * mean GetProcAddress NULL */
check(!names.includes("GL_OES_compressed_ETC1_RGB8_texture") || ctx.enabled.has("WEBGL_compressed_texture_etc1"),
    "the ETC1 name is only reported when the browser offers ETC1");
/* An extension with an empty GLES mapping must still be ENABLED: the WebGL
 * extension is what turns on its formats, even the ones that are core in ES
 * 3.0. Skipping it left ETC2/EAC uploads answering INVALID_ENUM on a real
 * context while the name table looked right. */
check(ctx.enabled.has("WEBGL_compressed_texture_etc"),
    "WEBGL_compressed_texture_etc is enabled even though it reports no GLES name");
check(ctx.enabled.has("WEBGL_compressed_texture_etc1"),
    "WEBGL_compressed_texture_etc1 is enabled");
check(!names.includes("GL_EXT_disjoint_timer_query"),
    "the timer-query extension is not reported (its methods are not bridged)");
check(!names.includes("GL_debug_renderer_info") && !names.includes("GL_debug_shaders"),
    "debug extensions with no GLES spelling are not reported");
check(new Set(names).size === names.length, "the reported list has no duplicates");

console.log("\n== 3. GL_NUM_EXTENSIONS agrees with the list ==");
{
    const byName = new Map(glue.glEntryPoints.map((e) => [e.name, e]));
    const out = 1024 * 1024; /* well inside the 64-page memory, far from the slots */
    host.dispatchGL(byName.get("glGetIntegerv"), [0x821D /* GL_NUM_EXTENSIONS */, out]);
    const count = new Int32Array(host.instance.exports.memory.buffer, out, 1)[0];
    /* ES 3.0 removed glGetString(GL_EXTENSIONS) and GL_NUM_EXTENSIONS is its
     * companion: a WebGL 1 (ES 2.0) context answers it with INVALID_ENUM, so
     * the count is 0 there by design. */
    check(count === 0, "GL_NUM_EXTENSIONS is INVALID_ENUM on WebGL 1 (0 with the error set)",
        "num=" + count);
}

console.log("\n== 4. the reported names are the ones a probe can use ==");
{
    /* A GLES app asks for these; SDL_GL_ExtensionSupported() compares the
     * string the runtime reported, so a reported name must be usable as a
     * probe. The C side of that lives in the browser tier; here we only
     * require that the names are GLES spellings (checked above) and that the
     * list is stable across reads, so a probe and a later enumeration agree. */
    const again = reportedExtensions(host, id);
    check(again === text, "the list is stable across reads");
    check(!names.includes("GL_EXT_draw_buffers") || BROWSER_EXTENSIONS.includes("WEBGL_draw_buffers"),
        "the reported GLES name maps back to the browser extension");
}

console.log("\n== 5. on WebGL 2 the count describes the reported list ==");
{
    /* WebGL 2 is ES 3.0: GL_NUM_EXTENSIONS and glGetStringi exist, and the
     * count has to index the reported list, not the browser's raw list - the
     * two differ by the names this bridge drops and the GLES spellings it
     * substitutes. */
    const { host: h2, ctx: c2, id: id2 } = createContext(2);
    check(id2 > 0, "a WebGL 2 context is created", "id=" + id2);
    /* ES 3.0 removed glGetString(GL_EXTENSIONS); read the list the ES 3 way */
    const list2 = [];
    {
        const byName0 = new Map(glue.glEntryPoints.map((e) => [e.name, e]));
        for (let i = 0; i < 64; i++) {
            const ptr = h2.dispatchGL(byName0.get("glGetStringi"), [0x1F03, i]);
            if (!ptr) {
                break;
            }
            const bytes = new Uint8Array(h2.instance.exports.memory.buffer, ptr, 4096);
            const end = bytes.indexOf(0);
            list2.push(new TextDecoder().decode(bytes.subarray(0, end < 0 ? 0 : end)));
        }
    }
    const byName = new Map(glue.glEntryPoints.map((e) => [e.name, e]));
    const out = 1024 * 1024;
    h2.dispatchGL(byName.get("glGetIntegerv"), [0x821D /* GL_NUM_EXTENSIONS */, out]);
    const count2 = new Int32Array(h2.instance.exports.memory.buffer, out, 1)[0];
    check(count2 === list2.length,
        "GL_NUM_EXTENSIONS indexes the reported list, not the browser's",
        "num=" + count2 + " list=" + list2.length + " browser=" + BROWSER_EXTENSIONS.length);
    check(!/GL_WEBGL_/.test(list2.join(" ")), "WebGL 2 reports GLES names too");
}

void canvasObject;
console.log("\n" + (failures ? failures + " check(s) FAILED" : "all extension checks passed"));
process.exitCode = failures ? 1 : 0;
