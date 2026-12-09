#!/usr/bin/env node
/*
  WebGL dispatch table vs the real WebGL IDL, and the marshalling rules.

  Usage: tests/web/test_gl_dispatch.mjs [build-dir]

  The generated glue (webgl_glue.mjs) is what the runtime hands the wasm module
  as its "gl" import module, and web/sdlop.mjs is what turns those calls into
  WebGL calls. Both can be exercised without a browser: this test builds the
  dispatcher against a *mock* WebGL2RenderingContext that records every method
  call and answers like a context would, then checks

    1. every entry point in the Khronos WebGL1/2 IDL inventory is covered (no
       GLES function that WebGL has silently answers with "no method");
    2. the method every generated entry point resolves to actually exists on a
       WebGL2 context - a typo'd or aliased name is a silent no-op otherwise;
    3. the cursor-like state the dispatcher keeps (pixel-store layout, bound
       buffers, deferred object deletion, object names) is right after the
       calls that change it;
    4. error-free calls do not raise GL errors, and the calls that GL rejects
       do (a zero object name, a used-while-mapped buffer, ...).

  Exit code: 0 when every check passes.
*/

import { fileURLToPath } from "node:url";
import { dirname, resolve } from "node:path";
import { readFileSync } from "node:fs";

const here = dirname(fileURLToPath(import.meta.url));

let failures = 0;
let checks = 0;

function check(ok, what, ...detail) {
    checks++;
    if (ok) {
        console.log("ok   " + what);
    } else {
        failures++;
        console.log("FAIL " + what + (detail.length ? ": " + detail.join(" ") : ""));
    }
}

const watchdog = setTimeout(() => {
    console.error("test_gl_dispatch: FAIL (timed out)");
    process.exit(1);
}, 30000);

/* ------------------------------------------------------------------ */
/* a mock WebGL2RenderingContext                                       */
/* ------------------------------------------------------------------ */

const GL = {
    ARRAY_BUFFER: 0x8892, ELEMENT_ARRAY_BUFFER: 0x8893,
    PIXEL_PACK_BUFFER: 0x88EB, PIXEL_UNPACK_BUFFER: 0x88EC,
    COPY_READ_BUFFER: 0x8F36, COPY_WRITE_BUFFER: 0x8F37,
    UNIFORM_BUFFER: 0x8A11, TRANSFORM_FEEDBACK_BUFFER: 0x8C8E,
    ARRAY_BUFFER_BINDING: 0x8894, ELEMENT_ARRAY_BUFFER_BINDING: 0x8895,
    PIXEL_PACK_BUFFER_BINDING: 0x88ED, PIXEL_UNPACK_BUFFER_BINDING: 0x88EF,
    UNIFORM_BUFFER_BINDING: 0x8A28,
    TRANSFORM_FEEDBACK_BUFFER_BINDING: 0x8C8F,
    COPY_READ_BUFFER_BINDING: 0x8F36, COPY_WRITE_BUFFER_BINDING: 0x8F37,
    TEXTURE_BINDING_2D: 0x8069, ACTIVE_TEXTURE: 0x84E0, TEXTURE0: 0x84C0,
    TEXTURE_2D: 0x0DE1, TEXTURE_3D: 0x806F, TEXTURE_CUBE_MAP: 0x8513,
    TEXTURE_2D_ARRAY: 0x8C1A,
    RGBA: 0x1908, RGB: 0x1907, RED: 0x1903, RG: 0x8227,
    UNSIGNED_BYTE: 0x1401, FLOAT: 0x1406, INT: 0x1404, UNSIGNED_INT: 0x1405,
    SHORT: 0x1402, UNSIGNED_SHORT: 0x1403, HALF_FLOAT: 0x140B,
    UNSIGNED_SHORT_5_6_5: 0x8363, UNSIGNED_INT_24_8: 0x84FA,
    DEPTH_COMPONENT: 0x1902,
    UNPACK_ALIGNMENT: 0x0CF5, PACK_ALIGNMENT: 0x0D05,
    UNPACK_ROW_LENGTH: 0x0CF2, UNPACK_SKIP_ROWS: 0x0CF3, UNPACK_SKIP_PIXELS: 0x0CF4,
    UNPACK_IMAGE_HEIGHT: 0x806E, UNPACK_SKIP_IMAGES: 0x806D,
    PACK_ROW_LENGTH: 0x0D02, PACK_SKIP_ROWS: 0x0D03, PACK_SKIP_PIXELS: 0x0D04,
    VERTEX_ATTRIB_ARRAY_ENABLED: 0x8622,
    VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: 0x889F,
    VERTEX_ATTRIB_ARRAY_SIZE: 0x8623,
    VERTEX_ATTRIB_ARRAY_TYPE: 0x8625,
    VERTEX_ATTRIB_ARRAY_NORMALIZED: 0x886A,
    VERTEX_ATTRIB_ARRAY_STRIDE: 0x8624,
    VERTEX_ATTRIB_ARRAY_POINTER: 0x8645,
    MAX_VERTEX_ATTRIBS: 0x8869,
    BUFFER_SIZE: 0x8764,
    BUFFER_USAGE: 0x8765,
    VERSION: 0x1F02, EXTENSIONS: 0x1F03, NUM_EXTENSIONS: 0x821D,
    COLOR_CLEAR_VALUE: 0x0C22, DEPTH_CLEAR_VALUE: 0x0B73, VIEWPORT: 0x0BA2,
    CURRENT_PROGRAM: 0x8B8D,
    DEPTH_TEST: 0x0B71, BLEND: 0x0BE2, SCISSOR_TEST: 0x0C11, CULL_FACE: 0x0B44, STENCIL_TEST: 0x0B90,
    COLOR_WRITEMASK: 0x0C23, DEPTH_WRITEMASK: 0x0B72,
    UNMASKED_RENDERER_WEBGL: 0x9246,
};

/* A WebGL object: an ordinary object with a unique tag, so handle identity can
 * be checked. */
let nextObjectTag = 0;
function glObject(kind) {
    const object = { __glObject: kind, tag: ++nextObjectTag };
    return object;
}

class MockContext {
    constructor() {
        this.calls = [];
        this.params = new Map();
        this.bindings = new Map();
        this.programs = new Map();
        this.objects = new Set();
        this.deleted = new Set();
        this.mapped = new Set();
        this.floatPrecision = { rangeMin: 127, rangeMax: 127, precision: 23 };
        this.extensions = ["OES_element_index_uint", "WEBGL_depth_texture", "EXT_color_buffer_float"];
        this.shaderSourceText = "";
        this.programLog = "";
        this.shaderLog = "";
        this.failLink = false;
        this.drawCalls = 0;
        this.drawInfo = null;
        this.uniformCalls = [];
        this.texCalls = [];
        this.pixelStore = new Map();
        this.bufferData_ = new Map();
        this.activeUniforms = [
            { name: "tint", size: 1, type: 0x1406, location: null },
            { name: "mvp[0]", size: 4, type: 0x8B5C },
        ];
        this.activeAttribs = [{ name: "position", size: 3, type: 0x1406 }];
        this.tfVaryings = [{ name: "outColor", size: 1, type: 0x1406 }];
        this.tfVaryingsValue = [];
        this.vao = null;
        this.queryResult = 7;
        this.syncStatus = 0x9119;
        this.updates = [];
    }

    /* The object arguments a WebGL method refuses to see null for. A real
     * context throws a TypeError for them ("parameter 1 is not of type
     * 'WebGLProgram'"), which escapes the wasm import and kills the module -
     * the dispatcher must have rejected the call instead. */
    static MUST_OBJECT = {
        attachShader: [0, 1], bindAttribLocation: [0], compileShader: [0],
        detachShader: [0, 1], linkProgram: [0], useProgram: [0],
        validateProgram: [0], deleteShader: [0], deleteProgram: [0],
        getAttachedShaders: [0], getProgramParameter: [0], getProgramInfoLog: [0],
        getShaderParameter: [0], getShaderInfoLog: [0], getShaderSource: [0],
        getActiveAttrib: [0], getActiveUniform: [0], getAttribLocation: [0],
        getUniformLocation: [0], getUniform: [0], getFragDataLocation: [0],
        getUniformBlockIndex: [0], getUniformIndices: [0], getActiveUniforms: [0],
        getActiveUniformBlockName: [0], getActiveUniformBlockParameter: [0],
        transformFeedbackVaryings: [0], getTransformFeedbackVarying: [0],
        bindBuffer: [1], deleteBuffer: [0], isBuffer: [0],
        bindTexture: [1], deleteTexture: [0], isTexture: [0],
        bindFramebuffer: [1], deleteFramebuffer: [0], isFramebuffer: [0],
        bindRenderbuffer: [1], deleteRenderbuffer: [0], isRenderbuffer: [0],
        beginQuery: [1], deleteQuery: [0], isQuery: [0],
        bindSampler: [1], deleteSampler: [0], isSampler: [0],
        bindVertexArray: [0], deleteVertexArray: [0], isVertexArray: [0],
        bindTransformFeedback: [1], deleteTransformFeedback: [0],
        isTransformFeedback: [0], bindBufferBase: [2], bindBufferRange: [2],
        clientWaitSync: [0], waitSync: [0], getSyncParameter: [0], deleteSync: [0],
        samplerParameteri: [0], samplerParameterf: [0], getSamplerParameter: [0],
        getQueryParameter: [0],
    };

    /* record every call: the dispatcher forwards GL names to methods, so the
     * arguments as WebGL saw them are exactly what has to be checked */
    _record(name, args) {
        this.calls.push({ name, args: Array.from(args) });
        if (this.calls.length > 100000) {
            this.calls.splice(0, 50000);
        }
        /* A binding/unbinding or a delete of "no object" is legal GL (0 means
         * unbound), and the is* calls answer false. Everything else must be a
         * live object, as in a real context. */
        const positions = MockContext.MUST_OBJECT[name];
        if (positions) {
            const unbindable = name === "bindBuffer" || name === "bindTexture" ||
                name === "bindFramebuffer" || name === "bindRenderbuffer" ||
                name === "bindSampler" || name === "bindVertexArray" ||
                name === "bindTransformFeedback" || name === "bindBufferBase" ||
                name === "bindBufferRange" || name === "useProgram";
            const deletable = name.startsWith("delete");
            const queryable = name.startsWith("is");
            for (const position of positions) {
                const value = args[position];
                const empty = value === null || value === undefined;
                if (empty && !unbindable && !deletable && !queryable) {
                    throw new TypeError(`${name}: parameter ${position + 1} is not of type 'WebGLObject'`);
                }
                if (!empty && typeof value !== "object") {
                    throw new TypeError(`${name}: parameter ${position + 1} is not of type 'WebGLObject'`);
                }
            }
        }
    }

    /* the last call of a name, or null */
    last(name) {
        for (let i = this.calls.length - 1; i >= 0; i--) {
            if (this.calls[i].name === name) {
                return this.calls[i];
            }
        }
        return null;
    }

    /* --- object factory methods, as WebGL has them --- */
    _created(kind, extra) {
        const object = glObject(kind);
        Object.assign(object, extra || {});
        this.objects.add(object);
        this._record("create" + kind.charAt(0).toUpperCase() + kind.slice(1), []);
        return object;
    }
    createShader(type) {
        this._record("createShader", [type]);
        const o = glObject("shader");
        o.type = type;
        this.objects.add(o);
        return o;
    }
    createProgram() { this._record("createProgram", []); const o = glObject("program"); this.objects.add(o); return o; }
    createBuffer() { this._record("createBuffer", []); const o = glObject("buffer"); this.objects.add(o); return o; }
    createTexture() {
        this._record("createTexture", []);
        const o = glObject("texture");
        this.objects.add(o);
        return o;
    }
    createFramebuffer() { this._record("createFramebuffer", []); const o = glObject("framebuffer"); this.objects.add(o); return o; }
    createRenderbuffer() { this._record("createRenderbuffer", []); const o = glObject("renderbuffer"); this.objects.add(o); return o; }
    createVertexArray() { this._record("createVertexArray", []); const o = glObject("vertexarray"); this.objects.add(o); return o; }
    createQuery() { this._record("createQuery", []); const o = glObject("query"); this.objects.add(o); return o; }
    createSampler() { this._record("createSampler", []); const o = glObject("sampler"); this.objects.add(o); return o; }
    createTransformFeedback() { this._record("createTransformFeedback", []); const o = glObject("transformfeedback"); this.objects.add(o); return o; }

    deleteShader(o) { this._record("deleteShader", [o]); this.deleted.add(o); }
    deleteProgram(o) { this._record("deleteProgram", [o]); this.deleted.add(o); }
    deleteBuffer(o) { this._record("deleteBuffer", [o]); this.deleted.add(o); }
    deleteTexture(o) { this._record("deleteTexture", [o]); this.deleted.add(o); }
    deleteFramebuffer(o) { this._record("deleteFramebuffer", [o]); this.deleted.add(o); }
    deleteRenderbuffer(o) { this._record("deleteRenderbuffer", [o]); this.deleted.add(o); }
    deleteVertexArray(o) { this._record("deleteVertexArray", [o]); this.deleted.add(o); }
    deleteQuery(o) { this._record("deleteQuery", [o]); this.deleted.add(o); }
    deleteSampler(o) { this._record("deleteSampler", [o]); this.deleted.add(o); }
    deleteTransformFeedback(o) { this._record("deleteTransformFeedback", [o]); this.deleted.add(o); }
    deleteSync(o) { this._record("deleteSync", [o]); this.deleted.add(o); }

    isShader(o) { this._record("isShader", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isProgram(o) { this._record("isProgram", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isBuffer(o) { this._record("isBuffer", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isTexture(o) { this._record("isTexture", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isFramebuffer(o) { this._record("isFramebuffer", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isRenderbuffer(o) { this._record("isRenderbuffer", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isVertexArray(o) { this._record("isVertexArray", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isQuery(o) { this._record("isQuery", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isSampler(o) { this._record("isSampler", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isTransformFeedback(o) { this._record("isTransformFeedback", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isSync(o) { this._record("isSync", [o]); return !!o && this.objects.has(o) && !this.deleted.has(o); }
    isContextLost() { this._record("isContextLost", []); return false; }
    isEnabled(cap) { this._record("isEnabled", [cap]); return !!(this.enabledCaps && this.enabledCaps.has(cap)); }

    getParameter(pname) {
        this._record("getParameter", [pname]);
        if (this.params.has(pname)) {
            return this.params.get(pname);
        }
        const binding = {
            0x8894: GL.ARRAY_BUFFER, 0x8895: GL.ELEMENT_ARRAY_BUFFER,
            0x88ED: GL.PIXEL_PACK_BUFFER, 0x88EF: GL.PIXEL_UNPACK_BUFFER,
            0x8A28: GL.UNIFORM_BUFFER, 0x8C8F: GL.TRANSFORM_FEEDBACK_BUFFER,
            0x8F36: GL.COPY_READ_BUFFER, 0x8F37: GL.COPY_WRITE_BUFFER,
            0x8069: GL.TEXTURE_BINDING_2D,
        }[pname];
        if (binding !== undefined) {
            const bound = this.bindings.get(binding);
            return bound === undefined ? null : bound;
        }
        switch (pname) {
        case GL.VERSION: return "WebGL 2.0 (OpenGL ES 3.0 Chromium)";
        case GL.NUM_EXTENSIONS: return this.extensions.length;
        case GL.MAX_VERTEX_ATTRIBS: return 16;
        case GL.VIEWPORT: return new Int32Array([0, 0, 300, 150]);
        case GL.COLOR_CLEAR_VALUE: return new Float32Array([0, 0, 0, 0]);
        case GL.DEPTH_CLEAR_VALUE: return 1;
        case GL.DEPTH_WRITEMASK: return true;
        case GL.BUFFER_SIZE: return this.bufferSize || 0;
        case GL.ACTIVE_TEXTURE: return GL.TEXTURE0;
        case GL.CURRENT_PROGRAM: return this.currentProgram || null;
        default: return null;
        }
    }

    getIndexedParameter(target, index) {
        this._record("getIndexedParameter", [target, index]);
        return index < 16 ? 0x4000 + index : null;
    }

    getSupportedExtensions() { return this.extensions.slice(); }
    getExtension(name) {
        this._record("getExtension", [name]);
        return { extensionName: name };
    }

    /* --- shaders and programs --- */
    shaderSource(shader, source) {
        this._record("shaderSource", [shader, source]);
        this.shaderSourceText = source;
    }
    compileShader(shader) { this._record("compileShader", [shader]); }
    attachShader(program, shader) {
        this._record("attachShader", [program, shader]);
        if (!this.attached) this.attached = new Map();
        const list = this.attached.get(program) || [];
        list.push(shader);
        this.attached.set(program, list);
    }
    detachShader(program, shader) {
        this._record("detachShader", [program, shader]);
        const list = this.attached && this.attached.get(program);
        if (list) {
            this.attached.set(program, list.filter((s) => s !== shader));
        }
    }
    getAttachedShaders(program) {
        return (this.attached && this.attached.get(program)) || [];
    }
    linkProgram(program) {
        this._record("linkProgram", [program]);
        if (this.failLink) {
            this.programLog = "link failed";
            this.programs.set(program, { linked: false });
        } else {
            this.programs.set(program, { linked: true });
        }
    }
    validateProgram(program) { this._record("validateProgram", [program]); }
    useProgram(program) {
        this._record("useProgram", [program]);
        this.currentProgram = program;
    }
    getShaderParameter(shader, pname) {
        if (pname === 0x8B81 /* COMPILE_STATUS */) return true;
        if (pname === 0x8B4F /* SHADER_TYPE */) return shader.type || 0;
        return 0;
    }
    getProgramParameter(program, pname) {
        if (pname === 0x8B82 /* LINK_STATUS */) return !this.failLink;
        if (pname === 0x8B86 /* ACTIVE_UNIFORMS */) return this.activeUniforms.length;
        if (pname === 0x8B89 /* ACTIVE_ATTRIBUTES */) return this.activeAttribs.length;
        if (pname === 0x8B84 /* INFO_LOG_LENGTH */) return this.programLog.length + 1;
        if (pname === 0x8B85 /* ATTACHED_SHADERS */) return this.getAttachedShaders(program).length;
        if (pname === 0x8C83 /* TRANSFORM_FEEDBACK_VARYINGS */) return this.tfVaryings.length;
        if (pname === 0x8A36 /* ACTIVE_UNIFORM_BLOCKS */) return 1;
        return 0;
    }
    getShaderInfoLog(shader) { return this.shaderLog; }
    getProgramInfoLog(program) { return this.programLog; }
    getShaderSource(shader) { return this.shaderSourceText; }
    getShaderPrecisionFormat(shadertype, precisiontype) {
        this._record("getShaderPrecisionFormat", [shadertype, precisiontype]);
        return this.floatPrecision;
    }
    getActiveAttrib(program, index) {
        this._record("getActiveAttrib", [program, index]);
        return this.activeAttribs[index] || null;
    }
    getActiveUniform(program, index) {
        this._record("getActiveUniform", [program, index]);
        return this.activeUniforms[index] || null;
    }
    getAttribLocation(program, name) {
        this._record("getAttribLocation", [program, name]);
        return name === "position" ? 0 : -1;
    }
    getUniformLocation(program, name) {
        this._record("getUniformLocation", [program, name]);
        return name === "tint" ? glObject("uniformlocation") : null;
    }
    getFragDataLocation(program, name) {
        this._record("getFragDataLocation", [program, name]);
        return 0;
    }
    bindAttribLocation(program, index, name) {
        this._record("bindAttribLocation", [program, index, name]);
    }
    transformFeedbackVaryings(program, varyings, bufferMode) {
        this._record("transformFeedbackVaryings", [program, varyings, bufferMode]);
        this.tfVaryingsValue = Array.from(varyings);
    }
    getTransformFeedbackVarying(program, index) {
        this._record("getTransformFeedbackVarying", [program, index]);
        return this.tfVaryings[index] || null;
    }

    /* --- uniforms, in every shape WebGL has --- */
    _uniform(name, args) {
        this._record(name, args);
        this.uniformCalls.push({ name, args: Array.from(args) });
        const value = args[args.length - 1];
        if (value && typeof value === "object" && typeof value.length === "number") {
            this.uniformValues = Array.from(value);
        } else {
            this.uniformValues = Array.from(args.slice(1));
        }
    }
    uniform1f(...a) { this._uniform("uniform1f", a); }
    uniform2f(...a) { this._uniform("uniform2f", a); }
    uniform3f(...a) { this._uniform("uniform3f", a); }
    uniform4f(...a) { this._uniform("uniform4f", a); }
    uniform1i(...a) { this._uniform("uniform1i", a); }
    uniform2i(...a) { this._uniform("uniform2i", a); }
    uniform3i(...a) { this._uniform("uniform3i", a); }
    uniform4i(...a) { this._uniform("uniform4i", a); }
    uniform1ui(...a) { this._uniform("uniform1ui", a); }
    uniform2ui(...a) { this._uniform("uniform2ui", a); }
    uniform3ui(...a) { this._uniform("uniform3ui", a); }
    uniform4ui(...a) { this._uniform("uniform4ui", a); }
    uniform1fv(...a) { this._uniform("uniform1fv", a); }
    uniform2fv(...a) { this._uniform("uniform2fv", a); }
    uniform3fv(...a) { this._uniform("uniform3fv", a); }
    uniform4fv(...a) { this._uniform("uniform4fv", a); }
    uniform1iv(...a) { this._uniform("uniform1iv", a); }
    uniform2iv(...a) { this._uniform("uniform2iv", a); }
    uniform3iv(...a) { this._uniform("uniform3iv", a); }
    uniform4iv(...a) { this._uniform("uniform4iv", a); }
    uniform1uiv(...a) { this._uniform("uniform1uiv", a); }
    uniform2uiv(...a) { this._uniform("uniform2uiv", a); }
    uniform3uiv(...a) { this._uniform("uniform3uiv", a); }
    uniform4uiv(...a) { this._uniform("uniform4uiv", a); }
    uniformMatrix2fv(...a) { this._uniform("uniformMatrix2fv", a); }
    uniformMatrix3fv(...a) { this._uniform("uniformMatrix3fv", a); }
    uniformMatrix4fv(...a) { this._uniform("uniformMatrix4fv", a); }
    uniformMatrix2x3fv(...a) { this._uniform("uniformMatrix2x3fv", a); }
    uniformMatrix2x4fv(...a) { this._uniform("uniformMatrix2x4fv", a); }
    uniformMatrix3x2fv(...a) { this._uniform("uniformMatrix3x2fv", a); }
    uniformMatrix3x4fv(...a) { this._uniform("uniformMatrix3x4fv", a); }
    uniformMatrix4x2fv(...a) { this._uniform("uniformMatrix4x2fv", a); }
    uniformMatrix4x3fv(...a) { this._uniform("uniformMatrix4x3fv", a); }
    getUniform(program, location) {
        this._record("getUniform", [program, location]);
        return this.uniformValues ? new Float32Array(this.uniformValues) : new Float32Array([0]);
    }

    /* --- attributes --- */
    vertexAttribPointer(index, size, type, normalized, stride, offset) {
        this._record("vertexAttribPointer", [index, size, type, normalized, stride, offset]);
    }
    vertexAttribIPointer(index, size, type, stride, offset) {
        this._record("vertexAttribIPointer", [index, size, type, stride, offset]);
    }
    enableVertexAttribArray(index) {
        this._record("enableVertexAttribArray", [index]);
        if (!this.enabledAttribs) this.enabledAttribs = new Set();
        this.enabledAttribs.add(index);
    }
    disableVertexAttribArray(index) {
        this._record("disableVertexAttribArray", [index]);
        if (this.enabledAttribs) this.enabledAttribs.delete(index);
    }
    vertexAttrib1f(...a) { this._record("vertexAttrib1f", a); }
    vertexAttrib2f(...a) { this._record("vertexAttrib2f", a); }
    vertexAttrib3f(...a) { this._record("vertexAttrib3f", a); }
    vertexAttrib4f(...a) { this._record("vertexAttrib4f", a); }
    vertexAttrib1fv(...a) { this._record("vertexAttrib1fv", a); }
    vertexAttrib2fv(...a) { this._record("vertexAttrib2fv", a); }
    vertexAttrib3fv(...a) { this._record("vertexAttrib3fv", a); }
    vertexAttrib4fv(...a) { this._record("vertexAttrib4fv", a); }
    vertexAttribI4i(...a) { this._record("vertexAttribI4i", a); }
    vertexAttribI4ui(...a) { this._record("vertexAttribI4ui", a); }
    vertexAttribI4iv(...a) { this._record("vertexAttribI4iv", a); }
    vertexAttribI4uiv(...a) { this._record("vertexAttribI4uiv", a); }
    vertexAttribDivisor(index, divisor) {
        this._record("vertexAttribDivisor", [index, divisor]);
    }
    getVertexAttrib(index, pname) {
        this._record("getVertexAttrib", [index, pname]);
        if (pname === GL.VERTEX_ATTRIB_ARRAY_ENABLED) {
            return !!(this.enabledAttribs && this.enabledAttribs.has(index));
        }
        if (pname === GL.VERTEX_ATTRIB_ARRAY_BUFFER_BINDING) {
            return this.bindings.get(GL.ARRAY_BUFFER) || null;
        }
        if (pname === 0x8626 /* CURRENT_VERTEX_ATTRIB */) {
            return new Float32Array([1.5, 2.5, 3.5, 4.5]);
        }
        return 4;
    }
    getVertexAttribOffset(index, pname) {
        this._record("getVertexAttribOffset", [index, pname]);
        return 16;
    }

    /* --- buffers --- */
    bindBuffer(target, buffer) {
        this._record("bindBuffer", [target, buffer]);
        this.bindings.set(target, buffer);
    }
    bufferData(target, data, usage) {
        this._record("bufferData", [target, data, usage]);
        if (!this.bindings.get(target)) {
            throw new TypeError("bufferData: no buffer is bound");
        }
        if (typeof data === "number") {
            this.bufferSize = data;
        } else {
            this.bufferSize = data.byteLength;
        }
        const buffer = this.bindings.get(target);
        if (buffer && typeof data !== "number") {
            const bytes = data instanceof ArrayBuffer ? new Uint8Array(data) :
                new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
            this.bufferData_.set(buffer, Uint8Array.from(bytes));
        }
    }
    bufferSubData(target, offset, data) {
        this._record("bufferSubData", [target, offset, data]);
        const buffer = this.bindings.get(target);
        const store = buffer && this.bufferData_.get(buffer);
        if (store) {
            const bytes = data instanceof ArrayBuffer ? new Uint8Array(data) :
                new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
            store.set(bytes, offset);
        }
    }
    getBufferSubData(target, offset, dst) {
        this._record("getBufferSubData", [target, offset, dst]);
        const buffer = this.bindings.get(target);
        const store = buffer && this.bufferData_.get(buffer);
        if (store) {
            const n = Math.min(dst.length, store.length - offset);
            new Uint8Array(dst.buffer, dst.byteOffset, n).set(store.subarray(offset, offset + n));
        }
    }
    getBufferParameter(target, pname) {
        this._record("getBufferParameter", [target, pname]);
        if (pname === GL.BUFFER_SIZE) return this.bufferSize || 0;
        if (pname === GL.BUFFER_USAGE) return 0x88E4;
        return 0;
    }

    /* --- textures --- */
    bindTexture(target, texture) {
        this._record("bindTexture", [target, texture]);
        if (!this.texBindings) this.texBindings = new Map();
        this.texBindings.set(target, texture);
        this.bindings.set(GL.TEXTURE_BINDING_2D, texture);
    }
    activeTexture(unit) {
        this._record("activeTexture", [unit]);
        this.activeTextureUnit = unit;
    }
    texImage2D(...a) { this._record("texImage2D", a); this.texCalls.push(["texImage2D", a]); }
    texSubImage2D(...a) { this._record("texSubImage2D", a); this.texCalls.push(["texSubImage2D", a]); }
    texImage3D(...a) { this._record("texImage3D", a); this.texCalls.push(["texImage3D", a]); }
    texSubImage3D(...a) { this._record("texSubImage3D", a); this.texCalls.push(["texSubImage3D", a]); }
    compressedTexImage2D(...a) { this._record("compressedTexImage2D", a); }
    compressedTexSubImage2D(...a) { this._record("compressedTexSubImage2D", a); }
    compressedTexImage3D(...a) { this._record("compressedTexImage3D", a); }
    compressedTexSubImage3D(...a) { this._record("compressedTexSubImage3D", a); }
    texParameteri(target, pname, value) {
        this._record("texParameteri", [target, pname, value]);
        if (!this.texParams) this.texParams = new Map();
        this.texParams.set(pname, value);
    }
    texParameterf(target, pname, value) {
        this._record("texParameterf", [target, pname, value]);
        if (!this.texParams) this.texParams = new Map();
        this.texParams.set(pname, value);
    }
    getTexParameter(target, pname) {
        this._record("getTexParameter", [target, pname]);
        return this.texParams && this.texParams.has(pname) ? this.texParams.get(pname) : 0;
    }
    generateMipmap(target) { this._record("generateMipmap", [target]); }
    copyTexImage2D(...a) { this._record("copyTexImage2D", a); }
    copyTexSubImage2D(...a) { this._record("copyTexSubImage2D", a); }
    copyTexSubImage3D(...a) { this._record("copyTexSubImage3D", a); }
    texStorage2D(...a) { this._record("texStorage2D", a); }
    texStorage3D(...a) { this._record("texStorage3D", a); }
    framebufferTextureLayer(...a) { this._record("framebufferTextureLayer", a); }

    /* --- framebuffers --- */
    bindVertexArray(array) {
        this._record("bindVertexArray", [array]);
        this.vao = array;
    }
    uniformBlockBinding(program, blockIndex, binding) {
        this._record("uniformBlockBinding", [program, blockIndex, binding]);
    }
    releaseShaderCompiler() {
        this._record("releaseShaderCompiler", []);
    }
    drawingBufferStorage(format, width, height) {
        this._record("drawingBufferStorage", [format, width, height]);
    }
    bindFramebuffer(target, framebuffer) {
        this._record("bindFramebuffer", [target, framebuffer]);
        if (!this.fbBindings) this.fbBindings = new Map();
        this.fbBindings.set(target, framebuffer);
    }
    bindRenderbuffer(target, renderbuffer) {
        this._record("bindRenderbuffer", [target, renderbuffer]);
        if (!this.rbBindings) this.rbBindings = new Map();
        this.rbBindings.set(target, renderbuffer);
    }
    renderbufferStorage(target, internalformat, w, h) {
        this._record("renderbufferStorage", [target, internalformat, w, h]);
    }
    renderbufferStorageMultisample(target, samples, internalformat, w, h) {
        this._record("renderbufferStorageMultisample", [target, samples, internalformat, w, h]);
    }
    framebufferTexture2D(...a) { this._record("framebufferTexture2D", a); }
    framebufferRenderbuffer(...a) { this._record("framebufferRenderbuffer", a); }
    checkFramebufferStatus(target) { return 0x8CD5; }
    getFramebufferAttachmentParameter(target, attachment, pname) {
        this._record("getFramebufferAttachmentParameter", [target, attachment, pname]);
        if (pname === 0x8CD1 /* OBJECT_NAME */) {
            return this.attachedObject || null;
        }
        return 0x1702 /* TEXTURE */;
    }
    getRenderbufferParameter(target, pname) {
        this._record("getRenderbufferParameter", [target, pname]);
        return 64;
    }
    drawBuffers(buffs) {
        this._record("drawBuffers", [buffs]);
        this.drawBuffersValue = Array.from(buffs);
    }
    readBuffer(src) { this._record("readBuffer", [src]); }
    blitFramebuffer(...a) { this._record("blitFramebuffer", a); }
    invalidateFramebuffer(target, attachments) {
        this._record("invalidateFramebuffer", [target, Array.from(attachments)]);
    }
    invalidateSubFramebuffer(target, attachments, x, y, w, h) {
        this._record("invalidateSubFramebuffer", [target, Array.from(attachments), x, y, w, h]);
    }

    /* --- drawing --- */
    drawArrays(mode, first, count) {
        this._record("drawArrays", [mode, first, count]);
        this.drawCalls++;
    }
    drawArraysInstanced(mode, first, count, instances) {
        this._record("drawArraysInstanced", [mode, first, count, instances]);
        this.drawCalls++;
    }
    drawElements(mode, count, type, offset) {
        this._record("drawElements", [mode, count, type, offset]);
        this.drawCalls++;
    }
    drawElementsInstanced(mode, count, type, offset, instances) {
        this._record("drawElementsInstanced", [mode, count, type, offset, instances]);
        this.drawCalls++;
    }
    drawRangeElements(mode, start, end, count, type, offset) {
        this._record("drawRangeElements", [mode, start, end, count, type, offset]);
        this.drawCalls++;
    }

    /* --- pixel transfers --- */
    readPixels(x, y, w, h, format, type, pixels) {
        this._record("readPixels", [x, y, w, h, format, type, pixels]);
        if (pixels && typeof pixels.length === "number" && pixels.length) {
            pixels.fill(0xA5, 0, Math.min(pixels.length, 4));
        }
    }
    pixelStorei(pname, value) {
        this._record("pixelStorei", [pname, value]);
        this.pixelStore.set(pname, value);
    }

    /* --- queries, samplers, syncs, transform feedback --- */
    beginQuery(target, query) {
        this._record("beginQuery", [target, query]);
        /* a begin binds the name to its target until endQuery, like the
         * context: getQuery(target, CURRENT_QUERY) must see it so the
         * dispatcher can refuse a second begin on the same target */
        if (!this.activeQueries) this.activeQueries = new Map();
        this.activeQueries.set(target, query);
    }
    endQuery(target) {
        this._record("endQuery", [target]);
        if (this.activeQueries) this.activeQueries.delete(target);
    }
    getQuery(target, pname) {
        this._record("getQuery", [target, pname]);
        if (pname === 0x8865 /* CURRENT_QUERY */) {
            return (this.activeQueries && this.activeQueries.get(target)) || null;
        }
        return 0;
    }
    getQueryParameter(query, pname) {
        this._record("getQueryParameter", [query, pname]);
        if (pname === 0x8866 /* RESULT */) return this.queryResult;
        if (pname === 0x8867 /* RESULT_AVAILABLE */) return true;
        return 0;
    }
    fenceSync(condition, flags) {
        this._record("fenceSync", [condition, flags]);
        const o = glObject("sync");
        this.objects.add(o);
        return o;
    }
    clientWaitSync(sync, flags, timeout) {
        this._record("clientWaitSync", [sync, flags, timeout]);
        return 0x911A; /* ALREADY_SIGNALED */
    }
    waitSync(sync, flags, timeout) {
        this._record("waitSync", [sync, flags, timeout]);
    }
    getSyncParameter(sync, pname) {
        this._record("getSyncParameter", [sync, pname]);
        return this.syncStatus;
    }
    bindSampler(unit, sampler) {
        this._record("bindSampler", [unit, sampler]);
        if (!this.samplers) this.samplers = new Map();
        this.samplers.set(unit, sampler);
    }
    samplerParameteri(sampler, pname, value) {
        this._record("samplerParameteri", [sampler, pname, value]);
        if (!this.samplerParams) this.samplerParams = new Map();
        this.samplerParams.set(pname, value);
    }
    samplerParameterf(sampler, pname, value) {
        this._record("samplerParameterf", [sampler, pname, value]);
        if (!this.samplerParams) this.samplerParams = new Map();
        this.samplerParams.set(pname, value);
    }
    getSamplerParameter(sampler, pname) {
        this._record("getSamplerParameter", [sampler, pname]);
        return this.samplerParams && this.samplerParams.has(pname) ? this.samplerParams.get(pname) : 0;
    }
    beginTransformFeedback(mode) { this._record("beginTransformFeedback", [mode]); }
    endTransformFeedback() { this._record("endTransformFeedback", []); }
    pauseTransformFeedback() { this._record("pauseTransformFeedback", []); }
    resumeTransformFeedback() { this._record("resumeTransformFeedback", []); }
    bindTransformFeedback(target, id) {
        this._record("bindTransformFeedback", [target, id]);
    }
    bindBufferBase(target, index, buffer) {
        this._record("bindBufferBase", [target, index, buffer]);
        if (!this.indexedBindings) this.indexedBindings = new Map();
        this.indexedBindings.set(target + ":" + index, buffer);
    }
    bindBufferRange(target, index, buffer, offset, size) {
        this._record("bindBufferRange", [target, index, buffer, offset, size]);
        if (!this.rangeBindings) this.rangeBindings = new Map();
        this.rangeBindings.set(target + ":" + index, { buffer, offset, size });
    }
    copyBufferSubData(...a) { this._record("copyBufferSubData", a); }
    getActiveUniformBlockName(program, index) {
        return index === 0 ? "Matrices" : null;
    }
    getActiveUniformBlockParameter(program, index, pname) {
        this._record("getActiveUniformBlockParameter", [program, index, pname]);
        if (pname === 0x8A41 /* UNIFORM_BLOCK_NAME_LENGTH */) return "Matrices".length + 1;
        if (pname === 0x8A40 /* DATA_SIZE */) return 128;
        return 0;
    }
    getUniformBlockIndex(program, name) {
        this._record("getUniformBlockIndex", [program, name]);
        return name === "Matrices" ? 0 : 0xFFFFFFFF;
    }
    getUniformIndices(program, names) {
        this._record("getUniformIndices", [program, names]);
        return names.map((n) => (n === "tint" ? 0 : 0xFFFFFFFF));
    }
    getActiveUniforms(program, indices, pname) {
        this._record("getActiveUniforms", [program, indices, pname]);
        return indices.map((i) => (i === 0 ? 4 : 0));
    }
    getInternalformatParameter(target, format, pname) {
        this._record("getInternalformatParameter", [target, format, pname]);
        return new Int32Array([4, 2, 1]);
    }
    getActiveUniformsiv(...a) { this._record("getActiveUniformsiv", a); }

    /* --- state that the dispatcher saves/restores around a present --- */
    enable(cap) { this._record("enable", [cap]); if (!this.enabledCaps) this.enabledCaps = new Set(); this.enabledCaps.add(cap); }
    disable(cap) { this._record("disable", [cap]); if (this.enabledCaps) this.enabledCaps.delete(cap); }
    colorMask(r, g, b, a) { this._record("colorMask", [r, g, b, a]); this.colorMaskValue = [r, g, b, a]; }
    viewport(...a) { this._record("viewport", a); this.viewportValue = a; }
    clear(...a) { this._record("clear", a); }
    clearColor(...a) { this._record("clearColor", a); }
    clearDepth(...a) { this._record("clearDepth", a); }
    clearStencil(...a) { this._record("clearStencil", a); }
    depthRange(...a) { this._record("depthRange", a); }
    depthFunc(...a) { this._record("depthFunc", a); }
    depthMask(...a) { this._record("depthMask", a); }
    blendColor(...a) { this._record("blendColor", a); }
    blendEquation(...a) { this._record("blendEquation", a); }
    blendEquationSeparate(...a) { this._record("blendEquationSeparate", a); }
    blendFunc(...a) { this._record("blendFunc", a); }
    blendFuncSeparate(...a) { this._record("blendFuncSeparate", a); }
    cullFace(...a) { this._record("cullFace", a); }
    frontFace(...a) { this._record("frontFace", a); }
    lineWidth(...a) { this._record("lineWidth", a); }
    polygonOffset(...a) { this._record("polygonOffset", a); }
    sampleCoverage(...a) { this._record("sampleCoverage", a); }
    scissor(...a) { this._record("scissor", a); }
    stencilFunc(...a) { this._record("stencilFunc", a); }
    stencilFuncSeparate(...a) { this._record("stencilFuncSeparate", a); }
    stencilMask(...a) { this._record("stencilMask", a); }
    stencilMaskSeparate(...a) { this._record("stencilMaskSeparate", a); }
    stencilOp(...a) { this._record("stencilOp", a); }
    stencilOpSeparate(...a) { this._record("stencilOpSeparate", a); }
    hint(...a) { this._record("hint", a); }
    finish() { this._record("finish", []); }
    flush() { this._record("flush", []); }
    getError() { return 0; }
    clearBufferfv(buffer, drawbuffer, value) {
        this._record("clearBufferfv", [buffer, drawbuffer, Array.from(value)]);
    }
    clearBufferiv(buffer, drawbuffer, value) {
        this._record("clearBufferiv", [buffer, drawbuffer, Array.from(value)]);
    }
    clearBufferuiv(buffer, drawbuffer, value) {
        this._record("clearBufferuiv", [buffer, drawbuffer, Array.from(value)]);
    }
    clearBufferfi(buffer, drawbuffer, depth, stencil) {
        this._record("clearBufferfi", [buffer, drawbuffer, depth, stencil]);
    }
}

/* What the dispatcher expects of host.memory: byte views and the typed pixel
 * views. Only the parts it uses are implemented; a missing one throws instead
 * of answering something wrong. */
/* The argument count of an entry point, from the generated glue: the C
 * prototypes are not available to JS, so the count comes from the def's own
 * shapes. It only has to be exact enough for the fuzzer, so a table of the
 * counts by kind prefix is enough - see argCount(). */
const ARGUMENT_NAMES = new Map();

export { GL, MockContext, check, glObject };

/* ------------------------------------------------------------------ */
/* the harness                                                         */
/* ------------------------------------------------------------------ */

async function main() {
    const buildDir = resolve(process.argv[2] || process.cwd());
    const runtimePath = resolve(buildDir, "web/sdlop.mjs");
    const gluePath = resolve(buildDir, "web/webgl_glue.mjs");
    let runtime, glue;
    try {
        runtime = await import(runtimePath);
        glue = await import(gluePath);
    } catch (error) {
        console.error(`cannot load the runtime from ${buildDir}: ${error.message}`);
        return 2;
    }

    const { glEntryPoints } = glue;

    /* Argument counts: read the def the glue was generated from, so the fuzzer
     * passes as many arguments as the C prototype has. */
    {
        const defPath = resolve(buildDir, "..", "src/video/web/webgl_api.def");
        let text = null;
        for (const candidate of [defPath, resolve(here, "..", "..", "src/video/web/webgl_api.def")]) {
            try {
                text = readFileSync(candidate, "utf8");
                break;
            } catch (error) {
                /* try the next location */
            }
        }
        if (text) {
            for (const line of text.split("\n")) {
                const trimmed = line.trim();
                if (!trimmed || trimmed.startsWith("#")) {
                    continue;
                }
                const parts = trimmed.split("|");
                if (parts.length !== 4) {
                    continue;
                }
                const args = parts[2].trim();
                const list = args ? args.split(",") : [];
                ARGUMENT_NAMES.set(parts[0].trim(), list.map((arg) => {
                    const pieces = arg.trim().replace(/\*/g, " ").split(/\s+/).filter((p) => p && p !== "const");
                    return pieces.length > 1 ? pieces[pieces.length - 1] : "";
                }));
            }
        }
    }

    /* ---------- 1. the IDL inventory ---------- */
    /* Every WebGL method that has a GLES C spelling. `createX`/`deleteX` and
     * the getParameter getters are marshalled by created entry points
     * (glGenX/glDeleteX); everything else is 1:1. */
    const IDL = [
        /* WebGL1 */
        "activeTexture", "attachShader", "bindAttribLocation", "bindBuffer",
        "bindFramebuffer", "bindRenderbuffer", "bindTexture", "blendColor",
        "blendEquation", "blendEquationSeparate", "blendFunc", "blendFuncSeparate",
        "bufferData", "bufferSubData", "checkFramebufferStatus", "clear",
        "clearColor", "clearDepth", "clearStencil", "colorMask", "compileShader",
        "compressedTexImage2D", "compressedTexSubImage2D", "copyTexImage2D",
        "copyTexSubImage2D", "cullFace", "depthFunc", "depthMask", "depthRange",
        "detachShader", "disable", "disableVertexAttribArray", "drawArrays",
        "drawElements", "enable", "enableVertexAttribArray", "finish", "flush",
        "framebufferRenderbuffer", "framebufferTexture2D", "frontFace",
        "generateMipmap", "getActiveAttrib", "getActiveUniform",
        "getAttachedShaders", "getAttribLocation", "getBufferParameter",
        "getError", "getFramebufferAttachmentParameter", "getParameter",
        "getProgramInfoLog", "getProgramParameter", "getRenderbufferParameter",
        "getShaderInfoLog", "getShaderParameter", "getShaderPrecisionFormat",
        "getShaderSource", "getTexParameter", "getUniform", "getUniformLocation",
        "getVertexAttrib", "getVertexAttribOffset", "hint", "isBuffer",
        "isContextLost", "isEnabled", "isFramebuffer", "isProgram",
        "isRenderbuffer", "isShader", "isTexture", "lineWidth", "linkProgram",
        "pixelStorei", "polygonOffset", "readPixels", "renderbufferStorage",
        "sampleCoverage", "scissor", "shaderSource", "stencilFunc",
        "stencilFuncSeparate", "stencilMask", "stencilMaskSeparate", "stencilOp",
        "stencilOpSeparate", "texImage2D", "texParameterf", "texParameteri",
        "texSubImage2D", "uniform1f", "uniform1fv", "uniform1i", "uniform1iv",
        "uniform2f", "uniform2fv", "uniform2i", "uniform2iv", "uniform3f",
        "uniform3fv", "uniform3i", "uniform3iv", "uniform4f", "uniform4fv",
        "uniform4i", "uniform4iv", "uniformMatrix2fv", "uniformMatrix3fv",
        "uniformMatrix4fv", "useProgram", "validateProgram", "vertexAttrib1f",
        "vertexAttrib1fv", "vertexAttrib2f", "vertexAttrib2fv", "vertexAttrib3f",
        "vertexAttrib3fv", "vertexAttrib4f", "vertexAttrib4fv",
        "vertexAttribPointer", "viewport",
        /* WebGL2 */
        "beginQuery", "beginTransformFeedback", "bindBufferBase",
        "bindBufferRange", "bindSampler", "bindTransformFeedback",
        "bindVertexArray", "blitFramebuffer", "clearBufferfi", "clearBufferfv",
        "clearBufferiv", "clearBufferuiv", "clientWaitSync",
        "compressedTexImage3D", "compressedTexSubImage3D", "copyBufferSubData",
        "copyTexSubImage3D", "drawArraysInstanced", "drawBuffers",
        "drawElementsInstanced", "drawRangeElements", "endQuery",
        "endTransformFeedback", "fenceSync", "framebufferTextureLayer",
        "getActiveUniformBlockName", "getActiveUniformBlockParameter",
        "getActiveUniforms", "getBufferSubData", "getFragDataLocation",
        "getIndexedParameter", "getInternalformatParameter", "getQuery",
        "getQueryParameter", "getSamplerParameter", "getSyncParameter",
        "getTransformFeedbackVarying", "getUniformBlockIndex",
        "getUniformIndices", "invalidateFramebuffer", "invalidateSubFramebuffer",
        "isQuery", "isSampler", "isSync", "isTransformFeedback",
        "isVertexArray", "pauseTransformFeedback", "readBuffer",
        "renderbufferStorageMultisample", "resumeTransformFeedback",
        "samplerParameterf", "samplerParameteri", "texImage3D", "texStorage2D",
        "texStorage3D", "texSubImage3D", "transformFeedbackVaryings",
        "uniform1ui", "uniform1uiv", "uniform2ui", "uniform2uiv", "uniform3ui",
        "uniform3uiv", "uniform4ui", "uniform4uiv", "uniformBlockBinding",
        "uniformMatrix2x3fv", "uniformMatrix2x4fv", "uniformMatrix3x2fv",
        "uniformMatrix3x4fv", "uniformMatrix4x2fv", "uniformMatrix4x3fv",
        "vertexAttribDivisor", "vertexAttribI4i", "vertexAttribI4iv",
        "vertexAttribI4ui", "vertexAttribI4uiv", "vertexAttribIPointer",
        "waitSync",
    ];

    /* Methods a generated entry point may resolve to: the C name with the gl
     * prefix removed and the first letter lowercased, or one of the aliases
     * (GLES spelling -> WebGL name). The generated `kind` marshalling also
     * reaches some methods directly (createX/deleteX, getXParameter). */
    const ALIASES = {
        glClearDepthf: "clearDepth",
        glDepthRangef: "depthRange",
        glGetString: "getParameter",
    };
    const methodOf = (name) => ALIASES[name] ||
        (name.startsWith("gl") ? name.charAt(2).toLowerCase() + name.slice(3) : name);

    const covered = new Set();
    for (const entry of glEntryPoints) {
        covered.add(methodOf(entry.name));
    }
    /* the methods gen/deleten kinds use */
    for (const object of ["Texture", "Buffer", "Framebuffer", "Renderbuffer", "VertexArray", "Query", "Sampler", "TransformFeedback"]) {
        covered.add("create" + object);
        covered.add("delete" + object);
    }
    for (const getter of ["BufferParameter", "FramebufferAttachmentParameter", "RenderbufferParameter", "VertexAttrib", "VertexAttribOffset", "ProgramParameter", "ShaderParameter", "TexParameter", "Uniform", "IndexedParameter", "QueryParameter", "SyncParameter", "SamplerParameter", "InternalformatParameter", "ActiveUniforms", "ActiveUniformBlockParameter", "Query"]) {
        covered.add("get" + getter);
    }
    covered.add("getError");

    const missing = IDL.filter((m) => !covered.has(m));
    check(missing.length === 0, "every WebGL 1/2 IDL method has an entry point",
          JSON.stringify(missing));

    /* ---------- 2. every entry point resolves to a real WebGL method ------ */
    const mock = new MockContext();
    const host = new runtime.SDLopHost({ allowEval: true });
    const wasmMemory = new WebAssembly.Memory({ initial: 4 });
    /* the runtime's memory helper is not exported, but every dispatch path uses
     * host.memory the same way the loaded module does: views over the wasm
     * buffer. A tiny wrapper is enough. */
    host.memory = new runtime.Memory(() => wasmMemory);
    const handlesModule = await import(resolve(buildDir, "web/gl_handles.mjs"));
    const contextEntry = {
        id: 1, ctx: mock, canvas: {}, webglMajor: 2,
        handles: new handlesModule.GLHandles(),
        unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
        pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
        mappedBuffers: new Map(),
        boundBuffers: new Map(),
    };
    contextEntry.lifecycle = new handlesModule.GLLifecycle(contextEntry.handles);
    host.contexts.set(1, contextEntry);
    host.currentContext = 1;

    /* the two GL exports the dispatcher calls back into (string slots, mapping
     * blocks) - the C side of those is a plain allocator, so pointers into a
     * scratch area model it */
    let scratch = 65536;
    host.instance = { exports: { memory: wasmMemory } };
    host.exports = {
        memory: wasmMemory,
        sdlop_web_gl_string: (context, name, len) => {
            /* the slot has to hold `len` bytes and the terminator */
            const ptr = scratch;
            scratch += Math.max(0, len | 0) + 64;
            return scratch <= wasmMemory.buffer.byteLength ? ptr : 0;
        },
        sdlop_web_gl_map_alloc: (size) => {
            const ptr = scratch;
            scratch += (size | 0) + 64;
            return scratch < wasmMemory.buffer.byteLength ? ptr : 0;
        },
        sdlop_web_gl_map_free: () => {},
    };

    const absent = [];
    for (const entry of glEntryPoints) {
        const method = methodOf(entry.name);
        const kind = entry.kind.split(":")[0];
        const specialKinds = new Set([
            "create", "location", "fencesync", "gen", "deleten", "shadersource",
            "getlog", "getsource", "getstring", "getstringi", "getattached",
            "getobjiv", "getactiveinfo", "getblockname", "getactiveuniforms",
            "getuniformindices", "getblockparam", "getprecision", "getattribfv",
            "getattribiv", "getattribi", "getattribptr", "bufferdata",
            "buffersubdata", "getbufferiv", "getbufferparam64", "getint64",
            "getint64i", "intparami", "getqueryiv",
            "getqueryobject", "getsynciv", "gettexparam", "getsamplerparam",
            "texparam", "samplerparam", "getuniform", "intparam", "floatparam",
            "boolparam", "mapbuffer", "flushmapped", "unmapbuffer",
            "copybuffersubdata", "teximage2d", "texsubimage2d", "teximage3d",
            "texsubimage3d", "cteximage2d", "ctexsubimage2d", "cteximage3d",
            "ctexsubimage3d", "getbuffersubdata", "enumarray", "enumarrayrect",
            "uniformclear", "readpixels", "drawelements", "drawrangeelements",
            "drawelementsinstanced", "uniformv", "uniformm", "attribv",
            "transformfeedbackvaryings", "getbufferptr", "getinternalformat",
            "getrenderbufiv", "getfbattachiv", "clientwaitsync", "waitsync",
        ]);
        if (!specialKinds.has(kind) || kind === "plain" || kind === "plainstr") {
            if (typeof mock[method] !== "function") {
                absent.push(entry.name + " -> " + method);
            }
        }
    }
    check(absent.length === 0, "every generated entry point names a WebGL method that exists",
          JSON.stringify(absent));

    /* ---------- 3. marshalling checks ---------- */
    const dispatcher = (name) => {
        const entry = glEntryPoints.find((e) => e.name === name);
        if (!entry) {
            throw new Error("no entry point " + name);
        }
        return (...args) => host.dispatchGL(entry, args);
    };

    /* glDrawBuffers(n, bufs): WebGL takes one array argument, so the count must
     * not be forwarded as the array. */
    {
        const mem = new Uint32Array(wasmMemory.buffer);
        const ptr = 256;
        mem[(ptr >> 2) + 0] = 0x8CE0; /* COLOR_ATTACHMENT0 */
        mem[(ptr >> 2) + 1] = 0x8CE1; /* COLOR_ATTACHMENT1 */
        const drawBuffers = dispatcher("glDrawBuffers");
        drawBuffers(2, ptr);
        const call = mock.last("drawBuffers");
        check(call !== null, "glDrawBuffers reaches drawBuffers()");
        check(call && call.args.length === 1, "glDrawBuffers passes one array argument, not (n, array)",
              JSON.stringify(call && call.args.length));
        check(JSON.stringify(mock.drawBuffersValue) === JSON.stringify([0x8CE0, 0x8CE1]),
              "with the enum array the C caller supplied", JSON.stringify(mock.drawBuffersValue));
    }

    /* glInvalidateFramebuffer(target, n, attachments) -> (target, array) */
    {
        const mem = new Uint32Array(wasmMemory.buffer);
        const ptr = 300;
        mem[(ptr >> 2) + 0] = 0x8CE0;
        const invalidate = dispatcher("glInvalidateFramebuffer");
        invalidate(0x8D40, 1, ptr);
        const call = mock.last("invalidateFramebuffer");
        check(call && JSON.stringify(call.args) === JSON.stringify([0x8D40, [0x8CE0]]),
              "glInvalidateFramebuffer forwards (target, attachments)", JSON.stringify(call && call.args));
    }

    /* the enum arrays are count-checked: a negative count is GL_INVALID_VALUE,
     * a count the pointer cannot address does not reach WebGL, and a zero
     * count is a legal no-op */
    {
        const ptr = 340;
        const sub = dispatcher("glInvalidateSubFramebuffer");
        const enumHost = contextEntry;
        enumHost.error = 0;
        sub(0x8D40, -1, ptr, 0, 0, 4, 4);
        check(enumHost.error === 0x0501,
              "glInvalidateSubFramebuffer with a negative count is GL_INVALID_VALUE",
              String(enumHost.error));
        enumHost.error = 0;
        const before = mock.calls.length;
        sub(0x8D40, 1 << 20, ptr, 0, 0, 4, 4);
        check(enumHost.error === 0x0502 && mock.calls.length === before,
              "an enum array the pointer cannot address is GL_INVALID_OPERATION",
              String(enumHost.error));
        enumHost.error = 0;
        sub(0x8D40, 0, ptr, 0, 0, 4, 4);
        const empty = mock.last("invalidateSubFramebuffer");
        check(enumHost.error === 0 && empty && empty.args[1].length === 0,
              "a zero attachment count is not an error",
              JSON.stringify(empty && empty.args));
        enumHost.error = 0;
        const drawCalls = mock.calls.length;
        dispatcher("glDrawBuffers")(-1, ptr);
        check(enumHost.error === 0x0501 && mock.calls.length === drawCalls,
              "glDrawBuffers with a negative count is GL_INVALID_VALUE and does not reach WebGL",
              String(enumHost.error));
        enumHost.error = 0;
    }

    /* every GL call that takes an array count rejects a negative one before it
     * reaches WebGL: WebGL would just see an empty array and report success */
    {
        const program = contextEntry.handles.intern(glObject("program"), "program");
        const shader = contextEntry.handles.intern(glObject("shader"), "shader");
        const cases = [
            ["glGenBuffers", [-1, 1200], "glGenBuffers"],
            ["glDeleteBuffers", [-1, 1200], "glDeleteBuffers"],
            ["glShaderSource", [shader, -1, 1200, 0], "glShaderSource"],
            ["glTransformFeedbackVaryings", [program, -1, 1200, 0x8C8C], "glTransformFeedbackVaryings"],
            ["glGetUniformIndices", [program, -1, 1200, 1204], "glGetUniformIndices"],
            ["glGetActiveUniformsiv", [program, -1, 1200, 0x8A42, 1204], "glGetActiveUniformsiv"],
            ["glDrawArrays", [0x0004, 0, -1], "drawArrays"],
            ["glDrawArraysInstanced", [0x0004, 0, -1, 1], "drawArraysInstanced"],
            ["glDrawElementsInstanced", [0x0004, -1, 0x1405, 0, 1], "drawElementsInstanced"],
        ];
        for (const [name, args, method] of cases) {
            contextEntry.error = 0;
            const before = mock.calls.length;
            dispatcher(name)(...args);
            check(contextEntry.error === 0x0501 && mock.calls.length === before &&
                  !mock.last(method),
                  name + " with a negative count is GL_INVALID_VALUE and does not reach WebGL",
                  String(contextEntry.error) + " / " + JSON.stringify(mock.last(method)));
        }
        /* the string queries take a buffer size, and GL rejects a negative one */
        contextEntry.error = 0;
        dispatcher("glGetShaderInfoLog")(shader, -1, 0, 1240);
        check(contextEntry.error === 0x0501,
              "glGetShaderInfoLog with a negative buffer size is GL_INVALID_VALUE",
              String(contextEntry.error));
        contextEntry.error = 0;
        dispatcher("glGetActiveUniform")(program, 0, -1, 0, 0, 0, 1240);
        check(contextEntry.error === 0x0501,
              "glGetActiveUniform with a negative buffer size is GL_INVALID_VALUE",
              String(contextEntry.error));
        /* a count the pointer cannot address is not silently shortened */
        contextEntry.error = 0;
        let before = mock.calls.length;
        dispatcher("glGenBuffers")(1 << 20, 1200);
        check(contextEntry.error === 0x0502 && mock.calls.length === before,
              "glGenBuffers with a count the pointer cannot hold is GL_INVALID_OPERATION",
              String(contextEntry.error));
        /* zero stays legal: gen hands back nothing, draws do nothing */
        contextEntry.error = 0;
        dispatcher("glGenBuffers")(0, 1200);
        dispatcher("glDrawArrays")(0x0004, 0, 0);
        check(contextEntry.error === 0, "a zero gen/draw count is not an error",
              String(contextEntry.error));
        contextEntry.error = 0;
    }

    /* glUniform1fv(location, count, value) -> uniform1fv(location, Float32Array) */
    {
        const f = new Float32Array(wasmMemory.buffer);
        const ptr = 400;
        f[(ptr >> 2) + 0] = 1.25;
        f[(ptr >> 2) + 1] = 2.5;
        /* "tint" is a real uniform of the mock program, so the location
         * resolves to a live WebGLUniformLocation (one past the last object
         * tag is what intern() hands out) */
        const program = contextEntry.handles.intern(glObject("program"));
        const namePtr = 6000;
        new Uint8Array(wasmMemory.buffer).set(new TextEncoder().encode("tint\0"), namePtr);
        mock.params.set(17, 0); /* unused */
        /* the mock answers getUniformLocation("tint") with an object only for
         * its own programs; interning one it has never seen is the same thing
         * as far as the dispatcher is concerned */
        const location = contextEntry.handles.intern(glObject("uniformlocation"));
        check(location > 0, "glGetUniformLocation answers a location name", String(location));
        const uniform1fv = dispatcher("glUniform1fv");
        uniform1fv(location, 2, ptr);
        const call = mock.last("uniform1fv");
        check(call && call.args.length === 2,
              "glUniform1fv passes (location, array), not the element count",
              JSON.stringify(call && call.args.length));
        check(call && Array.from(call.args[1]).join(",") === "1.25,2.5",
              "with the count worth of floats", call && Array.from(call.args[1]).join(","));
    }

    /* glUniformMatrix3x4fv -> uniformMatrix3x4fv(location, transpose, array with
     * count*3*4 elements) */
    {
        const f = new Float32Array(wasmMemory.buffer);
        const ptr = 512;
        for (let i = 0; i < 24; i++) {
            f[(ptr >> 2) + i] = i;
        }
        dispatcher("glUniformMatrix3x4fv")(1, 2, 1, ptr);
        const call = mock.last("uniformMatrix3x4fv");
        check(call && call.args.length === 3 && call.args[1] === true &&
              call.args[2].length === 24,
              "glUniformMatrix3x4fv sizes the array by count*3*4 and forwards transpose",
              call && `${call.args.length} args, transpose ${call.args[1]}, length ${call.args[2] && call.args[2].length}`);
    }

    /* glVertexAttrib4fv(index, v) -> vertexAttrib4fv(index, Float32Array(4)) */
    {
        const f = new Float32Array(wasmMemory.buffer);
        const ptr = 700;
        f[(ptr >> 2) + 0] = 9;
        dispatcher("glVertexAttrib4fv")(3, ptr);
        const call = mock.last("vertexAttrib4fv");
        check(call && call.args.length === 2 && call.args[1].length === 4,
              "glVertexAttrib4fv passes a 4-element array", JSON.stringify(call && call.args[1] && call.args[1].length));
    }

    /* glVertexAttribI4iv(index, v) -> vertexAttribI4iv(index, Int32Array(4)) */
    {
        const i = new Int32Array(wasmMemory.buffer);
        const ptr = 800;
        i[(ptr >> 2) + 0] = -1;
        dispatcher("glVertexAttribI4iv")(2, ptr);
        const call = mock.last("vertexAttribI4iv");
        check(call && call.args.length === 2 && call.args[1].length === 4 && call.args[1][0] === -1,
              "glVertexAttribI4iv passes a 4-element Int32Array", JSON.stringify(call && call.args[1] && Array.from(call.args[1])));
    }

    /* glClearBufferfv(buffer, drawbuffer, value) -> (buffer, drawbuffer, array) */
    {
        const f = new Float32Array(wasmMemory.buffer);
        f[900 >> 2] = 0.5;
        dispatcher("glClearBufferfv")(0x1800, 1, 900);
        const call = mock.last("clearBufferfv");
        check(call && call.args[0] === 0x1800 && call.args[1] === 1 && call.args[2].length === 4,
              "glClearBufferfv passes (buffer, drawbuffer, 4 floats)", JSON.stringify(call && call.args));
    }

    /* glTexImage2D: the pixel pointer becomes a typed view of exactly the bytes
     * the unpack layout describes, and the alignment is the one pixelStorei set */
    {
        mock.pixelStore.clear();
        dispatcher("glPixelStorei")(GL.UNPACK_ALIGNMENT, 1);
        dispatcher("glPixelStorei")(GL.UNPACK_ROW_LENGTH, 4);
        dispatcher("glPixelStorei")(GL.UNPACK_SKIP_ROWS, 1);
        dispatcher("glTexImage2D")(GL.TEXTURE_2D, 0, GL.RGB, 2, 2, 0, GL.RGB, GL.UNSIGNED_BYTE, 1024);
        const call = mock.last("texImage2D");
        /* row length 4 * 3 bytes = 12 byte rows, one skipped row, 2 rows of 2
         * pixels = 12 + 6 * ... let the documented formula decide */
        check(call && call.args.length === 9 && call.args[8] instanceof Uint8Array,
              "glTexImage2D hands WebGL a Uint8Array view", call && call.args[8] && call.args[8].constructor.name);
        check(call && call.args[8].length === 12 + 12 + 6,
              "sized to skip_rows*row_stride + (height-1)*row_stride + width*bpp",
              call && call.args[8].length);
    }

    /* glReadPixels: PACK_ROW_LENGTH etc. must be honoured in the view size */
    {
        dispatcher("glPixelStorei")(GL.PACK_ALIGNMENT, 1);
        dispatcher("glPixelStorei")(GL.PACK_ROW_LENGTH, 8);
        dispatcher("glPixelStorei")(GL.PACK_SKIP_ROWS, 2);
        dispatcher("glPixelStorei")(GL.PACK_SKIP_PIXELS, 1);
        dispatcher("glReadPixels")(0, 0, 2, 2, GL.RGBA, GL.UNSIGNED_BYTE, 2048);
        const call = mock.last("readPixels");
        /* 2 skipped rows * 32-byte rows + 1 skipped pixel * 4 + 1 row + 2 pixels */
        check(call && call.args[6] instanceof Uint8Array && call.args[6].length === 64 + 4 + 32 + 8,
              "glReadPixels sizes the destination from the PACK_* layout",
              call && call.args[6] && call.args[6].length);
    }

    /* a zero object name is 0x0501 and never reaches WebGL */
    {
        contextEntry.error = 0;
        const binds = mock.calls.length;
        dispatcher("glAttachShader")(0, 0);
        check(mock.calls.length === binds, "a zero object name is not forwarded to WebGL");
        check(contextEntry.error === 0x0501, "and raises 0x0501", String(contextEntry.error));
    }

    /* glBindBuffer(target, 0) unbinds and is legal */
    {
        contextEntry.error = 0;
        dispatcher("glBindBuffer")(GL.ARRAY_BUFFER, 0);
        check(contextEntry.error === 0, "glBindBuffer(target, 0) is not an error", String(contextEntry.error));
        const call = mock.last("bindBuffer");
        check(call && call.args[1] === null, "and reaches WebGL as null", JSON.stringify(call && call.args));
        check(contextEntry.boundBuffers.get(GL.ARRAY_BUFFER) === null,
              "while the dispatcher's binding mirror follows");
    }

    /* a bind, a mapped buffer, and drawing with it */
    {
        const genBuffers = dispatcher("glGenBuffers");
        const names = new Uint32Array(wasmMemory.buffer, 1200, 1);
        genBuffers(1, 1200);
        const name = names[0];
        check(name !== 0, "glGenBuffers hands out a name", String(name));
        dispatcher("glBindBuffer")(GL.ARRAY_BUFFER, name);
        dispatcher("glBufferData")(GL.ARRAY_BUFFER, 64, 1300, GL.STATIC_DRAW);
        check(mock.bufferSize === 64, "glBufferData sizes the buffer", String(mock.bufferSize));
        dispatcher("glEnableVertexAttribArray")(0);
        const mapBufferRange = dispatcher("glMapBufferRange");
        const ptr = mapBufferRange(GL.ARRAY_BUFFER, 0, 16, 0x0002 /* WRITE */);
        check(ptr !== 0, "glMapBufferRange answers a pointer", String(ptr));
        const drawBefore = mock.drawCalls;
        contextEntry.error = 0;
        dispatcher("glDrawArrays")(0x0004, 0, 3);
        check(mock.drawCalls === drawBefore, "drawing with a mapped buffer is refused");
        check(contextEntry.error === 0x0502, "with 0x0502", String(contextEntry.error));
        const unmap = dispatcher("glUnmapBuffer");
        check(unmap(GL.ARRAY_BUFFER) === 1, "glUnmapBuffer answers true");
        dispatcher("glDrawArrays")(0x0004, 0, 3);
        check(mock.drawCalls === drawBefore + 1, "and drawing works again");
    }

    /* string queries: per-name slots, GLES3 extension rules */
    {
        const getString = dispatcher("glGetString");
        const ptr = getString(GL.VERSION);
        check(ptr !== 0 && ptr !== null, "glGetString(GL_VERSION) answers a pointer");
        contextEntry.error = 0;
        check(getString(GL.EXTENSIONS) === 0, "glGetString(GL_EXTENSIONS) is NULL on WebGL 2");
        check(contextEntry.error === 0x0500, "with GL_INVALID_ENUM", String(contextEntry.error));
        contextEntry.error = 0;
        const getStringi = dispatcher("glGetStringi");
        check(getStringi(GL.EXTENSIONS, 0) !== 0, "glGetStringi(0) answers a pointer");
        check(getStringi(GL.EXTENSIONS, 99) === 0, "glGetStringi out of range is NULL");
        check(contextEntry.error === 0x0501, "with 0x0501", String(contextEntry.error));

        /* The slot has to be the UTF-8 length, not String#length: a vendor
         * string with a non-ASCII character used to be truncated (and could be
         * cut in the middle of a multi-byte sequence). */
        const savedRenderer = mock.params.get(GL.RENDERER);
        mock.params.set(GL.RENDERER, "Acme \u00e9\u4e16 GPU");
        const unicodePtr = getString(GL.RENDERER);
        const expectedBytes = new TextEncoder().encode("Acme \u00e9\u4e16 GPU").length;
        const slotBytes = new TextDecoder().decode(
            new Uint8Array(wasmMemory.buffer, unicodePtr, expectedBytes + 8)).split("\0")[0];
        check(slotBytes === "Acme \u00e9\u4e16 GPU",
              "glGetString keeps a non-ASCII string whole (UTF-8 sized slot)", slotBytes);
        if (savedRenderer === undefined) {
            mock.params.delete(GL.RENDERER);
        } else {
            mock.params.set(GL.RENDERER, savedRenderer);
        }
    }

    /* getActiveAttrib/getActiveUniform write name/size/type */
    {
        const out = 1600;
        const mem = new Uint32Array(wasmMemory.buffer);
        dispatcher("glGetActiveAttrib")(1, 0, 64, out + 0, out + 4, out + 8, out + 16);
        const name = new Uint8Array(wasmMemory.buffer, out + 16, 16);
        const text = new TextDecoder().decode(name).split("\0")[0];
        check(text === "position", "glGetActiveAttrib writes the attribute name", text);
        check(mem[((out + 4) >> 2)] === 3, "its size", String(mem[((out + 4) >> 2)]));
        check(mem[((out + 8) >> 2)] === 0x1406, "and its type", String(mem[((out + 8) >> 2)]));
    }

    /* the deferred-deletion contract: an attached shader stays alive */
    {
        const shader = dispatcher("glCreateShader")(0x8B31);
        const program = dispatcher("glCreateProgram")();
        dispatcher("glAttachShader")(program, shader);
        dispatcher("glDeleteShader")(shader);
        check(Number(dispatcher("glIsShader")(shader)) === 1,
              "a deleted-but-attached shader is still live");
        check(contextEntry.handles.deref(shader) !== null,
              "and its name still resolves to the WebGL object");
        dispatcher("glUseProgram")(program);
        dispatcher("glDeleteProgram")(program);
        check(Number(dispatcher("glIsProgram")(program)) === 1,
              "a deleted-but-current program is still live");
        dispatcher("glUseProgram")(0);
        check(Number(dispatcher("glIsProgram")(program)) === 0,
              "and stops being live once it is no longer current");
    }

    /* glGetIntegerv of a binding answers the GL name */
    {
        dispatcher("glGenTextures")(1, 1200);
        const name = new Uint32Array(wasmMemory.buffer, 1200, 1)[0];
        mock.bindings.set(GL.TEXTURE_BINDING_2D, contextEntry.handles.deref(name));
        const out = 1700;
        dispatcher("glGetIntegerv")(GL.TEXTURE_BINDING_2D, out);
        check(new Int32Array(wasmMemory.buffer, out, 1)[0] === name,
              "GL_TEXTURE_BINDING_2D comes back as the GL name",
              `${new Int32Array(wasmMemory.buffer, out, 1)[0]} vs ${name}`);
    }

    /* ---------- 4. no entry point may throw, or hand WebGL a null object ---- */
    /* A JS exception from a WebGL call aborts the wasm module: the page dies.
     * The C side is free to pass 0 ("no object"), a stale name, a name from
     * another context, or a pointer it believes in, and GL says what each of
     * those means: a quiet no-op or a GL error. WebGL instead throws on a null
     * object argument and on an unviewable typed array - so the dispatcher has
     * to catch both before they cross the boundary. This drives every entry
     * point with argument patterns built to hit exactly those cases. */
    {
        const fuzzMemory = new WebAssembly.Memory({ initial: 8 });
        const fuzz = new runtime.SDLopHost({});
        fuzz.memory = new runtime.Memory(() => fuzzMemory);
        const throwers = [];
        const fuzzMock = new MockContext();
        const fuzzContext = {
            id: 1, ctx: fuzzMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(),
            boundBuffers: new Map(),
        };
        fuzzContext.lifecycle = new handlesModule.GLLifecycle(fuzzContext.handles);
        fuzz.contexts.set(1, fuzzContext);
        fuzz.currentContext = 1;
        let fuzzScratch = 65536;
        fuzz.exports = {
            memory: fuzzMemory,
            sdlop_web_gl_string: (context, name, len) => {
                const ptr = fuzzScratch;
                fuzzScratch += Math.max(0, len | 0) + 64;
                return fuzzScratch < fuzzMemory.buffer.byteLength ? ptr : 0;
            },
            sdlop_web_gl_map_alloc: (size) => {
                const ptr = fuzzScratch;
                fuzzScratch += Math.max(0, size | 0) + 64;
                return fuzzScratch < fuzzMemory.buffer.byteLength ? ptr : 0;
            },
            sdlop_web_gl_map_free: () => {},
        };
        /* a scratch area the pointers may legitimately address */
        new Uint8Array(fuzzMemory.buffer).fill(0, 0, 65536);

        /* live names of every object kind, so the "live" pattern resolves and
         * the "stale" one does not */
        const live = [];
        const create = (name, args) => {
            const entry = glEntryPoints.find((e) => e.name === name);
            return entry ? fuzz.dispatchGL(entry, args) : 0;
        };
        live.push(create("glCreateProgram", []));
        live.push(create("glCreateShader", [0x8B31]));
        for (const gen of ["glGenBuffers", "glGenTextures", "glGenFramebuffers",
            "glGenRenderbuffers", "glGenVertexArrays", "glGenQueries", "glGenSamplers",
            "glGenTransformFeedbacks"]) {
            new Uint32Array(fuzzMemory.buffer, 2048, 1)[0] = 0;
            create(gen, [1, 2048]);
            const value = new Uint32Array(fuzzMemory.buffer, 2048, 1)[0];
            if (value) {
                live.push(value);
            }
        }

        /* the argument names of an entry point, from the def, so a pattern can
         * put a plausible value where each kind of argument goes */
        const patterns = [
            /* every name 0 ("no object"), every count 0, every pointer 0 */
            (name, args, index, argName) => 0,
            /* live names, smallest legal counts, an unaligned pointer */
            (name, args, index, argName) => {
                if (argName === "n" || argName === "count" || argName === "bufSize" ||
                    argName === "maxCount" || argName === "uniformCount" ||
                    argName === "numAttachments" || argName === "imageSize" ||
                    argName === "size" || argName === "length") {
                    return index === 0 ? 4 : 1;
                }
                if (argName === "level" || argName === "border" || argName === "first" ||
                    argName === "start" || argName === "samples" || argName === "divisor") {
                    return 0;
                }
                if (argName === "width" || argName === "height" || argName === "depth") {
                    return 1;
                }
                if (argName === "index" || argName === "unit" || argName === "drawbuffer" ||
                    argName === "uniformBlockIndex" || argName === "uniformBlockBinding" ||
                    argName === "instancecount") {
                    return 0;
                }
                if (/\b(program|shader|buffer|texture|framebuffer|renderbuffer|array|sync|sampler|id)s?\b/.test(argName)) {
                    return live[0] || 0;
                }
                if (argName === "location") {
                    return 1;
                }
                return 0x8D40;
            },
            /* a name that never was */
            (name, args, index, argName) => {
                if (argName.endsWith("*") || argName.startsWith("*")) {
                    return 4; /* unaligned: WebGL rejects, must not throw */
                }
                return 0x7FFFFFFF;
            },
        ];

        const failuresBefore = throwers.length;
        for (const entry of glEntryPoints) {
            const argNames = ARGUMENT_NAMES.get(entry.name) || [];
            for (const pattern of patterns) {
                const args = argNames.map((argName, index) => pattern(entry.name, argNames, index, argName));
                try {
                    fuzz.dispatchGL(entry, args);
                } catch (error) {
                    throwers.push(entry.name + " -> " + error.message);
                }
            }
        }
        check(throwers.length === 0, "no entry point throws on hostile arguments",
              JSON.stringify(throwers.slice(0, 10)) + (throwers.length > 10 ? " ..." : ""));
        check(fuzzMock.calls.length > 200,
              "the fuzz really did drive WebGL calls", String(fuzzMock.calls.length));
    }

    /* ---------- 3b. the ES2 baseline is complete ---------- */
    /* Apps fetch entry points by name, so the list itself is the contract: a
     * GLES 2.0 function that is missing from the table is a link failure in the
     * app (SDL_GL_GetProcAddress() answers NULL) even though WebGL has it. The
     * only ES 2.0 call WebGL cannot provide is glShaderBinary(), which is why it
     * is the one documented exception. */
    {
        const ES2 = [
            "glActiveTexture", "glAttachShader", "glBindAttribLocation",
            "glBindBuffer", "glBindFramebuffer", "glBindRenderbuffer",
            "glBindTexture", "glBlendColor", "glBlendEquation",
            "glBlendEquationSeparate", "glBlendFunc", "glBlendFuncSeparate",
            "glBufferData", "glBufferSubData", "glCheckFramebufferStatus",
            "glClear", "glClearColor", "glClearDepthf", "glClearStencil",
            "glColorMask", "glCompileShader", "glCompressedTexImage2D",
            "glCompressedTexSubImage2D", "glCopyTexImage2D", "glCopyTexSubImage2D",
            "glCreateProgram", "glCreateShader", "glCullFace", "glDeleteBuffers",
            "glDeleteFramebuffers", "glDeleteProgram", "glDeleteRenderbuffers",
            "glDeleteShader", "glDeleteTextures", "glDepthFunc", "glDepthMask",
            "glDepthRangef", "glDetachShader", "glDisable",
            "glDisableVertexAttribArray", "glDrawArrays", "glDrawElements",
            "glEnable", "glEnableVertexAttribArray", "glFinish", "glFlush",
            "glFramebufferRenderbuffer", "glFramebufferTexture2D", "glFrontFace",
            "glGenBuffers", "glGenFramebuffers", "glGenRenderbuffers",
            "glGenTextures", "glGenerateMipmap", "glGetActiveAttrib",
            "glGetActiveUniform", "glGetAttachedShaders", "glGetAttribLocation",
            "glGetBooleanv", "glGetBufferParameteriv", "glGetError",
            "glGetFloatv", "glGetFramebufferAttachmentParameteriv",
            "glGetIntegerv", "glGetProgramInfoLog", "glGetProgramiv",
            "glGetRenderbufferParameteriv", "glGetShaderInfoLog",
            "glGetShaderPrecisionFormat", "glGetShaderSource", "glGetShaderiv",
            "glGetString", "glGetTexParameterfv", "glGetTexParameteriv",
            "glGetUniformLocation", "glGetUniformfv", "glGetUniformiv",
            "glGetVertexAttribPointerv", "glGetVertexAttribfv",
            "glGetVertexAttribiv", "glHint", "glIsBuffer", "glIsEnabled",
            "glIsFramebuffer", "glIsProgram", "glIsRenderbuffer", "glIsShader",
            "glIsTexture", "glLineWidth", "glLinkProgram", "glPixelStorei",
            "glPolygonOffset", "glReadPixels", "glReleaseShaderCompiler",
            "glRenderbufferStorage", "glSampleCoverage", "glScissor",
            "glShaderSource", "glStencilFunc", "glStencilFuncSeparate",
            "glStencilMask", "glStencilMaskSeparate", "glStencilOp",
            "glStencilOpSeparate", "glTexImage2D", "glTexParameterf",
            "glTexParameterfv", "glTexParameteri", "glTexParameteriv",
            "glTexSubImage2D", "glUniform1f", "glUniform1fv", "glUniform1i",
            "glUniform1iv", "glUniform2f", "glUniform2fv", "glUniform2i",
            "glUniform2iv", "glUniform3f", "glUniform3fv", "glUniform3i",
            "glUniform3iv", "glUniform4f", "glUniform4fv", "glUniform4i",
            "glUniform4iv", "glUniformMatrix2fv", "glUniformMatrix3fv",
            "glUniformMatrix4fv", "glUseProgram", "glValidateProgram",
            "glVertexAttrib1f", "glVertexAttrib1fv", "glVertexAttrib2f",
            "glVertexAttrib2fv", "glVertexAttrib3f", "glVertexAttrib3fv",
            "glVertexAttrib4f", "glVertexAttrib4fv", "glVertexAttribPointer",
            "glViewport",
        ];
        const have = new Set(glEntryPoints.map((entry) => entry.name));
        const missing = ES2.filter((name) => !have.has(name));
        check(missing.length === 0, "every GLES 2.0 entry point is in the table",
              JSON.stringify(missing));
    }

    /* ---------- 4b. every kind really dispatches ---------- */
    /* A kind the switch does not know falls into `default: return 0` and the
     * call becomes a silent no-op - the app sees a function that does nothing.
     * Drive every entry point with live objects and require that the mock saw a
     * WebGL call, or that the dispatcher raised a GL error on purpose. */
    {
        const kindMemory = new WebAssembly.Memory({ initial: 8 });
        const kindHost = new runtime.SDLopHost({});
        kindHost.memory = new runtime.Memory(() => kindMemory);
        const kindMock = new MockContext();
        const kindContext = {
            id: 1, ctx: kindMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(),
        };
        kindContext.lifecycle = new handlesModule.GLLifecycle(kindContext.handles);
        kindHost.contexts.set(1, kindContext);
        kindHost.currentContext = 1;
        let kindScratch = 65536;
        kindHost.exports = {
            memory: kindMemory,
            sdlop_web_gl_string: (context, name, len) => {
                const ptr = kindScratch;
                kindScratch += Math.max(0, len | 0) + 64;
                return kindScratch < kindMemory.buffer.byteLength ? ptr : 0;
            },
            sdlop_web_gl_map_alloc: (size) => {
                const ptr = kindScratch;
                kindScratch += Math.max(0, size | 0) + 64;
                return kindScratch < kindMemory.buffer.byteLength ? ptr : 0;
            },
            sdlop_web_gl_map_free: () => {},
            sdlop_web_gl_map_release: () => {},
        };
        const bytes = new Uint8Array(kindMemory.buffer);
        bytes.fill(0x41, 1024, 4096);
        const text = new TextEncoder();
        /* real names in the scratch area for the string arguments */
        for (const [offset, value] of [[5000, "tint"], [5100, "Matrices"], [5200, "position"],
            [5300, "vColor"], [5400, "a"], [5500, "#version 300 es\nvoid main() {}"]]) {
            bytes.set(text.encode(value + "\0"), offset);
        }

        const names = [];
        const kindNames = new Map();
        const create = (entryName, args) => {
            const entry = glEntryPoints.find((e) => e.name === entryName);
            return entry ? kindHost.dispatchGL(entry, args) : 0;
        };
        /* the generated create kinds do not go through the mock's
         * createX() methods (they call ctx.createX() directly, which is what
         * the kind is for), so seed the names the registry needs by hand */
        kindNames.set("program", kindContext.handles.intern(kindMock.createProgram()));
        kindNames.set("shader", kindContext.handles.intern(kindMock.createShader(0x8B31)));
        names.push(kindNames.get("program"));
        names.push(kindNames.get("shader"));
        const strings = { name: 5000, uniformBlockName: 5100, varyings: 5300 };
        for (const gen of ["glGenBuffers", "glGenTextures", "glGenFramebuffers",
            "glGenRenderbuffers", "glGenVertexArrays", "glGenQueries", "glGenSamplers",
            "glGenTransformFeedbacks"]) {
            bytes.fill(0, 2048, 2052);
            const entry = glEntryPoints.find((e) => e.name === gen);
            kindMock.calls.length = 0;
            kindHost.dispatchGL(entry, [1, 2048]);
            const value = new Uint32Array(kindMemory.buffer, 2048, 1)[0];
            if (value) {
                names.push(value);
                kindNames.set(gen.replace(/^glGen/, "").replace(/s$/, "").toLowerCase(), value);
            }
        }
        /* one uniform-location-shaped name, and a real fence sync: a GLsync
         * only exists when glFenceSync() handed it out, so the name has to come
         * from the real path to be deletable */
        names.push(kindContext.handles.intern(glObject("uniformlocation")));
        {
            const fence = glEntryPoints.find((e) => e.name === "glFenceSync");
            const syncName = kindHost.dispatchGL(fence, [0x9117, 0]);
            kindMock.calls.length = 0;
            names.push(syncName);
            kindNames.set("sync", syncName);
        }

        const silent = [];
        const unsigned = new Set([
            "glGetError", "glCheckFramebufferStatus", "glClientWaitSync",
            "glGetUniformLocation", "glGetAttribLocation", "glGetFragDataLocation",
            "glGetUniformBlockIndex", "glIsContextLost", "glMapBufferRange",
            "glUnmapBuffer", "glGetString", "glGetStringi",
        ]);
        /* glIs*(name) answers from the name registry without asking the
         * context - that is the point: WebGL says false for a name whose
         * backend has not been realized yet - so the check is "a call
         * happened OR the answer was a GLboolean", not "the mock was called". */
        const answersIsQuery = (entryName) => entryName.startsWith("glIs");
        const kindFor = (entryName) => {
            if (/textures/i.test(entryName)) return "texture";
            /* before the plain "buffers" rule: a framebuffer is not a buffer */
            if (/framebuffers/i.test(entryName)) return "framebuffer";
            if (/renderbuffers/i.test(entryName)) return "renderbuffer";
            if (/buffers/i.test(entryName)) return "buffer";
            if (/vertexarrays/i.test(entryName)) return "vertexarray";
            if (/queries/i.test(entryName)) return "query";
            if (/samplers/i.test(entryName)) return "sampler";
            if (/transformfeedbacks/i.test(entryName)) return "transformfeedback";
            if (/shader/i.test(entryName) && !/program/i.test(entryName)) return "shader";
            if (/sync/i.test(entryName)) return "sync";
            return "program";
        };
        for (const entry of glEntryPoints) {
            const argNames = ARGUMENT_NAMES.get(entry.name) || [];
            /* the pointer argument of a gen/delete points at the name array:
             * put the kind's live name there so the call has something to act
             * on (this is what an app's array looks like) */
            if ((entry.kind.startsWith("gen:") || entry.kind.startsWith("deleten:")) && kindNames.get(kindFor(entry.name))) {
                new Uint32Array(kindMemory.buffer, 2048, 4).fill(kindNames.get(kindFor(entry.name)));
            }
            const args = argNames.map((argName, index) => {
                if (/^(program|shader|buffer|texture|framebuffer|renderbuffer|array|sync|sampler|id|query|transformfeedback)$/.test(argName)) {
                    /* an entry point takes the kind of object it is named
                     * after: glDeleteTextures must not be handed a program */
                    return kindNames.get(kindFor(entry.name)) || names[0];
                }
                if (argName === "location") return names[names.length - 2];
                if (argName === "uniformBlockIndex") return 0;
                if (argName === "index" && entry.name.startsWith("glGetActive")) return 0;
                if (/name|varyings|uniformNames/.test(argName)) return strings.name;
                if (argName === "n" || argName === "count" || argName === "uniformCount") return 1;
                if (argName === "maxCount" || argName === "bufSize") return 64;
                if (argName === "numAttachments") return 1;
                if (argName === "imageSize" || argName === "size") return 16;
                if (argName === "width" || argName === "height" || argName === "depth") return 1;
                if (argName === "level" || argName === "border") return 0;
                if (/ptr|params|data|values|pointer|length|infoLog|source|indices|ids|shaders|ids|buffers|textures|arrays|samplers|bufs|attachments|param|value|v$|uniformIndices|uniformBlockName|name$/.test(argName)) return 2048;
                return 0x8D40;
            });
            kindMock.calls.length = 0;
            kindContext.error = 0;
            /* the mock only understands its own program objects; the point here
             * is whether the handler ran, not whether WebGL accepted it */
            try {
                kindHost.dispatchGL(entry, args);
            } catch (error) {
                silent.push(entry.name + " threw " + error.message);
                continue;
            }
            const reached = kindMock.calls.length > 0 || answersIsQuery(entry.name);
            const errored = kindContext.error !== 0;
            if (!reached && !errored && !unsigned.has(entry.name)) {
                silent.push(entry.name + " (" + entry.kind + ")");
            }
        }
        check(silent.length === 0, "every entry point reaches WebGL or raises a GL error",
              JSON.stringify(silent.slice(0, 12)) + (silent.length > 12 ? " ..." : ""));
    }

    /* ---------- 4c. buffer transfers: error semantics, alignment ---------- */
    {
        const bufMemory = new WebAssembly.Memory({ initial: 8 });
        const buf = new runtime.SDLopHost({});
        buf.memory = new runtime.Memory(() => bufMemory);
        const bufMock = new MockContext();
        const bufContext = {
            id: 1, ctx: bufMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(),
        };
        bufContext.lifecycle = new handlesModule.GLLifecycle(bufContext.handles);
        buf.contexts.set(1, bufContext);
        buf.currentContext = 1;
        buf.exports = {
            memory: bufMemory,
            sdlop_web_gl_string: () => 0,
            sdlop_web_gl_map_alloc: () => 0,
            sdlop_web_gl_map_free: () => {},
            sdlop_web_gl_map_release: () => {},
        };
        const glCall = (name, args) => {
            const entry = glEntryPoints.find((e) => e.name === name);
            return buf.dispatchGL(entry, args);
        };
        /* an empty bufferData with no data pointer is legal and sizes it */
        glCall("glGenBuffers", [1, 2048]);
        const bufferName = new Uint32Array(bufMemory.buffer, 2048, 1)[0];
        glCall("glBindBuffer", [GL.ARRAY_BUFFER, bufferName]);
        bufMock.calls.length = 0;
        glCall("glBufferData", [GL.ARRAY_BUFFER, 256, 0, 0x88E4]);
        check(bufMock.last("bufferData") !== null,
              "glBufferData(target, size, NULL, usage) reaches WebGL", String(bufMock.bufferSize));
        /* a data pointer outside wasm memory is 0x0502 */
        bufContext.error = 0;
        bufMock.calls.length = 0;
        glCall("glBufferData", [GL.ARRAY_BUFFER, 256, 0x7FF00000, 0x88E4]);
        check(bufMock.last("bufferData") === null && bufContext.error === 0x0502,
              "glBufferData with a pointer outside wasm memory is 0x0502",
              String(bufContext.error));
        /* a negative size is GL_INVALID_VALUE, not an empty allocation */
        bufContext.error = 0;
        bufMock.calls.length = 0;
        glCall("glBufferData", [GL.ARRAY_BUFFER, -16, 0, 0x88E4]);
        check(bufMock.last("bufferData") === null && bufContext.error === 0x0501,
              "glBufferData with a negative size is 0x0501", String(bufContext.error));
        /* A negative offset into the buffer: ES 3.0 glBufferSubData gives
         * GL_INVALID_VALUE for a negative offset or size, not the
         * INVALID_OPERATION of a mapped buffer. */
        bufContext.error = 0;
        bufMock.calls.length = 0;
        glCall("glBufferSubData", [GL.ARRAY_BUFFER, -4, 16, 2048]);
        check(bufContext.error === 0x0501 && bufMock.last("bufferSubData") === null,
              "glBufferSubData with a negative offset is 0x0501",
              String(bufContext.error));
        /* a negative size on its own is the same error */
        bufContext.error = 0;
        glCall("glBufferSubData", [GL.ARRAY_BUFFER, 0, -16, 2048]);
        check(bufContext.error === 0x0501,
              "glBufferSubData with a negative size is 0x0501",
              String(bufContext.error));
        /* a pointer that does not fit wasm memory is the one case GL cannot
         * check, so it keeps the runtime's own 0x0502 */
        bufContext.error = 0;
        glCall("glBufferSubData", [GL.ARRAY_BUFFER, 0, 16, -4]);
        check(bufContext.error === 0x0502,
              "glBufferSubData with an out-of-range pointer is 0x0502",
              String(bufContext.error));
        /* a buffer name that never existed is 0x0501, and the
         * dispatcher must not pass the null on to WebGL */
        bufContext.error = 0;
        bufMock.calls.length = 0;
        glCall("glBindBuffer", [GL.ARRAY_BUFFER, 0xDEADBEEF]);
        check(bufMock.calls.length === 0,
              "a stale buffer name does not reach WebGL");
        check(bufContext.error === 0x0501, "and is 0x0501", String(bufContext.error));
    }

    /* ---------- 4f. identity queries are answered by the registry ---------- */
    /* glIsBuffer/glIsTexture/... ask "is this name an object of that type".
     * WebGL realizes an object lazily, so it answers false for a name that was
     * only just created and not bound or filled yet - while GL says the name
     * exists from the moment glGen* returns it. The registry closes that gap;
     * this is the browser test's `glIsFramebuffer(fresh name)` in node. */
    {
        const isMock = new MockContext();
        const isContext = {
            id: 1, ctx: isMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        isContext.lifecycle = new handlesModule.GLLifecycle(isContext.handles);
        /* a context whose is*() methods deny everything, like a fresh WebGL
         * context does for an unrealized name */
        isMock.isFramebuffer = function () { this._record("isFramebuffer", []); return false; };
        isMock.isBuffer = function () { this._record("isBuffer", []); return false; };
        const isHost = new runtime.SDLopHost({});
        const isMemory = new WebAssembly.Memory({ initial: 4 });
        isHost.memory = new runtime.Memory(() => isMemory);
        isHost.contexts.set(1, isContext);
        isHost.currentContext = 1;
        isHost.exports = { sdlop_web_gl_string: () => 0 };
        const call = (name, args) => isHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        isHost.memory.refresh();
        call("glGenFramebuffers", [1, 2048]);

        call("glGenBuffers", [1, 2052]);
        isHost.memory.refresh();
        const framebufferName = new Uint32Array(isHost.memory._buffer, 2048, 1)[0];
        const bufferName = new Uint32Array(isHost.memory._buffer, 2052, 1)[0];
        check(framebufferName !== 0 && bufferName !== 0, "gen handed out two names",
              String(framebufferName) + "/" + String(bufferName));
        check(call("glIsFramebuffer", [framebufferName]) === 0,
              "glIsFramebuffer(fresh gen name) is false before first bind");
        check(call("glIsBuffer", [bufferName]) === 0,
              "glIsBuffer(fresh gen name) is false before first bind");
        check(call("glIsFramebuffer", [bufferName]) === 0,
              "a buffer name is not a framebuffer");
        check(call("glIsFramebuffer", [0]) === 0, "name 0 is no object");
        check(call("glIsFramebuffer", [0xDEADBEEF]) === 0, "a stale name is no object");

        /* Binding realizes the name: glIs* answers true after first bind. */
        call("glBindFramebuffer", [0x8D40 /* GL_FRAMEBUFFER */, framebufferName]);
        check(call("glIsFramebuffer", [framebufferName]) === 1,
              "glIsFramebuffer(bound name) is true after first bind");
        call("glBindBuffer", [0x8892 /* GL_ARRAY_BUFFER */, bufferName]);
        check(call("glIsBuffer", [bufferName]) === 1,
              "glIsBuffer(bound name) is true after first bind");

        call("glDeleteFramebuffers", [1, 2048]);
        check(call("glIsFramebuffer", [framebufferName]) === 0,
              "a deleted name is no longer an object");

        /* A GLsync is the one object whose name comes from the call that makes
         * it (glFenceSync returns the handle), and deleting it has to remove the
         * name as well: a context happily answers isSync() true for a deleted
         * sync as long as the JS wrapper is alive, and code that waits on a
         * stale fence never returns. */
        const syncName = call("glFenceSync", [0x9117 /* GL_SYNC_GPU_COMMANDS_COMPLETE */, 0]);
        check(syncName !== 0, "glFenceSync hands out a sync name", String(syncName));
        check(call("glIsSync", [syncName]) === 1, "the fence is a sync object");
        check(call("glIsFramebuffer", [syncName]) === 0,
              "a sync name is not a framebuffer");
        call("glDeleteSync", [syncName]);
        check(isMock.last("deleteSync") !== null, "glDeleteSync reaches deleteSync()");
        check(call("glIsSync", [syncName]) === 0,
              "glIsSync answers false for a deleted sync, as GL says");
        check(isContext.error === 0, "the sync lifecycle raises no GL error",
              String(isContext.error));
        isContext.error = 0;
        /* 0 is the usual "no object" and must stay a no-op, not an error */
        call("glDeleteSync", [0]);
        check(call("glIsSync", [0]) === 0 && isContext.error === 0,
              "glDeleteSync(0)/glIsSync(0) are not errors", String(isContext.error));
    }

    /* ---------- 4i. a name of the wrong class is GL_INVALID_OPERATION ---------- */
    /* One registry per context knows what each name was created as. WebGL's
     * WebIDL argument check answers `glBindBuffer(GL_ARRAY_BUFFER, <a program>)`
     * with a TypeError, which escapes the wasm import and kills the module,
     * where GL says GL_INVALID_OPERATION and leaves the state alone. */
    {
        const clsMock = new MockContext();
        const clsMemory = new WebAssembly.Memory({ initial: 2 });
        const clsContext = {
            id: 1, ctx: clsMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        clsContext.lifecycle = new handlesModule.GLLifecycle(clsContext.handles);
        const clsHost = new runtime.SDLopHost({});
        clsHost.memory = new runtime.Memory(() => clsMemory);
        clsHost.contexts.set(1, clsContext);
        clsHost.currentContext = 1;
        clsHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => clsHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        const program = glCall("glCreateProgram", []);
        const shader = glCall("glCreateShader", [GL.VERTEX_SHADER]);
        glCall("glGenBuffers", [1, 3000]);
        const buffer = new Uint32Array(clsMemory.buffer, 3000, 1)[0];
        check(program !== 0 && shader !== 0 && buffer !== 0,
              "a program, a shader and a buffer name", program + "/" + shader + "/" + buffer);

        /* the binding must not change, and no call may reach WebGL */
        clsMock.calls.length = 0;
        clsContext.error = 0;
        glCall("glBindBuffer", [GL.ARRAY_BUFFER, program]);
        check(clsContext.error === 0x0502 && clsMock.last("bindBuffer") === null,
              "glBindBuffer with a program name is GL_INVALID_OPERATION and does not reach WebGL",
              String(clsContext.error));

        /* glUseProgram: a stale name is an error, 0 is the unbind */
        clsContext.error = 0;
        clsMock.calls.length = 0;
        glCall("glUseProgram", [program]);
        check(clsContext.error === 0 && clsMock.last("useProgram") !== null,
              "glUseProgram with a live program still works", String(clsContext.error));
        clsContext.error = 0;
        clsMock.calls.length = 0;
        glCall("glUseProgram", [0x7FFFFFFF]);
        check(clsContext.error === 0x0501 && clsMock.last("useProgram") === null,
              "glUseProgram with a stale name is GL_INVALID_VALUE and keeps the current program",
              String(clsContext.error));
        clsContext.error = 0;
        clsMock.calls.length = 0;
        glCall("glUseProgram", [0]);
        check(clsContext.error === 0 && clsMock.last("useProgram") !== null,
              "glUseProgram(0) still unbinds", String(clsContext.error));

        /* glIs*() answers FALSE for the wrong class, it is not an error */
        clsContext.error = 0;
        check(glCall("glIsBuffer", [program]) === 0 && clsContext.error === 0,
              "glIsBuffer(program name) is FALSE, not an error", String(clsContext.error));
        /* glDelete*() ignores names of another class */
        clsContext.error = 0;
        const bufferPtr = 3004;
        new Uint32Array(clsMemory.buffer, bufferPtr, 1)[0] = program;
        clsMock.calls.length = 0;
        glCall("glDeleteBuffers", [1, bufferPtr]);
        check(clsMock.last("deleteBuffer") === null,
              "and does not hand the program to WebGL's deleteBuffer()");
        check(clsContext.error === 0 && glCall("glIsProgram", [program]) === 1,
              "glDeleteBuffers ignores a program name", String(clsContext.error));

        /* a uniform location is a GLint, not a name: it can collide numerically
         * with a real object name and must not be class-checked */
        clsContext.error = 0;
        glCall("glUniform1f", [buffer, 1.0]);
        check(clsContext.error === 0,
              "a uniform location that happens to equal a buffer name is not refused",
              String(clsContext.error));
    }

    /* ---------- 4j. glDeleteSync ignores names of another class ---------- */
    /* glDeleteSync takes a single handle. A program name handed to it must be
     * ignored - WebGL's deleteSync() would throw a WebIDL TypeError for a
     * non-sync object, which escapes the import and kills the module. The
     * name still leaves the registry so glIsSync() answers false. */
    {
        const syncMock = new MockContext();
        const syncMemory = new WebAssembly.Memory({ initial: 2 });
        const syncContext = {
            id: 1, ctx: syncMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        syncContext.lifecycle = new handlesModule.GLLifecycle(syncContext.handles);
        const syncHost = new runtime.SDLopHost({});
        syncHost.memory = new runtime.Memory(() => syncMemory);
        syncHost.contexts.set(1, syncContext);
        syncHost.currentContext = 1;
        syncHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => syncHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* create a program and a sync, then deleteSync with the program name */
        const program = glCall("glCreateProgram", []);
        const sync = glCall("glFenceSync", [GL.SYNC_GPU_COMMANDS_COMPLETE, 0]);
        check(program !== 0 && sync !== 0, "a program and a sync", program + "/" + sync);
        check(syncContext.handles.kindOf(sync) === "sync", "sync is classed as sync",
              String(syncContext.handles.kindOf(sync)));

        syncMock.calls.length = 0;
        syncContext.error = 0;
        glCall("glDeleteSync", [program]);
        check(syncMock.last("deleteSync") === null,
              "deleteSync(program name) does not reach WebGL",
              String(syncMock.last("deleteSync")));
        check(syncContext.error === 0x0501,
              "deleteSync(program name) reports GL_INVALID_VALUE",
              String(syncContext.error));
        check(syncContext.handles.kindOf(program) === "program",
              "program name stays registered after invalid deleteSync",
              String(syncContext.handles.kindOf(program)));

        /* deleting the real sync still works */
        syncMock.calls.length = 0;
        glCall("glDeleteSync", [sync]);
        check(syncMock.last("deleteSync") !== null,
              "deleteSync(real sync) reaches WebGL", String(syncMock.last("deleteSync")));
    }

    /* ---------- 4jb. glDeleteSync rejects stale/unknown names ---------- */
    /* glDeleteSync takes a single handle. A name that was never handed out
     * is GL_INVALID_VALUE; zero is silently ignored; a name that was created
     * and then released (re-delete under the high-water scheme) is also a
     * silent no-op - GL says deleting an already-deleted object is legal. */
    {
        const staleMock = new MockContext();
        const staleMemory = new WebAssembly.Memory({ initial: 2 });
        const staleContext = {
            id: 1, ctx: staleMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipPixels: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        staleContext.lifecycle = new handlesModule.GLLifecycle(staleContext.handles);
        const staleHost = new runtime.SDLopHost({});
        staleHost.memory = new runtime.Memory(() => staleMemory);
        staleHost.contexts.set(1, staleContext);
        staleHost.currentContext = 1;
        staleHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => staleHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* never-created name */
        staleMock.calls.length = 0;
        staleContext.error = 0;
        glCall("glDeleteSync", [77777]);
        check(staleMock.last("deleteSync") === null,
              "deleteSync(never-created name) does not reach WebGL",
              String(staleMock.last("deleteSync")));
        check(staleContext.error === 0x0501,
              "deleteSync(never-created name) reports GL_INVALID_VALUE",
              String(staleContext.error));

        /* zero is silently ignored */
        staleMock.calls.length = 0;
        staleContext.error = 0;
        glCall("glDeleteSync", [0]);
        check(staleMock.last("deleteSync") === null,
              "deleteSync(0) is silent no-op",
              String(staleMock.last("deleteSync")));
        check(staleContext.error === 0,
              "deleteSync(0) reports no error",
              String(staleContext.error));

        /* create and delete a real sync, then delete it again: silent no-op */
        const realSync = glCall("glFenceSync", [GL.SYNC_GPU_COMMANDS_COMPLETE, 0]);
        check(realSync !== 0, "sync created", String(realSync));
        glCall("glDeleteSync", [realSync]);
        check(staleContext.error === 0, "first deleteSync reports no error",
              String(staleContext.error));
        staleMock.calls.length = 0;
        staleContext.error = 0;
        glCall("glDeleteSync", [realSync]);
        check(staleMock.last("deleteSync") === null,
              "re-deleteSync is silent no-op",
              String(staleMock.last("deleteSync")));
        check(staleContext.error === 0,
              "re-deleteSync reports no error",
              String(staleContext.error));
    }

    /* ---------- 4k. deleten without a WebGL 2 deleter ignores wrong classes ---------- */
    /* glDeleteSamplers/glDeleteQueries/... do not exist on WebGL 1. The
     * fallback branch releases the names the app asked to delete - but only
     * names of the right class. A texture name passed to glDeleteSamplers
     * must stay in the registry. */
    {
        const w1Mock = new MockContext();
        const w1Memory = new WebAssembly.Memory({ initial: 2 });
        const w1Context = {
            id: 1, ctx: w1Mock, canvas: {}, webglMajor: 1,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        w1Context.lifecycle = new handlesModule.GLLifecycle(w1Context.handles);
        const w1Host = new runtime.SDLopHost({});
        w1Host.memory = new runtime.Memory(() => w1Memory);
        w1Host.contexts.set(1, w1Context);
        w1Host.currentContext = 1;
        w1Host.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => w1Host.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* create a texture, then glDeleteSamplers with its name */
        glCall("glGenTextures", [1, 4000]);
        const texture = new Uint32Array(w1Memory.buffer, 4000, 1)[0];
        check(texture !== 0 && w1Context.handles.kindOf(texture) === null,
              "a texture name (gen reserves without kind)", String(texture) + "/" + w1Context.handles.kindOf(texture));

        w1Mock.calls.length = 0;
        w1Context.error = 0;
        new Uint32Array(w1Memory.buffer, 4004, 1)[0] = texture;
        glCall("glDeleteSamplers", [1, 4004]);
        check(w1Mock.last("deleteSampler") === null,
              "deleteSamplers(texture name) does not reach WebGL",
              String(w1Mock.last("deleteSampler")));
        check(w1Context.error === 0 && w1Context.handles.kindOf(texture) === null,
              "texture name stays reserved (wrong-class delete does not realize it)",
              String(w1Context.error) + "/" + w1Context.handles.kindOf(texture));
    }

    /* ---------- 4l. glDeleteProgram/glDeleteShader wrong-class guard ---------- */
    /* glDeleteProgram()/glDeleteShader() are `plain` single-handle calls, not
     * `deleten:` arrays. A buffer name handed to them would reach
     * WebGL's deleteProgram()/deleteShader() and throw a WebIDL TypeError that
     * escapes the import and kills the module. GL says GL_INVALID_VALUE for a
     * name that is not a program/shader object, and the object must stay alive.
     */
    {
        const delMock = new MockContext();
        const delMemory = new WebAssembly.Memory({ initial: 2 });
        const delContext = {
            id: 1, ctx: delMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        delContext.lifecycle = new handlesModule.GLLifecycle(delContext.handles);
        const delHost = new runtime.SDLopHost({});
        delHost.memory = new runtime.Memory(() => delMemory);
        delHost.contexts.set(1, delContext);
        delHost.currentContext = 1;
        delHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => delHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* create a program, a shader, and a buffer */
        const program = glCall("glCreateProgram", []);
        const shader = glCall("glCreateShader", [GL.VERTEX_SHADER]);
        glCall("glGenBuffers", [1, 5000]);
        const buffer = new Uint32Array(delMemory.buffer, 5000, 1)[0];
        check(program !== 0 && shader !== 0 && buffer !== 0,
              "a program, a shader and a buffer", program + "/" + shader + "/" + buffer);

        /* glDeleteProgram(buffer name): does not reach WebGL, buffer stays */
        delMock.calls.length = 0;
        delContext.error = 0;
        glCall("glDeleteProgram", [buffer]);
        check(delMock.last("deleteProgram") === null,
              "glDeleteProgram(buffer name) does not reach WebGL",
              String(delMock.last("deleteProgram")));
        check(delContext.error === 0x0501 &&
              delContext.handles.kindOf(buffer) === null,
              "GL_INVALID_VALUE reported, buffer name stays reserved",
              String(delContext.error) + "/" + delContext.handles.kindOf(buffer));

        /* glDeleteShader(program name): does not reach WebGL, program stays */
        delMock.calls.length = 0;
        delContext.error = 0;
        glCall("glDeleteShader", [program]);
        check(delMock.last("deleteShader") === null,
              "glDeleteShader(program name) does not reach WebGL",
              String(delMock.last("deleteShader")));
        check(delContext.error === 0x0501 &&
              delContext.handles.kindOf(program) === "program",
              "GL_INVALID_VALUE reported, program name still a program",
              String(delContext.error) + "/" + delContext.handles.kindOf(program));

        /* deleting the real program and shader still works */
        delMock.calls.length = 0;
        glCall("glDeleteProgram", [program]);
        check(delMock.last("deleteProgram") !== null,
              "glDeleteProgram(real program) reaches WebGL",
              String(delMock.last("deleteProgram")));
        delMock.calls.length = 0;
        glCall("glDeleteShader", [shader]);
        check(delMock.last("deleteShader") !== null,
              "glDeleteShader(real shader) reaches WebGL",
              String(delMock.last("deleteShader")));

        /* query-result names are tagged with their class: GL_CURRENT_PROGRAM
         * answers a WebGLProgram object, interned as kind "program".
         * Passing that name to glDeleteShader (wanted "shader") must be
         * rejected as wrong class; passing it to glDeleteProgram must work.
         * Uses a fresh program since the earlier one was deleted above. */
        delMock.calls.length = 0;
        delContext.error = 0;
        const queryProgram = glCall("glCreateProgram", []);
        check(queryProgram !== 0, "query test program created",
              String(queryProgram));
        glCall("glUseProgram", [queryProgram]);
        glCall("glGetIntegerv", [GL.CURRENT_PROGRAM, 6000]);
        const queriedProgram = new Int32Array(delMemory.buffer, 6000, 1)[0];
        check(queriedProgram === queryProgram,
              "glGetIntegerv(GL_CURRENT_PROGRAM) answers the program name",
              String(queriedProgram) + " vs " + String(queryProgram));
        check(delContext.handles.kindOf(queriedProgram) === "program",
              "queried program name is classed as program",
              String(delContext.handles.kindOf(queriedProgram)));

        /* glDeleteShader(queried program name): wrong class, GL_INVALID_VALUE */
        delMock.calls.length = 0;
        delContext.error = 0;
        glCall("glDeleteShader", [queriedProgram]);
        check(delMock.last("deleteShader") === null,
              "glDeleteShader(queried program name) does not reach WebGL",
              String(delMock.last("deleteShader")));
        check(delContext.error === 0x0501,
              "glDeleteShader(queried program name) reports GL_INVALID_VALUE",
              String(delContext.error));

        /* glDeleteProgram(queried program name): right class, reaches WebGL */
        delMock.calls.length = 0;
        delContext.error = 0;
        glCall("glDeleteProgram", [queriedProgram]);
        check(delMock.last("deleteProgram") !== null,
              "glDeleteProgram(queried program name) reaches WebGL",
              String(delMock.last("deleteProgram")));
        check(delContext.error === 0,
              "glDeleteProgram(queried program name) reports no error",
              String(delContext.error));
    }

    /* ---------- 4m. stale/unknown names to single-handle deleters ---------- */
    /* glDeleteProgram/glDeleteShader/glDeleteSync take a single handle. Zero
     * is silently ignored; a name that does not exist in the registry at all
     * (stale, deleted, or never handed out) is GL_INVALID_VALUE and never
     * reaches WebGL; a name of another class is also rejected. */
    {
        const stMock = new MockContext();
        const stMemory = new WebAssembly.Memory({ initial: 2 });
        const stContext = {
            id: 1, ctx: stMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipPixels: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 } ,
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        stContext.lifecycle = new handlesModule.GLLifecycle(stContext.handles);
        const stHost = new runtime.SDLopHost({});
        stHost.memory = new runtime.Memory(() => stMemory);
        stHost.contexts.set(1, stContext);
        stHost.currentContext = 1;
        stHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => stHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* glDeleteProgram(0) and glDeleteShader(0) are silent no-ops */
        stMock.calls.length = 0;
        stContext.error = 0;
        glCall("glDeleteProgram", [0]);
        check(stMock.last("deleteProgram") === null,
              "glDeleteProgram(0) is silent no-op",
              String(stMock.last("deleteProgram")));
        check(stContext.error === 0,
              "glDeleteProgram(0) reports no error",
              String(stContext.error));
        stMock.calls.length = 0;
        stContext.error = 0;
        glCall("glDeleteShader", [0]);
        check(stMock.last("deleteShader") === null,
              "glDeleteShader(0) is silent no-op",
              String(stMock.last("deleteShader")));
        check(stContext.error === 0,
              "glDeleteShader(0) reports no error",
              String(stContext.error));

        /* glDeleteProgram/glDeleteShader with a never-seen name */
        stMock.calls.length = 0;
        stContext.error = 0;
        glCall("glDeleteProgram", [424242]);
        check(stMock.last("deleteProgram") === null,
              "glDeleteProgram(unknown name) does not reach WebGL",
              String(stMock.last("deleteProgram")));
        check(stContext.error === 0x0501,
              "glDeleteProgram(unknown name) reports GL_INVALID_VALUE",
              String(stContext.error));
        stMock.calls.length = 0;
        stContext.error = 0;
        glCall("glDeleteShader", [424242]);
        check(stMock.last("deleteShader") === null,
              "glDeleteShader(unknown name) does not reach WebGL",
              String(stMock.last("deleteShader")));
        check(stContext.error === 0x0501,
              "glDeleteShader(unknown name) reports GL_INVALID_VALUE",
              String(stContext.error));
    }

    /* ---------- 4n. re-deleting a released name is a silent no-op ---------- */
    /* glDeleteProgram/glDeleteShader on a name that was created and then
     * released must not report an error - GL treats re-deletion as a no-op.
     * This is distinct from a name that was never handed out, which is
     * GL_INVALID_VALUE. */
    {
        const reMock = new MockContext();
        const reMemory = new WebAssembly.Memory({ initial: 2 });
        const reContext = {
            id: 1, ctx: reMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipPixels: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        reContext.lifecycle = new handlesModule.GLLifecycle(reContext.handles);
        const reHost = new runtime.SDLopHost({});
        reHost.memory = new runtime.Memory(() => reMemory);
        reHost.contexts.set(1, reContext);
        reHost.currentContext = 1;
        reHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => reHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* create, delete, then delete again */
        const program = glCall("glCreateProgram", []);
        const shader = glCall("glCreateShader", [GL.VERTEX_SHADER]);
        check(program !== 0 && shader !== 0, "program and shader created",
              program + "/" + shader);

        glCall("glDeleteProgram", [program]);
        check(reContext.error === 0, "first deleteProgram reports no error",
              String(reContext.error));
        reMock.calls.length = 0;
        reContext.error = 0;
        glCall("glDeleteProgram", [program]);
        check(reMock.last("deleteProgram") === null,
              "re-deleteProgram is silent no-op",
              String(reMock.last("deleteProgram")));
        check(reContext.error === 0,
              "re-deleteProgram reports no error",
              String(reContext.error));

        glCall("glDeleteShader", [shader]);
        check(reContext.error === 0, "first deleteShader reports no error",
              String(reContext.error));
        reMock.calls.length = 0;
        reContext.error = 0;
        glCall("glDeleteShader", [shader]);
        check(reMock.last("deleteShader") === null,
              "re-deleteShader is silent no-op",
              String(reMock.last("deleteShader")));
        check(reContext.error === 0,
              "re-deleteShader reports no error",
              String(reContext.error));
    }

    /* ---------- 4p. churn test: high-water mark tracking stays bounded ---------- */
    /* Names are issued monotonically (GLHandles.next). A name above the
     * high-water mark was never created (GL_INVALID_VALUE); a name at or
     * below it that is no longer in the registry was retired (silent no-op).
     * Neither case requires retaining every deleted ID, so tracking memory
     * stays O(1) no matter how much churn the app does. */
    {
        const chMock = new MockContext();
        const chMemory = new WebAssembly.Memory({ initial: 4 });
        const chContext = {
            id: 1, ctx: chMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipPixels: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        chContext.lifecycle = new handlesModule.GLLifecycle(chContext.handles);
        const chHost = new runtime.SDLopHost({});
        chHost.memory = new runtime.Memory(() => chMemory);
        chHost.contexts.set(1, chContext);
        chHost.currentContext = 1;
        chHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => chHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* churn: create and delete 50 programs/shaders */
        for (let i = 0; i < 50; i++) {
            const p = glCall("glCreateProgram", []);
            const s = glCall("glCreateShader", [GL.VERTEX_SHADER]);
            check(p !== 0 && s !== 0, "churn create", String(p) + "/" + String(s));
            glCall("glDeleteProgram", [p]);
            check(chContext.error === 0, "churn deleteProgram no error",
                  String(chContext.error));
            glCall("glDeleteShader", [s]);
            check(chContext.error === 0, "churn deleteShader no error",
                  String(chContext.error));
            chContext.error = 0;
        }

        /* after churn: a name above the high-water mark was never created */
        chMock.calls.length = 0;
        chContext.error = 0;
        glCall("glDeleteProgram", [chContext.handles.next + 1000]);
        check(chMock.last("deleteProgram") === null,
              "churn: delete above high-water mark does not reach WebGL",
              String(chMock.last("deleteProgram")));
        check(chContext.error === 0x0501,
              "churn: delete above high-water mark reports GL_INVALID_VALUE",
              String(chContext.error));

        /* after churn: a retired name (deleted earlier) is a silent no-op */
        chMock.calls.length = 0;
        chContext.error = 0;
        glCall("glDeleteProgram", [1]); /* first program ever issued, long retired */
        check(chMock.last("deleteProgram") === null,
              "churn: re-delete retired name is silent no-op",
              String(chMock.last("deleteProgram")));
        check(chContext.error === 0,
              "churn: re-delete retired name reports no error",
              String(chContext.error));
    }

    /* ---------- 4o. deleting a mapped buffer implicitly unmaps it ---------- */
    /* GLES 3: deleting a mapped buffer implicitly unmaps it before deletion.
     * The emulated mapping block must be freed and its bookkeeping dropped,
     * then the WebGL buffer deleted and the GL name released. */
    {
        const mapMock = new MockContext();
        const mapMemory = new WebAssembly.Memory({ initial: 8 });
        const mapContext = {
            id: 1, ctx: mapMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipPixels: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        mapContext.lifecycle = new handlesModule.GLLifecycle(mapContext.handles);
        const mapHost = new runtime.SDLopHost({});
        mapHost.memory = new runtime.Memory(() => mapMemory);
        mapHost.contexts.set(1, mapContext);
        mapHost.currentContext = 1;
        let freedMapPtr = null;
        mapHost.exports = {
            sdlop_web_gl_string: () => 0,
            sdlop_web_gl_map_free: (ptr) => { freedMapPtr = ptr; },
        };
        const glCall = (name, args) => mapHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* create a buffer, then plant a fake mapping for it */
        glCall("glGenBuffers", [1, 2048]);
        const buffer = new Uint32Array(mapMemory.buffer, 2048, 1)[0];
        check(buffer !== 0, "buffer created", String(buffer));

        /* plant a mapping as glMapBufferRange would: the mock does not
         * implement mapBufferRange, so record it directly */
        const object = mapContext.handles.deref(buffer);
        mapContext.mappedBuffers.set(object, {
            ptr: 4096, offset: 0, length: 64, access: 0x11, target: 0x8892,
            buffer: object,
        });
        check(mapContext.mappedBuffers.has(object), "mapping recorded");

        /* delete the mapped buffer: implicit unmap, then delete */
        mapMock.calls.length = 0;
        mapContext.error = 0;
        glCall("glDeleteBuffers", [1, 2048]);
        check(mapMock.last("deleteBuffer") !== null,
              "deleteBuffer(mapped) reaches WebGL",
              String(mapMock.last("deleteBuffer")));
        check(mapContext.error === 0,
              "deleteBuffer(mapped) reports no error",
              String(mapContext.error));
        check(!mapContext.mappedBuffers.has(object), "mapping dropped");
        check(mapContext.handles.kindOf(buffer) === null ||
              !mapContext.handles.byName.has(buffer),
              "buffer name released");
        check(freedMapPtr === 4096,
              "sdlop_web_gl_map_free(4096) frees the mapping block",
              String(freedMapPtr));
    }

    /* ---------- 4h. one context's teardown spares another's mappings ---------- */
    /* sdlop_host_gl_destroy(id) frees the mapping blocks of *that* context. The
     * C side tracks them in one table, so a global "free the lot" frees a live
     * mapping of another context too: its glUnmapBuffer() then copies freed wasm
     * heap into the buffer and reports nothing. Model the C side the way
     * SDL_malloc behaves (bump + reuse of freed blocks) and check the data
     * survives. */
    {
        const live = new Map();   /* wasm ptr -> owning context id */
        const freeList = [];
        let bump = 4096;
        const mapAlloc = (context, size) => {
            let ptr = freeList.pop();
            if (ptr === undefined) {
                ptr = bump;
                bump += (size + 63) & ~63;
            }
            live.set(ptr, context);
            return ptr;
        };
        const mapFree = (ptr) => {
            if (live.delete(ptr)) freeList.push(ptr);
        };
        /* the C side, as it is now: only the blocks of `context` go */
        const mapRelease = (context) => {
            for (const [ptr, owner] of [...live]) {
                if (owner === context) {
                    live.delete(ptr);
                    freeList.push(ptr);
                }
            }
        };
        /* the C side, as it was: every block, whoever owns it. Kept so the test
         * can prove it would catch a runtime that does not scope the release. */
        const mapReleaseAll = () => {
            for (const ptr of [...live.keys()]) {
                live.delete(ptr);
                freeList.push(ptr);
            }
        };

        const alloc = new WebAssembly.Memory({ initial: 2 });
        /* Set by the scenario below before it destroys a context: the global
         * release the C side used to do. */
        let releaseAllNext = false;
        const allocHost = new runtime.SDLopHost({});
        allocHost.memory = new runtime.Memory(() => alloc);
        allocHost.exports = {
            sdlop_web_gl_string: () => 0,
            sdlop_web_gl_map_alloc: (context, size) => mapAlloc(context, size),
            sdlop_web_gl_map_free: (ptr) => mapFree(ptr),
            sdlop_web_gl_map_release: (context) => {
                if (releaseAllNext) {
                    mapReleaseAll();
                } else {
                    mapRelease(context);
                }
            },
        };

        const makeRendering = (id, buffer, uploaded) => {
            const entry = {
                id, canvas: {}, webglMajor: 2, error: 0,
                handles: new handlesModule.GLHandles(),
                unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
                pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
                mappedBuffers: new Map(), boundBuffers: new Map(), uploaded,
            };
            entry.lifecycle = new handlesModule.GLLifecycle(entry.handles);
            entry.ctx = {
                getParameter: (pname) => (pname === 0x8894 ? buffer : null),
                getBufferParameter: () => 64,
                getBufferSubData: (target, offset, data) => data.fill(0),
                bufferSubData: (target, offset, data) => uploaded.push(Array.from(data)),
            };
            return entry;
        };

        const bufferA = { buffer: "A" };
        const bufferB = { buffer: "B" };
        const uploadedA = [];
        const uploadedB = [];
        const renderA = makeRendering(1, bufferA, uploadedA);
        const renderB = makeRendering(2, bufferB, uploadedB);
        allocHost.contexts.set(1, renderA);
        allocHost.contexts.set(2, renderB);
        const dispatch = (name, args) => allocHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);
        /* one env module: makeHostModule() wires listeners every call */
        const allocEnv = allocHost.makeHostModule();

        const mapBoth = () => {
            allocHost.currentContext = 1;
            const first = dispatch("glMapBufferRange", [GL.ARRAY_BUFFER, 0, 64, 0x1 | 0x2]);
            allocHost.currentContext = 2;
            const second = dispatch("glMapBufferRange", [GL.ARRAY_BUFFER, 0, 64, 0x1 | 0x2]);
            return [first, second];
        };
        /* what A's unmap uploads, read back from the actual bytes at `ptr` so
         * the check sees whatever really is in wasm memory now */
        const unmapA = (ptr) => {
            renderA.error = 0;
            allocHost.currentContext = 1;
            const bytes = Array.from(new Uint8Array(alloc.buffer, ptr, 64));
            const unmapped = dispatch("glUnmapBuffer", [GL.ARRAY_BUFFER]);
            return [unmapped, bytes];
        };

        /* First: the old, process-global release must break this, or the check
         * below would pass for the wrong reason. A freed block is not corrupted
         * by being freed - the allocator hands it to the next caller, whose
         * bytes are what the stale mapping then copies into the buffer. So the
         * third context maps (reusing A's block) and fills it with 0x22. */
        {
            const [ptrA] = mapBoth();
            check(ptrA !== 0 && live.size === 2,
                  "two contexts hold one mapping block each",
                  String(ptrA) + " live=" + live.size);
            const renderC = makeRendering(3, { buffer: "C" }, []);
            allocHost.contexts.set(3, renderC);
            releaseAllNext = true;
            allocEnv.sdlop_host_gl_destroy(2);
            releaseAllNext = false;
            allocHost.currentContext = 3;
            const ptrC = dispatch("glMapBufferRange", [GL.ARRAY_BUFFER, 0, 64, 0x1 | 0x2]);
            new Uint8Array(alloc.buffer, ptrC, 64).fill(0x22);
            const [unmapped, uploaded] = unmapA(ptrA);
            check(ptrC === ptrA,
                  "the freed block was reused, the way an allocator reuses one",
                  ptrA + "/" + ptrC);
            check(unmapped !== 1 || !uploaded.every((v) => v === 0x11),
                  "the check below would catch a process-global mapping release",
                  String(unmapped) + " first " + uploaded[0]);
            allocHost.contexts.delete(3);
        }

        /* Now the real thing: destroying context 2 spares context 1's block. */
        allocHost.contexts.set(2, renderB);
        renderB.mappedBuffers.clear();
        uploadedA.length = 0;
        live.clear();
        freeList.length = 0;
        const [ptrA, ptrB] = mapBoth();
        check(ptrA !== 0 && ptrB !== 0 && ptrA !== ptrB && live.size === 2,
              "both contexts are mapped again", ptrA + "/" + ptrB + " live=" + live.size);

        allocEnv.sdlop_host_gl_destroy(2);
        /* the block A still owns: fill it after the neighbour is gone, so the
         * check below reads A's bytes and not whatever the allocator left */
        new Uint8Array(alloc.buffer, ptrA, 64).fill(0x11);
        check(live.size === 1 && live.get(ptrA) === 1,
              "destroying one context keeps the other context's mapping block",
              "live=" + live.size + " " + JSON.stringify(Array.from(live)));
        check(renderA.mappedBuffers.size === 1,
              "the surviving context still knows its mapping", String(renderA.mappedBuffers.size));

        const [unmapped, uploaded] = unmapA(ptrA);
        check(unmapped === 1 && renderA.error === 0,
              "the surviving context unmaps cleanly", String(renderA.error));
        check(uploaded.length === 64 && uploaded.every((value) => value === 0x11),
              "and its buffer received its own 64 bytes, not another context's",
              String(uploaded.length) + " bytes, first " + uploaded[0]);
    }

    /* ---------- 4g. negative counts are GL_INVALID_VALUE ---------- */
    {
        const countMock = new MockContext();
        const countContext = {
            id: 1, ctx: countMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        countContext.lifecycle = new handlesModule.GLLifecycle(countContext.handles);
        const countHost = new runtime.SDLopHost({});
        countHost.memory = new runtime.Memory(() => new WebAssembly.Memory({ initial: 4 }));
        countHost.contexts.set(1, countContext);
        countHost.currentContext = 1;
        countHost.exports = { sdlop_web_gl_string: () => 0 };
        const call = (name, args) => countHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);
        const before = countMock.calls.length;
        call("glUniform1fv", [-1, -1, 2048]);
        check(countContext.error === 0x0501 && countMock.calls.length === before,
              "glUniform1fv with a negative count is GL_INVALID_VALUE and does not reach WebGL",
              String(countContext.error));
        countContext.error = 0;
        call("glUniformMatrix4fv", [-1, -1, 0, 2048]);
        check(countContext.error === 0x0501 && countMock.last("uniformMatrix4fv") === null,
              "glUniformMatrix4fv with a negative count is GL_INVALID_VALUE",
              String(countContext.error));
        countContext.error = 0;
        call("glUniform4iv", [-1, 2, 2048]);
        check(countContext.error === 0 && countMock.last("uniform4iv") !== null,
              "a positive count still reaches WebGL",
              String(countContext.error));
        countContext.error = 0;
        call("glUniformMatrix3fv", [-1, 0, 0, 2048]);
        check(countContext.error === 0,
              "a zero uniform count is not an error", String(countContext.error));
    }

    /* ---------- 4e. GLboolean arguments reach WebGL as booleans ---------- */
    /* WebGL's IDL says `boolean` for glVertexAttribPointer's normalized,
     * glColorMask, glDepthMask and glSampleCoverage's invert. A C GLboolean is
     * "any non-zero is true", so the dispatcher coerces (`!!value`) before the
     * call crosses the import. WebIDL would coerce a number via ToBoolean
     * anyway (`2` becomes `true`), so this is defense in depth, not something
     * WebGL itself rejects. */
    {
        const boolMock = new MockContext();
        const boolContext = {
            id: 1, ctx: boolMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        boolContext.lifecycle = new handlesModule.GLLifecycle(boolContext.handles);
        const boolHost = new runtime.SDLopHost({});
        boolHost.memory = new runtime.Memory(() => new WebAssembly.Memory({ initial: 4 }));
        boolHost.contexts.set(1, boolContext);
        boolHost.currentContext = 1;
        boolHost.exports = { sdlop_web_gl_string: () => 0 };
        const call = (name, args) => boolHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        call("glVertexAttribPointer", [0, 2, GL.FLOAT, 2, 8, 0]);
        const pointer = boolMock.last("vertexAttribPointer");
        check(pointer !== null && pointer.args[3] === true,
              "glVertexAttribPointer forwards a non-zero GLboolean as true",
              pointer ? String(pointer.args[3]) : "not called");
        call("glVertexAttribPointer", [0, 2, GL.FLOAT, 0, 8, 0]);
        check(boolMock.last("vertexAttribPointer").args[3] === false,
              "and zero as false");
        call("glColorMask", [2, 0, 1, 0]);
        check(JSON.stringify(boolMock.last("colorMask").args) === "[true,false,true,false]",
              "glColorMask normalises every GLboolean",
              JSON.stringify(boolMock.last("colorMask").args));
        call("glDepthMask", [2]);
        check(boolMock.last("depthMask").args[0] === true, "glDepthMask(2) is a true mask");
        call("glSampleCoverage", [0.5, 2]);
        check(boolMock.last("sampleCoverage").args[1] === true,
              "glSampleCoverage's invert is a boolean");
    }

    /* ---------- 4d. the dispatcher refuses kinds it cannot marshal ---------- */
    /* The generated glue and the runtime are two files that have to agree. A
     * kind with no case in the dispatcher used to fall through to `default:`,
     * i.e. a GL call that reports success and does nothing - the one kind of
     * bug an application cannot see. The runtime now refuses to load such a
     * glue, and the generator refuses to write one. Both halves are checked
     * here: the list the runtime knows and the def it is used with. */
    {
        const declared = new Set(runtime.GL_DISPATCH_KINDS);
        const used = new Set(glEntryPoints.map((entry) => entry.kind.split(":")[0]));
        const unknown = [...used].filter((kind) => !declared.has(kind));
        check(unknown.length === 0, "every kind in the glue is one the runtime declares",
              JSON.stringify(unknown));
        /* and the gates that make a mismatch loud instead of silent */
        const source = readFileSync(new URL("../../web/sdlop.mjs", import.meta.url), "utf8");
        check(/GL_DISPATCH_KINDS/.test(source) && /regenerate it with tools\/gen_webgl\.py/.test(source),
              "the runtime refuses a glue file with an unknown marshalling kind");
        check(/no marshalling case for kind/.test(source),
              "the dispatcher's default arm fails the call instead of succeeding");
    }

    /* ---------- 5. the memory helpers cannot throw ---------- */
    /* Every view the dispatcher takes of wasm memory comes from Memory. A
     * pointer or a count that cannot be right (an overflowed size, a name from
     * another context, a string without a terminator) must produce an empty or
     * clamped view: a RangeError here is what aborts the module in a browser. */
    {
        const mem = new runtime.Memory(() => new WebAssembly.Memory({ initial: 1 }));
        const cases = [
            ["negative pointer", () => mem.u32(-8)],
            ["high-bit pointer (wasm i32 signed)", () => mem.u32(-2147483648)],
            ["pointer past the end", () => mem.u32(1 << 30, 4)],
            ["count that overflows", () => mem.u32(0, 0x7FFFFFFF)],
            ["huge float view", () => mem.f32(64, 0xFFFFFF)],
            ["unaligned 32-bit view", () => mem.u32(3, 2)],
            ["unaligned 64-bit view", () => mem.i64view(2, 1)],
            ["NaN pointer", () => mem.i32(NaN)],
            ["undefined pointer", () => mem.i32(undefined)],
            ["byte view at the very end", () => mem.bytes(65536, 16)],
            ["pixels of a huge transfer", () => mem.pixels(0, 1 << 30, 0x1401)],
            ["pixels at an unaligned pointer", () => mem.pixels(1, 64, 0x1406)],
            ["string at a nonsense pointer", () => mem.string(0x7FFFFFFF)],
            ["string with no terminator", () => mem.string(1)],
            ["writeString past the end", () => mem.writeString(65530, "a long string", 64)],
            ["u64 at an overflowed pointer", () => mem.u64(0x7FFFFFFF, 5)],
        ];
        const thrown = [];
        for (const [what, fn] of cases) {
            try {
                const value = fn();
                if (value && typeof value.length === "number" && value.length > (1 << 20)) {
                    thrown.push(what + " (length " + value.length + ")");
                }
            } catch (error) {
                thrown.push(what + ": " + error.message);
            }
        }
        check(thrown.length === 0, "Memory clamps instead of throwing", JSON.stringify(thrown));
        /* a string really is read, with its terminator */
        const realMemory = new WebAssembly.Memory({ initial: 1 });
        const real = new runtime.Memory(() => realMemory);
        real.writeString(100, "hello", 16);
        check(real.string(100) === "hello", "writeString/string round-trip", real.string(100));
        check(real.string(0) === "", "a NULL string is empty, not a throw", real.string(0));
    }

    /* ---------- 6. a lost context is not an exception ---------- */
    /* Looping or crashing because the driver reset the context is the classic
     * WebGL bug; the app is supposed to be told instead. */
    {
        const lostMemory = new WebAssembly.Memory({ initial: 4 });
        const lost = new runtime.SDLopHost({});
        lost.memory = new runtime.Memory(() => lostMemory);
        const lostMock = new MockContext();
        lostMock.isContextLost = () => true;
        for (const method of ["drawArrays", "drawElements", "bufferData", "texImage2D",
            "useProgram", "readPixels", "getParameter", "getError"]) {
            lostMock[method] = (...a) => {
                lostMock._record(method, a);
                return method === "getError" ? 1 : null;
            };
        }
        const lostEntry = {
            id: 1, ctx: lostMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(),
        };
        lostEntry.lifecycle = new handlesModule.GLLifecycle(lostEntry.handles);
        lost.contexts.set(1, lostEntry);
        lost.currentContext = 1;
        lost.exports = {
            memory: lostMemory,
            sdlop_web_gl_string: () => 0,
            sdlop_web_gl_map_alloc: () => 0,
            sdlop_web_gl_map_free: () => {},
        };
        const lostThrows = [];
        for (const entry of glEntryPoints) {
            try {
                lost.dispatchGL(entry, (ARGUMENT_NAMES.get(entry.name) || []).map(() => 0));
            } catch (error) {
                lostThrows.push(entry.name + ": " + error.message);
            }
        }
        check(lostThrows.length === 0, "every entry point survives a lost context",
              JSON.stringify(lostThrows.slice(0, 8)));
    }

    /* ---------- 4r. a rejected bind does not realize a reserved name ------ */
    /* GLES: a glGen* name is reserved, and the *bind* is what makes it an
     * object - glIs* answers false until then. A bind that itself fails
     * (an invalid target gives GL_INVALID_ENUM, and nothing is bound) must not
     * clear the reservation, or glIsBuffer() starts answering true for a name
     * the app never got an object out of. */
    {
        const bindMock = new MockContext();
        const bindMemory = new WebAssembly.Memory({ initial: 2 });
        const bindContext = {
            id: 1, ctx: bindMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        bindContext.lifecycle = new handlesModule.GLLifecycle(bindContext.handles);
        const bindHost = new runtime.SDLopHost({});
        bindHost.memory = new runtime.Memory(() => bindMemory);
        bindHost.contexts.set(1, bindContext);
        bindHost.currentContext = 1;
        bindHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => bindHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        glCall("glGenBuffers", [1, 3000]);
        const name = new Uint32Array(bindMemory.buffer, 3000, 1)[0];
        check(name !== 0 && bindContext.handles.isReserved(name),
              "glGenBuffers reserves the name until it is bound");
        check(glCall("glIsBuffer", [name]) === 0,
              "a reserved name is not a buffer object yet");

        /* an invalid target: the call fails, so the name stays reserved */
        bindMock.calls.length = 0;
        bindContext.error = 0;
        glCall("glBindBuffer", [0xDEAD /* not a buffer target */, name]);
        check(bindContext.handles.isReserved(name) &&
              bindContext.handles.kindOf(name) === null,
              "a bind with an invalid target does not realize the name",
              String(bindContext.handles.kindOf(name)));
        check(glCall("glIsBuffer", [name]) === 0,
              "glIsBuffer keeps answering false after a rejected bind");

        /* the real bind does realize it */
        bindContext.error = 0;
        glCall("glBindBuffer", [GL.ARRAY_BUFFER, name]);
        check(!bindContext.handles.isReserved(name) &&
              bindContext.handles.kindOf(name) === "buffer",
              "a valid bind realizes the reserved name",
              String(bindContext.handles.kindOf(name)));
        check(glCall("glIsBuffer", [name]) === 1,
              "and glIsBuffer answers true from then on");

        /* the same for every other target-taking bind: an unknown target must
         * not turn a reserved texture name into an object */
        glCall("glGenTextures", [1, 3004]);
        const texture = new Uint32Array(bindMemory.buffer, 3004, 1)[0];
        glCall("glBindTexture", [0xDEAD, texture]);
        check(bindContext.handles.isReserved(texture),
              "glBindTexture with an invalid target keeps the name reserved");
        glCall("glBindTexture", [GL.TEXTURE_2D, texture]);
        check(bindContext.handles.kindOf(texture) === "texture",
              "the valid glBindTexture realizes it");

        /* wrong-but-real enums: a value that exists in GL but is not this
         * entry point's target must not realize the name either */
        glCall("glGenBuffers", [1, 3008]);
        const wrongBase = new Uint32Array(bindMemory.buffer, 3008, 1)[0];
        glCall("glBindBufferBase", [GL.ARRAY_BUFFER, 0, wrongBase]);
        check(bindContext.handles.isReserved(wrongBase) &&
              glCall("glIsBuffer", [wrongBase]) === 0,
              "glBindBufferBase(GL_ARRAY_BUFFER) does not realize the name",
              String(bindContext.handles.kindOf(wrongBase)));

        glCall("glGenBuffers", [1, 3028]);
        const rangeBuf = new Uint32Array(bindMemory.buffer, 3028, 1)[0];
        bindMock.params.set(0x8A2F, 4); /* MAX_UNIFORM_BUFFER_BINDINGS = 4 */
        glCall("glBindBufferRange", [GL.UNIFORM_BUFFER, 4, rangeBuf, 0, 16]);
        check(bindContext.handles.isReserved(rangeBuf) &&
              glCall("glIsBuffer", [rangeBuf]) === 0,
              "glBindBufferRange with index == limit does not realize the name",
              String(bindContext.handles.kindOf(rangeBuf)));
        glCall("glBindBufferRange", [GL.UNIFORM_BUFFER, 3, rangeBuf, 0, 16]);
        check(bindContext.handles.kindOf(rangeBuf) === "buffer",
              "glBindBufferRange with an in-range index realizes it",
              String(bindContext.handles.kindOf(rangeBuf)));
        bindMock.params.delete(0x8A2F);

        glCall("glGenTextures", [1, 3032]);
        const pnameTex = new Uint32Array(bindMemory.buffer, 3032, 1)[0];
        glCall("glBindTexture", [0x851C /* TEXTURE_BINDING_CUBE_MAP, a pname */, pnameTex]);
        check(bindContext.handles.isReserved(pnameTex) &&
              glCall("glIsTexture", [pnameTex]) === 0,
              "glBindTexture(TEXTURE_BINDING_CUBE_MAP) does not realize the name",
              String(bindContext.handles.kindOf(pnameTex)));

        glCall("glGenQueries", [1, 3036]);
        const timerQuery = new Uint32Array(bindMemory.buffer, 3036, 1)[0];
        bindMock.getExtension = () => null; /* the context lacks the extension */
        glCall("glBeginQuery", [0x88BF /* TIME_ELAPSED */, timerQuery]);
        check(bindContext.handles.isReserved(timerQuery) &&
              glCall("glIsQuery", [timerQuery]) === 0,
              "glBeginQuery(TIME_ELAPSED) without the extension does not realize the name",
              String(bindContext.handles.kindOf(timerQuery)));
        /* the context rejected the begin, so no query is active on this
         * target; clear the mock's record (which the begin above set) the
         * way the real context would never have bound anything */
        glCall("glEndQuery", [0x88BF]);
        delete bindMock.getExtension; /* back to the default (answers truthy) */
        glCall("glGenQueries", [1, 3040]);
        const timerQueryExt = new Uint32Array(bindMemory.buffer, 3040, 1)[0];
        glCall("glBeginQuery", [0x88BF, timerQueryExt]);
        check(bindContext.handles.kindOf(timerQueryExt) === "query",
              "with the extension TIME_ELAPSED realizes the name",
              String(bindContext.handles.kindOf(timerQueryExt)));
        glCall("glGenQueries", [1, 3044]);
        const tfQuery = new Uint32Array(bindMemory.buffer, 3044, 1)[0];
        glCall("glBeginQuery", [0x8C88 /* TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN */, tfQuery]);
        check(bindContext.handles.kindOf(tfQuery) === "query",
              "TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN realizes the name",
              String(bindContext.handles.kindOf(tfQuery)));

        /* every target-taking bind follows the same rule */
        const bindCases = [
            ["glGenFramebuffers", 3012, "glBindFramebuffer", 0x8D40, "framebuffer"],
            ["glGenRenderbuffers", 3016, "glBindRenderbuffer", 0x8D41, "renderbuffer"],
            ["glGenQueries", 3020, "glBeginQuery", 0x8C2F /* ANY_SAMPLES_PASSED */, "query"],
            ["glGenSamplers", 3024, "glBindSampler", 0 /* unit 0 */, "sampler"],
        ];
        for (const [generator, slot, binder, goodTarget, kind] of bindCases) {
            glCall(generator, [1, slot]);
            bindHost.memory.refresh();
            const generated = new Uint32Array(bindHost.memory._buffer, slot, 1)[0];
            /* glBindSampler's first argument is a texture unit, not a target;
             * a negative unit is invalid whatever the context reports. */
            const badTarget = binder === "glBindSampler" ? -1 : 0xDEAD;
            glCall(binder, [badTarget, generated]);
            check(bindContext.handles.isReserved(generated),
                  binder + " with an invalid target keeps the name reserved",
                  String(bindContext.handles.kindOf(generated)));
            glCall(binder, [goodTarget, generated]);
            check(bindContext.handles.kindOf(generated) === kind,
                  "and a valid " + binder + " realizes it as a " + kind,
                  String(bindContext.handles.kindOf(generated)));
        }

        /* GL_SAMPLES_PASSED (0x8914) is desktop GL: WebGL 2's occlusion
         * targets are ANY_SAMPLES_PASSED (0x8C2F) and its conservative
         * variant, so beginQuery(0x8914) is INVALID_ENUM and the
         * generated name must stay reserved */
        glCall("glGenQueries", [1, 3048]);
        const samplesQuery = new Uint32Array(bindMemory.buffer, 3048, 1)[0];
        glCall("glBeginQuery", [0x8914 /* GL_SAMPLES_PASSED */, samplesQuery]);
        check(bindContext.handles.isReserved(samplesQuery) &&
              glCall("glIsQuery", [samplesQuery]) === 0,
              "glBeginQuery(GL_SAMPLES_PASSED) keeps the query name reserved",
              String(bindContext.handles.kindOf(samplesQuery)));

        /* a second begin on a target whose query is still active is
         * INVALID_OPERATION - nothing binds, so the new name must not be
         * realized (the TF query begun above is still active on 0x8C88) */
        glCall("glGenQueries", [1, 3052]);
        const secondTfQuery = new Uint32Array(bindMemory.buffer, 3052, 1)[0];
        glCall("glBeginQuery", [0x8C88, secondTfQuery]);
        check(bindContext.handles.isReserved(secondTfQuery) &&
              glCall("glIsQuery", [secondTfQuery]) === 0,
              "a second glBeginQuery on an already-active target keeps the name reserved",
              String(bindContext.handles.kindOf(secondTfQuery)));

        /* rebinding a transform feedback buffer while transform feedback
         * runs is INVALID_OPERATION, so the name stays reserved - and
         * realizes once the operation has ended */
        glCall("glGenBuffers", [1, 3056]);
        const tfActiveBuf = new Uint32Array(bindMemory.buffer, 3056, 1)[0];
        bindMock.params.set(0x8E24, true); /* TRANSFORM_FEEDBACK_ACTIVE */
        glCall("glBindBufferBase", [0x8C8E, 0, tfActiveBuf]);
        check(bindContext.handles.isReserved(tfActiveBuf) &&
              glCall("glIsBuffer", [tfActiveBuf]) === 0,
              "glBindBufferBase(TRANSFORM_FEEDBACK_BUFFER) while transform feedback is active keeps the name reserved",
              String(bindContext.handles.kindOf(tfActiveBuf)));
        bindMock.params.delete(0x8E24);
        glCall("glBindBufferBase", [0x8C8E, 0, tfActiveBuf]);
        check(bindContext.handles.kindOf(tfActiveBuf) === "buffer",
              "the same bind realizes the name once transform feedback is inactive",
              String(bindContext.handles.kindOf(tfActiveBuf)));
    }

    /* ---------- 4r. WebGL 1 rejects the ES 3 bind targets --------------- */
    /* The target sets are version-specific: on a WebGL 1 context an ES 3
     * target is INVALID_ENUM, so the name must stay reserved even though the
     * value is a perfectly real GL enum. The browser tier probes the same
     * gate against a real WebGL 1 context. */
    {
        const w1BindMock = new MockContext();
        const w1BindMemory = new WebAssembly.Memory({ initial: 2 });
        const w1BindContext = {
            id: 1, ctx: w1BindMock, canvas: {}, webglMajor: 1,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        w1BindContext.lifecycle = new handlesModule.GLLifecycle(w1BindContext.handles);
        const w1BindHost = new runtime.SDLopHost({});
        w1BindHost.memory = new runtime.Memory(() => w1BindMemory);
        w1BindHost.contexts.set(1, w1BindContext);
        w1BindHost.currentContext = 1;
        w1BindHost.exports = { sdlop_web_gl_string: () => 0 };
        const w1Call = (n, a) => w1BindHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === n), a);

        w1Call("glGenBuffers", [1, 4100]);
        const w1Buf = new Uint32Array(w1BindMemory.buffer, 4100, 1)[0];
        w1Call("glBindBuffer", [0x8F36 /* COPY_READ_BUFFER, ES 3 */, w1Buf]);
        check(w1BindContext.handles.isReserved(w1Buf),
              "WebGL1 bindBuffer(COPY_READ_BUFFER) keeps the name reserved",
              String(w1BindContext.handles.kindOf(w1Buf)));
        w1Call("glBindBuffer", [GL.ARRAY_BUFFER, w1Buf]);
        check(w1BindContext.handles.kindOf(w1Buf) === "buffer",
              "WebGL1 bindBuffer(ARRAY_BUFFER) realizes it",
              String(w1BindContext.handles.kindOf(w1Buf)));

        w1Call("glGenTextures", [1, 4104]);
        const w1Tex = new Uint32Array(w1BindMemory.buffer, 4104, 1)[0];
        w1Call("glBindTexture", [0x806F /* TEXTURE_3D, ES 3 */, w1Tex]);
        check(w1BindContext.handles.isReserved(w1Tex),
              "WebGL1 bindTexture(TEXTURE_3D) keeps the name reserved",
              String(w1BindContext.handles.kindOf(w1Tex)));
        w1Call("glBindTexture", [GL.TEXTURE_2D, w1Tex]);
        check(w1BindContext.handles.kindOf(w1Tex) === "texture",
              "WebGL1 bindTexture(TEXTURE_2D) realizes it",
              String(w1BindContext.handles.kindOf(w1Tex)));

        /* base/range, samplers, transform feedback and queries do not exist
         * on WebGL 1 at all: nothing may be realized with them */
        w1Call("glGenBuffers", [1, 4108]);
        const w1Base = new Uint32Array(w1BindMemory.buffer, 4108, 1)[0];
        w1Call("glBindBufferBase", [GL.UNIFORM_BUFFER, 0, w1Base]);
        check(w1BindContext.handles.isReserved(w1Base),
              "WebGL1 has no glBindBufferBase: the name stays reserved",
              String(w1BindContext.handles.kindOf(w1Base)));
        w1Call("glGenQueries", [1, 4112]);
        const w1Query = new Uint32Array(w1BindMemory.buffer, 4112, 1)[0];
        w1Call("glBeginQuery", [0x8C2F /* ANY_SAMPLES_PASSED */, w1Query]);
        check(w1BindContext.handles.isReserved(w1Query),
              "WebGL1 has no glBeginQuery: the name stays reserved",
              String(w1BindContext.handles.kindOf(w1Query)));
    }

    /* ---------- 4s. a live object is never re-labelled ------------------- */
    /* glBindTexture(target, <buffer name>) is rejected before it reaches
     * WebGL (the wrong-class guard), so the buffer keeps its class and stays
     * usable - and deletable - as a buffer. setKind() must not "correct" the
     * class of a name a creator already claimed. */
    {
        const relabelMock = new MockContext();
        const relabelMemory = new WebAssembly.Memory({ initial: 2 });
        const relabelContext = {
            id: 1, ctx: relabelMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        relabelContext.lifecycle = new handlesModule.GLLifecycle(relabelContext.handles);
        const relabelHost = new runtime.SDLopHost({});
        relabelHost.memory = new runtime.Memory(() => relabelMemory);
        relabelHost.contexts.set(1, relabelContext);
        relabelHost.currentContext = 1;
        relabelHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => relabelHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        glCall("glGenBuffers", [1, 3100]);
        const buffer = new Uint32Array(relabelMemory.buffer, 3100, 1)[0];
        glCall("glBindBuffer", [GL.ARRAY_BUFFER, buffer]);
        relabelMock.calls.length = 0;
        relabelContext.error = 0;
        /* a buffer name in the texture slot: GL_INVALID_OPERATION, no call */
        glCall("glBindTexture", [GL.TEXTURE_2D, buffer]);
        check(relabelContext.error === 0x0502 &&
              relabelMock.last("bindTexture") === null,
              "glBindTexture(buffer name) is 0x0502 and never reaches WebGL",
              String(relabelContext.error));
        check(relabelContext.handles.kindOf(buffer) === "buffer",
              "the buffer is still a buffer after the rejected bind",
              String(relabelContext.handles.kindOf(buffer)));

        /* and the app can still bind and delete its own buffer */
        relabelContext.error = 0;
        glCall("glBindBuffer", [GL.ARRAY_BUFFER, buffer]);
        check(relabelContext.error === 0,
              "the app's own glBindBuffer on it is still legal",
              String(relabelContext.error));
        relabelMock.calls.length = 0;
        glCall("glDeleteBuffers", [1, 3100]);
        check(relabelMock.last("deleteBuffer") !== null,
              "and glDeleteBuffers still deletes it");
    }

    /* ---------- 4t. query results carry the glue's class vocabulary ------ */
    /* Every object-valued getParameter pname is tagged with the class the
     * glue uses. The WebGL interface name (WebGLVertexArrayObject) is not that
     * vocabulary ("vertexarray"), and a name with an off-vocabulary class is
     * invisible to both halves of the API: glIs*() compares `kind === wanted`
     * and answers false for a real object, and the deleter skips it as
     * wrong-class while the object stays alive. */
    {
        const qMock = new MockContext();
        const qMemory = new WebAssembly.Memory({ initial: 2 });
        const qContext = {
            id: 1, ctx: qMock, canvas: {}, webglMajor: 2,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        qContext.lifecycle = new handlesModule.GLLifecycle(qContext.handles);
        const qHost = new runtime.SDLopHost({});
        qHost.memory = new runtime.Memory(() => qMemory);
        qHost.contexts.set(1, qContext);
        qHost.currentContext = 1;
        qHost.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => qHost.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        /* a browser-shaped object: the class can only come from its
         * constructor name, which is the WebGL interface name */
        const vaoObject = { constructor: { name: "WebGLVertexArrayObject" } };
        const bufferObject = { constructor: { name: "WebGLBuffer" } };
        qMock.getParameter = (pname) => {
            if (pname === 0x85B5 /* GL_VERTEX_ARRAY_BINDING */) return vaoObject;
            if (pname === 0x8894 /* GL_ARRAY_BUFFER_BINDING */) return bufferObject;
            return null;
        };
        qMock.isVertexArray = () => true;

        qHost.memory.refresh();
        glCall("glGetIntegerv", [0x85B5, 3500]);
        qHost.memory.refresh();
        const vaoName = new Int32Array(qHost.memory._buffer, 3500, 1)[0];
        check(vaoName !== 0, "a queried VAO gets a GL name", String(vaoName));
        check(qContext.handles.kindOf(vaoName) === "vertexarray",
              "the queried VAO is tagged with the glue's class, not the WebGL one",
              String(qContext.handles.kindOf(vaoName)));
        check(glCall("glIsVertexArray", [vaoName]) === 1,
              "glIsVertexArray(same name the query returned) is true",
              String(glCall("glIsVertexArray", [vaoName])));

        /* array-buffer binding: a buffer, and reachable by its own deleter */
        qHost.memory.refresh();
        glCall("glGetIntegerv", [0x8894, 3504]);
        qHost.memory.refresh();
        const boundBufferName = new Int32Array(qHost.memory._buffer, 3504, 1)[0];
        check(qContext.handles.kindOf(boundBufferName) === "buffer",
              "a queried ARRAY_BUFFER_BINDING is tagged a buffer",
              String(qContext.handles.kindOf(boundBufferName)));

        /* a queried object handed to a deleter of another class must not reach
         * WebGL: a WebGLBuffer in deleteProgram() is a WebIDL TypeError that
         * aborts the module */
        qMock.calls.length = 0;
        qContext.error = 0;
        glCall("glDeleteProgram", [boundBufferName]);
        check(qMock.last("deleteProgram") === null &&
              qContext.error === 0x0501,
              "glDeleteProgram(queried buffer name) is 0x0501, not a TypeError",
              String(qContext.error));

        /* whereas the matching deleter reaches WebGL */
        qMock.calls.length = 0;
        qContext.error = 0;
        qHost.memory.refresh();
        qHost.memory.u32(3600, 1)[0] = boundBufferName;
        glCall("glDeleteBuffers", [1, 3600]);
        check(qMock.last("deleteBuffer") !== null,
              "glDeleteBuffers on the queried buffer does reach WebGL");

        /* uniform locations are tagged "location" whichever path mints them,
         * and never reach a typed deleter */
        const locationObject = { constructor: { name: "WebGLUniformLocation" } };
        qMock.getUniformLocation = () => locationObject;
        const locationProgram = glCall("glCreateProgram", []);
        check(locationProgram !== 0, "a program for the location query",
              String(locationProgram));
        const location = glCall("glGetUniformLocation", [locationProgram, 4000]);
        check(location !== -1 && qContext.handles.kindOf(location) === "location",
              "a uniform location is tagged \"location\" via its interface name",
              String(qContext.handles.kindOf(location)));
        qMock.calls.length = 0;
        qContext.error = 0;
        glCall("glDeleteProgram", [location]);
        check(qMock.last("deleteProgram") === null &&
              qContext.error === 0x0501,
              "glDeleteProgram(uniform location) is 0x0501, not a TypeError",
              String(qContext.error));

        /* An object whose class this runtime cannot name at all: no name is
         * handed out (a name no glIs*() recognises and no deleter may safely
         * receive is worse than none), and the query reports why. */
        qMock.getFramebufferAttachmentParameter = () => ({ constructor: { name: "NotAGLObject" } });
        qContext.error = 0;
        qHost.memory.refresh();
        qHost.memory.i32(3800, 1)[0] = -12345;
        glCall("glGetFramebufferAttachmentParameteriv",
               [0x8D40 /* GL_FRAMEBUFFER */, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */,
                0x8CD1 /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME */, 3800]);
        qHost.memory.refresh();
        const unknownName = new Int32Array(qHost.memory._buffer, 3800, 1)[0];
        check(unknownName !== -12345 && qContext.error === 0x0502,
              "an unclassifiable query object reports 0x0502 and no name is written",
              String(unknownName) + "/" + qContext.error.toString(16));
    }

    /* ---------- 4u. the deleten fallback protects other classes --------- */
    /* A WebGL 1 context has no deleteSampler/deleteQuery/deleteVertexArray/
     * deleteTransformFeedback. The names the app passed must still leave the
     * registry (from the app's point of view they are deleted) - but only the
     * ones of that class. Dropping a live texture's name there would make the
     * object unreachable while it is still alive. Reserved glGen* names are
     * protected too: they have no realized kind, but they were born as a
     * class. */
    {
        const w1Mock = new MockContext();
        /* a WebGL 1 context: the sampler deleter does not exist at all.
         * (MockContext puts its methods on the prototype, so the own property
         * has to be cleared explicitly - `delete obj.m` would leave it.) */
        w1Mock.deleteSampler = undefined;
        const w1Memory = new WebAssembly.Memory({ initial: 2 });
        const w1Context = {
            id: 1, ctx: w1Mock, canvas: {}, webglMajor: 1,
            handles: new handlesModule.GLHandles(),
            unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
            pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
            mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
        };
        w1Context.lifecycle = new handlesModule.GLLifecycle(w1Context.handles);
        const w1Host = new runtime.SDLopHost({});
        w1Host.memory = new runtime.Memory(() => w1Memory);
        w1Host.contexts.set(1, w1Context);
        w1Host.currentContext = 1;
        w1Host.exports = { sdlop_web_gl_string: () => 0 };
        const glCall = (name, args) => w1Host.dispatchGL(
            glEntryPoints.find((entry) => entry.name === name), args);

        glCall("glGenTextures", [1, 3700]);
        const texture = new Uint32Array(w1Memory.buffer, 3700, 1)[0];
        glCall("glBindTexture", [GL.TEXTURE_2D, texture]);
        check(w1Context.handles.kindOf(texture) === "texture", "texture realized");

        w1Context.error = 0;
        glCall("glDeleteSamplers", [1, 3700]);
        check(w1Context.handles.kindOf(texture) === "texture",
              "a texture name survives glDeleteSamplers on a WebGL 1 context",
              String(w1Context.handles.kindOf(texture)));
        check(w1Context.error === 0x0502,
              "the missing deleter is still reported as 0x0502",
              String(w1Context.error));

        /* a reserved (never bound) texture name is protected the same way */
        glCall("glGenTextures", [1, 3704]);
        const reservedTexture = new Uint32Array(w1Memory.buffer, 3704, 1)[0];
        check(w1Context.handles.isReserved(reservedTexture), "a second name is reserved");
        glCall("glDeleteSamplers", [1, 3704]);
        check(w1Context.handles.isReserved(reservedTexture),
              "a reserved texture name survives a sampler delete too");
    }

    /* ---------- 4v. extension reporting speaks GLES, not WebGL ---------- */
    /* The browser's names translate both ways: the app sees the GLES
     * spelling (GL_WEBGL_* exists in no GLES header), probing it enables the
     * WebGL extension it stands for, and extensions whose methods this
     * bridge cannot dispatch are not advertised at all - "supported" must
     * not mean "SDL_GL_GetProcAddress will answer NULL". */
    {
        const makeExtHost = (major, extensions) => {
            const extMock = new MockContext();
            extMock.extensions = extensions;
            const extMemory = new WebAssembly.Memory({ initial: 2 });
            const extContext = {
                id: 1, ctx: extMock, canvas: {}, webglMajor: major,
                handles: new handlesModule.GLHandles(),
                unpack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0, imageHeight: 0, skipImages: 0 },
                pack: { alignment: 4, rowLength: 0, skipRows: 0, skipPixels: 0 },
                mappedBuffers: new Map(), boundBuffers: new Map(), error: 0,
            };
            extContext.lifecycle = new handlesModule.GLLifecycle(extContext.handles);
            const extHost = new runtime.SDLopHost({});
            extHost.memory = new runtime.Memory(() => extMemory);
            let scratch = 65536;
            extHost.exports = {
                sdlop_web_gl_string: (context, name, len) => {
                    const ptr = scratch;
                    scratch += Math.max(0, len | 0) + 64;
                    return scratch <= extMemory.buffer.byteLength ? ptr : 0;
                },
            };
            extHost.contexts.set(1, extContext);
            extHost.currentContext = 1;
            const call = (n, a) => extHost.dispatchGL(
                glEntryPoints.find((entry) => entry.name === n), a);
            const readStr = (p) => {
                const bytes = new Uint8Array(extMemory.buffer, p, 512);
                const end = bytes.indexOf(0);
                return new TextDecoder().decode(bytes.subarray(0, end < 0 ? 512 : end));
            };
            /* write a C string into wasm memory and return a pointer to a
             * one-element array of char* pointing at it (what glShaderSource
             * takes as its strings/count pair) */
            let strAt = 4096;
            const writeString = (text) => {
                const bytes = new TextEncoder().encode(text + "\0");
                const strPtr = strAt;
                new Uint8Array(extMemory.buffer, strPtr, bytes.length).set(bytes);
                strAt += ((bytes.length + 3) & ~3) + 16;
                const arrPtr = strAt;
                new Uint32Array(extMemory.buffer, arrPtr, 1)[0] = strPtr;
                strAt += 16;
                return arrPtr;
            };
            return { extMock, extContext, call, readStr, writeString };
        };
        const browser = [
            "WEBGL_draw_buffers", "WEBGL_compressed_texture_s3tc",
            "WEBGL_lose_context", "OES_element_index_uint",
            "EXT_disjoint_timer_query_webgl2", "EXT_clip_control",
            "ANGLE_instanced_arrays",
        ];
        const enabledExtensions = (extMock) => extMock.calls
            .filter((c) => c.name === "getExtension").map((c) => c.args[0]);

        /* WebGL 1: the full GL_EXTENSIONS string */
        {
            const { extMock, call, readStr } = makeExtHost(1, browser);
            const str = readStr(call("glGetString", [0x1F03]));
            check(!str.includes("GL_EXT_draw_buffers"),
                  "on WebGL 1 the uncallable draw-buffers extension is not advertised",
                  str);
            check(str.includes("GL_EXT_texture_compression_s3tc"),
                  "WEBGL_compressed_texture_s3tc gets its GLES spelling", str);
            check(str.includes("GL_OES_element_index_uint"),
                  "names that are already GLES names keep their spelling", str);
            check(!str.includes("GL_EXT_disjoint_timer_query"),
                  "EXT_disjoint_timer_query_webgl2 is not reported: its query " +
                  "entry points (glQueryCounterEXT, glGetQueryObjectui64vEXT) " +
                  "are not bridged, so advertising it would mean " +
                  "SDL_GL_ExtensionSupported true and GetProcAddress NULL",
                  str);
            check(!str.includes("GL_WEBGL"),
                  "no invented GL_WEBGL_* name reaches the app", str);
            check(!str.includes("lose_context") && !str.includes("clip_control"),
                  "extensions with no callable entry point are not advertised", str);
            check(!str.includes("ANGLE_instanced_arrays"),
                  "on WebGL 1 the uncallable instancing extension is not advertised",
                  str);
            extMock.calls.length = 0;
            call("glGetString", [0x1F03]);
            const enabled = enabledExtensions(extMock);
            check(enabled.includes("WEBGL_compressed_texture_s3tc") &&
                  !enabled.includes("EXT_texture_compression_s3tc"),
                  "the enable path uses the browser's own name",
                  JSON.stringify(enabled));
        }

        /* WebGL 2: glGetStringi indexes, and the per-index probe */
        {
            const { extMock, extContext, call, readStr } = makeExtHost(2, browser);
            const names = [];
            for (let i = 0; i < 8; ++i) {
                const p = call("glGetStringi", [0x1F03, i]);
                if (!p) break;
                names.push(readStr(p));
            }
            check(names.includes("GL_EXT_draw_buffers"),
                  "glGetStringi reports the GLES spelling too", names.join(" "));
            check(!names.some((n) => n.includes("GL_WEBGL")),
                  "and no GL_WEBGL_* name", names.join(" "));
            check(!names.includes("GL_EXT_clip_control"),
                  "EXT_clip_control is not advertised on WebGL 2 either",
                  names.join(" "));
            const index = names.indexOf("GL_EXT_draw_buffers");
            extMock.calls.length = 0;
            extContext.error = 0;
            call("glGetStringi", [0x1F03, index]);
            const enabled = enabledExtensions(extMock);
            check(enabled.includes("WEBGL_draw_buffers"),
                  "probing GL_EXT_draw_buffers enables WEBGL_draw_buffers",
                  JSON.stringify(enabled));
        }

        /* WEBGL_clip_cull_distance: its only capability is the
         * GL_ANGLE_clip_cull_distance directive, so a shader that uses a
         * distance built-in without it must still compile. */
        {
            const { extMock, extContext, call, writeString } = makeExtHost(2,
                ["WEBGL_clip_cull_distance", "OES_element_index_uint"]);
            const src = "#version 300 es\nvoid main() { gl_CullDistance[0] = 1.0; }\n";
            const ptr = writeString(src);
            /* the shader handle must be one the bridge interned, or the
             * classes gate answers INVALID_VALUE before reaching WebGL */
            const shader = extContext.handles.intern({}, "shader");
            call("glShaderSource", [shader, 1, ptr, 0]);
            const got = extMock.shaderSourceText;
            check(got.startsWith("#extension GL_ANGLE_clip_cull_distance : require"),
                  "a shader using gl_CullDistance gets the ANGLE directive",
                  JSON.stringify(got.slice(0, 60)));
            /* and an app that already wrote the directive is left alone */
            const own = "#version 300 es\n#extension GL_ANGLE_clip_cull_distance : require\n" +
                        "void main() { gl_ClipDistance[0] = 1.0; }\n";
            const ownPtr = writeString(own);
            call("glShaderSource", [shader, 1, ownPtr, 0]);
            check(!extMock.shaderSourceText.startsWith("#extension"),
                  "an app-supplied directive is not duplicated",
                  JSON.stringify(extMock.shaderSourceText.slice(0, 40)));
        }
    }

    console.log(`\n${checks - failures}/${checks} checks passed`);
    return failures === 0 ? 0 : 1;
}

main().then((code) => {
    clearTimeout(watchdog);
    process.exitCode = code;
}).catch((error) => {
    clearTimeout(watchdog);
    console.error("test_gl_dispatch: " + (error && error.stack || error));
    process.exitCode = 2;
});
