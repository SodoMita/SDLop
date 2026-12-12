/*
  SDLop web runtime - the browser side of the wasm build.

  The library is a plain wasm32-wasi module: it needs no Emscripten glue and
  no C library on the host. This file provides everything the module imports:

    wasi_snapshot_preview1  the few WASI calls a single-threaded module makes
                            (stdout/stderr, clocks, randomness, exit)
    sdlop_web               canvas / DOM / WebGL context driving, i.e. what
                            src/video/web/sdlop_web_host.h declares
    gl                      every WebGL entry point in webgl_glue.mjs,
                            forwarded to the current rendering context

  and calls back into the module's exports (sdlop_web_entry, sdlop_web_frame
  and the sdlop_web_on_* input entry points).

  Usage:

      import { boot } from "./sdlop.mjs";
      await boot({ wasm: "test_web.wasm" });

  The import objects are built from the module's own import list, so a
  mismatch between the C side and this file can never silently rot: a missing
  handler throws at load time.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

import { glEntryPoints } from "./webgl_glue.mjs";
import { GLHandles, GLLifecycle, glClassOfObject } from "./gl_handles.mjs";
import { SDLopWebGPU } from "./webgpu.mjs";

/* SDL_SENSOR_ACCEL reports m/s^2 with the gravity part at exactly this
 * magnitude (SDL3's SDL_STANDARD_GRAVITY), whatever the device's idea of 1 g is
 * - SDL3's emscripten backend re-normalizes it the same way. */
const SDL_STANDARD_GRAVITY = 9.80665;

const WASI_ESUCCESS = 0;
const WASI_EBADF = 8;
const WASI_ENOSYS = 52;
const WASI_ENOTSUP = 58;
const WASI_ESPIPE = 70;

const GL_BYTE = 0x1400, GL_UNSIGNED_BYTE = 0x1401, GL_SHORT = 0x1402;
const GL_UNSIGNED_SHORT = 0x1403, GL_INT = 0x1404, GL_UNSIGNED_INT = 0x1405;
const GL_FLOAT = 0x1406;
const GL_RED = 0x1903, GL_RG = 0x8227, GL_RGB = 0x1907, GL_RGBA = 0x1908, GL_ALPHA = 0x1906;
const GL_RED_INTEGER = 0x8D94, GL_RG_INTEGER = 0x8228, GL_RGB_INTEGER = 0x8D98, GL_RGBA_INTEGER = 0x8D99;
const GL_LUMINANCE = 0x1909, GL_LUMINANCE_ALPHA = 0x190A;
const GL_DEPTH_COMPONENT = 0x1902, GL_DEPTH_STENCIL = 0x84F9;
const GL_VERSION = 0x1F02, GL_EXTENSIONS = 0x1F03, GL_SHADING_LANGUAGE_VERSION = 0x8B8C;
const GL_UNSIGNED_SHORT_5_6_5 = 0x8363, GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033;
const GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034;
const GL_UNSIGNED_INT_24_8 = 0x84FA, GL_UNSIGNED_INT_2_10_10_10_REV = 0x8368;
const GL_UNSIGNED_INT_10F_11F_11F_REV = 0x8C3B, GL_UNSIGNED_INT_5_9_9_9_REV = 0x8C3E;
const GL_FLOAT_32_UNSIGNED_INT_24_8_REV = 0x8DAD;
const GL_HALF_FLOAT = 0x140B;
/* 4-byte *signed* packed type: a Uint32Array is the wrong view class for it
 * (WebGL checks the array class, not only the element width) */
const GL_INT_2_10_10_10_REV = 0x8D9F;
const GL_PACK_ROW_LENGTH = 0x0D02, GL_PACK_SKIP_ROWS = 0x0D03, GL_PACK_SKIP_PIXELS = 0x0D04;
const GL_PACK_ALIGNMENT = 0x0D05;
const GL_UNPACK_ROW_LENGTH = 0x0CF2, GL_UNPACK_SKIP_ROWS = 0x0CF3, GL_UNPACK_SKIP_PIXELS = 0x0CF4;
const GL_UNPACK_ALIGNMENT = 0x0CF5, GL_UNPACK_SKIP_IMAGES = 0x806D, GL_UNPACK_IMAGE_HEIGHT = 0x806E;
const GL_INVALID_ENUM = 0x0500, GL_INVALID_VALUE = 0x0501, GL_INVALID_OPERATION = 0x0502;
const GL_NUM_EXTENSIONS = 0x821D;

/* GLES entry points whose WebGL method is named differently. Deriving the
 * method from the C name (drop "gl", lowercase the next letter) gets these
 * wrong: glClearDepthf would look for ctx.clearDepthf, which does not exist, so
 * the call would be a warned no-op and the app would keep the default depth
 * state. glGetString is special for a different reason (see dispatchGLInner).
 */
const GL_METHOD_ALIASES = {
    glClearDepthf: "clearDepth",
    glDepthRangef: "depthRange",
};
/* WebGL extension names and the GLES names an app probes instead. The
 * browser's name is the only string getExtension() accepts; the GLES name
 * is the only string SDL_GL_ExtensionSupported() can answer for, because
 * SDL compares probe strings exactly. So reporting translates forward
 * (browser -> GLES) and probing translates back (GLES -> browser). Names
 * with no GLES spelling are not reported at all - GL_WEBGL_* exists in no
 * GLES header, so feeding it to an app was an answer to a question no GLES
 * program asks. */
const EXT_GLES_NAMES = {
    WEBGL_draw_buffers: ["EXT_draw_buffers"],
    WEBGL_compressed_texture_s3tc: ["EXT_texture_compression_s3tc"],
    WEBGL_compressed_texture_s3tc_srgb: ["EXT_texture_compression_s3tc_srgb"],
    /* ETC2/EAC is core in ES 3.0 and has no extension name of its own.
     * Reporting OES_compressed_ETC1_RGB8_texture for it would claim the
     * ETC1 token (GL_ETC1_RGB8_OES 0x8D64) that this extension does not
     * provide, so nothing is reported for it. */
    WEBGL_compressed_texture_etc: [],
    WEBGL_compressed_texture_etc1: ["OES_compressed_ETC1_RGB8_texture"],
    WEBGL_compressed_texture_atc: ["AMD_compressed_ATC_texture"],
    WEBGL_compressed_texture_astc: ["OES_texture_compression_astc",
                                     "KHR_texture_compression_astc_ldr",
                                     "KHR_texture_compression_astc_hdr"],
    WEBGL_compressed_texture_pvrtc: ["IMG_texture_compression_pvrtc"],
    /* WEBGL_depth_texture brings the depth formats and the packed
     * depth-stencil ones; the ES 2.0 spellings are OES, and ANGLE keeps
     * its own. All three are declared in gl2ext.h. */
    WEBGL_depth_texture: ["OES_depth_texture", "OES_packed_depth_stencil",
                          "ANGLE_depth_texture"],
    /* WebGL 1's render-to-float-extension is named WEBGL_color_buffer_float
     * and has no GLES name of its own; the GLES spelling EXT_color_buffer_float
     * is the WebGL *2* name for a different (core ES 3.0) feature, so on a
     * WebGL 1 context reporting it would advertise ES 3.0 capability the
     * context does not have. Only map it when the context is WebGL 2. */
    WEBGL_color_buffer_float: ["EXT_color_buffer_float"],
    WEBGL_color_buffer_half_float: ["EXT_color_buffer_half_float"],
    WEBGL_blend_equation_advanced_coherent: ["KHR_blend_equation_advanced_coherent"],
    WEBGL_blend_func_extended: ["EXT_blend_func_extended"],
    WEBGL_clip_cull_distance: ["EXT_clip_cull_distance"],
    WEBGL_render_shared_exponent: ["QCOM_render_shared_exponent"],
    WEBGL_stencil_texturing: ["ANGLE_stencil_texturing"],
    /* no GLES spelling exists for these (method-only or debug extensions) */
    WEBGL_debug_shaders: [],
    WEBGL_lose_context: [],
    WEBGL_debug_renderer_info: [],
};
/* These expose their API as methods on the extension object; this bridge
 * dispatches core methods only, so "supported" for them would mean
 * SDL_GL_ExtensionSupported() answers true and SDL_GL_GetProcAddress()
 * answers NULL - the fail-open shape the name registry removed, one
 * layer up. Not advertised. */
const EXT_NO_ENTRY = new Set([
    "EXT_clip_control", "EXT_polygon_offset_clamp", "OES_draw_buffers_indexed",
    "OVR_multiview2", "WEBGL_multi_draw", "WEBGL_polygon_mode",
    "WEBGL_provoking_vertex", "WEBGL_shader_pixel_local_storage",
    "WEBGL_debug_shaders", "WEBGL_lose_context",
    "WEBGL_draw_instanced_base_vertex_base_instance",
    "WEBGL_multi_draw_instanced_base_vertex_base_instance",
    /* the timer-query entry points (glQueryCounterEXT,
     * glGetQueryObjectui64vEXT, ...) are on the extension object and are not
     * bridged; core glBeginQuery still accepts TIME_ELAPSED behind this
     * extension, but that is a core call, not a reason to advertise a
     * GL_EXT_disjoint_timer_query whose functions answer NULL */
    "EXT_disjoint_timer_query", "EXT_disjoint_timer_query_webgl2",
]);
/* ...and on WebGL 1 even the core-named providers are unreachable: those
 * entry points are gated to WebGL 2 (fail-closed, deliberately) and no
 * suffixed spelling (glBindVertexArrayOES, glDrawArraysInstancedANGLE) is
 * bridged. Emscripten rewrites to the extension object's methods; this
 * bridge does not, so it must not claim them. */
const EXT_NO_ENTRY_WEBGL1 = new Set([
    "ANGLE_instanced_arrays", "OES_vertex_array_object", "WEBGL_draw_buffers",
    "EXT_disjoint_timer_query",
]);
/* What to report to the app (GLES spellings) and what to enable on the
 * context (browser names), given the context's supported list. */
/* Names that are only a valid GLES name on a WebGL 2 context: on WebGL 1 the
 * same WebGL extension means a WebGL-1-only feature whose GLES spelling does
 * not exist, so it is not reported there. */
const EXT_WEBGL2_ONLY = new Set(["EXT_color_buffer_float"]);

const extensionReport = (browserList, major) => {
    const reported = [];
    const enable = [];
    const seen = new Set();
    for (const browser of browserList) {
        if (EXT_NO_ENTRY.has(browser)) continue;
        if (major < 2 && EXT_NO_ENTRY_WEBGL1.has(browser)) continue;
        let gles;
        if (Object.prototype.hasOwnProperty.call(EXT_GLES_NAMES, browser)) {
            gles = EXT_GLES_NAMES[browser];
        } else if (browser.startsWith("WEBGL_")) {
            continue; /* a WEBGL_ name with no known GLES spelling */
        } else {
            gles = [browser.replace(/^GL_/, "")];
        }
        /* an explicitly empty mapping (WEBGL_compressed_texture_etc) means
         * "enable it, report no GLES name": the WebGL extension still has an
         * effect - it is what turns on the compressed-format uploads, even for
         * formats that are core in ES 3.0 - it just does not correspond to a
         * GLES extension name an app could probe. Skipping it here left the
         * formats unavailable and made glTexImage2D answer INVALID_ENUM. */
        const hadNames = gles.length > 0;
        if (major < 2) {
            gles = gles.filter((name) => !EXT_WEBGL2_ONLY.has(name));
        }
        /* a version filter emptied it: nothing to enable and nothing to report */
        if (hadNames && !gles.length) continue;
        enable.push(browser);
        for (const name of gles) {
            const reportedName = "GL_" + name;
            if (!seen.has(reportedName)) {
                seen.add(reportedName);
                reported.push(reportedName);
            }
        }
    }
    return { reported, enable };
};
/* probing a reported GLES name enables the browser extension it stands
 * for (identity unless remapped above) */
let extBrowserForGles = null;
const browserExtensionFor = (glesName) => {
    if (!extBrowserForGles) {
        extBrowserForGles = new Map();
        for (const browser of Object.keys(EXT_GLES_NAMES)) {
            for (const name of EXT_GLES_NAMES[browser]) {
                if (!extBrowserForGles.has(name)) extBrowserForGles.set(name, browser);
            }
        }
    }
    return extBrowserForGles.get(glesName) || glesName;
};
/* Every marshalling kind the generated glue can name (tools/gen_webgl.py reads
 * the same list; webgl_api.def documents each one). A kind that is missing
 * here, or one the dispatcher forgot a case for, used to reach the `default:`
 * arm and become a silent no-op - a GL call that reports success and does
 * nothing. Both are hard errors at load time instead. */
export const GL_DISPATCH_KINDS = Object.freeze([
    /* scalar calls, strings, object creation and naming */
    "plain", "plainstr", "norm", "create", "location", "gen", "deleten",
    "shadersource", "getstring", "getstringi", "transformfeedbackvaryings",
    /* state and parameter queries */
    "intparam", "floatparam", "boolparam", "intparami", "getobjiv",
    "getbufferiv", "getbufferparam64", "getrenderbufiv", "getfbattachiv",
    "getprecision", "getattribfv", "getattribiv", "getattribi", "getattribptr",
    "getqueryiv", "getqueryobject", "getsynciv", "getint64", "getint64i",
    "gettexparam", "getsamplerparam", "getuniform", "getinternalformat",
    "getblockparam", "getblockname", "getuniformindices", "getactiveuniforms",
    "getactiveinfo", "getlog", "getsource", "getattached", "getbufferptr",
    /* buffers and transfers */
    "bufferdata", "buffersubdata", "copybuffersubdata", "getbuffersubdata",
    "mapbuffer", "flushmapped", "unmapbuffer", "enumarray", "enumarrayrect",
    "readpixels", "teximage2d", "texsubimage2d", "teximage3d", "texsubimage3d",
    "cteximage2d", "ctexsubimage2d", "cteximage3d", "ctexsubimage3d",
    /* draws, uniforms, sync */
    "drawelements", "drawrangeelements", "drawelementsinstanced",
    "uniformclear", "uniformv", "uniformm", "attribv",
    "texparam", "samplerparam",
    "fencesync", "clientwaitsync", "waitsync",
]);

/* The glue is generated code checked in at build time; a stale glue file next
 * to a newer dispatcher (or the other way round) is the kind of mismatch that
 * shows up as one API call silently doing nothing. Refuse to load instead. */
{
    const known = new Set(GL_DISPATCH_KINDS);
    const unknown = glEntryPoints
        .filter((entry) => !known.has(String(entry.kind).split(":", 1)[0]))
        .map((entry) => entry.name + " (" + entry.kind + ")");
    if (unknown.length) {
        throw new Error("sdlop: webgl_glue.mjs names marshalling kinds this " +
            "runtime does not implement: " + unknown.join(", ") +
            " - regenerate it with tools/gen_webgl.py");
    }
}



/* bytes per pixel of a GL/texture format + type pair (0 = unknown) */
function pixelSize(format, type) {
    /* Packed pixel types have a fixed transfer width independent of the
     * component count in the format. */
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        return 2;
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8:
    case GL_INT_2_10_10_10_REV:
        return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
        return 8;
    default:
        break;
    }
    let components;
    switch (format) {
    case GL_RGBA:
    case GL_RGBA_INTEGER:
        components = 4;
        break;
    case GL_RGB:
    case GL_RGB_INTEGER:
        components = 3;
        break;
    case GL_RG:
    case GL_RG_INTEGER:
    case GL_LUMINANCE_ALPHA:
        components = 2;
        break;
    case GL_RED:
    case GL_RED_INTEGER:
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_DEPTH_COMPONENT:
        components = 1;
        break;
    default:
        return 0;
    }
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return components;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT:
        return components * 2;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:
        return components * 4;
    default:
        return 0;
    }
}

/* Bytes a pixel transfer occupies in wasm memory, including skipped pixels and
 * rows, row-length padding, and (for 3D uploads) skipped images/image-height
 * padding. The WebGL pixelStore state is still applied by the context; this
 * computes how much source/destination memory must be exposed to that call. */
function asBigInt(value) {
    if (typeof value === "bigint") return value;
    const number = Number(value);
    return Number.isFinite(number) ? BigInt(Math.trunc(number)) : 0n;
}

function pixelTransferSize(width, height, depth, pixelBytes, layout, is3D = false) {
    if (width <= 0 || height <= 0 || depth <= 0 || pixelBytes <= 0) {
        return 0;
    }
    const align = layout.alignment > 0 ? layout.alignment : 1;
    /* Keep the view large enough even when rowLength < width: WebGL will
     * report the invalid state, but the marshaller must not under-size first. */
    const rowLength = layout.rowLength > 0 ? Math.max(width, layout.rowLength) : width;
    const rowStride = Math.ceil(rowLength * pixelBytes / align) * align;
    const imageHeight = is3D && layout.imageHeight > 0 ? Math.max(height, layout.imageHeight) : height;
    const imageStride = rowStride * imageHeight;
    const skipImages = is3D ? layout.skipImages : 0;
    /* Only expose bytes through the final pixel, not padding after the last
     * row/image. Over-allocating is observable for typed-array views near the
     * end of wasm memory and can throw instead of letting WebGL report the
     * undersized transfer as a GL error. */
    return skipImages * imageStride + layout.skipRows * rowStride + layout.skipPixels * pixelBytes +
        (depth - 1) * imageStride + (height - 1) * rowStride + width * pixelBytes;
}

/* The view GL wants for a pixel transfer of `type`. WebGL checks the array
 * class, not just the bytes: a GL_UNSIGNED_SHORT_5_6_5 upload has to be a
 * Uint16Array, and handing over a Uint8Array view of the same memory is
 * rejected with GL_INVALID_OPERATION even though the bytes are right. */
function pixelViewClass(type) {
    switch (type) {
    case GL_BYTE:
        return "i8";
    case GL_SHORT:
        return "i16";
    case GL_INT:
        return "i32";
    case GL_UNSIGNED_SHORT:
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
    case GL_HALF_FLOAT:
        return "u16";
    case GL_UNSIGNED_INT:
    case GL_UNSIGNED_INT_24_8:
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
    case GL_INT_2_10_10_10_REV:
        return "i32";
    case GL_FLOAT:
        return "f32";
    default:
        return "u8";
    }
}

/* Byte length -> element count for that view, or an error the dispatcher
 * turns into a named failure when the pointer cannot be viewed that way. */
function pixelViewCount(kind, bytes) {
    const unit = kind.endsWith("8") ? 1 : kind.endsWith("16") ? 2 : 4;
    if (bytes % unit !== 0) {
        throw new Error(`pixel transfer of ${bytes} bytes is not a whole number of ${kind} elements`);
    }
    return bytes / unit;
}

export class SDLopExit extends Error {
    constructor(code) {
        super(`SDLop exited with code ${code}`);
        this.code = code;
    }
}

/* ------------------------------------------------------------------ */
/* memory helpers                                                      */
/* ------------------------------------------------------------------ */

/* Views over the module's linear memory.
 *
 * Every function here is total: a pointer or a length the C side made up (a
 * buffer it never allocated, a count that overflowed, a string that is not
 * there) has to come back as an empty or clamped view, never as a JavaScript
 * RangeError. A GL call that throws out of the wasm import kills the module -
 * the page - and GL's own contract for a bad pointer is a GL error, which
 * WebGL can only report if it is handed something it can look at. So an
 * out-of-range request is clamped to what the memory really has, and the call
 * that made it reports the size mismatch itself (a transfer into a zero-length
 * view is a GL_INVALID_OPERATION), or is a no-op where GL says so.
 */
class Memory {
    constructor(getMemory) {
        this.getMemory = getMemory;
        this._buffer = null;
        this._u8 = null;
        this.decoder = new TextDecoder("utf-8");
        this.encoder = new TextEncoder();
        /* how far string() will look for a terminator: a GL string is short, a
         * missing terminator must not cost a full scan of the heap */
        this.maxStringLength = 64 * 1024;
    }

    refresh() {
        const buffer = this.getMemory().buffer;
        /* A shared buffer keeps its identity when the memory grows (only its
         * byteLength changes), so identity alone is not enough on a threaded
         * build: a view made before the growth would silently stay short. */
        if (buffer !== this._buffer || this._u8.length !== buffer.byteLength) {
            this._buffer = buffer;
            this._u8 = new Uint8Array(buffer);
        }
    }

    get u8() {
        this.refresh();
        return this._u8;
    }

    /* A typed-array view of `count` elements at `ptr`, clamped to the memory
     * and aligned down so the constructor cannot throw. wasm i32 pointer
     * arguments arrive signed at the JS boundary (bit 31 set -> negative),
     * so normalize with >>> 0 before clamping. Lengths/counts stay signed. */
    view(Kind, ptr, count) {
        this.refresh();
        const length = this._buffer.byteLength;
        const unit = Kind.BYTES_PER_ELEMENT;
        let start = Number(ptr) >>> 0;
        let elements = Number(count);
        elements = Number.isFinite(elements) ? Math.trunc(elements) : 0;
        start = Math.min(start, length);
        const room = Math.floor((length - start) / unit);
        elements = Math.min(Math.max(0, elements), room);
        if (start % unit !== 0) {
            /* an unaligned pointer: the caller gets the elements that do fit
             * from the aligned address below it */
            start -= start % unit;
        }
        try {
            return new Kind(this._buffer, start, elements);
        } catch (error) {
            return new Kind(0);
        }
    }

    bytes(ptr, len) {
        return this.view(Uint8Array, ptr, len);
    }

    /* The view a pixel transfer of `bytes` bytes needs for a GL type: GL
     * rejects a Uint8Array where it expects a Uint16Array (RGB565) and so on. */
    pixels(ptr, bytes, type) {
        this.refresh();
        const kind = pixelViewClass(type);
        const Kind = kind === "i8" ? Int8Array : kind === "i16" ? Int16Array :
            kind === "u16" ? Uint16Array : kind === "i32" ? Int32Array :
                kind === "u32" ? Uint32Array : kind === "f32" ? Float32Array : Uint8Array;
        const size = Kind.BYTES_PER_ELEMENT;
        const length = this._buffer.byteLength;
        let start = Number(ptr);
        start = Number.isFinite(start) ? Math.trunc(start) : 0;
        let requested = Number(bytes);
        requested = Number.isFinite(requested) ? Math.max(0, Math.trunc(requested)) : 0;
        /* A pointer that is not in wasm memory (negative, or past the end)
         * must not become a view of *some* memory: the empty view lets WebGL
         * report the undersized transfer as a GL error, while clamping a
         * negative pointer to 0 would upload whatever happens to be at the
         * bottom of the heap and report success. */
        if (start < 0 || start >= length) {
            return new Kind(0);
        }
        /* Only whole elements can be viewed; the transfer is rejected by WebGL
         * if the size mismatch matters. */
        start = Math.min(start, length);
        const available = length - start;
        let count = Math.min(Math.floor(requested / size), Math.floor(available / size));
        if (start % size !== 0) {
            /* WebGL rejects an unaligned client pointer as a GL error itself;
             * handing it an empty view is safe and cannot throw here. */
            return new Kind(0);
        }
        try {
            return new Kind(this._buffer, start, Math.max(0, count));
        } catch (error) {
            return new Kind(0);
        }
    }

    u32(ptr, count = 1) {
        return this.view(Uint32Array, ptr, count);
    }

    i32(ptr, count = 1) {
        return this.view(Int32Array, ptr, count);
    }

    f32(ptr, count = 1) {
        return this.view(Float32Array, ptr, count);
    }

    u16(ptr, count = 1) {
        return this.view(Uint16Array, ptr, count);
    }

    i16(ptr, count = 1) {
        return this.view(Int16Array, ptr, count);
    }

    i64view(ptr, count = 1) {
        return this.view(BigInt64Array, ptr, count);
    }

    u64view(ptr, count = 1) {
        return this.view(BigUint64Array, ptr, count);
    }

    /* A C string, or "" when the pointer does not address one. The scan is
     * bounded (maxStringLength) so a missing terminator cannot lock the page. */
    string(ptr) {
        if (!ptr) {
            return "";
        }
        const mem = this.u8;
        let start = Number(ptr);
        start = Number.isFinite(start) ? Math.trunc(start) : 0;
        if (start < 0 || start >= mem.length) {
            return "";
        }
        let end = start;
        const limit = Math.min(mem.length, start + this.maxStringLength);
        while (end < limit && mem[end] !== 0) {
            end++;
        }
        return this.decode(mem.subarray(start, end));
    }

    /* TextDecoder.decode() refuses views backed by a SharedArrayBuffer
     * ("The provided ArrayBufferView value must not be shared") - and the
     * threaded build's memory IS one. Copy first; the threadless build never
     * takes the branch. */
    decode(bytes) {
        if (typeof SharedArrayBuffer !== "undefined" &&
            bytes.buffer instanceof SharedArrayBuffer) {
            return this.decoder.decode(new Uint8Array(bytes));
        }
        return this.decoder.decode(bytes);
    }

    u64(ptr, value) {
        this.refresh();
        const view = this.view(BigUint64Array, ptr, 1);
        if (view.length) {
            view[0] = BigInt(value);
        }
    }

    /* Copy `text` into wasm memory at `ptr`, at most `max` bytes including the
     * terminator, and never past the end of memory. Returns the byte count
     * written (without the terminator). */
    writeString(ptr, text, max) {
        const mem = this.u8;
        let start = Number(ptr);
        start = Number.isFinite(start) ? Math.trunc(start) : 0;
        if (start < 0 || start >= mem.length) {
            return 0;
        }
        const encoded = this.encoder.encode(text);
        let room = Number(max);
        room = Number.isFinite(room) ? Math.max(0, Math.trunc(room)) : 0;
        room = Math.min(room, mem.length - start);
        if (room === 0) {
            return 0;
        }
        const n = Math.min(encoded.length, room - 1);
        mem.set(encoded.subarray(0, n), start);
        mem[start + n] = 0;
        return n;
    }
}

export { Memory };

/* ------------------------------------------------------------------ */
/* the host runtime                                                    */
/* ------------------------------------------------------------------ */

export class SDLopHost {
    constructor(options = {}) {
        this.options = options;
        this.instance = null;
        this.memory = null;
        this.log = [];
        this.logPartial = "";
        this.exitCode = null;
        this.ready = false;
        this.frames = 0;
        this.frameActive = false;
        this.frameScheduled = false;

        /* sensors: which SDL_SENSOR_* kinds a C sensor is open for, so the
         * deviceMotion listener only runs while somebody is listening. The
         * values are the SDL_SensorType numbers (1 accelerometer, 2 gyroscope),
         * which is what the host ABI carries. */
        this.sensorWatches = new Set();
        this.sensorListener = null;
        /* "granted" / "denied" once the platform has decided for good, null
         * while undecided; the error text of a refused attempt is kept apart,
         * because "asked too early" is not a verdict */
        this.motionPermissionState = null;
        this.motionPermissionError = null;
        this.motionPermissionPromise = null;
        /* one-shot gesture listeners armed while the permission is still
         * undecided: see armMotionPermissionRetry() */
        this.motionRetryListeners = null;

        this.canvases = new Map(); /* handle -> { canvas, listening, locked } */
        this.nextCanvas = 0;
        this.contexts = new Map(); /* handle -> { ctx, canvas, handles } */
        this.nextContext = 0;
        this.currentContext = 0;
        this.webgpu = new SDLopWebGPU(this);

        /* JSPI: WebAssembly.Suspending/promising let an import suspend the wasm
         * stack, so SDL_Delay() can yield to the browser instead of spinning
         * (a classic blocking main() then behaves like on the desktop). Opt out
         * with { jspi: false } (or ?jspi=0 in the test shell); without the API
         * the sleep import spins and nothing else changes. */
        const jspiApi = typeof WebAssembly === "object" &&
            typeof WebAssembly.Suspending === "function" &&
            typeof WebAssembly.promising === "function";
        this.jspi = jspiApi && options.jspi !== false;
        this.jspiRequested = options.jspi === true;
        /* promisingDepth counts live WebAssembly.promising calls (the entry
         * point, a frame, _initialize - one of them may be suspended while
         * another runs); plainDepth counts the calls on the other stacks (DOM
         * handlers, the scratch arena, GL names). A sleep may only suspend when
         * the second is zero and the first is not - see canSuspend(). */
        this.promisingDepth = 0;
        this.plainDepth = 0;
        this.promisingExports = new Map();
        this.framePending = false;
        this.frameAgain = false;

        /* threads (opt-in, -DSDLOP_WEB_THREADS=ON): a module that imports
         * sdlop_host_thread_spawn is threaded. The host then imports memory,
         * snapshots TLS right after instantiation, assigns ids, and spawns
         * workers through web/sdlop_thread_worker.mjs. Design and measured
         * limits: docs/web-threads-design.md, docs/web-threads-feasibility.md. */
        this.threaded = false;
        this.sharedMemory = null;   /* the one WebAssembly.Memory, imported by
                                     * main and every worker */
        this.wasmBytes = null;      /* set by loadSDLop: what workers compile */
        this.moduleMaxBytes = 0;    /* memory ceiling: stacks/TLS live at the
                                     * top of linear memory */
        this.tlsImage = null;       /* pristine snapshot of the TLS segment */
        this.nextThreadId = 1;      /* 1 = this instance; workers get 2, 3, ... */
        this.nodeWorkerThreads = null; /* preload of node:worker_threads */
        this._futexView = null;
        /* Node's main thread may block in Atomics.wait; a browser page may
         * not (Phase 0). The worker script never constructs an SDLopHost. */
        this.nodeRuntime = typeof process === "object" && process !== null &&
            typeof process.versions === "object" && process.versions !== null &&
            !!process.versions.node && typeof window === "undefined";

        this._onExit = null;
        this._onLog = null;
        this._done = new Promise((resolve) => {
            this._resolveDone = resolve;
        });
    }

    /* ---------- sleeping ---------- */

    /* The no-JSPI sleep: block this thread, which is the page - what this
     * driver always did, now in the runtime because the C side calls the
     * import either way. */
    spin(ns) {
        const ms = Number(ns) / 1e6;
        if (!(ms > 0)) {
            return;
        }
        const clock = () => (typeof performance !== "undefined" ? performance.now() : Date.now());
        const end = clock() + ms;
        while (clock() < end) {
            /* spin */
        }
    }

    /* May the stack C is running on suspend? Only inside one of the runtime's
     * promising calls, and never from a plain one: a plain stack cannot suspend
     * at all (the engine would trap), and on the DOM path it also must not - a
     * handler runs SDL_PushEvent(), and an event whose watcher was left
     * suspended would be overtaken by the next one.
     *
     * plainDepth is the answer to "is the stack that is running now a plain
     * one", and it is raised by every call the host makes into the module that
     * is not one of PROMISING_EXPORTS (see callPlain()), so a promising call
     * that is merely suspended elsewhere cannot make this say yes. */
    canSuspend() {
        return this.jspi && this.promisingDepth > 0 && this.plainDepth === 0 ? 1 : 0;
    }

    /* Called through WebAssembly.Suspending when JSPI is on: returning a promise
     * suspends the wasm stack, so the delay really is a timer. It lasts at least
     * ns: setTimeout() takes whole milliseconds (so a fractional delay can fire
     * early) and a timer may fire a hair before the clock says the time is up,
     * so re-arm until the clock agrees - SDLOP_SLEEP_UNTIL_NS promises "on or
     * after", and the desktop implementation loops the same way. */
    sleepSuspending(ns) {
        if (!this.jspi) {
            /* unreachable (canSuspend() is false without JSPI): a promise here
             * would lose the sleep instead of taking it */
            this.spin(ns);
            return Promise.resolve();
        }
        const clock = () => (typeof performance !== "undefined" ? performance.now() : Date.now());
        const deadline = clock() + Number(ns) / 1e6;
        return (async () => {
            for (;;) {
                const left = deadline - clock();
                if (!(left > 0)) {
                    return;
                }
                await new Promise((resolve) => setTimeout(resolve, left));
            }
        })();
    }

    /* A promise for a promising call, with a synchronous throw turned into a
     * rejection (JSPI suspends on that promise, so it must always exist). The
     * count stays up until it settles, including while it is suspended. */
    invokePromising(call, ...args) {
        /* the count has to be up before the call: the module asks
         * sdlop_host_can_suspend() from inside it, starting with the very first
         * sleep */
        this.promisingDepth++;
        let promise;
        try {
            promise = Promise.resolve(call(...args));
        } catch (error) {
            promise = Promise.reject(error);
        }
        const settle = () => {
            this.promisingDepth--;
        };
        promise.then(settle, settle);
        return promise;
    }

    /* Wrap a module export once: with JSPI the entry points must be called
     * through WebAssembly.promising, or a sleep inside them throws SuspendError.
     * The wrapper is cached - a new one per animation frame would be waste. */
    promisingExport(name) {
        if (this.promisingExports.has(name)) {
            return this.promisingExports.get(name);
        }
        const fn = this.instance && this.instance.exports[name];
        const wrapped = typeof fn === "function" ? WebAssembly.promising(fn) : null;
        this.promisingExports.set(name, wrapped);
        return wrapped;
    }

    /* One plain call into the module: a DOM handler, a scratch-arena lookup, a
     * GL name. While one is on the stack canSuspend() answers no, so a sleep
     * inside it spins - which the stack requires (it cannot suspend) and the DOM
     * path requires for order (the handler is pushing events, and the next one
     * must not jump the queue). */
    callPlain(fn, args) {
        this.plainDepth++;
        try {
            return fn(...args);
        } finally {
            this.plainDepth--;
        }
    }

    /* The module's exports as the host calls them: PROMISING_EXPORTS are absent
     * (promisingExport() owns those), every other function is wrapped in
     * callPlain(). Built once at load(), so "every plain call is counted" does
     * not depend on remembering to say so at each call site - there is no other
     * way to reach an export. */
    makeExportView() {
        const raw = this.instance.exports;
        const view = { memory: raw.memory };
        for (const name of Object.keys(raw)) {
            const fn = raw[name];
            if (typeof fn !== "function" || PROMISING_EXPORTS.has(name)) {
                continue;
            }
            view[name] = (...args) => this.callPlain(fn, args);
        }
        return view;
    }

    /* Call a DOM handler (sdlop_web_on_key and friends). These stay plain,
     * synchronous calls: the handler pushes events, and SDL_PushEvent() runs the
     * app's watchers, so a handler whose watch sleeps must not be left suspended
     * - the next event would be queued in front of it (a press whose debounce
     * sleeps, then its release: the app would see the release first and its key
     * state would be stuck). Deep inside, canSuspend() answers "no" and the sleep
     * spins instead, which is what the desktop does to the pushing thread; the
     * event is queued, in order, when the handler returns. */
    callHandler(name, ...args) {
        const fn = this.exports && this.exports[name];
        if (typeof fn !== "function") {
            return undefined;
        }
        try {
            return fn(...args);
        } catch (error) {
            /* a handler may call SDL_ExitProcess(): that is an exit, not a
             * runtime error */
            if (error instanceof SDLopExit) {
                this.finish(error.code);
            } else {
                this.fail(error);
            }
            return undefined;
        }
    }

    /* ---------- output ---------- */

    emit(text) {
        const parts = (this.logPartial + text).split("\n");
        this.logPartial = parts.pop();
        for (const line of parts) {
            this.log.push(line);
            if (typeof this._onLog === "function") {
                this._onLog(line);
            } else if (typeof console !== "undefined") {
                console.log(line);
            }
        }
    }

    /* Print whatever is still buffered (a trailing line without a newline).
     * Called when the application finishes. */
    flushLog() {
        if (!this.logPartial) {
            return;
        }
        const line = this.logPartial;
        this.logPartial = "";
        this.log.push(line);
        if (typeof this._onLog === "function") {
            this._onLog(line);
        } else if (typeof console !== "undefined") {
            console.log(line);
        }
    }

    /* ---------- wasi ---------- */

    makeWasi() {
        const host = this;
        const mem = () => host.memory;
        const iovs = (ptr, count) => {
            const out = [];
            const view = mem().u32(ptr, count * 2);
            for (let i = 0; i < count; i++) {
                out.push([view[i * 2], view[i * 2 + 1]]);
            }
            return out;
        };
        const stdout = (fd, text) => {
            if (fd === 2 && typeof console !== "undefined" && typeof host._onLog !== "function") {
                console.error(text);
            }
            host.emit(text);
        };
        return {
            args_sizes_get(argcPtr, sizePtr) {
                mem().u32(argcPtr)[0] = 1;
                mem().u32(sizePtr)[0] = 5; /* "app\0" */
                return WASI_ESUCCESS;
            },
            args_get(argvPtr, bufPtr) {
                mem().u32(argvPtr)[0] = bufPtr;
                host.memory.writeString(bufPtr, "app", 5);
                return WASI_ESUCCESS;
            },
            environ_sizes_get(countPtr, sizePtr) {
                mem().u32(countPtr)[0] = 0;
                mem().u32(sizePtr)[0] = 0;
                return WASI_ESUCCESS;
            },
            environ_get() {
                return WASI_ESUCCESS;
            },
            clock_res_get(clockId, resPtr) {
                host.memory.u64(resPtr, 1000);
                return WASI_ESUCCESS;
            },
            clock_time_get(clockId, precision, timePtr) {
                const now = clockId === 0
                    ? Date.now() * 1e6
                    : (globalThis.performance ? performance.now() : Date.now()) * 1e6;
                host.memory.u64(timePtr, Math.round(now));
                return WASI_ESUCCESS;
            },
            random_get(ptr, len) {
                const bytes = host.memory.bytes(ptr, len);
                const cryptoObj = globalThis.crypto;
                if (cryptoObj && typeof cryptoObj.getRandomValues === "function") {
                    for (let i = 0; i < len; i += 65536) {
                        cryptoObj.getRandomValues(bytes.subarray(i, Math.min(i + 65536, len)));
                    }
                } else {
                    for (let i = 0; i < len; i++) {
                        bytes[i] = (Math.random() * 256) | 0;
                    }
                }
                return WASI_ESUCCESS;
            },
            fd_write(fd, iovsPtr, iovsLen, nwrittenPtr) {
                let written = 0;
                for (const [ptr, len] of iovs(iovsPtr, iovsLen)) {
                    stdout(fd, host.memory.decode(host.memory.bytes(ptr, len)));
                    written += len;
                }
                mem().u32(nwrittenPtr)[0] = written;
                return WASI_ESUCCESS;
            },
            fd_read(fd, iovsPtr, iovsLen, nreadPtr) {
                mem().u32(nreadPtr)[0] = 0; /* stdin is always at EOF */
                return WASI_ESUCCESS;
            },
            fd_close() {
                return WASI_ESUCCESS;
            },
            fd_seek(fd, offset, whence, outPtr) {
                /* WASM passes the i64 offset as ONE BigInt argument, so the
                 * signature is (fd, offset: i64, whence: i32, outPtr: i32).
                 * Nothing here is a file: stdin/stdout/stderr are character
                 * devices, so the honest answer is ESPIPE - seeking a
                 * character device. (The old five-argument version took the
                 * offset halves, got `undefined` for outPtr and cheerfully
                 * wrote a zero-length result at memory offset 0.) */
                if (!outPtr) {
                    return WASI_EBADF;
                }
                return fd <= 2 ? WASI_ESPIPE : WASI_EBADF;
            },
            fd_fdstat_get(fd, outPtr) {
                const view = host.memory.bytes(outPtr, 24);
                view.fill(0);
                view[0] = fd <= 2 ? 2 : 0; /* filetype: character device */
                return fd <= 2 ? WASI_ESUCCESS : WASI_EBADF;
            },
            fd_fdstat_set_flags() {
                return WASI_ESUCCESS;
            },
            fd_filestat_get() {
                return WASI_EBADF;
            },
            fd_prestat_get() {
                return WASI_EBADF;
            },
            fd_prestat_dir_name() {
                return WASI_EBADF;
            },
            fd_readdir() {
                return WASI_EBADF;
            },
            fd_sync() {
                return WASI_ESUCCESS;
            },
            fd_datasync() {
                return WASI_ESUCCESS;
            },
            path_open() {
                return WASI_ENOSYS; /* the web build has no filesystem */
            },
            path_filestat_get() {
                return WASI_ENOSYS;
            },
            poll_oneoff(inPtr, outPtr, nsubs, neventsPtr) {
                /* no sleeping: report "no events" so a sleep returns at once
                 * (a blocking sleep would freeze the page) */
                mem().u32(neventsPtr)[0] = 0;
                return WASI_ESUCCESS;
            },
            sched_yield() {
                return WASI_ESUCCESS;
            },
            proc_exit(code) {
                throw new SDLopExit(code >>> 0);
            },
            proc_raise() {
                return WASI_ENOSYS;
            },
            sock_accept() {
                return WASI_ENOTSUP;
            },
            sock_recv() {
                return WASI_ENOTSUP;
            },
            sock_send() {
                return WASI_ENOTSUP;
            },
            sock_shutdown() {
                return WASI_ENOTSUP;
            },
        };
    }

    /* ---------- DOM ---------- */

    doc() {
        return typeof document !== "undefined" ? document : null;
    }

    win() {
        return typeof window !== "undefined" ? window : null;
    }

    canvasFor(handle) {
        const entry = this.canvases.get(handle);
        return entry ? entry.canvas : null;
    }

    /* A canvas' size has two units: the backing store (canvas.width/height, in
     * device pixels) and the CSS box it is displayed in. SDL measures a window
     * and a display in logical units - the CSS box - and draws into the backing
     * store, which is the same thing times the window's pixel ratio. A page that
     * sizes its own canvas (the test shell has width="640" and no CSS at all) is
     * its own ratio. */
    canvasLogicalSize(canvas) {
        if (!canvas) {
            return [0, 0];
        }
        let ratio = 1;
        for (const entry of this.canvases.values()) {
            if (entry.canvas === canvas && entry.pixelRatio > 0) {
                ratio = entry.pixelRatio;
                break;
            }
        }
        const cssW = canvas.clientWidth;
        const cssH = canvas.clientHeight;
        return [
            (typeof cssW === "number" && cssW > 0) ? cssW : Math.round(canvas.width / ratio),
            (typeof cssH === "number" && cssH > 0) ? cssH : Math.round(canvas.height / ratio),
        ];
    }

    /* SDL3's emscripten backend asks one question at window creation: does the
     * page lay the canvas out itself? It gives the element a 1x1 backing store
     * and reads the CSS size back - a page that styles the canvas (`width: 100%`,
     * a grid cell) still reports its own box, a canvas nobody styles collapses to
     * 1x1. `wdata->external_size` is that answer, and SDL3 writes the CSS size
     * (to show a high-density buffer at the logical size) only when it is false;
     * otherwise it would override the page and jump a full-width canvas to a
     * fixed box. Probing through getBoundingClientRect() matches SDL3's
     * emscripten_get_element_css_size(): border and padding are part of the box a
     * page asks for. */
    probeExternalSize(canvas) {
        if (!canvas) {
            return false;
        }
        const width = canvas.width;
        const height = canvas.height;
        canvas.width = 1;
        canvas.height = 1;
        let cssW = canvas.clientWidth;
        let cssH = canvas.clientHeight;
        if (typeof canvas.getBoundingClientRect === "function") {
            const rect = canvas.getBoundingClientRect();
            if (rect) {
                cssW = rect.width;
                cssH = rect.height;
            }
        }
        canvas.width = width;
        canvas.height = height;
        return (typeof cssW === "number" && Math.floor(cssW) !== 1) ||
               (typeof cssH === "number" && Math.floor(cssH) !== 1);
    }

    /* Evaluating JavaScript in the page is a test hook, not something a game
     * needs, and it is unrestricted by nature: a module that the page does not
     * trust (a mod, a downloaded map, somebody else's wasm) would otherwise run
     * arbitrary script in the host page. Opt in with loadSDLop({ allowEval:
     * true }); the test shell does. */
    evaluate(js) {
        if (!this.options.allowEval) {
            this.emit("sdlop: sdlop_host_eval is disabled; pass allowEval: true to loadSDLop()\n");
            return undefined;
        }
        /* eslint-disable-next-line no-eval */
        return (0, eval)(js);
    }

    /* window.open() with no scheme check would let a module open javascript: or
     * data: URLs in a new tab - the tab is same-origin, so that is a way to run
     * script in the page that embeds us. Only http(s) leaves the sandbox. */
    openURL(url) {
        const win = typeof window !== "undefined" ? window : null;
        if (!win || typeof win.open !== "function") {
            return false;
        }
        let parsed;
        try {
            const base = typeof location !== "undefined" && location.href ? location.href : undefined;
            parsed = new URL(String(url), base);
        } catch (error) {
            this.emit("sdlop: SDL_OpenURL: not a URL: " + String(url) + "\n");
            return false;
        }
        if (parsed.protocol !== "http:" && parsed.protocol !== "https:") {
            this.emit("sdlop: SDL_OpenURL: refusing the '" + parsed.protocol + "' scheme (http/https only)\n");
            return false;
        }
        win.open(parsed.href, "_blank", "noopener");
        return true;
    }

    /* ---------- sdlop_web imports ---------- */

    makeHostModule() {
        const host = this;

        return {
            sdlop_host_available() {
                const doc = host.doc();
                return doc && doc.getElementById("canvas") ? 1 : 0;
            },
            sdlop_host_canvas_width() {
                const doc = host.doc();
                const canvas = doc ? doc.getElementById("canvas") : null;
                /* see sdlop_host_canvas_height(): logical, not backing-store */
                return canvas ? host.canvasLogicalSize(canvas)[0] : 0;
            },
            sdlop_host_canvas_height() {
                const doc = host.doc();
                const canvas = doc ? doc.getElementById("canvas") : null;
                /* the canvas' *logical* size: what SDL measures a display and a
                 * window in. The backing store may be larger (high-density
                 * windows), but that is pixels, not CSS pixels. */
                return canvas ? host.canvasLogicalSize(canvas)[1] : 0;
            },
            sdlop_host_device_pixel_ratio() {
                const win = host.win();
                const ratio = win && typeof win.devicePixelRatio === "number" ? win.devicePixelRatio : 1;
                return ratio > 0 ? ratio : 1;
            },
            sdlop_host_win_create() {
                const doc = host.doc();
                if (!doc || typeof doc.createElement !== "function") {
                    return -1;
                }
                let canvas = null;
                let id = null;
                if (host.nextCanvas === 0) {
                    canvas = doc.getElementById("canvas");
                    id = "canvas";
                }
                if (!canvas) {
                    id = `sdlop-canvas-${host.nextCanvas}`;
                    canvas = doc.createElement("canvas");
                    canvas.id = id;
                    canvas.width = 1280;
                    canvas.height = 720;
                    canvas.addEventListener("contextmenu", (event) => event.preventDefault());
                    (doc.body || doc.documentElement).appendChild(canvas);
                }
                /* probed before anything sizes this canvas, and only once:
                 * SDL3 asks the same question in CreateWindow */
                const externalSize = host.probeExternalSize(canvas);
                const handle = host.nextCanvas++;
                host.canvases.set(handle, {
                    canvas,
                    externalSize,
                    listening: false,
                    locked: false,
                    id,
                    /* the *logical* size SDL has been told about, and the
                     * pixel ratio the backing store was sized by: anything else
                     * that changes canvas.width/height is a resize the app has
                     * to hear about */
                    sdlSize: [canvas.width, canvas.height],
                    pixelRatio: 1,
                });
                return handle;
            },
            sdlop_host_win_get_id(handle, ptr, maxLen) {
                const entry = host.canvases.get(handle >>> 0);
                host.memory.writeString(ptr >>> 0, entry ? `#${entry.id}` : "", maxLen >>> 0);
            },
            sdlop_host_win_destroy(handle) {
                const entry = host.canvases.get(handle);
                if (!entry) {
                    return;
                }
                if (entry.listening) {
                    for (const [target, type, fn] of entry.handlers || []) {
                        if (target && target.removeEventListener) {
                            target.removeEventListener(type, fn);
                        }
                    }
                    entry.handlers = [];
                }
                for (const observer of entry.observers || []) {
                    if (observer && observer.disconnect) {
                        observer.disconnect();
                    }
                }
                entry.observers = [];
                if (handle !== 0 && entry.canvas.remove) {
                    entry.canvas.remove();
                }
                host.canvases.delete(handle);
            },
            sdlop_host_win_width(handle) {
                const canvas = host.canvasFor(handle);
                return canvas ? canvas.width : 0;
            },
            sdlop_host_win_height(handle) {
                const canvas = host.canvasFor(handle);
                return canvas ? canvas.height : 0;
            },
            sdlop_host_win_set_size(handle, width, height, pixelRatio) {
                const canvas = host.canvasFor(handle);
                const entry = host.canvases.get(handle);
                const ratio = (typeof pixelRatio === "number" && pixelRatio > 0) ? pixelRatio : 1;
                if (canvas) {
                    /* SDL3's emscripten backend: the backing store is the
                     * logical size times the ratio, the CSS box the logical
                     * size, so the compositor maps one canvas pixel to one
                     * device pixel on a high-density display. */
                    canvas.width = Math.round(width * ratio);
                    canvas.height = Math.round(height * ratio);
                    /* SDL3 only touches the CSS size when the ratio is not 1
                     * *and* the page has not laid the canvas out itself
                     * (wdata->external_size): the compositor has to be told to
                     * show the big buffer at the logical size, but a page that
                     * styles its own canvas (width: 100%, a grid cell) keeps its
                     * layout, and input still maps back through the CSS box
                     * because position()/motion() divide by it. */
                    if (canvas.style && !(entry && entry.externalSize)) {
                        canvas.style.width = ratio !== 1 ? width + "px" : "";
                        canvas.style.height = ratio !== 1 ? height + "px" : "";
                    }
                }
                if (entry) {
                    /* SDL asked for this size: it is the baseline, not a
                     * resize it needs to be told about */
                    entry.sdlSize = [width, height];
                    entry.pixelRatio = ratio;
                }
            },
            sdlop_host_win_listen(handle) {
                const entry = host.canvases.get(handle);
                if (!entry || entry.listening || !entry.canvas.addEventListener) {
                    return;
                }
                entry.listening = true;
                entry.handlers = [];
                const add = (type, fn, options) => {
                    entry.canvas.addEventListener(type, fn, options);
                    entry.handlers.push([entry.canvas, type, fn]);
                };
                const addOn = (target, type, fn) => {
                    if (!target || !target.addEventListener) {
                        return;
                    }
                    target.addEventListener(type, fn);
                    entry.handlers.push([target, type, fn]);
                };
                /* A DOM event is in CSS pixels relative to the canvas box and
                 * SDL reports window coordinates in logical units, which is the
                 * same thing whenever the page shows the canvas at the size SDL
                 * asked for. It does not when the page displays the canvas at
                 * another size (responsive CSS, a stretched fullscreen): 200,100
                 * in a canvas shown at twice its logical size is (100,50) to the
                 * app. Note this is the *logical* size over the CSS box, not the
                 * backing store over the CSS box: on a high-density window the
                 * backing store is twice the logical size, and SDL3's emscripten
                 * backend divides by the CSS size too (SDL_emscriptenevents.c,
                 * xscale = window->w / client_w). */
                const scaleFor = () => {
                    const canvas = entry.canvas;
                    const rect = canvas.getBoundingClientRect
                        ? canvas.getBoundingClientRect()
                        : { left: 0, top: 0, width: entry.sdlSize ? entry.sdlSize[0] : canvas.width,
                            height: entry.sdlSize ? entry.sdlSize[1] : canvas.height };
                    const logical = entry.sdlSize || [canvas.width, canvas.height];
                    const scaleX = rect.width > 0 ? logical[0] / rect.width : 1;
                    const scaleY = rect.height > 0 ? logical[1] / rect.height : 1;
                    return [scaleX, scaleY, rect];
                };
                const position = (event) => {
                    const [scaleX, scaleY, rect] = scaleFor();
                    return [(event.clientX - rect.left) * scaleX, (event.clientY - rect.top) * scaleY];
                };
                /* Pointer-lock motion is in the same CSS pixels as the
                 * position: without the ratio the app turns twice as far as the
                 * mouse moved on a canvas displayed at twice its logical size. */
                const motion = (event) => {
                    const [scaleX, scaleY] = scaleFor();
                    return [(event.movementX || 0) * scaleX, (event.movementY || 0) * scaleY];
                };
                /* The canvas' backing store can change without SDL asking: this
                 * page's own code, a fullscreen the browser entered or left, a
                 * device-pixel-ratio change. The app has to hear about it, so
                 * anything that moves canvas.width/height is reported through
                 * sdlop_web_on_resize(). SDL's own resizes go through
                 * sdlop_host_win_set_size(), which moves the baseline first, so
                 * they do not come back as an event. */
                const syncSize = () => {
                    const canvas = entry.canvas;
                    if (!canvas || !entry.sdlSize) {
                        return;
                    }
                    const ratio = entry.pixelRatio > 0 ? entry.pixelRatio : 1;
                    const logical = [Math.round(canvas.width / ratio), Math.round(canvas.height / ratio)];
                    if (logical[0] === entry.sdlSize[0] && logical[1] === entry.sdlSize[1]) {
                        return;
                    }
                    entry.sdlSize = logical;
                    host.callHandler("sdlop_web_on_resize", handle, logical[0], logical[1]);
                };
                /* in fullscreen the browser owns the size: render at the
                 * display's real pixels instead of stretching the old backing
                 * store, and tell SDL the new size */
                const fitFullscreen = () => {
                    const doc = host.doc();
                    if (!doc || doc.fullscreenElement !== entry.canvas) {
                        return;
                    }
                    const rect = entry.canvas.getBoundingClientRect();
                    const win = host.win();
                    const dpr = win && win.devicePixelRatio ? win.devicePixelRatio : 1;
                    if (rect.width > 0 && rect.height > 0) {
                        entry.canvas.width = Math.round(rect.width * dpr);
                        entry.canvas.height = Math.round(rect.height * dpr);
                    }
                    syncSize();
                };
                addOn(host.win(), "resize", () => {
                    fitFullscreen();
                    syncSize();
                });
                addOn(host.doc(), "fullscreenchange", () => {
                    fitFullscreen();
                    syncSize();
                });
                const win = host.win();
                if (win && typeof win.ResizeObserver === "function") {
                    /* display-size changes (CSS, layout, a fullscreen the
                     * browser entered) do not fire a window resize */
                    const observer = new win.ResizeObserver(() => {
                        fitFullscreen();
                        syncSize();
                    });
                    observer.observe(entry.canvas);
                    (entry.observers || (entry.observers = [])).push(observer);
                }
                add("mousemove", (event) => {
                    const [x, y] = position(event);
                    const [dx, dy] = motion(event);
                    host.callHandler("sdlop_web_on_mouse_move", handle, x, y, dx, dy);
                });
                const button = (down) => (event) => {
                    const [x, y] = position(event);
                    host.callHandler("sdlop_web_on_mouse_button", handle, down, event.button, x, y);
                };
                add("mousedown", button(1));
                add("mouseup", button(0));
                add("wheel", (event) => {
                    if (event.preventDefault) {
                        event.preventDefault();
                    }
                    host.callHandler("sdlop_web_on_wheel", handle, event.deltaX || 0,
                                   event.deltaY || 0, event.deltaMode || 0);
                }, { passive: false });
            },
            sdlop_host_win_fullscreen(handle, on) {
                const canvas = host.canvasFor(handle);
                const doc = host.doc();
                try {
                    if (on && canvas && canvas.requestFullscreen) {
                        canvas.requestFullscreen().catch(() => {});
                    } else if (!on && doc && doc.exitFullscreen && doc.fullscreenElement) {
                        doc.exitFullscreen().catch(() => {});
                    }
                } catch (error) {
                    /* needs a user gesture: ignore, the window stays as it is */
                }
            },
            sdlop_host_win_pointer_lock(handle, on) {
                const canvas = host.canvasFor(handle);
                const doc = host.doc();
                try {
                    if (on) {
                        if (canvas && canvas.requestPointerLock) {
                            const result = canvas.requestPointerLock();
                            if (result && typeof result.catch === "function") {
                                result.catch(() => {});
                            }
                            return 1;
                        }
                        return 0;
                    }
                    if (doc && doc.exitPointerLock) {
                        doc.exitPointerLock();
                    }
                    return 1;
                } catch (error) {
                    return -1;
                }
            },
            sdlop_host_set_title(ptr) {
                const doc = host.doc();
                if (doc) {
                    doc.title = host.memory.string(ptr);
                }
            },
            sdlop_host_gl_create(handle, major, alpha, depth, stencil, antialias) {
                const canvas = host.canvasFor(handle);
                const canvasEntry = host.canvases.get(handle >>> 0);
                if (canvasEntry && canvasEntry.contextKind && canvasEntry.contextKind !== "webgl") {
                    host.emit(`sdlop: cannot create WebGL context on canvas already bound to ${canvasEntry.contextKind}\n`);
                    return 0;
                }
                if (!canvas || !canvas.getContext) {
                    return 0;
                }
                const attributes = {
                    alpha: !!alpha,
                    depth: !!depth,
                    stencil: !!stencil,
                    antialias: !!antialias,
                    premultipliedAlpha: false,
                    preserveDrawingBuffer: false,
                    failIfMajorPerformanceCaveat: false,
                };
                let ctx = null;
                try {
                    /* Ask for exactly what the caller requested. Falling back
                     * from webgl2 to webgl would hand an app that asked for an
                     * ES 3 context one that only has the ES 2 API, with no way
                     * to notice: failing here is the honest answer. */
                    ctx = canvas.getContext(major >= 2 ? "webgl2" : "webgl", attributes);
                } catch (error) {
                    ctx = null;
                }
                if (!ctx) {
                    if (major >= 2) {
                        console.warn("sdlop: this page cannot create a WebGL 2 context");
                    }
                    return 0;
                }
                if (canvasEntry) {
                    canvasEntry.contextKind = "webgl";
                }
                const id = ++host.nextContext;
                /* each context owns its object names: WebGL objects cannot be
                 * shared with another context */
                host.contexts.set(id, {
                    id,
                    ctx,
                    canvas,
                    webglMajor: major,
                    handles: new GLHandles(),
                    /* GL error this runtime owes the app (a name that does not
                     * name a live object is GL_INVALID_VALUE, which WebGL
                     * cannot be asked for because it throws instead) */
                    error: 0,
                    /* Pixel transfer layouts mirror the ES pixel-store state;
                     * WebGL applies these values while the marshaller sizes the
                     * typed-array view that backs each C pointer. */
                    pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
                    unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
                    mappedBuffers: new Map(),
                    boundBuffers: new Map(),
                });
                host.contexts.get(id).lifecycle =
                    new GLLifecycle(host.contexts.get(id).handles);
                /* WebGL extensions are opt-in: an app that never probes gets
                 * nothing (a shader with #extension GL_OES_standard_derivatives
                 * fails to compile, a compressed upload is INVALID_ENUM), while
                 * an app that enumerates currently ends up with everything
                 * enabled as a side effect of reading the string. Enable what
                 * this bridge reports as soon as the context exists - the way
                 * Emscripten does - so both apps work and the probe stops
                 * being a state change. */
                if (ctx.getSupportedExtensions) {
                    const sets = extensionReport(ctx.getSupportedExtensions() || [], major);
                    const entry = host.contexts.get(id);
                    for (const extension of sets.enable) {
                        const got = ctx.getExtension(extension);
                        /* WEBGL_clip_cull_distance is usable only if the
                         * browser also accepted the ANGLE directive; remember
                         * it so shaderSource can add what the app left out. */
                        if (extension === "WEBGL_clip_cull_distance" && got) {
                            entry.clipCullDistance = true;
                        }
                    }
                }
                /* a fresh context becomes current, like emscripten/EGL do */
                host.currentContext = id;
                return id;
            },
            sdlop_host_gl_destroy(id) {
                const entry = host.contexts.get(id);
                if (!entry) {
                    return;
                }
                for (const mapping of entry.mappedBuffers.values()) {
                    host.exports.sdlop_web_gl_map_free(mapping.ptr);
                }
                entry.mappedBuffers.clear();
                /* A mapping whose glUnmapBuffer() never came still holds a
                 * block; the C side tracks them per context. It must be *this*
                 * context's release: another live context's mapping shares the
                 * same heap, and freeing it would make that context's
                 * glUnmapBuffer() copy freed memory into its buffer. */
                if (typeof host.exports.sdlop_web_gl_map_release === "function") {
                    host.exports.sdlop_web_gl_map_release(id);
                }
                const lose = entry.ctx.getExtension && entry.ctx.getExtension("WEBGL_lose_context");
                if (lose && lose.loseContext) {
                    lose.loseContext();
                }
                host.contexts.delete(id);
                if (host.currentContext === id) {
                    host.currentContext = 0;
                }
            },
            sdlop_host_gl_make_current(id) {
                if (id === 0) {
                    host.currentContext = 0;
                    return 1;
                }
                if (!host.contexts.has(id)) {
                    return 0;
                }
                host.currentContext = id;
                return 1;
            },
            sdlop_host_gl_get_current() {
                return host.currentContext || 0;
            },
            /* SDLOP_SLEEP_NS: the C macros ask can_suspend() first, then call
             * one of these two. sdlop_host_sleep_ns is the one wrapped in
             * WebAssembly.Suspending in load(); a promise from it suspends the
             * wasm stack, which is only legal inside a promising call - hence
             * the question. */
            sdlop_host_can_suspend() {
                return host.canSuspend();
            },
            sdlop_host_sleep_ns(ns) {
                return host.sleepSuspending(ns);
            },
            sdlop_host_sleep_spin_ns(ns) {
                host.spin(ns);
            },
            /* --- threads: only a module built with SDLOP_WEB_THREADS imports
             * these; the threadless module never reaches them --- */
            sdlop_host_thread_spawn(startArg) {
                return host.spawnThread(startArg);
            },
            sdlop_host_futex_wait(addr, expected, timeoutNs) {
                /* may return a promise (browser main thread, JSPI): the
                 * runtime wraps this import in WebAssembly.Suspending at load */
                return host.futexWait(addr, expected, timeoutNs);
            },
            sdlop_host_futex_wake(addr, n) {
                return host.futexWake(addr, n);
            },
            /* A canvas has exactly one WebGL context, so an app that asked for
             * SDL_WINDOW_OPENGL and the software presenter that blits
             * SDL_GetWindowSurface() share it - the presenter's handle is a
             * second name for the same GL context, with its own object names.
             * Everything the blit touches is therefore the app's state: snapshot
             * it here, hand the presenter a clean slate, and put it back in
             * present_end(). Jobs are done on the raw context, so the objects
             * are the same objects the app's names refer to. */
            sdlop_host_present_begin(id, attrib0, attrib1) {
                const entry = host.contexts.get(id);
                if (!entry) {
                    return 0;
                }
                const g = entry.ctx;
                const attribs = [];
                for (const index of [attrib0, attrib1]) {
                    if (index < 0) {
                        continue;
                    }
                    attribs.push({
                        index,
                        buffer: g.getVertexAttrib(index, g.VERTEX_ATTRIB_ARRAY_BUFFER_BINDING),
                        size: g.getVertexAttrib(index, g.VERTEX_ATTRIB_ARRAY_SIZE),
                        type: g.getVertexAttrib(index, g.VERTEX_ATTRIB_ARRAY_TYPE),
                        normalized: g.getVertexAttrib(index, g.VERTEX_ATTRIB_ARRAY_NORMALIZED),
                        stride: g.getVertexAttrib(index, g.VERTEX_ATTRIB_ARRAY_STRIDE),
                        offset: g.getVertexAttribOffset(index, g.VERTEX_ATTRIB_ARRAY_POINTER),
                        enabled: g.getVertexAttrib(index, g.VERTEX_ATTRIB_ARRAY_ENABLED),
                    });
                }
                /* a full-screen quad must not inherit the app's enables: a
                 * depth test, a scissor box or a cull face left over from the
                 * app would clip or drop the presented frame */
                /* the presenter samples and uploads on texture unit 0, so the
                 * app's active unit *and* unit 0 both have to come back */
                const activeTexture = g.getParameter(g.ACTIVE_TEXTURE);
                const activeTextureBinding = g.getParameter(g.TEXTURE_BINDING_2D);
                const unpackPnames = [g.UNPACK_ALIGNMENT];
                if (entry.webglMajor >= 2) {
                    unpackPnames.push(
                        g.UNPACK_ROW_LENGTH, g.UNPACK_SKIP_ROWS, g.UNPACK_SKIP_PIXELS,
                        g.UNPACK_IMAGE_HEIGHT, g.UNPACK_SKIP_IMAGES);
                }
                for (let i = unpackPnames.length - 1; i >= 0; i--) {
                    if (!Number.isInteger(unpackPnames[i])) unpackPnames.splice(i, 1);
                }
                g.activeTexture(g.TEXTURE0);
                const unit0Texture = g.getParameter(g.TEXTURE_BINDING_2D);
                const caps = [g.DEPTH_TEST, g.BLEND, g.SCISSOR_TEST, g.CULL_FACE, g.STENCIL_TEST];
                entry.present = {
                    program: g.getParameter(g.CURRENT_PROGRAM),
                    viewport: g.getParameter(g.VIEWPORT),
                    unpack: unpackPnames.map((pname) => [pname, g.getParameter(pname)]),
                    unpackLayout: { ...entry.unpack },
                    activeTexture,
                    activeTextureBinding,
                    unit0Texture,
                    arrayBuffer: g.getParameter(g.ARRAY_BUFFER_BINDING),
                    /* WebGL names GL_COLOR_WRITEMASK "COLOR_WRITEMASK" (and has
                     * no COLOR_MASK at all) */
                    colorMask: g.getParameter(g.COLOR_WRITEMASK !== undefined ? g.COLOR_WRITEMASK : 0x0C23),
                    caps: caps.map((cap) => [cap, g.isEnabled(cap)]),
                    attribs,
                };
                for (const [cap] of entry.present.caps) {
                    g.disable(cap);
                }
                g.colorMask(true, true, true, true);
                for (const [pname] of entry.present.unpack) {
                    g.pixelStorei(pname, pname === g.UNPACK_ALIGNMENT ? 4 : 0);
                }
                Object.assign(entry.unpack, {
                    alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0,
                    imageHeight: 0, skipImages: 0,
                });
                host.currentContext = id;
                return 1;
            },
            sdlop_host_present_end(id, previous) {
                const entry = host.contexts.get(id);
                const state = entry && entry.present;
                if (!state) {
                    return 0;
                }
                const g = entry.ctx;
                for (const a of state.attribs) {
                    if (a.buffer) {
                        g.bindBuffer(g.ARRAY_BUFFER, a.buffer);
                        g.vertexAttribPointer(a.index, a.size, a.type, a.normalized, a.stride, a.offset);
                    }
                    if (a.enabled) {
                        g.enableVertexAttribArray(a.index);
                    } else {
                        g.disableVertexAttribArray(a.index);
                    }
                }
                g.bindBuffer(g.ARRAY_BUFFER, state.arrayBuffer);
                g.activeTexture(g.TEXTURE0);
                g.bindTexture(g.TEXTURE_2D, state.unit0Texture);
                g.activeTexture(state.activeTexture);
                if (state.activeTexture !== g.TEXTURE0) {
                    g.bindTexture(g.TEXTURE_2D, state.activeTextureBinding);
                }
                g.viewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]);
                for (const [pname, value] of state.unpack) {
                    g.pixelStorei(pname, value);
                }
                Object.assign(entry.unpack, state.unpackLayout);
                g.colorMask(state.colorMask[0], state.colorMask[1], state.colorMask[2], state.colorMask[3]);
                for (const [cap, enabled] of state.caps) {
                    if (enabled) {
                        g.enable(cap);
                    } else {
                        g.disable(cap);
                    }
                }
                g.useProgram(state.program);
                /* The presenter changes programs through the C GL wrappers,
                 * but restoring the saved application state above bypasses
                 * those wrappers. Keep deferred GL object lifetime tracking in
                 * sync with the raw context restoration. */
                entry.lifecycle.useProgram(state.program ? entry.handles.intern(state.program) : 0);
                entry.present = null;
                /* the presenter's handle was current during the blit: the app's
                 * context goes back, or its names would stop resolving */
                host.currentContext = previous && host.contexts.has(previous) ? previous : 0;
                return 1;
            },
            sdlop_host_request_frame() {
                host.frameActive = true;
                host.scheduleFrame();
            },
            sdlop_host_exit(code) {
                host.finish(code);
            },
            sdlop_host_open_url(ptr) {
                return host.openURL(host.memory.string(ptr)) ? 1 : 0;
            },
            sdlop_host_battery_level() {
                return host.battery && typeof host.battery.level === "number" ? host.battery.level : -1;
            },
            sdlop_host_battery_charging() {
                return host.battery && host.battery.charging ? 1 : 0;
            },
            sdlop_host_eval(ptr) {
                host.evaluate(host.memory.string(ptr));
            },
            sdlop_host_sensor_available(kind) {
                return host.sensorAvailable(kind);
            },
            sdlop_host_sensor_watch(kind, on) {
                return host.sensorWatch(kind, on !== 0);
            },
        };
    }

    /* ---------- WebGL imports ---------- */

    /* A GL entry point the WebGL context does not have would otherwise be a
     * silent no-op (returning 0), which is very hard to debug from the app: say
     * it once per name. */
    warnMissingGL(name, why) {
        const rendering = this.glEntry();
        if (rendering && !rendering.error) {
            /* WebGL does not expose GLES entry points which its context lacks.
             * Make the unsupported call observable through the GL error API. */
            rendering.error = GL_INVALID_OPERATION;
        }
        if (!this.missingGL) {
            this.missingGL = new Set();
        }
        if (this.missingGL.has(name)) {
            return;
        }
        this.missingGL.add(name);
        console.warn("sdlop: " + name + " is not available: " + why);
    }

    /* the current rendering context: { ctx, canvas, handles } (null when the
     * C side has not made one current) */
    glEntry() {
        return this.contexts.get(this.currentContext) || null;
    }

    glContext() {
        const entry = this.glEntry();
        return entry ? entry.ctx : null;
    }

    makeGLModule() {
        const host = this;
        const module = {};
        for (const entry of glEntryPoints) {
            module[entry.name] = (...args) => host.dispatchGL(entry, args);
        }
        return module;
    }

    dispatchGL(entry, args) {
        /* A JS exception from a WebGL call (a wrong argument, a lost context)
         * would otherwise abort the module with no clue which entry point blew
         * up: name it, then let the exception do its thing. */
        try {
            return this.dispatchGLInner(entry, args);
        } catch (error) {
            console.error("sdlop: " + entry.name + " failed: " + (error && error.message ? error.message : error));
            throw error;
        }
    }

    dispatchGLInner(entry, args) {
        const { name, kind, handles } = entry;
        const rendering = this.glEntry();
        if (!rendering) {
            /* no context made current: GL calls are no-ops, object names cannot
             * be created (so every create returns 0) and glGetUniformLocation
             * keeps GL's -1 for "no such uniform" */
            return kind.startsWith("location") ? -1 : 0;
        }
        const ctx = rendering.ctx;
        const registry = rendering.handles;
        const lifecycle = rendering.lifecycle;
        const mem = this.memory;
        /* Translate the object names first, so that every handler below -
         * plain, plainstr, uniform*, getlog, getattached, ... - sees the WebGL
         * object where the C side passed the GLuint. `rawNames` keeps the
         * numbers for glDelete* (the registry entry has to go as well). */
        let rawNames = null;
        let missingObject = false;
        /* a name that is not 0 but names nothing: "0" is the one value GL
         * defines as an ordinary no-object argument (the unbind, the detach),
         * everything else is a mistake the app has to hear about */
        let missingName = false;
        /* a live name of the wrong class: glBindBuffer(GL_ARRAY_BUFFER, program)
         * is GL_INVALID_OPERATION ("not a buffer object"), and WebGL cannot be
         * asked - it throws a WebIDL TypeError, which escapes the wasm import
         * and aborts the module */
        let wrongObjectClass = false;
        if (handles) {
            rawNames = args.slice();
            for (const index of handles) {
                args[index] = registry.deref(args[index]);
                if (args[index] === null || args[index] === undefined) {
                    /* 0 ("no object"), a name that never was, or one whose
                     * object is gone */
                    missingObject = true;
                    if (rawNames[index]) {
                        missingName = true;
                    }
                }
            }
        }
        const classes = entry.classes;
        if (classes) {
            for (const key of Object.keys(classes)) {
                const index = Number(key);
                /* kindOf is null for glGen* names until first bind; originKindOf
                 * also reports the class they were born as, so a wrong-class
                 * name is caught even before it is realized. A name whose class
                 * the registry does not know at all (one that came back from a
                 * query) is left to WebGL: refusing it could break a correct
                 * app. */
                const kind = registry.originKindOf(rawNames[index]);
                if (kind && kind !== classes[key]) {
                    wrongObjectClass = true;
                }
            }
        }
        /* WebGL has no glGetString: the string entry points are getParameter()
         * with the corresponding enum (GL_VERSION, GL_VENDOR, ...) */
        /* the C entry points are glXxx(), the WebGL methods are xxx(): the
         * dispatcher works on the stripped name */
        const method = GL_METHOD_ALIASES[name] ||
            (name.startsWith("gl") ? name.charAt(2).toLowerCase() + name.slice(3) : name);
        const fn = name === "glGetString" ? ctx.getParameter : ctx[method];
        /* Kinds with their own marshalling (gen, getobjiv, teximage2d, ...) do
         * not go through `call`, so a missing method must not abort them: it
         * turns into a warned no-op instead. */
        const call = typeof fn === "function"
            ? (...a) => fn.apply(ctx, a)
            : () => {
                this.warnMissingGL(name, "the WebGL context has no such method");
                return 0;
            };
        /* A query can answer with a WebGL object (a binding, an attachment):
         * the C side must get the GL name it handed out, not 0. */
        /* Derive the object class from a WebGL object so that names handed out
         * for query results (bindings, attachments, ...) are tagged rather
         * than kindless - kindless names would reach WebGL's delete*() as the
         * wrong object type and throw a WebIDL TypeError.
         *
         * The class has to be spelled the way the glue spells it
         * ("vertexarray", not WebGLVertexArrayObject's "vertexarrayobject"):
         * glIs*() and the delete guards compare against `classes`, so a name
         * with an off-vocabulary class answers false to its own glIs*() and is
         * skipped by its own deleter. glClassOfObject() is the one map from
         * WebGL interface names to that vocabulary. */
        const objectKindOf = (value) => glClassOfObject(value);
        const numeric = (value) => {
            if (value && typeof value === "object" && typeof value.length !== "number") {
                /* A WebGL object in a numeric slot (glGetFramebufferAttachmentParameter's
                 * GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, a binding query): the C
                 * side gets the object's GL name. An object whose class cannot be
                 * named gets no name at all - a handle that no glIs*() recognises
                 * and no deleter may safely receive is worse than none, and it
                 * would be indistinguishable from a real name. GL_INVALID_OPERATION
                 * is the error for a query the implementation cannot answer. */
                const kind = objectKindOf(value);
                if (!kind) {
                    rendering.error ||= GL_INVALID_OPERATION;
                    return 0;
                }
                return registry.intern(value, kind);
            }
            if (typeof value === "boolean") {
                return value ? 1 : 0;
            }
            return typeof value === "number" ? value : 0;
        };
        /* "createFramebuffer" -> "framebuffer": the class a name was made as,
         * for glIs*(name) */
        /* the object class a WebGL method works on: createProgram/deleteProgram
         * -> "program", isProgram -> "program". The class names are the ones
         * the API def uses (vertexarray, transformfeedback, ...). */
        const creatorKind = (creator) => {
            if (typeof creator !== "string") {
                return null;
            }
            const stripped = creator.replace(/^(create|delete|is)/, "");
            return stripped === creator ? null : stripped.toLowerCase();
        };
        const boundBuffer = (target) => {
            if (typeof ctx.getParameter !== "function") return null;
            let binding;
            switch (target) {
            case 0x8892: binding = 0x8894; break; /* ARRAY_BUFFER */
            case 0x8893: binding = 0x8895; break; /* ELEMENT_ARRAY_BUFFER */
            case 0x88EB: binding = 0x88ED; break; /* PIXEL_PACK_BUFFER */
            case 0x88EC: binding = 0x88EF; break; /* PIXEL_UNPACK_BUFFER */
            case 0x8F36: binding = 0x8F36; break; /* COPY_READ_BUFFER */
            case 0x8F37: binding = 0x8F37; break; /* COPY_WRITE_BUFFER */
            case 0x8A11: binding = 0x8A28; break; /* UNIFORM_BUFFER */
            case 0x8C8E: binding = 0x8C8F; break; /* TRANSFORM_FEEDBACK_BUFFER */
            default: return null;
            }
            return ctx.getParameter(binding);
        };
        /* A pointer and a length the C side handed over: is that many bytes
         * really in wasm memory? GL says a pointer that does not address the
         * data the call describes is GL_INVALID_OPERATION; WebGL would either
         * throw on the view or reject a short one with a less specific error,
         * so the check happens here and the call reports it. */
        const addressable = (ptr, length) => {
            const start = Number(ptr) >>> 0;
            const size = Number(length);
            if (!Number.isFinite(start) || !Number.isFinite(size)) {
                return false;
            }
            const total = mem.getMemory().buffer.byteLength;
            return size >= 0 && start + size <= total;
        };
        /* A count that describes an array (`glGenBuffers(n, ...)`,
         * `glShaderSource(count, ...)`, `glDrawArrays(..., count, ...)`): GL
         * rejects a negative one with GL_INVALID_VALUE and does nothing.
         * WebGL would take a zero-length view and answer as if the call had
         * simply had nothing to do, so the error is reported here. */
        const countError = (value) => {
            const number = Number(value);
            if (!Number.isFinite(number) || number < 0) {
                rendering.error ||= GL_INVALID_VALUE;
                return true;
            }
            return false;
        };
        /* n enums or names at `ptr`: GL's error for a pointer that does not
         * address the data a call describes is GL_INVALID_OPERATION. */
        const arrayError = (ptr, count, unit = 4) => {
            if (Number(count) > 0 && !addressable(ptr, Math.trunc(Number(count)) * unit)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return true;
            }
            return false;
        };
        /* Does this glBind*() call name a target the GLES spec accepts?
         *
         * This matters for reserved glGen* names: a bind realizes the name as
         * an object, and only a bind that really happened may do that.
         * glBindBuffer(0xDEAD, name) is GL_INVALID_ENUM and binds nothing, so
         * the name has to stay reserved (glIsBuffer keeps answering false).
         *
         * The target sets are the ES 2.0/3.0 ones; a target that is not in here
         * is treated as invalid, which is the fail-safe direction (the name
         * stays reserved instead of becoming an object no bind created). WebGL
         * answers GL_INVALID_ENUM for these anyway, so nothing is swallowed:
         * the call still reaches the context, which owns the error state.
         *
         * Only called when a reserved name is about to be realized, i.e. once
         * per generated name - never on the ordinary glBind*() path. */
        const bindTargetValid = () => {
            const target = rawNames ? rawNames[0] : 0;
            const index = rawNames ? rawNames[1] : -1;
            /* WebGL 1 is ES 2.0: the ES 3 targets below are INVALID_ENUM on
             * it, so a name bound with one stays reserved. The browser-tier
             * tests probe this against a real WebGL 1 context rather than
             * trusting this list. */
            const major = rendering.webglMajor;
            /* An out-of-range binding index is INVALID_VALUE: the call binds
             * nothing, so the name must stay reserved. A limit the context
             * cannot report (0/NaN) is "no information", not "nothing is
             * valid" - the same rule the sampler unit below uses. */
            const indexInBounds = (limitPname) => {
                const limit = Number(ctx.getParameter(limitPname));
                if (!Number.isFinite(limit) || limit <= 0) return true;
                return Number.isInteger(index) && index >= 0 && index < limit;
            };
            switch (name) {
            case "glBindBuffer":
                /* GL_ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER, and the ES 3 targets
                 * (COPY_*, PIXEL_PACK/UNPACK, TRANSFORM_FEEDBACK, UNIFORM) */
                return major >= 2
                    ? [0x8892, 0x8893, 0x8F36, 0x8F37, 0x88EB, 0x88EC,
                       0x8C8E, 0x8A11].includes(target)
                    : [0x8892, 0x8893].includes(target);
            case "glBindBufferBase":
            case "glBindBufferRange":
                /* base/range exist only on ES 3, and only uniform-buffer and
                 * transform-feedback bindings are legal targets for them -
                 * never the general glBindBuffer set - with the index in
                 * range too (an out-of-range index binds nothing either) */
                if (major < 2) return false;
                if (target === 0x8A11 /* UNIFORM_BUFFER */) {
                    return indexInBounds(0x8A2F /* MAX_UNIFORM_BUFFER_BINDINGS */);
                }
                if (target === 0x8C8E /* TRANSFORM_FEEDBACK_BUFFER */) {
                    if (ctx.getParameter(0x8E24 /* TRANSFORM_FEEDBACK_ACTIVE */)) {
                        /* ES 3.0 2.13.2 / ARB_transform_feedback2: rebinding
                         * a transform feedback buffer while the operation
                         * runs is INVALID_OPERATION, so the name must stay
                         * reserved. */
                        return false;
                    }
                    return indexInBounds(0x8C8B /* MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS */);
                }
                return false;
            case "glBindTexture":
                /* TEXTURE_2D, TEXTURE_CUBE_MAP, and the ES 3 3D/array targets.
                 * (0x851C is TEXTURE_BINDING_CUBE_MAP - a pname, not a target.) */
                return major >= 2
                    ? [0x0DE1, 0x8513, 0x8C1A, 0x806F].includes(target)
                    : [0x0DE1, 0x8513].includes(target);
            case "glBindFramebuffer":
                if (target === 0x8D40) return true; /* FRAMEBUFFER */
                /* DRAW/READ_FRAMEBUFFER are ES 3 */
                return major >= 2 &&
                       (target === 0x8CA9 || target === 0x8CA8);
            case "glBindRenderbuffer":
                return target === 0x8D41; /* RENDERBUFFER */
            case "glBindSampler": {
                if (major < 2) return false; /* WebGL 1 has no sampler objects */
                /* (unit, sampler): the first argument is a texture unit, whose
                 * valid range only the context knows. A limit the context cannot
                 * report (0/NaN) is treated as "no information" rather than as
                 * "nothing is valid" - otherwise a texture unit 0 would stop
                 * realizing names on a context that simply did not answer. */
                const limit = Number(ctx.getParameter(0x8B4D /* MAX_COMBINED_TEXTURE_IMAGE_UNITS */));
                const usable = Number.isFinite(limit) && limit > 0;
                return Number.isInteger(target) && target >= 0 && (!usable || target < limit);
            }
            case "glBindTransformFeedback":
                if (major < 2) return false; /* WebGL 1 has no transform feedback */
                return target === 0x8E22; /* TRANSFORM_FEEDBACK */
            case "glBeginQuery":
                /* WebGL 1 has no query objects at all; on WebGL 2 the targets
                 * are the ES 3 occlusion/TF queries (GL_SAMPLES_PASSED is
                 * desktop-only and never valid here), and TIME_ELAPSED exists
                 * only behind its extension - without it the call is
                 * INVALID_ENUM and must not realize the name. */
                if (major < 2) return false;
                if (target === 0x88BF /* TIME_ELAPSED */) {
                    if (!ctx.getExtension("EXT_disjoint_timer_query_webgl2")) {
                        return false;
                    }
                } else if (![0x8C2F /* ANY_SAMPLES_PASSED */,
                             0x8D6A /* ANY_SAMPLES_PASSED_CONSERVATIVE */,
                             0x8C88 /* TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN */
                            ].includes(target)) {
                    return false;
                }
                /* A target that already has an active query answers
                 * INVALID_OPERATION without binding the new name, so a
                 * reserved name must stay reserved there too. */
                return !ctx.getQuery(target, 0x8865 /* CURRENT_QUERY */);
            default:
                /* glBindVertexArray / glBindAttribLocation name no target */
                return true;
            }
        };
        const pixelSource = (target, pointer, byteLength, type) => {
            if (boundBuffer(target)) return pointer >>> 0;
            return pointer && byteLength > 0 ? mem.pixels(pointer, byteLength, type) : null;
        };
        const hasMappedVertexBuffer = () => {
            if (!rendering.mappedBuffers.size) return false;
            const maxAttribs = Number(ctx.getParameter(0x8869 /* GL_MAX_VERTEX_ATTRIBS */)) || 0;
            for (let index = 0; index < maxAttribs; ++index) {
                if (ctx.getVertexAttrib(index, 0x8622 /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */)) {
                    const buffer = ctx.getVertexAttrib(index, 0x889F /* GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING */);
                    if (buffer && rendering.mappedBuffers.has(buffer)) return true;
                }
            }
            return false;
        };
        const [kindName, kindArg] = kind.split(":");
        /* A zero or stale object name is GL_INVALID_VALUE and the call does
         * nothing (GL 2.0 / ES 2.0 "Errors"). Handing the null to WebGL instead
         * throws "parameter 1 is not of type 'WebGLProgram'", which the runtime
         * cannot recover from: the whole module dies. The exceptions are the
         * calls where GL defines "names nothing" as ordinary input: glIs*
         * answers false, glDelete* ignores it, glBind*(.., 0)/glUseProgram(0)
         * unbind, glFramebuffer*(.., 0) detaches, and the uniform setters
         * ignore the -1 that a failed glGetUniformLocation returns. */
        /* glGetUniformLocation answers -1 for a uniform the compiler optimised
         * away, and passing that location to any glUniform* is specified to do
         * nothing - a "this uniform is optional" pattern apps rely on, so those
         * setters take a missing object (the scalar glUniform1f/2f/3f/4f and
         * 1i/2i/3i/4i are plain calls, the vector and matrix ones their own
         * kinds). */
        const nullObjectUnbinds = name === "glBindBuffer" || name === "glBindTexture" ||
            name === "glBindFramebuffer" || name === "glBindRenderbuffer" ||
            name === "glBindVertexArray" || name === "glBindSampler" ||
            name === "glBindTransformFeedback" || name === "glBindBufferBase" ||
            name === "glBindBufferRange";
        const uniformLocationSetter = name.startsWith("glUniform") && name !== "glUniformBlockBinding";
        /* glDeleteSync(NULL) is specified to be ignored, like the glDelete*
         * name arrays; glIsSync(NULL) is FALSE. glClientWaitSync/glWaitSync/
         * glGetSynciv do require a sync object, so they keep the error. */
        /* Unbind/detach calls take 0 as "no object" - but only 0: a stale or
         * foreign name is not a request to bind nothing. glBindBuffer(0x1234)
         * for a name that is gone is GL_INVALID_VALUE and leaves the binding
         * alone; treating it as an unbind would be a silent state change. */
        const acceptsMissingObject = kindName === "deleten" || uniformLocationSetter ||
            name.startsWith("glIs") || name.startsWith("glDelete") ||
            (nullObjectUnbinds && !missingName) ||
            (name === "glUseProgram" && !missingName) ||
            ((name === "glFramebufferTexture2D" || name === "glFramebufferRenderbuffer" ||
              name === "glFramebufferTextureLayer") && !missingName);
        if (missingObject && !acceptsMissingObject) {
            /* glBeginQuery(target, 0) and glBindBufferBase(target, index, 0)
             * are GL_INVALID_OPERATION in GL, not GL_INVALID_VALUE */
            rendering.error = name === "glBeginQuery" ? GL_INVALID_OPERATION : GL_INVALID_VALUE;
            return kindName.startsWith("location") ? -1 : 0;
        }
        if (wrongObjectClass) {
            /* GL 2.0 / ES 2.0 "Errors": an argument that names an object of the
             * wrong type is GL_INVALID_OPERATION, and the call does nothing -
             * the app's current binding/program stays as it was. (Only a *live*
             * name can get here; 0 and stale names were handled above.) */
            rendering.error ||= GL_INVALID_OPERATION;
            return kindName.startsWith("location") ? -1 : 0;
        }
        switch (kindName) {
        case "norm": {
            /* GLboolean arguments that go to a WebGL call whose IDL says
             * boolean (glVertexAttribPointer's normalized, glColorMask,
             * glDepthMask, glSampleCoverage's invert). The C side treats a
             * GLboolean as "any non-zero"; the IDL boolean conversion would
             * turn a raw 2 into true rather than reject it, so normalizing
             * here is defense in depth - every path carries a real boolean. */
            const copy = args.slice();
            for (const index of kindArg.split(",").map(Number)) {
                if (index >= 1 && index <= copy.length) {
                    copy[index - 1] = copy[index - 1] !== 0;
                }
            }
            return call(...copy);
        }
        case "plain": {
            if (name === "glDeleteSync") {
                /* the one deleter that takes a single handle instead of
                 * (count, names). The name has to leave the registry, or
                 * glIsSync() would keep answering true for an object WebGL has
                 * already dropped (and the name would pin the object).
                 *
                 * What each input gets, per GLES 3.0 (glDeleteSync):
                 *   0                  silently ignored, like every glDelete*
                 *   a live sync        released, deleteSync() called
                 *   already released   silent no-op (re-deleting, GL says)
                 *   never issued       GL_INVALID_VALUE
                 *   a non-sync name    GL_INVALID_VALUE, name kept (a program
                 *                      is not a sync object and stays usable)
                 * A context without deleteSync() keeps the name: nothing was
                 * deleted then, and the runtime must not pretend otherwise. */
                const syncName = rawNames && rawNames[0];
                const kind = registry.originKindOf(syncName);
                if (syncName !== 0) {
                    const known = registry.byName.has(syncName);
                    if (known) {
                        if (kind !== "sync") {
                            /* GL_INVALID_VALUE for "a value that is not a sync
                             * object". That covers a live object of another
                             * class (a program name) *and* a name whose class
                             * the bridge cannot derive (a query result from an
                             * object this runtime did not mint).
                             *
                             * Forwarding either to WebGL's deleteSync() is a
                             * WebIDL TypeError that escapes the wasm import and
                             * aborts the module; and failing closed is the
                             * documented rule for a name of unknown class (see
                             * the `classes` check above). The name is kept
                             * registered: the app still owns that object. */
                            rendering.error ||= GL_INVALID_VALUE;
                            return 0;
                        }
                    } else if (syncName > registry.next) {
                        /* names are issued monotonically from 1; anything
                         * above the high-water mark was never created */
                        rendering.error ||= GL_INVALID_VALUE;
                        return 0;
                    } else {
                        /* <= the high-water mark but not in the registry:
                         * issued once and then released - silent no-op */
                        return 0;
                    }
                }
                const object = registry.deref(syncName);
                if (object) {
                    if (typeof ctx.deleteSync === "function") {
                        ctx.deleteSync(object);
                    } else {
                        this.warnMissingGL(name, "the WebGL context has no deleteSync()");
                    }
                }
                /* 0, a stale name and a deleted one all end up unnamed, which
                 * is what glIsSync() has to answer from then on */
                registry.release(rawNames && rawNames[0]);
                return 0;
            }
            if (name === "glDeleteProgram" || name === "glDeleteShader") {
                const delName = rawNames && rawNames[0];
                /* kindOf is null for glGen* names until first bind; originKindOf
                 * also reports the class they were born as, so glDeleteProgram
                 * on a freshly gen'd buffer name is caught as wrong class. */
                const kind = registry.originKindOf(delName);
                const wanted = name === "glDeleteProgram" ? "program" : "shader";
                /* Zero is silently ignored, like every glDelete*. A name that
                 * exists in the registry with a known different class (a buffer
                 * name handed to glDeleteProgram) must not reach WebGL - it
                 * would throw a WebIDL TypeError. A name that was created and
                 * then deleted (retired) is a silent no-op, like GL says for
                 * re-deleting an object. A name that was never handed out at
                 * all is GL_INVALID_VALUE and never reaches WebGL. */
                if (delName !== 0) {
                    const known = registry.byName.has(delName);
                    if (known) {
                        if (kind && kind !== wanted) {
                            rendering.error ||= GL_INVALID_VALUE;
                            return 0;
                        }
                        /* right class or unknown kind - let through */
                    } else if (delName > registry.next) {
                        /* names are issued monotonically from 1; anything
                         * above the high-water mark was never created */
                        rendering.error ||= GL_INVALID_VALUE;
                        return 0;
                    } else {
                        /* <= the high-water mark but not in the registry:
                         * issued once and then released - silent no-op */
                        return 0;
                    }
                }
                if (delName === 0) {
                    return 0;
                }
            }
            if (name === "glGetError") {
                const pending = rendering.error | 0;
                if (pending) {
                    /* the error this runtime owed the app, before the ones the
                     * context itself is holding */
                    rendering.error = 0;
                    return pending;
                }
            }
            if ((name === "glIsProgram" || name === "glIsShader") && rawNames &&
                lifecycle.pending.has(rawNames[0]) && lifecycle.isAlive(rawNames[0])) {
                /* WebGL reports false for some delete-pending objects even
                 * while GL keeps them alive (current programs / attached
                 * shaders). Preserve GL's deferred-deletion behavior. */
                return 1;
            }
            /* glIsXxx(name) asks whether the *name* is an object of that type.
             * The registry answers, not the context: WebGL answers false for a
             * name it has not realized yet, which for a glCreate*() name (an
             * object from the moment it is returned) is already the wrong
             * answer. The registry knows the class, and it knows the one case
             * where GL also says no - a glGen*() name that has not been bound
             * yet, which is reserved rather than an object (see below).
             * glIsEnabled and glIsContextLost take no name. */
            if (rawNames && rawNames[0] !== 0 && name.startsWith("glIs") &&
                name !== "glIsEnabled" && name !== "glIsContextLost") {
                if (missingObject) {
                    return 0;
                }
                const wanted = name.slice(4).toLowerCase();
                const kind = registry.kindOf(rawNames[0]);
                /* glGen* names are reserved but not objects until first bind
                 * (GLES: glIsBuffer is false before first bind). */
                if (registry.isReserved(rawNames[0])) {
                    return 0;
                }
                /* an entry whose class is unknown (a name that came back from
                 * a query) is left to the context */
                if (kind) {
                    return kind === wanted ? 1 : 0;
                }
            }
            if (name === "glDrawArrays" || name === "glDrawArraysInstanced") {
                if (countError(args[2])) {
                    return 0;
                }
                if (hasMappedVertexBuffer()) {
                    rendering.error ||= GL_INVALID_OPERATION;
                    return 0;
                }
            }
            if (name === "glPixelStorei") {
                const [pname, value] = args;
                if (pname === GL_UNPACK_ALIGNMENT || pname === GL_PACK_ALIGNMENT) {
                    /* Invalid alignments are rejected by WebGL; don't let them
                     * corrupt the marshaller's last valid layout. */
                    if (value === 1 || value === 2 || value === 4 || value === 8) {
                        (pname === GL_UNPACK_ALIGNMENT ? rendering.unpack : rendering.pack).alignment = value;
                    }
                } else if (rendering.webglMajor >= 2 && value >= 0) {
                    const packState = rendering.pack;
                    const unpackState = rendering.unpack;
                    switch (pname) {
                    case GL_PACK_ROW_LENGTH: packState.rowLength = value; break;
                    case GL_PACK_SKIP_ROWS: packState.skipRows = value; break;
                    case GL_PACK_SKIP_PIXELS: packState.skipPixels = value; break;
                    case GL_UNPACK_ROW_LENGTH: unpackState.rowLength = value; break;
                    case GL_UNPACK_SKIP_ROWS: unpackState.skipRows = value; break;
                    case GL_UNPACK_SKIP_PIXELS: unpackState.skipPixels = value; break;
                    case GL_UNPACK_IMAGE_HEIGHT: unpackState.imageHeight = value; break;
                    case GL_UNPACK_SKIP_IMAGES: unpackState.skipImages = value; break;
                    default: break;
                    }
                }
            }
            /* Decide realization for reserved names BEFORE the call: the
             * predicates read context state - an already-active query on the
             * target, active transform feedback - that the call itself would
             * change (a successful beginQuery activates its own target), so
             * evaluating after the call would always see "already active".
             * The call runs either way; the context owns the error state. */
            let bindValid = null;
            if (entry.classes && rawNames &&
                (name.startsWith("glBind") || name === "glBeginQuery")) {
                for (const key of Object.keys(entry.classes)) {
                    const boundName = rawNames[Number(key)];
                    if (boundName && registry.isReserved(boundName)) {
                        bindValid = bindTargetValid();
                        break;
                    }
                }
            }
            const result = call(...args);
            /* Binding a generated name realizes it as an object of the bound
             * class. GLES: glGen* names are reserved but glIs* is false until
             * first bind, so only a real bind call realizes the name.
             *
             * "Real" is the point: glBindBuffer(0xDEAD, name) is
             * GL_INVALID_ENUM and binds nothing, so it must not turn a
             * reserved name into an object either - an app that then asks
             * glIsBuffer() has to keep hearing false. The target is checked
             * against the set the GLES spec accepts for that entry point; a
             * target that is not in the set realizes nothing, which is the
             * fail-safe direction and is also what WebGL does with it.
             *
             * (entry.classes is set on 55 entry points, most of which do not
             * bind anything - glAttachShader, glUseProgram, ... - so this is
             * restricted to the calls that really bind, and bindTargetValid()
             * is only consulted when one of them carries a reserved name.) */
            if (bindValid) {
                for (const key of Object.keys(entry.classes)) {
                    const boundName = rawNames[Number(key)];
                    if (boundName && registry.isReserved(boundName)) {
                        registry.setKind(boundName, entry.classes[key]);
                    }
                }
            }
            /* Object lifetimes GL does not end at glDelete* time: an attached
             * shader and the current program outlive their delete, so their
             * names have to keep working until the object really goes away
             * (web/gl_handles.mjs, GLLifecycle). Everything else - buffers,
             * textures, framebuffers, renderbuffers - dies on the spot in the
             * "deleten" case. */
            switch (name) {
            case "glAttachShader":
                lifecycle.attachShader(rawNames[0], rawNames[1]);
                break;
            case "glDetachShader":
                lifecycle.detachShader(rawNames[0], rawNames[1]);
                break;
            case "glUseProgram":
                lifecycle.useProgram(rawNames[0]);
                break;
            case "glBindBuffer":
                rendering.boundBuffers.set(args[0], args[1]);
                break;
            case "glDeleteShader":
                lifecycle.deleteShader(rawNames[0]);
                break;
            case "glDeleteProgram":
                lifecycle.deleteProgram(rawNames[0]);
                break;
            default:
                break;
            }
            /* glIs* answers GLboolean (GL_TRUE/GL_FALSE); WebGL returns a JS
             * boolean, and an entry point whose method was missing must not
             * make glIsTexture() answer "true" through undefined. */
            if (name.startsWith("glIs")) {
                return result ? 1 : 0;
            }
            return result;
        }
        case "create": {
            /* ctx.createShader()/createProgram()/...: hand out a name */
            const creator = ctx["create" + kindArg];
            if (typeof creator !== "function") {
                this.warnMissingGL(name, "the WebGL context cannot create " + kindArg);
                return 0;
            }
            /* the class is the one the WebGL method creates: createVertexArray
             * is a "vertexarray", which is what glIsVertexArray() asks for.
             * intern() stores the kind it is given, so it gets the class, not
             * the creator name. */
            return registry.intern(creator.apply(ctx, args), creatorKind("create" + kindArg));
        }
        case "location": {
            /* glGetUniformLocation: the last argument is a C string, the
             * result is a WebGLUniformLocation (or null -> -1, like GL).
             * Tagged "location" so wrong-class guards never hand a
             * WebGLUniformLocation to deleteProgram/deleteShader (which would
             * throw a WebIDL TypeError and kill the module). glIs* answers
             * false for it, classes checks exclude it. */
            const last = args.length - 1;
            const copy = args.slice();
            copy[last] = mem.string(args[last]);
            const location = ctx.getUniformLocation(copy[0], copy[1]);
            return location ? registry.intern(location, "location", "location") : -1;
        }
        case "plainstr": {
            const last = args.length - 1;
            const copy = args.slice();
            copy[last] = mem.string(args[last]);
            return call(...copy);
        }
        case "fencesync": {
            if (typeof ctx.fenceSync !== "function") {
                this.warnMissingGL(name, "the WebGL context has no sync objects");
                return 0;
            }
            /* interned with its class so that glIsSync() and the class check on
             * glDeleteSync()/glClientWaitSync() can answer for it: a GLsync has
             * no glGen* counterpart, so this is the only place the class is
             * known */
            return registry.intern(ctx.fenceSync(args[0], args[1]), "sync");
        }
        case "clientwaitsync":
            return ctx.clientWaitSync(args[0], args[1], Number(args[2]));
        case "waitsync": {
            /* WebGL exposes GLint64 as a Number and uses -1 for
             * GL_TIMEOUT_IGNORED. The C GL signature is GLuint64, so convert
             * the all-ones unsigned sentinel explicitly instead of rounding
             * it to 2^64 as a JavaScript Number. */
            const timeout = typeof args[2] === "bigint" && args[2] === 0xFFFFFFFFFFFFFFFFn
                ? -1 : Number(args[2]);
            return ctx.waitSync(args[0], args[1], timeout);
        }
        case "getactiveinfo": {
            let info;
            if (name === "glGetActiveAttrib") {
                info = ctx.getActiveAttrib(args[0], args[1]);
            } else if (name === "glGetActiveUniform") {
                info = ctx.getActiveUniform(args[0], args[1]);
            } else {
                info = ctx.getTransformFeedbackVarying(args[0], args[1]);
            }
            /* GL_INVALID_VALUE for a negative bufSize (ES 3.0 2.10.1) */
            if (countError(args[2])) {
                return 0;
            }
            const bufSize = Math.max(0, args[2]);
            /* `length` is the number of characters *actually written* into the
             * buffer, excluding the terminator - not the length of the whole
             * name. ES 3.0 glGetActiveUniform:
             *
             *   "Returns the number of characters actually written by OpenGL
             *    in the string indicated by name (excluding the null
             *    terminator)"
             *
             * and for a name that does not fit (glGetProgramResourceName, the
             * same rule): "the first bufSize-1 characters of the name string
             * will be written to name, followed by a null terminator."
             *
             * So a truncated name reports the truncated count, and an app that
             * wants to detect truncation compares against its own bufSize
             * (which it already has). Reporting the untruncated length instead
             * would make an app read past the end of its own buffer. Both the
             * string and the count therefore come from one writeString(). */
            const written = info && args[6] ? mem.writeString(args[6], info.name || "", bufSize) : 0;
            if (args[3]) mem.i32(args[3])[0] = info ? written : 0;
            if (args[4]) mem.i32(args[4])[0] = info ? numeric(info.size) : 0;
            /* GLenum is a 32-bit enum in ES 3 (glGetActiveUniform's `type` is
             * GL_UNSIGNED_INT >> 0); writing it as a float view would be a
             * different width, writing it through the byte view a substring */
            if (args[5]) mem.i32(args[5])[0] = info ? numeric(info.type) : 0;
            return 0;
        }
        case "getblockname": {
            if (countError(args[2])) {
                return 0;
            }
            const text = ctx.getActiveUniformBlockName(args[0], args[1]) || "";
            const written = args[4] ? mem.writeString(args[4], text, Math.max(0, args[2])) : 0;
            if (args[3]) mem.i32(args[3])[0] = written;
            return 0;
        }
        case "transformfeedbackvaryings": {
            const varyings = [];
            if (countError(args[1]) || arrayError(args[2], args[1])) {
                return 0;
            }
            const pointers = mem.u32(args[2], args[1]);
            for (let i = 0; i < pointers.length; ++i) varyings.push(mem.string(pointers[i]));
            return ctx.transformFeedbackVaryings(args[0], varyings, args[3]);
        }
        case "getstring":
        case "getstringi": {
            const supportedExtensions = () => extensionReport(
                ctx.getSupportedExtensions ? ctx.getSupportedExtensions() || [] : [],
                rendering.webglMajor).reported;
            let value;
            let extensionIndex = -1;
            if (kindName === "getstringi") {
                if (rendering.webglMajor < 2) {
                    this.warnMissingGL(name, "glGetStringi requires a WebGL 2 context");
                    return 0;
                }
                if (args[0] !== GL_EXTENSIONS) {
                    rendering.error ||= GL_INVALID_ENUM;
                    return 0;
                }
                const extensions = supportedExtensions();
                extensionIndex = args[1] >>> 0;
                if (extensionIndex >= extensions.length) {
                    rendering.error ||= GL_INVALID_VALUE;
                    return 0;
                }
                value = extensions[extensionIndex];
                /* WebGL extensions are opt-in, while GL extension strings
                 * describe functionality available to the current context.
                 * SDL_GL_ExtensionSupported() probes the GL string, so enable
                 * the browser extension the reported GLES name stands for. */
                if (ctx.getExtension && value.startsWith("GL_")) {
                    ctx.getExtension(browserExtensionFor(value.slice(3)));
                }
            } else if (args[0] === GL_EXTENSIONS) {
                if (rendering.webglMajor >= 2) {
                    /* GLES 3 removed glGetString(GL_EXTENSIONS); use
                     * glGetStringi and GL_NUM_EXTENSIONS instead. */
                    rendering.error ||= GL_INVALID_ENUM;
                    return 0;
                }
                const sets = extensionReport(
                    ctx.getSupportedExtensions ? ctx.getSupportedExtensions() || [] : [],
                    rendering.webglMajor);
                if (ctx.getExtension) {
                    for (const extension of sets.enable) ctx.getExtension(extension);
                }
                value = sets.reported.join(" ");
            } else {
                value = call(...args);
            }
            let text = value === null || value === undefined ? "" : String(value);
            /* Present browser version strings as the corresponding GL ES API
             * version: many GL clients parse the leading major/minor digits. */
            if (kindName === "getstring" && args[0] === GL_VERSION && /^WebGL 2/i.test(text)) {
                text = "OpenGL ES 3.0 (WebGL 2)";
            } else if (kindName === "getstring" && args[0] === GL_VERSION && /^WebGL 1/i.test(text)) {
                text = "OpenGL ES 2.0 (WebGL 1)";
            } else if (kindName === "getstring" && args[0] === GL_SHADING_LANGUAGE_VERSION && /^WebGL GLSL ES 3/i.test(text)) {
                text = "OpenGL ES GLSL ES 3.00 (WebGL 2)";
            } else if (kindName === "getstring" && args[0] === GL_SHADING_LANGUAGE_VERSION && /^WebGL GLSL ES 1/i.test(text)) {
                /* a GLES 2 client parses the leading "OpenGL ES GLSL ES 1.0"
                 * (and picks its #version from the minor digit) */
                text = "OpenGL ES GLSL ES 1.00 (WebGL 1)";
            }
            /* One slot per (context, name): string pointers stay stable for the
             * life of a context. glGetStringi has one slot per extension index. */
            const slotName = kindName === "getstringi" ? ((GL_EXTENSIONS + 0x10000 + extensionIndex) | 0) : args[0];
            /* The slot has to hold the *UTF-8* encoding: String#length counts
             * UTF-16 code units, and a vendor string with a non-ASCII
             * character in it would otherwise be cut short (or split in the
             * middle of a sequence, handing the app invalid UTF-8). */
            const bytes = mem.encoder.encode(text).length;
            const ptr = this.exports.sdlop_web_gl_string(rendering.id, slotName, bytes);
            if (!ptr) {
                return 0;
            }
            mem.writeString(ptr, text, bytes + 1);
            return ptr;
        }
        case "intparami": {
            if (typeof ctx.getIndexedParameter !== "function") {
                this.warnMissingGL(name, "the WebGL context has no indexed-parameter queries");
                mem.i32(args[2])[0] = 0;
                return 0;
            }
            const value = ctx.getIndexedParameter(args[0], args[1]);
            /* glGetIntegeri_v: a GLint[4] or a single value; the array form is
             * what GL_BLEND_EQUATION_RGB style enums and the indexed
             * UBO/transform-feedback bindings answer with */
            const values = value && typeof value.length === "number" ? Array.from(value) : [value];
            const out = mem.i32(args[2], values.length);
            for (let i = 0; i < values.length && i < out.length; i++) out[i] = numeric(values[i]);
            return 0;
        }
        case "getqueryiv": {
            const value = ctx.getQuery(args[0], args[1]);
            mem.i32(args[2])[0] = numeric(value);
            return 0;
        }
        case "getqueryobject": {
            const value = ctx.getQueryParameter(args[0], args[1]);
            mem[kindArg === "u" ? "u32" : "i32"](args[2])[0] = numeric(value);
            return 0;
        }
        case "getsynciv": {
            /* GLsizei count, GLsizei *length, GLint *values. `count` is the
             * size of the caller's array, so writing count values into it is
             * right; `length` (when given) is what was written. */
            if (countError(args[2])) {
                return 0;
            }
            const value = ctx.getSyncParameter(args[0], args[1]);
            const values = value && typeof value.length === "number" ? Array.from(value) : [value];
            const n = Math.min(Math.max(0, args[2]), values.length);
            const out = mem.i32(args[4], n);
            for (let i = 0; i < n && i < out.length; i++) out[i] = numeric(values[i]);
            if (args[3]) mem.i32(args[3])[0] = n;
            return 0;
        }
        case "gettexparam":
        case "getsamplerparam": {
            /* The answer is one texel of state: a number, or - for a 0x813A
             * GL_TEXTURE_BORDER_COLOR style pname - an array WebGL fills to the
             * caller's `count`. Here the caller gives only a pointer, so the
             * array is sized by what the context returned; the int/float
             * variant decides the element width, not the numeric value. */
            const value = kindName === "gettexparam"
                ? ctx.getTexParameter(args[0], args[1])
                : ctx.getSamplerParameter(args[0], args[1]);
            if (value === null || value === undefined) {
                return 0; /* WebGL already recorded the GL error */
            }
            const values = Array.isArray(value) || ArrayBuffer.isView(value)
                ? Array.from(value) : [value];
            const view = mem[kindArg === "f" ? "f32" : "i32"](args[2], values.length);
            for (let i = 0; i < values.length && i < view.length; i++) {
                view[i] = kindArg === "f" ? (Number.isFinite(Number(values[i])) ? Number(values[i]) : 0)
                    : (Number(values[i]) | 0);
            }
            return 0;
        }
        case "texparam":
        case "samplerparam": {
            /* glTexParameterfv/iv and glSamplerParameterfv/iv take one scalar
             * (_f/_i suffix) - a vector form does not exist in WebGL for the
             * setters. A pointer the app did not provide is a no-op with an
             * error; a float and an int read of the same memory must not be
             * confused. */
            if (!args[2]) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            const setter = kindName === "texparam" ? "texParameter" : "samplerParameter";
            const isFloat = kindArg === "f";
            const method = ctx[setter + (isFloat ? "f" : "i")];
            if (typeof method !== "function") {
                this.warnMissingGL(name, "the WebGL context has no " + setter + (isFloat ? "f" : "i"));
                return 0;
            }
            const value = isFloat ? mem.f32(args[2], 1)[0] : mem.i32(args[2], 1)[0];
            return method.call(ctx, args[0], args[1], value);
        }
        case "getuniform": {
            /* glGetUniformfv/iv/uiv. WebGL answers the array the uniform's type
             * needs (a matrix is 4/6/9/16 floats, an array uniform the whole
             * array), so the view is sized by what came back - never by the
             * caller, who does not know the length either. A null answer is
             * "no such uniform location": GL_INVALID_OPERATION, and the caller's
             * buffer is left alone rather than filled with zeros that look like
             * real uniform data. */
            if (!args[2]) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            const value = ctx.getUniform(args[0], args[1]);
            if (value === null || value === undefined) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            const values = Array.isArray(value) || ArrayBuffer.isView(value)
                ? Array.from(value) : [value];
            const viewName = kindArg === "f" ? "f32" : kindArg === "u" ? "u32" : "i32";
            const view = mem[viewName](args[2], values.length);
            for (let i = 0; i < values.length && i < view.length; i++) view[i] = numeric(values[i]);
            return 0;
        }
        case "intparam":
        case "floatparam":
        case "boolparam": {
            /* There is no getIntegerv/getFloatv/getBooleanv on a WebGL
             * context: all three are getParameter(). The result is a number, an
             * array (ranges, viewport, ...) or - for the binding queries such
             * as GL_ARRAY_BUFFER_BINDING or GL_TEXTURE_BINDING_2D - a WebGL
             * object, which has to come back as its GL name. */
            const out = args[1];
            let value;
            if (args[0] === GL_NUM_EXTENSIONS) {
                if (rendering.webglMajor < 2) {
                    rendering.error ||= GL_INVALID_ENUM;
                    value = 0;
                } else {
                    /* The count has to describe the list an app can actually
                     * read: extensionReport() drops the names with no GLES
                     * spelling and substitutes the GLES one for the rest, so
                     * the browser's own length would index past the end of
                     * glGetStringi's answer and disagree with
                     * glGetString(GL_EXTENSIONS). */
                    value = ctx.getSupportedExtensions
                        ? extensionReport(ctx.getSupportedExtensions() || [], rendering.webglMajor).reported.length
                        : 0;
                }
            } else {
                value = ctx.getParameter(args[0]);
            }
            if (value && typeof value === "object" && typeof value.length !== "number") {
                /* Tag query results with their class so that glDeleteProgram/
                 * glDeleteShader can reject wrong-class names instead of
                 * forwarding a WebGL object of the wrong type to a typed
                 * deleter (which would throw a WebIDL TypeError through the
                 * wasm import).
                 *
                 * Every binding query answers with an object, not just
                 * GL_CURRENT_PROGRAM: GL_ARRAY_BUFFER_BINDING, TEXTURE_BINDING_2D,
                 * FRAMEBUFFER_BINDING, RENDERBUFFER_BINDING, VERTEX_ARRAY_BINDING,
                 * SAMPLER_BINDING, ... all do. The class comes from the object
                 * itself (glClassOfObject), so an object-valued pname this file
                 * has never heard of is still tagged correctly. */
                const queryKind = objectKindOf(value);
                if (!queryKind) {
                    /* An object whose class this runtime cannot name (not one of
                     * the WebGL interfaces the glue knows). Handing out a name
                     * for it would produce a handle no glIs*() recognises and no
                     * deleter may safely receive, so report GL_INVALID_OPERATION
                     * and write no name - GL's answer for a query the
                     * implementation cannot satisfy. */
                    rendering.error ||= GL_INVALID_OPERATION;
                    value = 0;
                } else {
                    value = registry.intern(value, queryKind);
                }
            }
            const values = value && typeof value.length === "number" ? Array.from(value) : [value];
            if (kindName === "boolparam") {
                /* GLboolean is one byte, not a Uint32 */
                const view = mem.bytes(out, values.length);
                for (let i = 0; i < values.length; i++) {
                    view[i] = values[i] ? 1 : 0;
                }
            } else if (kindName === "floatparam") {
                const view = mem.f32(out, values.length);
                for (let i = 0; i < values.length; i++) {
                    view[i] = Number(values[i]);
                }
            } else {
                const view = mem.i32(out, values.length);
                for (let i = 0; i < values.length; i++) {
                    view[i] = Number(values[i]) | 0;
                }
            }
            return 0;
        }
        case "gen": {
            /* The def names the WebGL creator (gen:createTexture), so a name
             * match cannot pick the wrong object class - glGenTextures used to
             * be the fallback for anything unrecognised. */
            const count = args[0];
            const out = args[1];
            if (countError(count) || arrayError(out, count)) {
                return 0;
            }
            const view = mem.u32(out, count);
            const creator = kindArg || "createTexture";
            if (typeof ctx[creator] !== "function") {
                this.warnMissingGL(name, "the WebGL context has no " + creator + "()");
                view.fill(0);
                return 0;
            }
            /* the view is clamped to wasm memory, so a count the C side got
             * wrong cannot overrun it (or hang the page) */
            for (let i = 0; i < view.length; i++) {
                const object = ctx[creator]();
                /* a context that is out of memory answers null: one failed
                 * name, not a JS TypeError out of the import. glGen* names are
                 * reserved but not objects until first bind (GLES: glIsBuffer
                 * is false before first bind), so intern without a kind and
                 * mark the name as reserved; the bind call realizes it. */
                if (object) {
                    const name = registry.intern(object, null, creatorKind(creator));
                    registry.reserve(name);
                    view[i] = name;
                } else {
                    view[i] = 0;
                }
            }
            return 0;
        }
        case "deleten": {
            const count = args[0];
            if (countError(count) || arrayError(args[1], count)) {
                return 0;
            }
            const view = mem.u32(args[1], count);
            const deleter = kindArg || "deleteTexture";
            const wanted = creatorKind(deleter);
            if (typeof ctx[deleter] !== "function") {
                /* no such WebGL method (they are WebGL 2 only): the names the
                 * app asked to delete are gone from its point of view, so they
                 * must not answer glIs*() any more — but only names of this
                 * class. A name of another class (a texture passed to
                 * glDeleteSamplers on a WebGL 1 context) is ignored, not
                 * dropped from the registry. */
                this.warnMissingGL(name, "the WebGL context has no " + deleter + "()");
                for (const objectName of Array.from(view)) {
                    /* originKindOf, not kindOf: a reserved glGen* name has no
                     * kind yet but was born as one particular class, and it has
                     * to be protected from a deleter of a different class just
                     * like a realized object. */
                    const known = registry.originKindOf(objectName);
                    if (wanted && objectName && known && known !== wanted) {
                        continue;
                    }
                    registry.release(objectName);
                }
                return 0;
            }
            const unmapBuffer = deleter === "deleteBuffer";
            const deleterKind = creatorKind(deleter);
            for (const objectName of Array.from(view)) {
                /* kindOf is null for glGen* names until first bind;
                 * originKindOf also reports the class they were born as. */
                const known = registry.originKindOf(objectName);
                if (deleterKind && objectName && known && known !== deleterKind) {
                    /* glDeleteBuffers with a program name: GL ignores a name
                     * that is not a buffer object. Handing the program to
                     * WebGL's deleteBuffer() is a WebIDL TypeError that kills
                     * the module, and the object must stay alive. */
                    continue;
                }
                /* A name born outside any creator (a query result) has no class
                 * yet. Deliberately nothing here: the name is about to be
                 * released, so a class would not outlive this loop, and if the
                 * class is unknown the object is left to WebGL, which is the
                 * documented rule for query-derived names. */
                const object = registry.deref(objectName);
                /* GLES 3: deleting a mapped buffer implicitly unmaps it first -
                 * drop the emulated mapping block and its bookkeeping, unbind
                 * if needed, then delete the buffer as usual. */
                if (object && unmapBuffer && rendering.mappedBuffers.has(object)) {
                    const mapping = rendering.mappedBuffers.get(object);
                    rendering.mappedBuffers.delete(object);
                    if (typeof this.exports.sdlop_web_gl_map_free === "function") {
                        this.exports.sdlop_web_gl_map_free(mapping.ptr);
                    }
                    for (const [target, bound] of rendering.boundBuffers) {
                        if (bound === object) rendering.boundBuffers.set(target, null);
                    }
                }
                if (object) {
                    ctx[deleter](object);
                    if (unmapBuffer) {
                        for (const [target, bound] of rendering.boundBuffers) {
                            if (bound === object) rendering.boundBuffers.set(target, null);
                        }
                    }
                }
                /* 0 and stale names: nothing to delete (GL ignores them) */
                registry.release(objectName);
            }
            return 0;
        }
        case "shadersource": {
            const [shader, count, stringsPtr, lengthsPtr] = args;
            if (countError(count) || arrayError(stringsPtr, count)) {
                return 0;
            }
            const pointers = mem.u32(stringsPtr, count);
            /* clamped: only the pointers that exist in wasm memory are read */
            const lengths = lengthsPtr ? mem.i32(lengthsPtr, pointers.length) : null;
            let source = "";
            for (let i = 0; i < pointers.length; i++) {
                if (lengths && lengths[i] >= 0) {
                    source += mem.decode(mem.bytes(pointers[i], lengths[i]));
                } else {
                    source += mem.string(pointers[i]);
                }
            }
            /* WEBGL_clip_cull_distance's only capability is the
             * GL_ANGLE_clip_cull_distance directive; a shader that uses
             * gl_ClipDistance/gl_CullDistance must enable it or it fails to
             * compile. The extension is enabled at context creation, so add
             * the directive when the app wrote a distance built-in without
             * one. This bridge only ever adds the directive for shaders that
             * reference it - nothing else is rewritten. */
            if ((rendering.clipCullDistance || (ctx.getSupportedExtensions &&
                     (ctx.getSupportedExtensions() || []).includes("WEBGL_clip_cull_distance"))) &&
                /\bgl_(Clip|Cull)Distance\b/.test(source) &&
                !/#extension\s+GL_ANGLE_clip_cull_distance\b/.test(source)) {
                source = "#extension GL_ANGLE_clip_cull_distance : require\n" + source;
            }
            ctx.shaderSource(shader, source);
            return 0;
        }
        case "getlog":
        case "getsource": {
            const [object, bufferSize, lengthPtr, logPtr] = args;
            if (countError(bufferSize)) {
                return 0;
            }
            const text = kindName === "getlog"
                ? (name.includes("Program") ? ctx.getProgramInfoLog(object) : ctx.getShaderInfoLog(object))
                : ctx.getShaderSource(object);
            const value = text === null || text === undefined ? "" : String(text);
            /* Same rule as glGetActiveUniform above: `length` is the number of
             * characters actually written (excluding the terminator), so a
             * truncated log reports the truncated count, not the full one. */
            const written = mem.writeString(logPtr, value, Math.max(0, bufferSize));
            if (lengthPtr) {
                mem.i32(lengthPtr)[0] = written;
            }
            return 0;
        }
        case "getuniformindices": {
            const [program, count, namesPtr, indicesPtr] = args;
            if (countError(count) || arrayError(namesPtr, count) || arrayError(indicesPtr, count)) {
                return 0;
            }
            if (typeof ctx.getUniformIndices !== "function") {
                this.warnMissingGL(name, "the WebGL context has no uniform-index queries");
                mem.u32(indicesPtr, Math.max(0, count)).fill(0xFFFFFFFF);
                return 0;
            }
            const pointers = mem.u32(namesPtr, Math.max(0, count));
            const names = Array.from(pointers, (ptr) => mem.string(ptr));
            const values = ctx.getUniformIndices(program, names);
            const out = mem.u32(indicesPtr, pointers.length);
            for (let i = 0; i < out.length; i++) {
                out[i] = values && values[i] !== undefined ? values[i] : 0xFFFFFFFF;
            }
            return 0;
        }
        case "getactiveuniforms": {
            const [program, count, indicesPtr, pname, paramsPtr] = args;
            if (countError(count) || arrayError(indicesPtr, count) || arrayError(paramsPtr, count)) {
                return 0;
            }
            if (typeof ctx.getActiveUniforms !== "function") {
                this.warnMissingGL(name, "the WebGL context has no active-uniform queries");
                mem.i32(paramsPtr, Math.max(0, count)).fill(0);
                return 0;
            }
            const indices = mem.u32(indicesPtr, Math.max(0, count));
            const values = ctx.getActiveUniforms(program, Array.from(indices), pname) || [];
            const out = mem.i32(paramsPtr, indices.length);
            for (let i = 0; i < out.length; i++) {
                out[i] = values[i] === undefined ? 0 : numeric(values[i]);
            }
            return 0;
        }
        case "getblockparam": {
            if (typeof ctx.getActiveUniformBlockParameter !== "function") {
                this.warnMissingGL(name, "the WebGL context has no uniform-block queries");
                mem.i32(args[3])[0] = 0;
                return 0;
            }
            const value = ctx.getActiveUniformBlockParameter(args[0], args[1], args[2]);
            if (value && typeof value.length === "number") {
                const out = mem.i32(args[3], value.length);
                for (let i = 0; i < value.length && i < out.length; i++) out[i] = numeric(value[i]);
            } else {
                mem.i32(args[3])[0] = numeric(value);
            }
            return 0;
        }
        case "getattached": {
            const [program, maxCount, countPtr, shadersPtr] = args;
            const list = ctx.getAttachedShaders(program) || [];
            const n = Math.max(0, Math.min(list.length, maxCount));
            const view = mem.u32(shadersPtr, n);
            for (let i = 0; i < n && i < view.length; i++) {
                view[i] = registry.intern(list[i], "shader");
            }
            if (countPtr) {
                mem.i32(countPtr)[0] = n;
            }
            return 0;
        }
        case "getobjiv": {
            /* glGetProgramiv/glGetShaderiv: one GLint. WebGL may answer an
             * array for the pnames that describe a resource (the active
             * uniform/attribute counts are numbers, but GL_ACTIVE_UNIFORM_BLOCKS
             * and the binary lengths are not always), so the reply is copied
             * field by field into the caller's GLint. */
            const [object, pname, out] = args;
            const value = name.includes("Program")
                ? ctx.getProgramParameter(object, pname)
                : ctx.getShaderParameter(object, pname);
            if (!out) {
                return 0;
            }
            if (value && typeof value.length === "number") {
                const view = mem.i32(out, value.length);
                for (let i = 0; i < value.length && i < view.length; i++) view[i] = numeric(value[i]);
                return 0;
            }
            mem.i32(out)[0] = typeof value === "number" ? (value | 0) : (value ? 1 : 0);
            return 0;
        }
        case "getbufferiv":
        case "getbufferparam64": {
            const target = args[0], pname = args[1];
            const buffer = boundBuffer(target);
            const mapping = buffer && rendering.mappedBuffers.get(buffer);
            let value;
            /* GL: every glGetBufferParameter* with no buffer bound to `target`
             * is GL_INVALID_OPERATION and writes nothing. WebGL answers
             * null/0 for some of these instead, which reads as a real value. */
            if (!buffer) {
                rendering.error ||= GL_INVALID_OPERATION;
                value = 0;
            } else if (pname === 0x88BC /* GL_BUFFER_MAPPED */) {
                value = !!mapping;
            } else if (pname === 0x911F /* GL_BUFFER_ACCESS_FLAGS */) {
                value = mapping ? mapping.access : 0;
            } else if (pname === 0x9120 /* GL_BUFFER_MAP_LENGTH */) {
                value = mapping ? mapping.length : 0;
            } else if (pname === 0x9121 /* GL_BUFFER_MAP_OFFSET */) {
                value = mapping ? mapping.offset : 0;
            } else {
                value = ctx.getBufferParameter(target, pname);
            }
            if (kindName === "getbufferparam64") mem.i64view(args[2])[0] = asBigInt(value);
            else mem.i32(args[2])[0] = typeof value === "boolean" ? (value ? 1 : 0) :
                (typeof value === "number" ? value : 0);
            return 0;
        }
        case "getint64":
        case "getint64i": {
            const value = kindName === "getint64i"
                ? ctx.getIndexedParameter(args[0], args[1])
                : ctx.getParameter(args[0]);
            const values = value && typeof value.length === "number" ? Array.from(value) : [value];
            const out = mem.i64view(args[kindName === "getint64i" ? 2 : 1], values.length);
            for (let i = 0; i < values.length && i < out.length; i++) out[i] = asBigInt(values[i]);
            return 0;
        }
        case "getbufferptr": {
            if (args[1] !== 0x88BD /* GL_BUFFER_MAP_POINTER */) {
                rendering.error ||= 0x0500 /* GL_INVALID_ENUM */;
                mem.u32(args[2])[0] = 0;
                return 0;
            }
            const buffer = boundBuffer(args[0]);
            if (!buffer) rendering.error ||= GL_INVALID_OPERATION;
            const mapping = buffer && rendering.mappedBuffers.get(buffer);
            if (args[2]) {
                mem.u32(args[2])[0] = mapping ? mapping.ptr : 0;
            }
            return 0;
        }
        case "getinternalformat": {
            if (typeof ctx.getInternalformatParameter !== "function") {
                this.warnMissingGL(name, "the WebGL context has no internal-format queries");
                mem.i32(args[4], Math.max(0, args[3])).fill(0);
                return 0;
            }
            const value = ctx.getInternalformatParameter(args[0], args[1], args[2]);
            /* getInternalformatParameter answers an Int32Array for
             * GL_NUM_SAMPLE_COUNTS and for GL_SAMPLES, a number for the
             * single-value enums - and nothing at all for an internal format
             * the context does not support (GL_INVALID_ENUM is left to WebGL's
             * own error at the next glGetError). */
            if (value === null || value === undefined) {
                return 0;
            }
            const values = typeof value.length === "number" ? Array.from(value) : [value];
            const n = Math.min(Math.max(0, args[3]), values.length);
            if (!args[4]) {
                return 0;
            }
            const out = mem.i32(args[4], n);
            for (let i = 0; i < out.length && i < n; i++) out[i] = numeric(values[i]);
            return 0;
        }
        case "getrenderbufiv": {
            const value = ctx.getRenderbufferParameter(args[0], args[1]);
            mem.i32(args[2])[0] = typeof value === "number" ? value : 0;
            return 0;
        }
        case "getfbattachiv": {
            /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME answers with the attached
             * renderbuffer/texture, the other parameters with numbers or
             * booleans */
            const value = ctx.getFramebufferAttachmentParameter(args[0], args[1], args[2]);
            if (!args[3]) {
                return 0;
            }
            mem.i32(args[3])[0] = numeric(value);
            return 0;
        }
        case "getprecision": {
            const value = ctx.getShaderPrecisionFormat(args[0], args[1]) || { rangeMin: 0, rangeMax: 0, precision: 0 };
            const range = mem.i32(args[2], 2);
            range[0] = value.rangeMin;
            range[1] = value.rangeMax;
            mem.i32(args[3])[0] = value.precision;
            return 0;
        }
        case "getattribfv":
        case "getattribiv": {
            const value = ctx.getVertexAttrib(args[0], args[1]);
            if (value && typeof value.length === "number") {
                const view = kindName === "getattribfv" ? mem.f32(args[2], value.length) : mem.i32(args[2], value.length);
                for (let i = 0; i < value.length; i++) {
                    view[i] = value[i];
                }
            } else if (kindName === "getattribfv") {
                /* a scalar answer to a glGetVertexAttribfv query: the caller
                 * reads it back as a float, so it has to be stored as one
                 * (writing 4 through an integer view reads back 5.6e-45) */
                mem.f32(args[2])[0] = numeric(value);
            } else {
                /* a number, or the bound buffer of
                 * GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING */
                mem.i32(args[2])[0] = numeric(value);
            }
            return 0;
        }
        case "getattribi": {
            const value = ctx.getVertexAttrib(args[0], args[1]);
            const values = value && typeof value.length === "number" ? Array.from(value) : [value];
            const out = mem[kindArg === "u" ? "u32" : "i32"](args[2], values.length);
            for (let i = 0; i < values.length; i++) out[i] = numeric(values[i]);
            return 0;
        }
        case "getattribptr": {
            mem.u32(args[2])[0] = ctx.getVertexAttribOffset(args[0], args[1]) >>> 0;
            return 0;
        }
        case "mapbuffer": {
            const [target, offset, length, access] = args;
            const buffer = boundBuffer(target);
            if (!buffer || rendering.mappedBuffers.has(buffer)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            const bufferSize = Number(ctx.getBufferParameter(target, 0x8764 /* GL_BUFFER_SIZE */));
            const read = (access & 0x1) !== 0;
            const write = (access & 0x2) !== 0;
            const invalidReadCombination = read && (access & (0x04 | 0x08 | 0x10 | 0x20));
            const invalidFlushCombination = (access & 0x10) && !write;
            if (offset < 0 || length <= 0 || offset + length > bufferSize ||
                !(read || write) || (access & ~0x3F)) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            if (invalidReadCombination || invalidFlushCombination) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            const ptr = this.exports.sdlop_web_gl_map_alloc(rendering.id, length);
            if (!ptr) {
                rendering.error ||= 0x0505 /* GL_OUT_OF_MEMORY */;
                return 0;
            }
            const record = { ptr, offset, length, access, target, buffer };
            try {
                if (!(access & 0x0C /* INVALIDATE_RANGE/BUFFER */)) {
                    ctx.getBufferSubData(target, offset, mem.bytes(ptr, length));
                }
            } catch (error) {
                this.exports.sdlop_web_gl_map_free(ptr);
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            rendering.mappedBuffers.set(buffer, record);
            return ptr;
        }
        case "flushmapped": {
            const [target, relativeOffset, length] = args;
            const buffer = boundBuffer(target);
            const mapping = buffer && rendering.mappedBuffers.get(buffer);
            if (!mapping || !(mapping.access & 2) || !(mapping.access & 0x10)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            if (relativeOffset < 0 || length < 0 || relativeOffset + length > mapping.length) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            /* the flush range is part of the mapping, and the mapping is in
             * wasm memory: a range outside either is GL_INVALID_VALUE-bound
             * (checked above) and never reaches the typed-array constructor
             * with a length wasm memory does not have */
            if (length > 0 && addressable(mapping.ptr + relativeOffset, length)) {
                ctx.bufferSubData(target, mapping.offset + relativeOffset,
                    mem.bytes(mapping.ptr + relativeOffset, length));
            }
            return 0;
        }
        case "unmapbuffer": {
            const target = args[0];
            const buffer = boundBuffer(target);
            const mapping = buffer && rendering.mappedBuffers.get(buffer);
            if (!mapping) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            if ((mapping.access & 2) && !(mapping.access & 0x10)) {
                try {
                    ctx.bufferSubData(mapping.target, mapping.offset, mem.bytes(mapping.ptr, mapping.length));
                } catch (error) {
                    /* WebGL can reject the write (the buffer was resized under
                     * the mapping, or the context is lost). The mapping is over
                     * either way and its block is freed; the failure becomes a
                     * GL error rather than an exception out of the import. */
                    this.exports.sdlop_web_gl_map_free(mapping.ptr);
                    rendering.mappedBuffers.delete(buffer);
                    rendering.error ||= GL_INVALID_OPERATION;
                    return 0;
                }
            }
            rendering.mappedBuffers.delete(buffer);
            this.exports.sdlop_web_gl_map_free(mapping.ptr);
            return 1;
        }
        case "bufferdata": {
            const [target, size, dataPtr, usage] = args;
            const buffer = boundBuffer(target);
            if (buffer && rendering.mappedBuffers.has(buffer)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            if (size < 0) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            if (dataPtr && size > 0 && !addressable(dataPtr, size)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            /* an unbound buffer is GL_INVALID_OPERATION, and WebGL refuses a
             * byte count handed to a buffer it cannot see */
            if (!buffer) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            const data = dataPtr && size > 0 ? mem.bytes(dataPtr, size) : size;
            ctx.bufferData(target, data, usage);
            return 0;
        }
        case "buffersubdata": {
            const [target, offset, size, dataPtr] = args;
            const buffer = boundBuffer(target);
            if (buffer && rendering.mappedBuffers.has(buffer)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            /* ES 3.0 glBufferSubData: a negative offset or size is
             * GL_INVALID_VALUE - not the INVALID_OPERATION of a mapped buffer
             * above. (A range past the end of the buffer is the same error, and
             * WebGL checks that one itself: the GL name cannot tell this side
             * how large the buffer is.) */
            if (offset < 0 || size < 0) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            /* a pointer/count pair that does not fit wasm memory is the one
             * case GL has no error for, because a real GL implementation's
             * pointer is not something it can check */
            if (!addressable(dataPtr, size)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            ctx.bufferSubData(target, offset, mem.bytes(dataPtr, size));
            return 0;
        }
        case "copybuffersubdata": {
            const [readTarget, writeTarget] = args;
            const readBuffer = boundBuffer(readTarget);
            const writeBuffer = boundBuffer(writeTarget);
            if ((readBuffer && rendering.mappedBuffers.has(readBuffer)) ||
                (writeBuffer && rendering.mappedBuffers.has(writeBuffer))) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            return call(...args);
        }
        case "teximage2d":
        case "texsubimage2d":
        case "teximage3d":
        case "texsubimage3d": {
            const copy = args.slice();
            const last = copy.length - 1;
            const pixelsPtr = copy[last];
            /* glTexSubImage2D takes xoffset/yoffset after level */
            const is3D = kindName.endsWith("3d");
            const isImage = kindName.startsWith("teximage");
            const width = args[isImage ? 3 : (is3D ? 5 : 4)];
            const height = args[isImage ? 4 : (is3D ? 6 : 5)];
            const depth = is3D ? args[isImage ? 5 : 7] : 1;
            const format = args[last - 2];
            const type = args[last - 1];
            const bytes = pixelsPtr
                ? pixelTransferSize(width, height, depth, pixelSize(format, type), rendering.unpack, is3D)
                : 0;
            const pixelBufferTarget = rendering.webglMajor >= 2 ? 0x88EC /* GL_PIXEL_UNPACK_BUFFER */ : 0;
            copy[last] = pixelBufferTarget
                ? pixelSource(pixelBufferTarget, pixelsPtr, bytes, type)
                : (pixelsPtr && bytes > 0 ? mem.pixels(pixelsPtr, bytes, type) : null);
            return call(...copy);
        }
        case "cteximage2d":
        case "ctexsubimage2d":
        case "cteximage3d":
        case "ctexsubimage3d": {
            const copy = args.slice();
            const last = copy.length - 1;
            const dataPtr = copy[last];
            const imageSize = args[last - 1];
            if (rendering.webglMajor >= 2 && boundBuffer(0x88EC /* GL_PIXEL_UNPACK_BUFFER */)) {
                copy[last] = dataPtr >>> 0;
                return call(...copy); /* WebGL's imageSize + byte-offset overload */
            }
            copy.splice(last - 1, 1); /* WebGL's view overload has no imageSize argument */
            copy[copy.length - 1] = dataPtr && imageSize > 0 ? mem.bytes(dataPtr, imageSize) : null;
            copy.push(0, Math.max(0, imageSize)); /* srcOffset, srcLengthOverride */
            return call(...copy);
        }
        case "getbuffersubdata": {
            const [target, offset, size, dataPtr] = args;
            const buffer = boundBuffer(target);
            if (buffer && rendering.mappedBuffers.has(buffer)) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            if (typeof ctx.getBufferSubData !== "function") {
                this.warnMissingGL(name, "the WebGL context has no buffer readback");
                return 0;
            }
            if (!addressable(dataPtr, Math.max(0, size))) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            ctx.getBufferSubData(target, offset, mem.bytes(dataPtr, Math.max(0, size)));
            return 0;
        }
        case "enumarray":
        case "enumarrayrect": {
            /* The C side hands over (n, const GLenum *bufs) that WebGL takes as
             * one array - plus, for glInvalidateFramebuffer, the target in
             * front and, for glInvalidateSubFramebuffer, the rectangle after.
             * glDrawBuffers is the only one without a target. */
            const hasTarget = kindName === "enumarrayrect" || name === "glInvalidateFramebuffer";
            const count = hasTarget ? args[1] : args[0];
            const ptr = hasTarget ? args[2] : args[1];
            /* GL_INVALID_VALUE for a negative count; a zero count is legal and
             * means "change nothing". */
            if (countError(count) || arrayError(ptr, count)) {
                return 0;
            }
            const enums = mem.u32(ptr, count);
            if (kindName === "enumarrayrect") {
                return call(args[0], enums, args[3], args[4], args[5], args[6]);
            }
            return hasTarget ? call(args[0], enums) : call(enums);
        }
        case "uniformclear": {
            const width = args[0] === 0x1800 ? 4 : 1; /* GL_COLOR vs depth/stencil */
            const values = kindArg === "f" ? mem.f32(args[2], width) :
                kindArg === "u" ? mem.u32(args[2], width) : mem.i32(args[2], width);
            return call(args[0], args[1], values);
        }
        case "readpixels": {
            const [x, y, width, height, format, type, pixelsPtr] = args;
            const bytes = pixelTransferSize(width, height, 1, pixelSize(format, type), rendering.pack);
            ctx.readPixels(x, y, width, height, format, type,
                rendering.webglMajor >= 2
                    ? pixelSource(0x88EB /* GL_PIXEL_PACK_BUFFER */, pixelsPtr, bytes, type)
                    : (pixelsPtr && bytes > 0 ? mem.pixels(pixelsPtr, bytes, type) : null));
            return 0;
        }
        case "drawelements": {
            const [mode, count, type, indicesPtr] = args;
            if (countError(count)) {
                return 0;
            }
            /* WebGL has no client-side arrays: the pointer is a byte offset
             * into the current VAO's ELEMENT_ARRAY_BUFFER. */
            const elementBuffer = boundBuffer(0x8893 /* GL_ELEMENT_ARRAY_BUFFER */);
            if (!elementBuffer || rendering.mappedBuffers.has(elementBuffer) || hasMappedVertexBuffer()) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            ctx.drawElements(mode, count, type, indicesPtr >>> 0);
            return 0;
        }
        case "drawrangeelements":
        case "drawelementsinstanced": {
            /* glDrawRangeElements(mode, start, end, count, type, indices) has
             * its count in the fourth slot, glDrawElementsInstanced in the
             * second */
            if (countError(args[name === "glDrawRangeElements" ? 3 : 1])) {
                return 0;
            }
            const elementBuffer = boundBuffer(0x8893 /* GL_ELEMENT_ARRAY_BUFFER */);
            if (!elementBuffer || rendering.mappedBuffers.has(elementBuffer) || hasMappedVertexBuffer()) {
                rendering.error ||= GL_INVALID_OPERATION;
                return 0;
            }
            const copy = args.slice();
            copy[name === "glDrawRangeElements" ? 5 : 3] >>>= 0;
            return call(...copy);
        }
        case "uniformv": {
            const components = parseInt(kindArg, 10); /* "1f" .. "4i" */
            const isUnsigned = kindArg.endsWith("u");
            const isInt = kindArg.endsWith("i") || isUnsigned;
            const count = args[1];
            const ptr = args[2];
            /* GL_INVALID_VALUE for a negative count. WebGL would see a
             * zero-length array and either ignore the call or throw; the
             * error is GL's, so it is reported before the call. The error
             * also sticks: glGetError() has to answer it even though the
             * call did nothing. */
            if (!Number.isFinite(Number(count)) || Number(count) < 0) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            const n = count * components;
            const view = isUnsigned ? mem.u32(ptr, n) : isInt ? mem.i32(ptr, n) : mem.f32(ptr, n);
            return call(args[0], view);
        }
        case "uniformm": {
            /* C: (location, count, transpose, value)
             * WebGL: uniformMatrixNfv(location, transpose, value) */
            /* The GLboolean `transpose` is a C integer: forwarding it as the
             * JS number would still work for 0/1, but an app that passes 2
             * (true, in C) has to mean true and not "a truthy 2 that WebGL
             * rejects as a boolean argument". */
            const dimensions = kindArg.split("x").map(Number);
            const count = args[1];
            if (!Number.isFinite(Number(count)) || Number(count) < 0) {
                rendering.error ||= GL_INVALID_VALUE;
                return 0;
            }
            const columns = dimensions[1] || dimensions[0];
            const elements = Math.max(0, count) * dimensions[0] * columns;
            const view = elements > 0 ? mem.f32(args[3], elements) : new Float32Array(0);
            args[3] = view;
            return call(args[0], args[2] !== 0, args[3]);
        }
        case "attribv": {
            if (kindArg === "i" || kindArg === "u") {
                const view = mem[kindArg === "u" ? "u32" : "i32"](args[1], 4);
                return call(args[0], view);
            }
            const components = parseInt(kindArg, 10);
            return call(args[0], mem.f32(args[1], components));
        }
        default:
            /* Unreachable: the KINDS check above refuses a glue file whose kind
             * has no case here. Never silently "succeed" with a call that did
             * nothing - that is a bug an app cannot see. */
            this.warnMissingGL(name, "no marshalling case for kind " + kind);
            rendering.error ||= GL_INVALID_OPERATION;
            return kindName.startsWith("location") ? -1 : 0;
        }
    }

    /* ---------- frames ---------- */

    scheduleFrame() {
        if (this.frameScheduled || this.exitCode !== null) {
            return;
        }
        this.frameScheduled = true;
        const run = () => {
            this.frameScheduled = false;
            if (this.exitCode !== null) {
                return;
            }
            if (this.framePending) {
                /* a frame is suspended in SDL_Delay/SDL_WaitEvent: calling in
                 * again would re-enter the module on top of it */
                this.frameAgain = true;
                return;
            }
            const clock = () => (typeof performance !== "undefined" ? performance.now() : Date.now());
            const measure = (startedAt) => {
                /* A frame that overruns the 16 ms budget does not crash - it
                 * turns into slow motion, and nothing in the app says why. Say
                 * it once, with the number, and only after a few frames so a
                 * slow first frame (JIT warm-up, shader compile) is not
                 * reported as the app's fault.
                 *
                 * startedAt is taken immediately before the call, not at the
                 * top of the tick: the tick runs other work (the pending-frame
                 * check, and in the JSPI path a promise resume), and charging
                 * that to the module reports frames that took 4 ms as 18 ms -
                 * blaming the app for the scheduler's time. */
                const took = clock() - startedAt;
                this.frameCount = (this.frameCount || 0) + 1;
                if (took > 16 && this.frameCount > 3) {
                    this.slowFrames = (this.slowFrames || 0) + 1;
                    if (this.slowFrames === 1 || this.slowFrames % 60 === 0) {
                        this.emit(`SDLop web runtime: sdlop_web_frame took ` +
                                  `${took.toFixed(1)} ms (over the 16 ms frame budget); ` +
                                  `${this.slowFrames} slow frame(s) so far\n`);
                    }
                }
            };
            /* Declared OUTSIDE the try: a frame that throws still has to be
             * reported with the time it actually spent. Inside the block it
             * would go out of scope before the catch could read it, and the
             * fallback there measures from the catch - always ~0 - which is
             * the opposite of useful. */
            let startedAt = 0;
            try {
                if (!this.jspi) {
                    startedAt = clock();
                    this.instance.exports.sdlop_web_frame();
                    measure(startedAt);
                    return;
                }
                const call = this.promisingExport("sdlop_web_frame");
                if (!call) {
                    return;
                }
                this.framePending = true;
                startedAt = clock();
                this.invokePromising(call).then(() => {
                    measure(startedAt);
                    this.framePending = false;
                    if (this.frameAgain && this.exitCode === null) {
                        this.frameAgain = false;
                        this.scheduleFrame();
                    }
                }, (error) => {
                    /* A frame that rejected spent real time before it failed;
                     * it is exactly the frame whose duration someone wants. */
                    measure(startedAt);
                    this.framePending = false;
                    this.fail(error);
                });
            } catch (error) {
                /* the call threw synchronously: charge the time it got to spend */
                measure(startedAt || clock());
                this.fail(error);
            }
        };
        if (typeof requestAnimationFrame === "function") {
            requestAnimationFrame(run);
        } else {
            setTimeout(run, 16);
        }
    }

    /* ---------- lifecycle ---------- */

    finish(code) {
        if (this.exitCode !== null) {
            return;
        }
        this.exitCode = code >>> 0;
        this.frameActive = false;
        this.flushLog();
        if (typeof globalThis === "object") {
            globalThis.__sdlop = this;
        }
        this._resolveDone(this.exitCode);
        if (typeof this._onExit === "function") {
            this._onExit(this.exitCode);
        }
    }

    fail(error) {
        this.error = error;
        if (typeof console !== "undefined") {
            console.error("SDLop runtime error:", error);
        }
        this.finish(1);
    }

    /* ---------- threads ---------- */

    /* A wasm pointer is an i32 byte offset into linear memory. The view must
     * cover it; a shared buffer keeps its identity when the memory grows, so
     * length is what tells us to rebuild. */
    futexView() {
        const buffer = this.sharedMemory.buffer;
        const view = this._futexView;
        if (!view || view.buffer !== buffer || view.length * 4 < buffer.byteLength) {
            this._futexView = new Int32Array(buffer, 0, buffer.byteLength >> 2);
        }
        return this._futexView;
    }

    /* The suspending half of the browser-main-thread wait: an async function,
     * wrapped in WebAssembly.Suspending at load. Atomics.waitAsync + await
     * suspends the wasm stack; timers keep running (Phase 0). */
    async futexWaitSuspending(addr, expected, timeoutNs) {
        const view = this.futexView();
        const index = addr >>> 2;
        if (view[index] !== expected) {
            return 0; /* the value already changed: the caller rechecks */
        }
        const infinite = !(timeoutNs >= 0);
        const timeoutMs = infinite ? undefined : Math.max(0, timeoutNs / 1e6);
        const result = Atomics.waitAsync(view, index, expected, timeoutMs);
        if (result.async === "not-equal") {
            return 0;
        }
        if (result.async === "timed-out") {
            return 1;
        }
        const how = await result.value;
        return how === "timed-out" ? 1 : 0;
    }

    /* Main-instance futex wait. Returns 0 (woken/changed), 1 (timeout) or -1
     * (this stack cannot block - never spin, never deadlock). Node's main
     * thread blocks directly in Atomics.wait (measured); the browser main
     * thread only through JSPI on a suspendable stack. Workers never use this:
     * they have their own import object in sdlop_thread_worker.mjs. */
    futexWait(addr, expected, timeoutNs) {
        if (!this.sharedMemory) {
            return -1;
        }
        if (this.nodeRuntime) {
            const view = this.futexView();
            const index = addr >>> 2;
            if (view[index] !== expected) {
                return 0;
            }
            const infinite = !(timeoutNs >= 0);
            const how = Atomics.wait(view, index, expected,
                                     infinite ? Infinity : Math.max(0, timeoutNs / 1e6));
            return how === "timed-out" ? 1 : 0;
        }
        if (!this.canSuspend()) {
            return -1;
        }
        return this.futexWaitSuspending(addr, expected, timeoutNs);
    }

    futexWake(addr, n) {
        if (!this.sharedMemory) {
            return 0;
        }
        const view = this.futexView();
        return Atomics.notify(view, addr >>> 2, n < 0 ? Infinity : n);
    }

    /* Create a worker running web/sdlop_thread_worker.mjs against this
     * instance's shared memory. Returns the host-assigned thread id (> 0) or
     * a negative code. Synchronous and non-blocking on purpose: SDL_CreateThread
     * must work on the browser main thread without JSPI (the id is known
     * before the worker runs anything). */
    spawnThread(startArg) {
        if (!this.threaded || !this.wasmBytes || !this.sharedMemory || !this.tlsImage) {
            return -1;
        }
        if (this.nodeRuntime && !this.nodeWorkerThreads) {
            return -1; /* loadSDLop preloads it for a threaded node run */
        }
        if (!this.nodeRuntime && typeof Worker !== "function") {
            return -1;
        }
        const tid = ++this.nextThreadId;
        if (tid > 64) {
            /* the stack/TLS bands below are sized for 64 threads */
            this.nextThreadId--;
            return -1;
        }
        /* Stacks grow down from the top of linear memory (1 MiB each), TLS
         * sits in a band below them (64 KiB slots). The heap grows up from
         * __heap_base and only meets this region under extreme use - the same
         * address space on every instance, which is why the allocator must be
         * locked (Phase 0: wasi-libc's is not). */
        const stackTop = this.moduleMaxBytes - (tid - 2) * 1024 * 1024;
        const tlsBase = this.moduleMaxBytes - 64 * 1024 * 1024 - (tid - 2) * 64 * 1024;
        if (tlsBase < this.moduleMaxBytes / 2 || this.tlsImage.length > 64 * 1024) {
            this.nextThreadId--;
            return -1;
        }
        /* The join-completion numbers a dying worker needs (see
         * sdlop_web_thread_join_state_offset in src/SDL_thread.c): node's
         * main thread waits in a synchronous Atomics.wait and cannot run a
         * message handler, so the worker completes the join itself. */
        const raw = this.instance && this.instance.exports;
        const stateOffset = raw &&
            typeof raw.sdlop_web_thread_join_state_offset === "function"
            ? raw.sdlop_web_thread_join_state_offset() : 0;
        const aliveValue = raw &&
            typeof raw.sdlop_web_thread_join_alive_value === "function"
            ? raw.sdlop_web_thread_join_alive_value() : 0;
        const completeValue = raw &&
            typeof raw.sdlop_web_thread_join_complete_value === "function"
            ? raw.sdlop_web_thread_join_complete_value() : 0;
        const payload = {
            bytes: this.wasmBytes,
            memory: this.sharedMemory,
            tid,
            startArg,
            stackTop,
            tlsBase,
            tlsImage: this.tlsImage,
            stateOffset,
            aliveValue,
            completeValue,
        };
        /* A worker that dies before run_thread() completes never wakes
         * SDL_WaitThread itself; the C export completes the join, and it
         * validates magic+tid because the record may already be freed and
         * reused by the time a late message arrives (its CAS makes a double
         * completion harmless). Spawn returning tid means the record is
         * registered, so this is safe from every handler below - but NOT
         * from the construction catch, where spawn returned -1. */
        const spawnFailed = (reason) => {
            this.emit(`sdlop: thread ${tid} worker error: ${reason}\n`);
            try {
                const fail = this.instance &&
                    this.instance.exports.sdlop_web_thread_spawn_failed;
                if (typeof fail === "function") {
                    fail(startArg | 0, tid);
                }
            } catch (error) {
                this.emit(`sdlop: join completion for thread ${tid} failed: ${error}\n`);
            }
        };
        try {
            if (this.nodeRuntime) {
                const { Worker } = this.nodeWorkerThreads;
                const worker = new Worker(new URL("./sdlop_thread_worker.mjs", import.meta.url),
                                          { workerData: payload });
                /* One verdict per worker: 'done' or 'error' settles it; an
                 * 'exit' with nothing reported (a crash node reports only as
                 * an exit code) would otherwise leave the join blocked
                 * forever, and a later verdict must not touch a record that
                 * may already be freed and reused. */
                let reported = false;
                worker.on("error", (error) => {
                    if (reported) {
                        return;
                    }
                    reported = true;
                    spawnFailed(String(error));
                });
                worker.on("message", (message) => {
                    if (reported) {
                        return;
                    }
                    reported = true;
                    if (message && message.type === "error") {
                        spawnFailed(message.message);
                    }
                    /* 'done': run_thread already completed the join */
                });
                worker.on("exit", (code) => {
                    if (reported) {
                        return;
                    }
                    reported = true;
                    spawnFailed(`worker exited with code ${code} before reporting`);
                });
            } else {
                const worker = new Worker(new URL("./sdlop_thread_worker.mjs", import.meta.url));
                let reported = false;
                worker.onerror = (event) => {
                    if (reported) {
                        return;
                    }
                    reported = true;
                    spawnFailed(event.message || String(event));
                };
                worker.onmessage = (event) => {
                    if (reported) {
                        return;
                    }
                    reported = true;
                    const message = event.data;
                    if (message && message.type === "error") {
                        spawnFailed(message.message);
                    }
                };
                worker.postMessage(payload);
            }
        } catch (error) {
            this.nextThreadId--;
            this.emit(`sdlop: could not start thread ${tid}: ${error}\n`);
            return -1;
        }
        return tid;
    }

    /* ---------- loading ---------- */

    async load(module) {
        const needed = WebAssembly.Module.imports(module);
        /* Threaded = it imports shared memory or the spawn entry point. The
         * OR matters: a module linked with --import-memory always has
         * env.memory, but sdlop_host_thread_spawn only survives the link when
         * something references SDL_CreateThread. */
        this.threaded = needed.some((entry) =>
            (entry.module === "sdlop_web" && entry.name === "sdlop_host_thread_spawn") ||
            (entry.module === "env" && entry.name === "memory"));
        const importObject = {
            wasi_snapshot_preview1: this.makeWasi(),
            sdlop_web: this.makeHostModule(),
            gl: this.makeGLModule(),
            wgpu: this.webgpu.makeImports(),
        };
        if (this.threaded) {
            /* One shared memory for this instance and every worker: created
             * from the module's own import limits (host initial >= module min,
             * host maximum <= module max - the constraint Phase 0 hit
             * experimentally). */
            if (!this.wasmBytes) {
                throw new Error("web runtime: a threaded module needs the wasm bytes " +
                                "(pass a URL or bytes to loadSDLop, not a precompiled WebAssembly.Module)");
            }
            const limits = parseMemoryImportLimits(this.wasmBytes);
            if (!limits || limits.max === null) {
                throw new Error("web runtime: the threaded module imports env.memory without a " +
                                "maximum; link it with -Wl,--max-memory=<bytes>");
            }
            if (!limits.shared) {
                /* detected as threaded (it imports env.memory or spawns), but
                 * a non-shared memory cannot be handed to workers - say so
                 * here rather than failing later with an opaque LinkError */
                throw new Error("web runtime: a threaded module must import a SHARED " +
                                "env.memory; link it with -Wl,--shared-memory " +
                                "-Wl,--import-memory -Wl,--max-memory=<bytes>");
            }
            this.sharedMemory = new WebAssembly.Memory({
                initial: limits.min,
                maximum: limits.max,
                shared: true,
            });
            /* Reserve the full address space up front: worker stacks and TLS
             * live at the TOP of linear memory (spawnThread), and a typed
             * array cannot be built past the buffer's current length (the
             * first spawn hit exactly that: RangeError at tlsBase). Growing
             * does not change the memory's min/max, so the import check
             * below still sees the module's own limits. The heap grows inside
             * this space; where the two meet under extreme use is the
             * documented limitation, same as any fixed stack placement. */
            if (limits.max > limits.min) {
                this.sharedMemory.grow(limits.max - limits.min);
            }
            this.moduleMaxBytes = limits.max * 65536;
            importObject.env = { memory: this.sharedMemory };
        }

        for (const { module: name, name: field, kind } of needed) {
            const provider = importObject[name];
            if (!provider) {
                throw new Error(`web runtime: unknown import module "${name}" (${field})`);
            }
            if (kind === "memory") {
                /* env.memory on a threaded build: a WebAssembly.Memory, not a
                 * function; created from the module's own limits above */
                continue;
            }
            if (typeof provider[field] !== "function") {
                if (name === "wasi_snapshot_preview1") {
                    /* not implemented: report "no such syscall" instead of
                     * refusing to start (file APIs, sockets, ...) */
                    provider[field] = () => WASI_ENOSYS;
                } else {
                    throw new Error(`web runtime: missing import ${name}.${field}`);
                }
            }
        }

        if (this.jspi) {
            /* the one import that may suspend; everything else stays a plain
             * synchronous call, so GL and DOM work exactly as before. Wrapped
             * after the import check above - a WebAssembly.Suspending object is
             * what the engine wants there, but it is not a function. */
            const hostModule = importObject.sdlop_web;
            hostModule.sdlop_host_sleep_ns =
                new WebAssembly.Suspending(hostModule.sdlop_host_sleep_ns);
            /* the futex wait may return a promise too (a join or a lock on the
             * browser main thread): same wrapping, same rules */
            hostModule.sdlop_host_futex_wait =
                new WebAssembly.Suspending(hostModule.sdlop_host_futex_wait);
            importObject.wgpu.wgpu_wait_any_suspend =
                new WebAssembly.Suspending(importObject.wgpu.wgpu_wait_any_suspend);
        } else if (this.jspiRequested) {
            /* JSPI was asked for and is not there. Losing it is not cosmetic:
             * without it SDL_Delay() spins, a blocking main() freezes the tab,
             * and nothing that waits on a WebGPU future can block. Name the
             * browser, because "which browser do you have" is the first
             * question and a bare "no JSPI" line does not answer it. */
            const ua = typeof navigator === "object" && navigator && navigator.userAgent
                ? navigator.userAgent
                : "(no user agent)";
            this.emit("SDLop web runtime: WebAssembly.Suspending (JSPI) is missing, so " +
                      "SDL_Delay() spins and blocks the page; this build asked for it.\n" +
                      `SDLop web runtime: browser: ${ua}\n`);
            if (typeof console === "object" && console && typeof console.warn === "function") {
                console.warn("SDLop: JSPI (WebAssembly.Suspending) is unavailable in this " +
                             "browser; blocking waits become busy-waits. " + ua);
            }
        }

        this.instance = await WebAssembly.instantiate(module, importObject);
        this.exports = this.makeExportView();
        /* A threaded module links with --export-memory, but an imported memory
         * may or may not be re-exported; the shared one is the answer either
         * way. */
        this.memory = new Memory(() => this.instance.exports.memory || this.sharedMemory);
        if (this.threaded) {
            /* Phase 0 protocol, in order: snapshot the TLS image while it
             * still holds the linked-in initial values (instantiation has
             * already run __wasm_init_memory, which only the first instance -
             * this one - initialises), then mark this instance as the main
             * one. Workers restore the image into their own __tls_base. */
            const exports = this.instance.exports;
            if (typeof exports.__stack_pointer !== "object" ||
                typeof exports.__tls_base !== "object" ||
                typeof exports.__tls_size !== "object" ||
                typeof exports.sdlop_web_thread_init !== "function" ||
                typeof exports.sdlop_web_thread_spawn_failed !== "function" ||
                typeof exports.sdlop_web_thread_join_state_offset !== "function" ||
                typeof exports.sdlop_web_thread_join_alive_value !== "function" ||
                typeof exports.sdlop_web_thread_join_complete_value !== "function") {
                throw new Error("web runtime: a threaded module must export __stack_pointer, " +
                                "__tls_base, __tls_size, sdlop_web_thread_init and the " +
                                "sdlop_web_thread_spawn_failed/join_* family " +
                                "(link with -Wl,--export=__stack_pointer and friends)");
            }
            const tlsBase = exports.__tls_base.value;
            const tlsSize = exports.__tls_size.value;
            if (!(tlsBase >= 0) || !(tlsSize >= 0) || tlsBase + tlsSize > this.moduleMaxBytes) {
                throw new Error(`web runtime: bad TLS globals (base=${tlsBase} size=${tlsSize})`);
            }
            /* Hand the interposed allocator its region before _initialize():
             * [__heap_base, max - stack band - TLS band). The bands must match
             * spawnThread() exactly (64 MiB stacks + 4 MiB TLS at the top), or
             * malloc would hand out stack or TLS addresses. */
            if (this.moduleMaxBytes < 128 * 1024 * 1024) {
                throw new Error("web runtime: a threaded module needs --max-memory of at least " +
                                "128MiB for the stack and TLS bands");
            }
            if (typeof exports.__heap_base !== "object" ||
                typeof exports.sdlop_web_set_heap !== "function") {
                throw new Error("web runtime: a threaded module must export __heap_base and " +
                                "sdlop_web_set_heap (link with -Wl,--export=__heap_base)");
            }
            exports.sdlop_web_set_heap(exports.__heap_base.value,
                                       this.moduleMaxBytes - 68 * 1024 * 1024);
            this.tlsImage = new Uint8Array(this.sharedMemory.buffer, tlsBase, tlsSize).slice();
            exports.sdlop_web_thread_init(1);
        }
        if (typeof this.instance.exports._initialize === "function") {
            /* a static constructor can sleep too, so it gets the same rules as
             * the entry point: a promising call, which may suspend */
            if (this.jspi) {
                await this.invokePromising(this.promisingExport("_initialize"));
            } else {
                this.instance.exports._initialize();
            }
        }
        this.ready = true;
        return this;
    }

    /* Run the application. Resolves with the exit code once main() returns
     * (SDL_MAIN_USE_CALLBACKS apps finish when their iteration loop does). */
    async start() {
        if (!this.ready) {
            throw new Error("load() first");
        }
        /* sdlop_web_entry is the host entry point (SDL_main.c). Modules that do
         * not use the video driver (pure unit tests) have no such export: run
         * their plain C entry point instead, which was linked with
         * -Wl,--export=__main_void for exactly this. */
        const exported = this.instance.exports;
        const entry = exported.sdlop_web_entry || exported.__main_void || exported.main || exported._start;
        if (typeof entry !== "function") {
            throw new Error("web runtime: the module exports no entry point (sdlop_web_entry, __main_void, main or _start)");
        }
        /* The frame callback is what keeps the page alive: the runtime calls it
         * from requestAnimationFrame with no guard. A module that lacks it
         * used to fail later, from inside a rAF callback, as a bare "TypeError:
         * this.instance.exports.sdlop_web_frame is not a function" with no
         * clue which build was wrong. Check it here, where the three required
         * exports can be named together. A module driven by SDL_main.c always
         * has it; a test that never touches the video driver may not, and is
         * allowed to be run for its entry point alone. */
        if (typeof exported.sdlop_web_entry === "function" &&
            typeof exported.sdlop_web_frame !== "function") {
            throw new Error("web runtime: the module was built with the web video driver " +
                            "(it exports sdlop_web_entry) but does not export sdlop_web_frame. " +
                            "Required exports: _initialize, sdlop_web_entry, sdlop_web_frame. " +
                            "Check that the link used the same SDLop video backend as the runtime.");
        }
        /* battery state, when the browser exposes it (SDL_GetPowerInfo) */
        const navigatorObj = typeof navigator !== "undefined" ? navigator : null;
        if (navigatorObj && typeof navigatorObj.getBattery === "function") {
            navigatorObj.getBattery().then((battery) => {
                this.battery = battery;
            }).catch(() => {});
        }
        try {
            /* with JSPI the call has to go through WebAssembly.promising: that
             * is what makes a sleep inside it suspend instead of throwing
             * SuspendError. A blocking main() therefore keeps this promise
             * pending while the page carries on (frames, input, timers). */
            const call = this.jspi ? WebAssembly.promising(entry) : entry;
            const rc = this.jspi ? await this.invokePromising(call) : call();
            if (entry !== exported.sdlop_web_entry && typeof rc === "number" && this.exitCode === null) {
                /* a plain C main() that returned: its int is the exit code */
                this.finish(rc);
            }
        } catch (error) {
            if (error instanceof SDLopExit) {
                this.finish(error.code);
            } else {
                this.fail(error);
            }
            return this.done();
        }
        if (typeof globalThis === "object") {
            globalThis.__sdlop = this;
        }
        /* a plain main() that returned is a finished program; a callbacks app
         * keeps running through requestAnimationFrame */
        if (!this.frameActive && this.exitCode === null) {
            this.finish(0);
        }
        return this.done();
    }

    done() {
        return this._done;
    }

    /* ---------- sensors ---------- */

    /* The page, when it has DeviceMotionEvent - the one source of motion data a
     * browser exposes (node has no window at all, so a node run reports no
     * sensors, which is what SDL's dummy backend looks like). */
    sensorPage() {
        const win = typeof window !== "undefined" ? window : null;
        if (!win || typeof win.DeviceMotionEvent !== "function") {
            return null;
        }
        return win;
    }

    sensorAvailable(kind) {
        const win = this.sensorPage();
        if (!win) {
            return 0;
        }
        /* one deviceMotion stream feeds both: accelerationIncludingGravity for
         * the accelerometer, rotationRate for the gyroscope, both part of the
         * spec (a browser may still leave a field null per event) */
        return (kind === 1 || kind === 2) ? 1 : 0;
    }

    /* iOS 13+ gates motion behind a permission that only a user gesture can
     * grant, so the request made when a watch starts usually fails. Ask again on
     * the next call instead of caching that failure, and - because an app opens
     * its sensors in SDL_AppInit, long before any gesture exists - arm a one-shot
     * retry on the next pointer/key event so the request is finally made from
     * inside a gesture handler, which is what WebKit requires. An app can still
     * call host.requestMotionPermission() itself to put the prompt on a specific
     * "enable tilt" button; the automatic retry just means it does not have to.
     *
     * Resolves to a permission state, never to an error message:
     *   "granted" - readings will arrive
     *   "denied"  - the platform said no for good; do not ask again
     *   "prompt"  - not decided (no gesture yet, or the request failed); ask
     *               again later. The reason is in motionPermissionError. */
    requestMotionPermission() {
        const win = this.sensorPage();
        if (!win || typeof win.DeviceMotionEvent.requestPermission !== "function") {
            return Promise.resolve("granted"); /* no gate on this platform */
        }
        if (this.motionPermissionState === "granted" || this.motionPermissionState === "denied") {
            return Promise.resolve(this.motionPermissionState);
        }
        if (!this.motionPermissionPromise) {
            this.motionPermissionPromise = Promise.resolve()
                .then(() => win.DeviceMotionEvent.requestPermission())
                .then((state) => (state === "granted" || state === "denied") ? state : "prompt",
                      (error) => {
                          /* "requires a user gesture" is not a verdict: keep the
                           * state at "prompt" so the next call tries again (and
                           * keep the text for the log) */
                          this.motionPermissionError = String(error && error.message ? error.message : error);
                          return "prompt";
                      })
                .then((state) => {
                    this.motionPermissionState = state;
                    this.motionPermissionPromise = null;
                    if (state === "prompt") {
                        /* no verdict yet (no gesture): try again on the next
                         * one instead of leaving the app to notice */
                        this.armMotionPermissionRetry();
                    } else {
                        this.disarmMotionPermissionRetry();
                    }
                    if (state !== "granted") {
                        this.emit("sdlop: motion permission is '" + state + "'" +
                            (this.motionPermissionError ? " (" + this.motionPermissionError + ")" : "") +
                            (state === "prompt" ? "; retrying on the next user gesture\n"
                                                : "; sensor readings stay silent\n"));
                    }
                    return state;
                });
        }
        return this.motionPermissionPromise;
    }

    /* Ask again on the next user gesture. iOS rejects
     * DeviceMotionEvent.requestPermission() unless it is called with transient
     * user activation, which an app that opened its sensors during startup does
     * not have - and there is no SDL call an app could make to get one. So the
     * runtime waits for a gesture itself: the first deliberate pointer/touch
     * press re-asks from inside the handler, and if the user says yes the
     * devicemotion listener that is already attached starts delivering.
     *
     * Only pointer and touch presses are listened for, and only ones that are
     * not aimed at a text-entry control (see gestureIsIntentional): a tap or a
     * key typed into somebody's form field is a user gesture by the spec, but
     * nobody means "let the game tilt" with it, and an iOS permission prompt
     * appearing there is the surprise that gets a page blocked. Typing is not in
     * the list at all - an app that wants tilt enabled from the keyboard calls
     * host.requestMotionPermission() itself.
     *
     * Capture phase and passive (the handlers never call preventDefault), so the
     * page's own handlers cannot swallow them and cannot be slowed by them.
     * Removed once the permission is decided or the last watch closes. An app
     * that does not want a prompt at all - one that will only enable motion from
     * its own button - passes loadSDLop({ autoMotionPermission: false }). */
    armMotionPermissionRetry() {
        const win = this.sensorPage();
        if (!win || this.motionRetryListeners || typeof win.addEventListener !== "function") {
            return;
        }
        if (this.options.autoMotionPermission === false) {
            return; /* the app drives the prompt itself */
        }
        if (this.motionPermissionState === "granted" || this.motionPermissionState === "denied") {
            return;
        }
        if (this.sensorWatches.size === 0) {
            return; /* nobody is listening: do not leave listeners behind */
        }
        const options = { capture: true, passive: true };
        const listeners = [];
        const fire = (event) => {
            if (!this.gestureIsIntentional(event)) {
                return; /* keep waiting for one that is */
            }
            this.disarmMotionPermissionRetry();
            /* inside the gesture handler, which is the whole point; the promise
             * never rejects, and a still-undecided answer re-arms below */
            Promise.resolve(this.requestMotionPermission()).then((state) => {
                if (state === "prompt") {
                    this.armMotionPermissionRetry();
                }
            });
        };
        for (const type of ["pointerdown", "mousedown", "touchend"]) {
            const handler = (event) => fire(event);
            win.addEventListener(type, handler, options);
            listeners.push([type, handler]);
        }
        this.motionRetryListeners = listeners;
    }

    disarmMotionPermissionRetry() {
        const listeners = this.motionRetryListeners;
        if (!listeners) {
            return;
        }
        this.motionRetryListeners = null;
        const win = this.sensorPage();
        const options = { capture: true };
        for (const [type, handler] of listeners) {
            if (win && typeof win.removeEventListener === "function") {
                win.removeEventListener(type, handler, options);
            }
        }
    }

    /* Did the user mean this event, or did it merely happen to be a gesture?
     * Text entry is not a request for motion data: skip presses aimed at an
     * input, a textarea, a select or a contenteditable, and everything inside
     * one (a listener on window sees the event after it bubbled up from them). */
    gestureIsIntentional(event) {
        let node = event && (event.target || event.srcElement);
        if (node && node.nodeType === 3) { /* TEXT_NODE */
            node = node.parentNode;
        }
        for (; node; node = node.parentNode) {
            const tag = typeof node.tagName === "string" ? node.tagName.toUpperCase() : "";
            if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT") {
                return false;
            }
            if (node.isContentEditable === true) {
                return false;
            }
        }
        return true;
    }

    onDeviceMotion(event) {
        const host = this;
        const finite = (value) => (typeof value === "number" && Number.isFinite(value)) ? value : null;
        if (host.sensorWatches.has(1)) {
            /* SDL_SENSOR_ACCEL is m/s^2 with the gravity part at exactly
             * SDL_STANDARD_GRAVITY, and SDL3's emscripten backend gets there
             * from the two DOM fields: the gravity vector is
             * accelerationIncludingGravity - acceleration, and the reading is
             * that vector scaled to SDL's gravity plus the linear acceleration.
             * Do the same conversion here so a browser reading and a desktop
             * reading mean the same thing. */
            const raw = event.accelerationIncludingGravity;
            const linear = event.acceleration;
            const gravity = SDL_STANDARD_GRAVITY;
            if (raw) {
                const x = finite(raw.x) || 0;
                const y = finite(raw.y) || 0;
                const z = finite(raw.z) || 0;
                /* browsers without a linear-acceleration sensor report null for
                 * acceleration; treating it as zero keeps the gravity part at
                 * SDL_STANDARD_GRAVITY instead of dividing by zero */
                const lx = (linear && finite(linear.x)) || 0;
                const ly = (linear && finite(linear.y)) || 0;
                const lz = (linear && finite(linear.z)) || 0;
                const gx = x - lx;
                const gy = y - ly;
                const gz = z - lz;
                const total = Math.abs(gx) + Math.abs(gy) + Math.abs(gz);
                if (total > 0) {
                    host.callHandler("sdlop_web_on_sensor", 1,
                        lx + (gx / total) * gravity,
                        ly + (gy / total) * gravity,
                        lz + (gz / total) * gravity);
                }
            }
        }
        if (host.sensorWatches.has(2)) {
            /* SDL_SENSOR_GYRO is rad/s. SDL3's emscripten backend maps the DOM's
             * rotationRateAlpha/Beta/Gamma straight onto x/y/z and converts
             * degrees to radians - SDL_emscriptensensor.c, the gyroscope
             * callback: data[0] = rotationRateAlpha * PI / 180, data[1] = beta,
             * data[2] = gamma, no axis swap, even though the DOM defines the
             * DeviceMotion axes in a different frame from the accelerometer
             * (README records the caveat). Follow it, so the same page reading
             * means the same SDL values as in SDL3. */
            const r = event.rotationRate;
            const degrees = Math.PI / 180;
            const x = r ? finite(r.alpha) : null;
            const y = r ? finite(r.beta) : null;
            const z = r ? finite(r.gamma) : null;
            if (x !== null || y !== null || z !== null) {
                host.callHandler("sdlop_web_on_sensor", 2,
                                 (x || 0) * degrees, (y || 0) * degrees, (z || 0) * degrees);
            }
        }
    }

    sensorWatch(kind, on) {
        const win = this.sensorPage();
        if (!win) {
            return 0;
        }
        if (on) {
            this.sensorWatches.add(kind);
            if (!this.sensorListener) {
                this.sensorListener = (event) => this.onDeviceMotion(event);
                win.addEventListener("devicemotion", this.sensorListener);
            }
            /* fire and forget: requestMotionPermission() resolves to a state,
             * it never rejects */
            this.requestMotionPermission();
        } else {
            this.sensorWatches.delete(kind);
            if (this.sensorWatches.size === 0) {
                if (this.sensorListener) {
                    win.removeEventListener("devicemotion", this.sensorListener);
                    this.sensorListener = null;
                }
                this.disarmMotionPermissionRetry();
            }
        }
        return 1;
    }

    /* Attach the window-level listeners. Called by boot() when a DOM exists;
     * kept separate so a test can drive the host without them. */
    installWindowListeners() {
        const win = typeof window !== "undefined" ? window : null;
        const doc = this.doc();
        if (!win || !doc) {
            return;
        }
        const key = (down) => (event) => {
            /* 1 shift, 2 ctrl, 4 alt, 8 meta, 16 caps lock, 32 num lock,
             * 64 scroll lock. The locks are toggles the page keeps for us: its
             * modifier state is already updated when the event arrives, so it
             * is the absolute truth and the library must not toggle them
             * again (see SDLOP_WebOnKey). */
            const lock = (name) => typeof event.getModifierState === "function" &&
                event.getModifierState(name);
            const mods = (event.shiftKey ? 1 : 0) | (event.ctrlKey ? 2 : 0) |
                (event.altKey ? 4 : 0) | (event.metaKey ? 8 : 0) |
                (lock("CapsLock") ? 16 : 0) | (lock("NumLock") ? 32 : 0) |
                (lock("ScrollLock") ? 64 : 0);
            const capacity = this.exports.sdlop_web_scratch_size();
            const encoded = new TextEncoder().encode(event.code || "").subarray(0, capacity - 1);
            const ptr = this.exports.sdlop_web_scratch(encoded.length);
            this.memory.u8.set(encoded, ptr);
            this.memory.u8[ptr + encoded.length] = 0;
            this.callHandler("sdlop_web_on_key", down, event.repeat ? 1 : 0,
                             event.keyCode || 0, event.location || 0, mods, ptr);
        };
        win.addEventListener("keydown", key(1));
        win.addEventListener("keyup", key(0));
        win.addEventListener("focus", () => this.callHandler("sdlop_web_on_focus", 1));
        win.addEventListener("blur", () => this.callHandler("sdlop_web_on_focus", 0));
        win.addEventListener("beforeunload", (event) => {
            this.callHandler("sdlop_web_on_beforeunload");
            if (event && typeof event.preventDefault === "function") {
                event.preventDefault();
                event.returnValue = "";
            }
        });
        doc.addEventListener("pointerlockchange", () => {
            const lockedCanvas = doc.pointerLockElement || null;
            for (const [handle, entry] of this.canvases) {
                const locked = entry.canvas === lockedCanvas;
                if (locked !== entry.locked) {
                    entry.locked = locked;
                    this.callHandler("sdlop_web_on_pointerlock", handle, locked ? 1 : 0);
                }
            }
        });
    }
}

/* The exports the runtime calls through WebAssembly.promising: the only stacks a
 * sleep may suspend (see SDLopHost.canSuspend()). Every other export is reached
 * through the host's plain view - SDLopHost.callPlain() - so a call site cannot
 * forget to say that it is a plain call. */
const PROMISING_EXPORTS = new Set(["sdlop_web_entry", "sdlop_web_frame", "_initialize"]);

/* ------------------------------------------------------------------ */
/* public helpers                                                      */
/* ------------------------------------------------------------------ */

/* The limits of a module's memory import: a threaded module imports
 * env.memory (shared), and the host has to create it with initial >= the
 * module's minimum and maximum <= the module's maximum. The limits are not
 * part of WebAssembly.Module.imports(), so read them from the binary: walk
 * the sections until the import section and decode the memory entry. */
function parseMemoryImportLimits(source) {
    /* node hands over a Buffer (a view), the browser an ArrayBuffer: normalise
     * to a Uint8Array so byteOffset/byteLength are always right */
    const bytes = ArrayBuffer.isView(source)
        ? new Uint8Array(source.buffer, source.byteOffset, source.byteLength)
        : new Uint8Array(source);
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const decoder = new TextDecoder();
    let offset = 8; /* magic + version */
    const u32 = () => {
        let result = 0;
        let shift = 0;
        for (;;) {
            const byte = view.getUint8(offset++);
            result += (byte & 0x7f) * Math.pow(2, shift);
            if (!(byte & 0x80)) {
                return result >>> 0;
            }
            shift += 7;
        }
    };
    const name = () => {
        const length = u32();
        const text = decoder.decode(new Uint8Array(view.buffer, view.byteOffset + offset, length));
        offset += length;
        return text;
    };
    while (offset < view.byteLength) {
        const id = view.getUint8(offset++);
        const size = u32();
        const end = offset + size;
        if (id === 2) { /* import section */
            const count = u32();
            for (let i = 0; i < count; i++) {
                const moduleName = name();
                const fieldName = name();
                const kind = view.getUint8(offset++);
                if (kind === 2) { /* memory */
                    const flags = u32();
                    const min = u32();
                    const max = (flags & 1) ? u32() : null;
                    if (moduleName === "env" && fieldName === "memory") {
                        return { min, max, shared: !!(flags & 2) };
                    }
                } else if (kind === 0) { /* func */
                    u32();
                } else if (kind === 1) { /* table */
                    offset += 1; /* element type */
                    const tableFlags = u32();
                    u32();
                    if (tableFlags & 1) {
                        u32();
                    }
                } else if (kind === 3) { /* global */
                    offset += 2; /* value type + mutability */
                } else if (kind === 4) { /* tag */
                    offset += 1;
                    u32();
                } else {
                    throw new Error(`web runtime: unknown import kind ${kind}`);
                }
            }
        }
        offset = end;
    }
    return null;
}

export async function loadSDLop(options = {}) {
    const source = options.wasm;
    if (!source) {
        throw new Error("loadSDLop: pass { wasm: 'app.wasm' }");
    }
    const host = new SDLopHost(options);
    if (typeof options.onLog === "function") {
        host._onLog = options.onLog;
    }
    let module;
    let sourceBytes = null;
    if (typeof source === "string" || source instanceof URL) {
        if (typeof WebAssembly.instantiateStreaming === "function" && typeof fetch === "function") {
            const response = await fetch(source);
            if (!response.ok) {
                throw new Error(`fetch ${source}: ${response.status} ${response.statusText}`);
            }
            const forWorkers = response.clone();
            module = await WebAssembly.compileStreaming(response);
            sourceBytes = await forWorkers.arrayBuffer();
        } else {
            const bytes = await (await import("node:fs/promises")).readFile(source);
            module = await WebAssembly.compile(bytes);
            sourceBytes = bytes;
        }
    } else if (source instanceof ArrayBuffer || ArrayBuffer.isView(source)) {
        module = await WebAssembly.compile(source);
        sourceBytes = source;
    } else {
        module = source; /* an already compiled WebAssembly.Module */
    }

    /* ---- threaded modules: detect, gate, keep the bytes ----
     * (same rule as load(): shared memory OR the spawn import) */
    const threaded = WebAssembly.Module.imports(module).some((entry) =>
        (entry.module === "sdlop_web" && entry.name === "sdlop_host_thread_spawn") ||
        (entry.module === "env" && entry.name === "memory"));
    if (threaded && options.threads === false) {
        throw new Error("loadSDLop: this module is threaded, but threads: false was requested");
    }
    if (!threaded && options.threads === true) {
        throw new Error("loadSDLop: threads: true was requested, but the module does not import " +
                        "sdlop_host_thread_spawn (build it with -DSDLOP_WEB_THREADS=ON)");
    }
    if (threaded) {
        /* SharedArrayBuffer needs a cross-origin isolated page in a browser
         * (measured, Phase 0); Node needs no headers at all. Refuse here,
         * before any instantiation, with the exact headers to add. */
        const isBrowser = typeof window === "object" && window !== null &&
            typeof document === "object" && document !== null;
        if (isBrowser && !crossOriginIsolated) {
            const message = "SDLop: this page is not cross-origin isolated, so a threaded wasm " +
                "module cannot run: serve it with Cross-Origin-Opener-Policy: same-origin and " +
                "Cross-Origin-Embedder-Policy: require-corp";
            host.emit(message + "\n");
            throw new Error(message);
        }
        if (!sourceBytes) {
            throw new Error("loadSDLop: a threaded module needs the wasm bytes or a URL, " +
                            "not a precompiled WebAssembly.Module");
        }
        host.wasmBytes = sourceBytes;
        if (host.nodeRuntime) {
            /* preloaded here (async) so spawnThread() can stay synchronous */
            host.nodeWorkerThreads = await import("node:worker_threads");
        }
    }

    await host.load(module);
    return host;
}

export async function boot(options = {}) {
    const host = await loadSDLop(options);
    host.installWindowListeners();
    const code = await host.start();
    return code;
}

export default boot;
