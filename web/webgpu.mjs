/*
  SDLop web runtime - browser WebGPU bridge (no Emscripten).

  Provides the wasm import module "wgpu" declared in
  src/video/web/sdlop_webgpu_host.h and forwards every call directly to the
  browser's navigator.gpu objects.

  Hot-path commands (draw, dispatch, bind, copy, writeBuffer, getters) cross
  the boundary as plain scalars with zero allocation. Complex nested
  descriptors use a little-endian binary stream so C struct layout and padding
  never enter the ABI.

  This module does not touch the DOM at import time, so it can also be driven
  from Node tests with a stub navigator.gpu and canvas.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

import {
    ENUM_VAL,
    ENUM_TO_STR,
    STR_TO_ENUM,
    LIMITS_FIELDS,
    COMPAT_LIMITS_FIELDS,
} from "./webgpu_enums.mjs";

const U32_UNDEFINED = 0xFFFFFFFF;
const U64_UNDEFINED = 0xFFFFFFFFFFFFFFFFn;
const STR_NULL = 0xFFFFFFFF;

const decoder = new TextDecoder("utf-8");
const encoder = new TextEncoder();

function decodeUTF8(bytes) {
    /* Threaded wasm instances use SharedArrayBuffer-backed memory. TextDecoder
     * requires an ordinary ArrayBuffer view, so copy only on that path. */
    if (typeof SharedArrayBuffer !== "undefined" && bytes.buffer instanceof SharedArrayBuffer) {
        return decoder.decode(new Uint8Array(bytes));
    }
    return decoder.decode(bytes);
}

function asU64(v) {
    return BigInt.asUintN(64, typeof v === "bigint" ? v : BigInt(v));
}

function u64ToOptNum(v) {
    const u = asU64(v);
    return u === U64_UNDEFINED ? undefined : Number(u);
}

function enumStr(table, value) {
    const map = ENUM_TO_STR[table];
    return map ? map[value >>> 0] : undefined;
}

/* Decode an enum value that has a defined zero ("undefined") member, such as
 * WGPULoadOp/WGPUStoreOp. Returns one of
 *
 *   "undefined"  the explicit zero code - the caller said nothing
 *   "known"      a code the table names; .name holds it
 *   "unknown"    anything else; .code holds the raw value
 *
 * enumStr() cannot tell these apart: ENUM_TO_STR deliberately omits the
 * zero-valued name, so both "the caller left it unset" and "the descriptor
 * carries a code that does not exist" come back as undefined. Rewriting an
 * unknown code into a valid operation would hide a malformed descriptor
 * behind a pass that runs, so the two are separated here. */
function enumCodec(table, value) {
    const code = value >>> 0;
    const zero = ENUM_VAL[table] && ENUM_VAL[table].undefined;
    if (typeof zero === "number" && code === (zero >>> 0)) {
        return { kind: "undefined", code };
    }
    const name = enumStr(table, code);
    if (name !== undefined) {
        return { kind: "known", name, code };
    }
    return { kind: "unknown", code };
}

/* Decode an enum value where zero is not a member of the enum: either the
 * caller meant something (a 1-based code this table names) or it passed a code
 * that does not exist. There is no third "unset" state, so an unrecognised
 * code is a defect in the descriptor, not a default, and it decodes to
 * undefined. Callers decide what that costs them - see requiredEnum(). */
function optionalEnum(table, value) {
    const code = value >>> 0;
    const name = enumStr(table, code);
    return name === undefined ? undefined : { kind: "known", name, code };
}

/* An enum field with no valid "unset" state, which the device requires. When
 * the code cannot be decoded the bridge must not substitute a plausible
 * default: it reports the field, marks the descriptor as refused, and the
 * owning create() returns 0. Returns the decoded name or undefined. */
/* The name a C developer would search for: the message used to say
 * "not a member of texture_format", which is the table's internal key and
 * appears nowhere in webgpu.h. */
const C_ENUM_NAMES = {
    texture_format: "WGPUTextureFormat",
    vertex_format: "WGPUVertexFormat",
    index_format: "WGPUIndexFormat",
    address_mode: "WGPUAddressMode",
    filter_mode: "WGPUFilterMode",
    mipmap_filter_mode: "WGPUMipmapFilterMode",
    compare_function: "WGPUCompareFunction",
    texture_aspect: "WGPUTextureAspect",
    query_type: "WGPUQueryType",
    feature_name: "WGPUFeatureName",
    error_filter: "WGPUErrorFilter",
    storage_texture_access: "WGPUStorageTextureAccess",
    texture_view_dimension: "WGPUTextureViewDimension",
    texture_dimension: "WGPUTextureDimension",
    primitive_topology: "WGPUPrimitiveTopology",
    front_face: "WGPUFrontFace",
    cull_mode: "WGPUCullMode",
    vertex_step_mode: "WGPUVertexStepMode",
    blend_operation: "WGPUBlendOperation",
    blend_factor: "WGPUBlendFactor",
    stencil_operation: "WGPUStencilOperation",
    predefined_color_space: "WGPUPredefinedColorSpace",
    tone_mapping_mode: "WGPUToneMappingMode",
    component_swizzle: "WGPUComponentSwizzle",
};

function enumName(table) {
    return C_ENUM_NAMES[table] || table;
}

function requiredEnum(ctx, table, value, what) {
    const decoded = optionalEnum(table, value);
    if (decoded === undefined) {
        ctx.warn(`${ctx.descriptorOwner} cannot be created: ${what} is ` +
            `${value >>> 0}, which is not a member of ${enumName(table)}. A descriptor built ` +
            `from memory the bridge does not own usually looks like this; the ` +
            `create() call was refused rather than silently given a different value.`);
        ctx.badDescriptor = true;
        return undefined;
    }
    return decoded.name;
}

/* Decode an enum whose zero member means "not specified". Both the explicit
 * zero and an unrecognised code used to arrive as undefined, and callers could
 * not tell them apart - that ambiguity is what turned a damaged load operation
 * into a "clear". enumCodec() is the shared answer: undefined is completed from
 * the caller's other fields, anything the table does not name refuses the
 * descriptor. */
function optionalBoolField(value) {
    /* WGPUOptionalBool: false=0, true=1, Undefined=2, and nothing else. */
    if ((value >>> 0) === ENUM_VAL.optional_bool.true) return true;
    if ((value >>> 0) === ENUM_VAL.optional_bool.false) return false;
    return undefined;
}

function strEnum(table, text, fallback = 0) {
    if (typeof text !== "string") {
        return fallback;
    }
    const map = STR_TO_ENUM[table];
    if (!map) {
        return fallback;
    }
    const v = map[text];
    return v === undefined ? fallback : v;
}

function classifyError(err) {
    if (!err) {
        return ENUM_VAL.error_type.no_error;
    }
    const g = globalThis;
    if (typeof g.GPUValidationError === "function" && err instanceof g.GPUValidationError) {
        return ENUM_VAL.error_type.validation;
    }
    if (typeof g.GPUOutOfMemoryError === "function" && err instanceof g.GPUOutOfMemoryError) {
        return ENUM_VAL.error_type.out_of_memory;
    }
    if (typeof g.GPUInternalError === "function" && err instanceof g.GPUInternalError) {
        return ENUM_VAL.error_type.internal;
    }
    const name = err.constructor && err.constructor.name;
    if (name === "GPUValidationError") {
        return ENUM_VAL.error_type.validation;
    }
    if (name === "GPUOutOfMemoryError") {
        return ENUM_VAL.error_type.out_of_memory;
    }
    if (name === "GPUInternalError") {
        return ENUM_VAL.error_type.internal;
    }
    return ENUM_VAL.error_type.unknown;
}

function errorMessage(err) {
    if (!err) {
        return "";
    }
    if (typeof err.message === "string") {
        return err.message;
    }
    return String(err);
}

function pipelineErrorStatus(err) {
    const reason = err && typeof err.reason === "string" ? err.reason : "";
    if (reason === "validation") {
        return ENUM_VAL.create_pipeline_async_status.validation_error;
    }
    if (reason === "internal") {
        return ENUM_VAL.create_pipeline_async_status.internal_error;
    }
    return ENUM_VAL.create_pipeline_async_status.internal_error;
}

/* ---------- binary reader / writer ---------- */

class BinReader {
    constructor(u8, offset, length) {
        this.u8 = u8;
        this.view = new DataView(u8.buffer, u8.byteOffset + offset, length);
        this.base = offset;
        this.pos = 0;
        this.len = length;
    }

    u8val() {
        const v = this.view.getUint8(this.pos);
        this.pos += 1;
        return v;
    }

    u32() {
        const v = this.view.getUint32(this.pos, true);
        this.pos += 4;
        return v;
    }

    i32() {
        const v = this.view.getInt32(this.pos, true);
        this.pos += 4;
        return v;
    }

    u64() {
        const v = this.view.getBigUint64(this.pos, true);
        this.pos += 8;
        return v;
    }

    f32() {
        const v = this.view.getFloat32(this.pos, true);
        this.pos += 4;
        return v;
    }

    f64() {
        const v = this.view.getFloat64(this.pos, true);
        this.pos += 8;
        return v;
    }

    /* Returns string, or undefined for a null WGPUStringView sentinel. */
    str() {
        const n = this.u32();
        if (n === STR_NULL) {
            return undefined;
        }
        if (n === 0) {
            return "";
        }
        const start = this.base + this.pos;
        this.pos += n;
        return decodeUTF8(this.u8.subarray(start, start + n));
    }

    constants() {
        const count = this.u32();
        if (count === 0) {
            return undefined;
        }
        const out = Object.create(null);
        for (let i = 0; i < count; i++) {
            const key = this.str() || "";
            const val = this.f64();
            out[key] = val;
        }
        return out;
    }
}

class BinWriter {
    constructor(initial = 256) {
        this.buf = new Uint8Array(initial);
        this.view = new DataView(this.buf.buffer);
        this.pos = 0;
    }

    ensure(extra) {
        const need = this.pos + extra;
        if (need <= this.buf.length) {
            return;
        }
        let cap = this.buf.length * 2;
        while (cap < need) {
            cap *= 2;
        }
        const next = new Uint8Array(cap);
        next.set(this.buf.subarray(0, this.pos));
        this.buf = next;
        this.view = new DataView(this.buf.buffer);
    }

    u32(v) {
        this.ensure(4);
        this.view.setUint32(this.pos, v >>> 0, true);
        this.pos += 4;
    }

    u64(v) {
        this.ensure(8);
        this.view.setBigUint64(this.pos, asU64(v), true);
        this.pos += 8;
    }

    str(text) {
        if (text === null || text === undefined) {
            this.u32(0);
            return;
        }
        const bytes = encoder.encode(String(text));
        this.ensure(4 + bytes.length);
        this.view.setUint32(this.pos, bytes.length >>> 0, true);
        this.pos += 4;
        if (bytes.length > 0) {
            this.buf.set(bytes, this.pos);
            this.pos += bytes.length;
        }
    }

    bytes() {
        return this.buf.subarray(0, this.pos);
    }
}

/* ---------- handle table ---------- */

export class WgpuHandles {
    constructor(prefix = 0) {
        this.next = 0;
        /* Each wasm worker has its own JS WebGPU handle table, while the C
         * wrapper list lives in shared linear memory. Reserve the high six
         * bits for the owning instance so equal local counters cannot alias
         * objects created by the main instance or another worker. */
        this.prefix = prefix >>> 0;
        this.map = new Map();
    }

    intern(obj) {
        if (obj === null || obj === undefined) {
            return 0;
        }
        const id = (this.prefix + ++this.next) >>> 0;
        this.map.set(id, obj);
        return id;
    }

    get(id) {
        if (!id) {
            return null;
        }
        return this.map.get(id >>> 0) || null;
    }

    release(id) {
        if (!id) {
            return;
        }
        this.map.delete(id >>> 0);
    }

    get size() {
        return this.map.size;
    }
}

/* ---------- WebGPU host controller ---------- */

export class SDLopWebGPU {
    constructor(host) {
        this.host = host;
        this.handles = new WgpuHandles(host.wgpuIdPrefix || 0);
        this.external = new WgpuHandles(host.wgpuIdPrefix || 0);
        this.mappedRanges = new WgpuHandles(host.wgpuIdPrefix || 0);
        /* futureId (BigInt) -> Promise that settles AFTER the C callback
         * handler has been notified, so Promise.race wakes with state updated. */
        this.pendingFutures = new Map();
        /* deviceId -> GPUAdapterInfo fallback for browsers without device.adapterInfo */
        this.deviceAdapterInfo = new Map();
        /* surfaceId -> { ctx, canvas, canvasHandle } */
        this.surfaces = new Map();
    }

    /* Public JS interop helpers */
    internExternal(obj) {
        return this.external.intern(obj);
    }

    releaseExternal(id) {
        this.external.release(id);
    }

    getObject(id) {
        return this.handles.get(id);
    }

    gpu() {
        const nav = typeof navigator !== "undefined" ? navigator : null;
        return nav && nav.gpu ? nav.gpu : null;
    }

    readStr(ptr, len) {
        if (!ptr || len === 0 || len === STR_NULL) {
            return len === STR_NULL ? undefined : "";
        }
        return decodeUTF8(this.host.memory.bytes(ptr >>> 0, len >>> 0));
    }

    allocBytes(bytes) {
        if (!bytes || bytes.length === 0) {
            return [0, 0];
        }
        const alloc = this.host.exports && this.host.exports.sdlop_webgpu_alloc;
        if (typeof alloc !== "function") {
            return [0, 0];
        }
        const ptr = alloc(bytes.length >>> 0) >>> 0;
        if (!ptr) {
            return [0, 0];
        }
        /* refresh() inside memory.u8 handles memory.grow inside malloc */
        this.host.memory.u8.set(bytes, ptr);
        return [ptr, bytes.length >>> 0];
    }

    allocStr(text) {
        if (!text) {
            return [0, 0];
        }
        return this.allocBytes(encoder.encode(String(text)));
    }

    writeOutBlob(outPtrAddr, outLenAddr, bytes) {
        const [ptr, len] = this.allocBytes(bytes);
        if (outPtrAddr) {
            this.host.memory.u32(outPtrAddr >>> 0)[0] = ptr;
        }
        if (outLenAddr) {
            this.host.memory.u32(outLenAddr >>> 0)[0] = len;
        }
    }

    reader(ptr, len) {
        return new BinReader(this.host.memory.u8, ptr >>> 0, len >>> 0);
    }

    trackFuture(futureId, promise, persistent = false) {
        const key = asU64(futureId);
        const tracked = promise.then(
            () => { this.pendingFutures.delete(key); },
            () => { this.pendingFutures.delete(key); },
        );
        if (!persistent) {
            this.pendingFutures.set(key, tracked);
        }
        return tracked;
    }

    async waitForPending() {
        /* A worker must not be torn down while finite WebGPU requests are
         * still waiting to deliver their C callbacks. Device-lost futures are
         * intentionally excluded: they can remain pending for the lifetime
         * of a healthy device. */
        while (this.pendingFutures.size) {
            await Promise.all([...this.pendingFutures.values()]);
        }
    }

    /* ---------- encoding helpers (JS -> C) ---------- */

    encodeLimits(limits) {
        const w = new BinWriter(160);
        for (const f of LIMITS_FIELDS) {
            const v = limits ? limits[f.name] : undefined;
            if (f.type === "u32") {
                w.u32(typeof v === "number" && Number.isFinite(v) ? v : U32_UNDEFINED);
            } else {
                w.u64(typeof v === "number" && Number.isFinite(v) ? BigInt(Math.trunc(v)) : U64_UNDEFINED);
            }
        }
        for (const f of COMPAT_LIMITS_FIELDS) {
            const v = limits ? limits[f.name] : undefined;
            w.u32(typeof v === "number" && Number.isFinite(v) ? v : U32_UNDEFINED);
        }
        return w.bytes();
    }

    encodeFeatures(featureSet, tableName) {
        const list = [];
        if (featureSet && typeof featureSet[Symbol.iterator] === "function") {
            for (const name of featureSet) {
                const code = strEnum(tableName, name, 0);
                if (code !== 0) {
                    list.push(code);
                }
            }
        }
        const w = new BinWriter(4 + list.length * 4);
        w.u32(list.length);
        for (const code of list) {
            w.u32(code);
        }
        return w.bytes();
    }

    encodeAdapterInfo(info) {
        const w = new BinWriter(128);
        w.str(info && info.vendor ? info.vendor : "");
        w.str(info && info.architecture ? info.architecture : "");
        w.str(info && info.device ? info.device : "");
        w.str(info && info.description ? info.description : "");
        const isFallback = !!(info && info.isFallbackAdapter);
        w.u32(isFallback ? ENUM_VAL.adapter_type.CPU : ENUM_VAL.adapter_type.unknown);
        w.u32(info && typeof info.subgroupMinSize === "number" ? info.subgroupMinSize : 0);
        w.u32(info && typeof info.subgroupMaxSize === "number" ? info.subgroupMaxSize : 0);
        return w.bytes();
    }

    encodeCompilationInfo(info) {
        const msgs = info && info.messages ? info.messages : [];
        const w = new BinWriter(64 + msgs.length * 64);
        w.u32(msgs.length);
        for (const m of msgs) {
            w.str(m && m.message ? m.message : "");
            w.u32(strEnum("compilation_message_type", m && m.type, ENUM_VAL.compilation_message_type.info));
            w.u64(m && typeof m.lineNum === "number" ? m.lineNum : 0);
            w.u64(m && typeof m.linePos === "number" ? m.linePos : 0);
            w.u64(m && typeof m.offset === "number" ? m.offset : 0);
            w.u64(m && typeof m.length === "number" ? m.length : 0);
        }
        return w.bytes();
    }

    /* ---------- decoding helpers (C -> JS) ---------- */

    decodeLabel(r, out) {
        const label = r.str();
        if (label) {
            out.label = label;
        }
    }

    /* A decode context: which create() is being decoded, and whether anything
     * in its descriptor could not be translated. Every enum field that the
     * device requires goes through requiredEnum(ctx, ...), which records the
     * first refusal here, so the create() can return the same "no object" a
     * handle-less call would - rather than a plausible-looking object built
     * from values the caller never wrote. */
    decodeContext(owner) {
        return { descriptorOwner: owner, badDescriptor: false,
                 warn: (message) => this.warn(message) };
    }

    /* Blend and stencil fields default to a well-defined behaviour when the
     * enum's zero member is used (a blend component with no operation is the
     * GPU's default replace-with-source), so only an unrecognised NONZERO code
     * is a refusal - the zero case keeps working exactly as before. */
    decodeBlendComponent(r, ctx) {
        const op = optionalEnum("blend_operation", r.u32());
        const src = optionalEnum("blend_factor", r.u32());
        const dst = optionalEnum("blend_factor", r.u32());
        const c = {};
        if (op) c.operation = op.name;
        if (src) c.srcFactor = src.name;
        if (dst) c.dstFactor = dst.name;
        return c;
    }

    decodeStencilFace(r, ctx) {
        const compare = optionalEnum("compare_function", r.u32());
        const failOp = optionalEnum("stencil_operation", r.u32());
        const depthFailOp = optionalEnum("stencil_operation", r.u32());
        const passOp = optionalEnum("stencil_operation", r.u32());
        const s = {};
        if (compare) s.compare = compare.name;
        if (failOp) s.failOp = failOp.name;
        if (depthFailOp) s.depthFailOp = depthFailOp.name;
        if (passOp) s.passOp = passOp.name;
        return s;
    }

    decodeComputePipelineDesc(ptr, len, ctx = this.decodeContext("compute pipeline")) {
        const r = this.reader(ptr, len);
        const desc = {};
        this.decodeLabel(r, desc);
        const layoutId = r.u32();
        desc.layout = layoutId ? this.handles.get(layoutId) : "auto";
        const module = this.handles.get(r.u32());
        const entryPoint = r.str();
        const constants = r.constants();
        const compute = { module };
        if (entryPoint !== undefined) compute.entryPoint = entryPoint;
        if (constants !== undefined) compute.constants = constants;
        desc.compute = compute;
        return desc;
    }

    decodeRenderPipelineDesc(ptr, len, ctx = this.decodeContext("render pipeline")) {
        const r = this.reader(ptr, len);
        const desc = {};
        this.decodeLabel(r, desc);
        const layoutId = r.u32();
        desc.layout = layoutId ? this.handles.get(layoutId) : "auto";

        const vMod = this.handles.get(r.u32());
        const vEntry = r.str();
        const vConst = r.constants();
        const vBufCount = r.u32();
        const buffers = [];
        for (let i = 0; i < vBufCount; i++) {
            const isNull = r.u8val();
            if (isNull) {
                buffers.push(null);
                continue;
            }
            const stepMode = optionalEnum("vertex_step_mode", r.u32());
            const arrayStride = Number(r.u64());
            const attrCount = r.u32();
            const attributes = [];
            for (let j = 0; j < attrCount; j++) {
                /* format is required by the device: an attribute whose format
                 * decodes to nothing used to be pushed as { format: undefined }
                 * and failed as "required member is undefined", an error that
                 * names the JS member and not the WGPUVertexFormat code that
                 * actually caused it. */
                const format = requiredEnum(ctx, "vertex_format", r.u32(),
                    `vertex buffer ${i} attribute ${j} format`);
                const offset = Number(r.u64());
                const shaderLocation = r.u32();
                attributes.push({ format, offset, shaderLocation });
            }
            const vb = { arrayStride, attributes };
            if (stepMode) vb.stepMode = stepMode.name;
            buffers.push(vb);
        }
        const vertex = { module: vMod };
        if (vEntry !== undefined) vertex.entryPoint = vEntry;
        if (vConst !== undefined) vertex.constants = vConst;
        if (buffers.length > 0) vertex.buffers = buffers;
        desc.vertex = vertex;

        const topology = optionalEnum("primitive_topology", r.u32());
        const stripIndexFormat = optionalEnum("index_format", r.u32());
        const frontFace = optionalEnum("front_face", r.u32());
        const cullMode = optionalEnum("cull_mode", r.u32());
        const unclippedDepth = r.u8val() !== 0;
        const primitive = {};
        if (topology) primitive.topology = topology.name;
        if (stripIndexFormat) primitive.stripIndexFormat = stripIndexFormat.name;
        if (frontFace) primitive.frontFace = frontFace.name;
        if (cullMode) primitive.cullMode = cullMode.name;
        if (unclippedDepth) primitive.unclippedDepth = true;
        desc.primitive = primitive;

        if (r.u8val()) {
            const ds = { format: requiredEnum(ctx, "texture_format", r.u32(),
                "depthStencil format") };
            /* WGPUOptionalBool is three-valued and a fourth value is a defect,
             * not "leave it to the default": false/true/Undefined are the only
             * members, and anything else used to be silently read as Unset. */
            const dweCode = r.u32() >>> 0;
            const dwe = optionalBoolField(dweCode);
            if (dwe !== undefined) {
                ds.depthWriteEnabled = dwe;
            } else if (dweCode !== ENUM_VAL.optional_bool.undefined &&
                       dweCode !== U32_UNDEFINED) {
                ctx.badDescriptor = true;
                this.warn(`render pipeline cannot be created: depthStencil ` +
                    `depthWriteEnabled is ${dweCode}, which is not a member of ` +
                    `WGPUOptionalBool (only false, true and Undefined exist).`);
            }
            const depthCompare = optionalEnum("compare_function", r.u32());
            if (depthCompare) ds.depthCompare = depthCompare.name;
            const front = this.decodeStencilFace(r, ctx);
            if (Object.keys(front).length > 0) ds.stencilFront = front;
            const back = this.decodeStencilFace(r, ctx);
            if (Object.keys(back).length > 0) ds.stencilBack = back;
            ds.stencilReadMask = r.u32();
            ds.stencilWriteMask = r.u32();
            ds.depthBias = r.i32();
            ds.depthBiasSlopeScale = r.f32();
            ds.depthBiasClamp = r.f32();
            desc.depthStencil = ds;
        }

        const msCount = r.u32();
        const msMask = r.u32();
        const msAlpha = r.u8val() !== 0;
        const multisample = { mask: msMask };
        if (msCount > 0) multisample.count = msCount;
        if (msAlpha) multisample.alphaToCoverageEnabled = true;
        desc.multisample = multisample;

        if (r.u8val()) {
            const fMod = this.handles.get(r.u32());
            const fEntry = r.str();
            const fConst = r.constants();
            const targetCount = r.u32();
            const targets = [];
            for (let i = 0; i < targetCount; i++) {
                const fmtCode = r.u32();
                if (fmtCode === 0) {
                    targets.push(null);
                    continue;
                }
                const target = { format: requiredEnum(ctx, "texture_format", fmtCode,
                    `fragment target ${i} format`) };
                if (r.u8val()) {
                    target.blend = {
                        color: this.decodeBlendComponent(r, ctx),
                        alpha: this.decodeBlendComponent(r, ctx),
                    };
                }
                target.writeMask = r.u32();
                targets.push(target);
            }
            const fragment = { module: fMod, targets };
            if (fEntry !== undefined) fragment.entryPoint = fEntry;
            if (fConst !== undefined) fragment.constants = fConst;
            desc.fragment = fragment;
        }

        return desc;
    }

    decodeTexelCopyTexture(texId, mip, ox, oy, oz, aspectCode) {
        const info = {
            texture: this.handles.get(texId),
            mipLevel: mip >>> 0,
            origin: { x: ox >>> 0, y: oy >>> 0, z: oz >>> 0 },
        };
        /* Omitting the aspect means 'all', which is the only safe reading of a
         * code that decodes to nothing - but a nonzero code that is not in the
         * table is a defect, because copying the depth aspect when the caller
         * asked for stencil is a silent wrong result, not a missing default. */
        const decoded = optionalEnum("texture_aspect", aspectCode);
        if (decoded) info.aspect = decoded.name;
        else if ((aspectCode >>> 0) !== 0) {
            this.warn(`texel copy aspect is ${aspectCode >>> 0}, which is not a member ` +
                `of ${enumName("texture_aspect")}; the copy used aspect 'all', which may not be ` +
                `what the descriptor meant.`);
        }
        return info;
    }

    decodeTexelCopyLayout(offset, bpr, rpi) {
        const layout = { offset: Number(asU64(offset)) };
        if ((bpr >>> 0) !== U32_UNDEFINED) layout.bytesPerRow = bpr >>> 0;
        if ((rpi >>> 0) !== U32_UNDEFINED) layout.rowsPerImage = rpi >>> 0;
        return layout;
    }

    /* Bridge problems are reported through the host's log so they reach the
     * app (SDL_Log) and the page console. They are warnings rather than
     * exceptions because one bad call must not take the whole runtime down -
     * but they must never be silent: the visible symptom is usually a black
     * canvas or a null pointer, and "error" with no reason is not actionable. */
    warn(message) {
        this.host.emit(`sdlop: WebGPU: ${message}\n`);
    }

    createSurfaceForCanvas(canvas, canvasHandle) {
        if (!canvas || typeof canvas.getContext !== "function") {
            return 0;
        }
        const entry = canvasHandle >= 0 ? this.host.canvases.get(canvasHandle) : null;
        if (entry && entry.contextKind && entry.contextKind !== "webgpu") {
            this.host.emit(`sdlop: cannot create WebGPU surface on canvas already bound to ${entry.contextKind}\n`);
            return 0;
        }
        let ctx = null;
        try {
            ctx = canvas.getContext("webgpu");
        } catch (err) {
            this.host.emit(`sdlop: canvas.getContext('webgpu') failed: ${errorMessage(err)}\n`);
            return 0;
        }
        if (!ctx) {
            return 0;
        }
        if (entry) {
            entry.contextKind = "webgpu";
        }
        const id = this.handles.intern(ctx);
        this.surfaces.set(id, { ctx, canvas, canvasHandle });
        return id;
    }

    /* ---------- wasm import module "wgpu" ---------- */

    makeImports() {
        const self = this;
        const host = this.host;

        return {
            /* availability / GPU singleton */
            wgpu_available() {
                return self.gpu() ? 1 : 0;
            },
            wgpu_has_jspi() {
                return host.jspi ? 1 : 0;
            },
            wgpu_get_preferred_canvas_format() {
                const gpu = self.gpu();
                if (!gpu || typeof gpu.getPreferredCanvasFormat !== "function") {
                    return 0;
                }
                return strEnum("texture_format", gpu.getPreferredCanvasFormat(), 0);
            },
            wgpu_has_wgsl_language_feature(feature) {
                const gpu = self.gpu();
                const name = enumStr("WGSL_language_feature_name", feature);
                if (!gpu || !gpu.wgslLanguageFeatures || !name) {
                    return 0;
                }
                return gpu.wgslLanguageFeatures.has(name) ? 1 : 0;
            },
            wgpu_get_wgsl_language_features(outPtr, outLen) {
                const gpu = self.gpu();
                const bytes = self.encodeFeatures(
                    gpu ? gpu.wgslLanguageFeatures : null,
                    "WGSL_language_feature_name",
                );
                self.writeOutBlob(outPtr, outLen, bytes);
            },

            /* generic handles & labels */
            wgpu_release(id) {
                const key = id >>> 0;
                self.deviceAdapterInfo.delete(key);
                self.surfaces.delete(key);
                self.handles.release(key);
            },
            wgpu_set_label(id, ptr, len) {
                const obj = self.handles.get(id);
                if (!obj) {
                    return;
                }
                try {
                    obj.label = self.readStr(ptr, len) || "";
                } catch {
                    /* GPUCanvasContext has no writable label property */
                }
            },

            /* external JS image/video sources */
            wgpu_ext_from_canvas_handle(canvasHandle) {
                const canvas = host.canvasFor(canvasHandle);
                return canvas ? self.external.intern(canvas) : 0;
            },
            wgpu_ext_query_selector(ptr, len) {
                const doc = host.doc();
                if (!doc || typeof doc.querySelector !== "function") {
                    return 0;
                }
                const sel = self.readStr(ptr, len);
                if (!sel) {
                    return 0;
                }
                try {
                    const el = doc.querySelector(sel);
                    return el ? self.external.intern(el) : 0;
                } catch {
                    return 0;
                }
            },
            wgpu_ext_release(extId) {
                self.external.release(extId);
            },

            /* futures & JSPI timed wait */
            wgpu_drop_future(futureId) {
                self.pendingFutures.delete(asU64(futureId));
            },
            wgpu_wait_any_suspend(idsPtr, count, timeoutNs) {
                const n = count >>> 0;
                const racers = [];
                if (n > 0 && idsPtr) {
                    const view = new BigUint64Array(host.memory.u8.buffer, idsPtr >>> 0, n);
                    for (let i = 0; i < n; i++) {
                        const p = self.pendingFutures.get(view[i]);
                        if (p) {
                            racers.push(p);
                        }
                    }
                }
                const tNs = asU64(timeoutNs);
                if (racers.length === 0) {
                    return Promise.resolve();
                }
                if (tNs === U64_UNDEFINED) {
                    return Promise.race(racers);
                }
                const ms = Number(tNs) / 1e6;
                if (!(ms > 0)) {
                    return Promise.resolve();
                }
                /* Clamp setTimeout delay to signed 32-bit int max (~24.8 days) */
                const clamped = Math.min(Math.ceil(ms), 0x7FFFFFFF);
                let timer = null;
                const timeoutPromise = new Promise((resolve) => {
                    timer = setTimeout(resolve, clamped);
                });
                return Promise.race([...racers, timeoutPromise]).finally(() => {
                    if (timer !== null) {
                        clearTimeout(timer);
                    }
                });
            },

            /* instance / surface */
            wgpu_request_adapter(futureId, descPtr, descLen) {
                const fid = asU64(futureId);
                const gpu = self.gpu();
                if (!gpu || typeof gpu.requestAdapter !== "function") {
                    const p = Promise.resolve().then(() => {
                        const [mp, ml] = self.allocStr("WebGPU (navigator.gpu) is not available");
                        host.callHandler("sdlop_webgpu_on_future_obj", fid,
                            ENUM_VAL.request_adapter_status.unavailable, 0, mp, ml);
                    });
                    self.trackFuture(fid, p);
                    return;
                }
                let options;
                let invalidOptions = false;
                if (descPtr && descLen > 0) {
                    const r = self.reader(descPtr, descLen);
                    options = {};
                    const fl = optionalEnum("feature_level", r.u32());
                    if (fl) options.featureLevel = fl.name;
                    const pp = optionalEnum("power_preference", r.u32());
                    if (pp) options.powerPreference = pp.name;
                    if (r.u8val()) options.forceFallbackAdapter = true;
                    const backend = optionalEnum("backend_type", r.u32());
                    const compatibleSurface = r.u32();
                    const xrCompatible = r.u8val() !== 0;
                    // This runtime only exposes the browser's WebGPU backend;
                    // native-only backend constraints cannot be satisfied here.
                    if (backend && backend.name !== "WebGPU") {
                        invalidOptions = true;
                    }
                    // Browser GPU adapters are inherently compatible with
                    // WebGPU canvas contexts. Still reject stale surface IDs.
                    if (compatibleSurface && !self.surfaces.has(compatibleSurface)) {
                        invalidOptions = true;
                    }
                    if (xrCompatible) options.xrCompatible = true;
                }
                let raw;
                try {
                    raw = invalidOptions ? Promise.resolve(null)
                        : options ? gpu.requestAdapter(options) : gpu.requestAdapter();
                } catch (err) {
                    raw = Promise.reject(err);
                }
                const p = Promise.resolve(raw).then((adapter) => {
                    if (!adapter) {
                        const [mp, ml] = self.allocStr("No compatible WebGPU adapter found");
                        host.callHandler("sdlop_webgpu_on_future_obj", fid,
                            ENUM_VAL.request_adapter_status.unavailable, 0, mp, ml);
                        return;
                    }
                    const id = self.handles.intern(adapter);
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.request_adapter_status.success, id, 0, 0);
                }, (err) => {
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.request_adapter_status.error, 0, mp, ml);
                });
                self.trackFuture(fid, p);
            },
            wgpu_surface_create_from_canvas_handle(canvasHandle) {
                const canvas = host.canvasFor(canvasHandle);
                return self.createSurfaceForCanvas(canvas, canvasHandle);
            },
            wgpu_surface_create_from_selector(ptr, len) {
                const doc = host.doc();
                if (!doc || typeof doc.querySelector !== "function") {
                    return 0;
                }
                const sel = self.readStr(ptr, len);
                if (!sel) {
                    return 0;
                }
                let canvas = null;
                try {
                    canvas = doc.querySelector(sel);
                } catch {
                    return 0;
                }
                if (!canvas) {
                    return 0;
                }
                let matchedHandle = -1;
                for (const [h, entry] of host.canvases) {
                    if (entry.canvas === canvas) {
                        matchedHandle = h;
                        break;
                    }
                }
                return self.createSurfaceForCanvas(canvas, matchedHandle);
            },
            wgpu_surface_configure(surfaceId, descPtr, descLen) {
                const s = self.surfaces.get(surfaceId >>> 0);
                if (!s || !descPtr || !descLen) {
                    return;
                }
                const r = self.reader(descPtr, descLen);
                const device = self.handles.get(r.u32());
                const requestedFormatCode = r.u32();
                const requestedFormat = enumStr("texture_format", requestedFormatCode);
                /* A code the table does not name is not the same as the
                 * Undefined member (0): the first is a broken descriptor, the
                 * second is "you decide". Both used to take the same branch. */
                if (requestedFormat === undefined && (requestedFormatCode >>> 0) !== 0) {
                    self.warn(`surface configure asked for texture format ` +
                        `${requestedFormatCode >>> 0}, which is not a member of ` +
                        `${enumName("texture_format")}; the preferred canvas format was used instead.`);
                }
                const usage = r.u32();
                /* A canvas only presents in the format the browser prefers.
                 * Configure with anything else and the failure is either a
                 * validation error at configure time or - worse - a silently
                 * channel-swapped image, which looks exactly like a shader bug.
                 * Neither is acceptable, so resolve it here and say so. */
                const gpu = self.gpu();
                const preferred = gpu && typeof gpu.getPreferredCanvasFormat === "function"
                    ? gpu.getPreferredCanvasFormat()
                    : undefined;
                let format = requestedFormat;
                if (preferred && requestedFormat !== preferred) {
                    if (requestedFormat === undefined) {
                        /* WGPUTextureFormat_Undefined is 0 and has no canvas
                         * meaning; the only useful reading is "use the one the
                         * browser prefers". */
                        self.warn(`surface configure left the format undefined; using the ` +
                            `preferred '${preferred}'. Ask wgpu_get_preferred_canvas_format().`);
                    } else {
                        self.warn(`canvas format '${requestedFormat}' is not the preferred ` +
                            `'${preferred}'; configuring with '${preferred}' instead. Draw into ` +
                            `it with that format, or ask wgpu_get_preferred_canvas_format().`);
                    }
                    format = preferred;
                }
                const width = r.u32();
                const height = r.u32();
                const vfCount = r.u32();
                const viewFormats = [];
                for (let i = 0; i < vfCount; i++) {
                    const code = r.u32();
                    const f = enumStr("texture_format", code);
                    if (f !== undefined) {
                        viewFormats.push(f);
                    } else if ((code >>> 0) !== 0) {
                        /* Dropping it silently would make the canvas accept a
                         * view format it was never told about; the caller's
                         * createView() then fails much later, somewhere else. */
                        self.warn(`canvas viewFormats[${i}] is texture format ` +
                            `${code >>> 0}, which is not a member of ${enumName("texture_format")}; ` +
                            `it was dropped from the configuration.`);
                    }
                }
                /* The view formats were chosen against the format the caller
                 * ASKED for. When that format is coerced, the view formats
                 * that were derived from it have to move with it - the sRGB
                 * twin is the usual pair, because an sRGB view over a linear
                 * canvas is how a page gets gamma-correct drawing. A view
                 * format tied to the old base but left behind is how
                 * configure() ends up rejecting the whole configuration, which
                 * the surface survives by silently keeping its previous one.
                 *
                 * Only the replaced format and its twin are touched; anything
                 * else the caller listed was never derived from it. */
                if (viewFormats.length > 0 && format !== requestedFormat &&
                    requestedFormat !== undefined) {
                    const twin = (f) => (f.endsWith("-srgb")
                        ? f.slice(0, -"-srgb".length)
                        : `${f}-srgb`);
                    const remapped = viewFormats.map((vf) => {
                        if (vf === requestedFormat) return format;
                        if (vf === twin(requestedFormat)) return twin(format);
                        return vf;
                    });
                    if (remapped.some((v, i) => v !== viewFormats[i])) {
                        self.warn(`canvas view formats remapped for the coerced base format: ` +
                            `[${viewFormats.join(", ")}] -> [${remapped.join(", ")}]`);
                        viewFormats.length = 0;
                        viewFormats.push(...remapped);
                    }
                }
                const alphaModeCode = r.u32();
                /* Only "opaque" and "premultiplied" exist in
                 * GPUCanvasConfiguration; passing "auto", "unpremultiplied" or
                 * "inherit" straight through throws a TypeError on the
                 * configure() call, so they have to be resolved here.
                 * Resolving them is fine - doing it silently is not, because
                 * the caller's compositing choice is what gets changed.
                 *
                 * Decode the raw code, not the name: ENUM_TO_STR for this enum
                 * carries only {1: opaque, 2: premultiplied}, so auto (0),
                 * unpremultiplied (3) and inherit (4) all come back undefined
                 * and are indistinguishable through enumStr(). Using the name
                 * would make "unpremultiplied" look exactly like "auto" and
                 * make the warning below unreachable. */
                const ALPHA_MODES = { 0: "auto", 1: "opaque", 2: "premultiplied",
                                      3: "unpremultiplied", 4: "inherit" };
                const requestedAlpha = ALPHA_MODES[alphaModeCode];
                let alphaMode = "opaque";
                if (requestedAlpha === "premultiplied") {
                    alphaMode = "premultiplied";
                } else if (requestedAlpha === "unpremultiplied" || requestedAlpha === "inherit") {
                    /* These two have no GPUCanvasConfiguration equivalent, and
                     * "unpremultiplied" in particular is a real change in how
                     * the page composites the canvas - so say so rather than
                     * quietly making it opaque. */
                    self.warn(`composite alpha mode '${requestedAlpha}' has no canvas ` +
                        `equivalent; using 'opaque'. The canvas compositor supports only ` +
                        `'opaque' and 'premultiplied'.`);
                }
                /* Everything else - including "auto", the value a caller gets
                 * from WGPU_SURFACE_CONFIGURATION_INIT - becomes "opaque",
                 * which is what an omitted alphaMode resolves to in the
                 * browser. Passing "auto" through would throw: it is not a
                 * GPUCanvasAlphaMode at all. */
                const cfg = {
                    device,
                    format,
                    usage,
                    viewFormats,
                    alphaMode,
                };
                if (r.u8val()) {
                    /* Both have an _Undefined member that means "leave the
                     * default"; an unrecognised nonzero code is a defect and is
                     * reported rather than silently becoming the default. */
                    const csCode = r.u32();
                    const cs = optionalEnum("predefined_color_space", csCode);
                    if (cs) cfg.colorSpace = cs.name;
                    else if ((csCode >>> 0) !== 0) {
                        self.warn(`surface colorSpace is ${csCode >>> 0}, which is not a ` +
                            `member of ${enumName("predefined_color_space")}; the default was used.`);
                    }
                    const tmCode = r.u32();
                    const tm = optionalEnum("tone_mapping_mode", tmCode);
                    if (tm) cfg.toneMapping = { mode: tm.name };
                    else if ((tmCode >>> 0) !== 0) {
                        self.warn(`surface toneMapping mode is ${tmCode >>> 0}, which is not ` +
                            `a member of ${enumName("tone_mapping_mode")}; the default was used.`);
                    }
                }
                /* The backing store has one owner: the window layer, which
                 * sizes it from the logical size and devicePixelRatio
                 * (sdlop.mjs). A surface configure is relative to the window,
                 * so it must not resize the canvas behind that layer's back -
                 * two writers disagree the moment the DPR changes mid-run. If
                 * the requested size disagrees, say so and let the window win;
                 * the app draws into whatever the canvas actually is. */
                if (width > 0 && height > 0 && s.canvas) {
                    const cw = s.canvas.width;
                    const ch = s.canvas.height;
                    if (cw !== width || ch !== height) {
                        self.warn(`surface configure asked for ${width}x${height} but ` +
                            `the canvas is ${cw}x${ch}; keeping the canvas size. Size the ` +
                            `window instead - the window layer owns the backing store.`);
                    }
                }
                try {
                    s.ctx.configure(cfg);
                } catch (err) {
                    /* configure() throws on a configuration the canvas cannot
                     * take - and the surface silently keeps its PREVIOUS
                     * configuration, so the only visible symptom is that the
                     * app's rendering goes somewhere it did not expect. Report
                     * it, naming what was attempted. */
                    self.warn(`surface configure failed: ${errorMessage(err)} ` +
                        `(attempted format '${cfg.format}', alphaMode '${cfg.alphaMode}'); ` +
                        `the surface keeps its previous configuration.`);
                }
            },
            wgpu_surface_unconfigure(surfaceId) {
                const s = self.surfaces.get(surfaceId >>> 0);
                if (s && typeof s.ctx.unconfigure === "function") {
                    s.ctx.unconfigure();
                }
            },
            wgpu_surface_get_current_texture(surfaceId, outStatusPtr) {
                const s = self.surfaces.get(surfaceId >>> 0);
                if (!s) {
                    if (outStatusPtr) {
                        host.memory.u32(outStatusPtr >>> 0)[0] =
                            ENUM_VAL.surface_get_current_texture_status.error;
                    }
                    return 0;
                }
                try {
                    const tex = s.ctx.getCurrentTexture();
                    if (!tex) {
                        self.warn("getCurrentTexture returned no texture " +
                            "(the surface is not configured, or the canvas has zero size)");
                        if (outStatusPtr) {
                            host.memory.u32(outStatusPtr >>> 0)[0] =
                                ENUM_VAL.surface_get_current_texture_status.error;
                        }
                        return 0;
                    }
                    if (outStatusPtr) {
                        host.memory.u32(outStatusPtr >>> 0)[0] =
                            ENUM_VAL.surface_get_current_texture_status.success_optimal;
                    }
                    return self.handles.intern(tex);
                } catch (err) {
                    /* The engine's whole failure mode is a black canvas, so
                     * "error" on its own is not actionable. getCurrentTexture
                     * throws with a reason when the device is lost, the
                     * surface was never configured, or the texture is stale -
                     * carry that reason out. */
                    self.warn(`getCurrentTexture failed: ${errorMessage(err)}`);
                    if (outStatusPtr) {
                        host.memory.u32(outStatusPtr >>> 0)[0] =
                            ENUM_VAL.surface_get_current_texture_status.error;
                    }
                    return 0;
                }
            },
            wgpu_surface_get_configuration(surfaceId, outPtr, outLen) {
                const s = self.surfaces.get(surfaceId >>> 0);
                if (!s || typeof s.ctx.getConfiguration !== "function") {
                    return 0;
                }
                const cfg = s.ctx.getConfiguration();
                if (!cfg) {
                    return 0;
                }
                const vfs = Array.isArray(cfg.viewFormats) ? cfg.viewFormats : [];
                const w = new BinWriter(32 + vfs.length * 4);
                w.u32(strEnum("texture_format", cfg.format, 0));
                w.u32(typeof cfg.usage === "number" ? cfg.usage : 0);
                w.u32(strEnum("predefined_color_space", cfg.colorSpace, ENUM_VAL.predefined_color_space.SRGB));
                w.u32(strEnum("tone_mapping_mode",
                    cfg.toneMapping && cfg.toneMapping.mode,
                    ENUM_VAL.tone_mapping_mode.standard));
                w.u32(strEnum("composite_alpha_mode", cfg.alphaMode, ENUM_VAL.composite_alpha_mode.opaque));
                w.u32(vfs.length);
                for (const vf of vfs) {
                    w.u32(strEnum("texture_format", vf, 0));
                }
                self.writeOutBlob(outPtr, outLen, w.bytes());
                return 1;
            },

            /* adapter */
            wgpu_adapter_get_limits(adapterId, outPtr, outLen) {
                const adapter = self.handles.get(adapterId);
                if (!adapter) return 0;
                self.writeOutBlob(outPtr, outLen, self.encodeLimits(adapter.limits));
                return 1;
            },
            wgpu_adapter_has_feature(adapterId, feature) {
                /* An unrecognised code answers "no", which is the honest
                 * answer to "do you have a feature that does not exist" - but
                 * it is also indistinguishable from "this build lacks it", so
                 * requestDevice() is where an unknown feature is refused. */
                const adapter = self.handles.get(adapterId);
                const name = enumStr("feature_name", feature);
                return adapter && adapter.features && name && adapter.features.has(name) ? 1 : 0;
            },
            wgpu_adapter_get_features(adapterId, outPtr, outLen) {
                const adapter = self.handles.get(adapterId);
                self.writeOutBlob(outPtr, outLen,
                    self.encodeFeatures(adapter ? adapter.features : null, "feature_name"));
            },
            wgpu_adapter_get_info(adapterId, outPtr, outLen) {
                const adapter = self.handles.get(adapterId);
                if (!adapter) return 0;
                self.writeOutBlob(outPtr, outLen, self.encodeAdapterInfo(adapter.info));
                return 1;
            },
            wgpu_adapter_request_device(adapterId, reqFutureId, lostFutureId, hasUncapturedCb, descPtr, descLen) {
                const rfid = asU64(reqFutureId);
                const lfid = asU64(lostFutureId);
                const adapter = self.handles.get(adapterId);
                if (!adapter) {
                    const p = Promise.resolve().then(() => {
                        const [mp, ml] = self.allocStr("Invalid WGPUAdapter handle");
                        host.callHandler("sdlop_webgpu_on_future_obj", rfid,
                            ENUM_VAL.request_device_status.error, 0, mp, ml);
                    });
                    self.trackFuture(rfid, p);
                    return;
                }
                let desc;
                const ctx = self.decodeContext("device");
                if (descPtr && descLen > 0) {
                    const r = self.reader(descPtr, descLen);
                    desc = {};
                    self.decodeLabel(r, desc);
                    const fCount = r.u32();
                    if (fCount > 0) {
                        const requiredFeatures = [];
                        for (let i = 0; i < fCount; i++) {
                            const code = r.u32();
                            const f = optionalEnum("feature_name", code);
                            if (f) {
                                requiredFeatures.push(f.name);
                            } else {
                                /* Dropping a required feature is the difference
                                 * between a device that can run the app and one
                                 * that fails later inside a shader, so say it. */
                                ctx.badDescriptor = true;
                                self.warn(`device cannot be created: required feature ` +
                                    `${code >>> 0} is not a member of ${enumName("feature_name")}.`);
                            }
                        }
                        desc.requiredFeatures = requiredFeatures;
                    }
                    if (r.u8val()) {
                        const requiredLimits = Object.create(null);
                        let any = false;
                        for (const f of LIMITS_FIELDS) {
                            if (f.type === "u32") {
                                const v = r.u32();
                                if (v !== U32_UNDEFINED) {
                                    requiredLimits[f.name] = v;
                                    any = true;
                                }
                            } else {
                                const v = r.u64();
                                if (v !== U64_UNDEFINED) {
                                    requiredLimits[f.name] = Number(v);
                                    any = true;
                                }
                            }
                        }
                        if (r.u8val()) {
                            for (const f of COMPAT_LIMITS_FIELDS) {
                                const v = r.u32();
                                if (v !== U32_UNDEFINED) {
                                    requiredLimits[f.name] = v;
                                    any = true;
                                }
                            }
                        }
                        if (any) {
                            desc.requiredLimits = requiredLimits;
                        }
                    }
                    const qLabel = r.str();
                    if (qLabel) {
                        desc.defaultQueue = { label: qLabel };
                    }
                }
                let raw;
                try {
                    raw = ctx.badDescriptor
                        ? Promise.reject(new Error("device descriptor could not be " +
                            "translated (see the log)"))
                        : desc ? adapter.requestDevice(desc) : adapter.requestDevice();
                } catch (err) {
                    raw = Promise.reject(err);
                }
                const adapterInfoSnapshot = adapter.info || null;
                const p = Promise.resolve(raw).then((device) => {
                    const devId = self.handles.intern(device);
                    if (adapterInfoSnapshot) {
                        self.deviceAdapterInfo.set(devId, adapterInfoSnapshot);
                    }
                    if (typeof device.addEventListener === "function") {
                        device.addEventListener("uncapturederror", (event) => {
                            if (hasUncapturedCb && event && typeof event.preventDefault === "function") {
                                event.preventDefault();
                            }
                            const err = event ? event.error : null;
                            const errType = classifyError(err);
                            const [mp, ml] = self.allocStr(errorMessage(err));
                            host.callHandler("sdlop_webgpu_on_uncaptured_error",
                                devId, errType, mp, ml);
                        });
                    }
                    if (device.lost && typeof device.lost.then === "function") {
                        const lostPromise = device.lost.then((info) => {
                            const reason = info && info.reason === "destroyed"
                                ? ENUM_VAL.device_lost_reason.destroyed
                                : ENUM_VAL.device_lost_reason.unknown;
                            const [mp, ml] = self.allocStr(info && info.message ? info.message : "");
                            host.callHandler("sdlop_webgpu_on_future_obj", lfid, reason, 0, mp, ml);
                        }, (err) => {
                            const [mp, ml] = self.allocStr(errorMessage(err));
                            host.callHandler("sdlop_webgpu_on_future_obj", lfid,
                                ENUM_VAL.device_lost_reason.unknown, 0, mp, ml);
                        });
                        self.trackFuture(lfid, lostPromise, true);
                    }
                    host.callHandler("sdlop_webgpu_on_future_obj", rfid,
                        ENUM_VAL.request_device_status.success, devId, 0, 0);
                }, (err) => {
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_future_obj", rfid,
                        ENUM_VAL.request_device_status.error, 0, mp, ml);
                });
                self.trackFuture(rfid, p);
            },

            /* device */
            wgpu_device_get_limits(deviceId, outPtr, outLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                self.writeOutBlob(outPtr, outLen, self.encodeLimits(dev.limits));
                return 1;
            },
            wgpu_device_has_feature(deviceId, feature) {
                const dev = self.handles.get(deviceId);
                const name = enumStr("feature_name", feature);
                return dev && dev.features && name && dev.features.has(name) ? 1 : 0;
            },
            wgpu_device_get_features(deviceId, outPtr, outLen) {
                const dev = self.handles.get(deviceId);
                self.writeOutBlob(outPtr, outLen,
                    self.encodeFeatures(dev ? dev.features : null, "feature_name"));
            },
            wgpu_device_get_adapter_info(deviceId, outPtr, outLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const info = dev.adapterInfo || self.deviceAdapterInfo.get(deviceId >>> 0) || null;
                self.writeOutBlob(outPtr, outLen, self.encodeAdapterInfo(info));
                return 1;
            },
            wgpu_device_get_queue(deviceId) {
                const dev = self.handles.get(deviceId);
                return dev && dev.queue ? self.handles.intern(dev.queue) : 0;
            },
            wgpu_device_destroy(deviceId) {
                const dev = self.handles.get(deviceId);
                if (dev && typeof dev.destroy === "function") {
                    dev.destroy();
                }
            },
            wgpu_device_push_error_scope(deviceId, filter) {
                const dev = self.handles.get(deviceId);
                /* A dropped push does not fail alone: it leaves the matching
                 * pop() to observe the NEXT scope's errors, or none at all -
                 * a validation check that silently stopped checking. */
                const decoded = optionalEnum("error_filter", filter);
                if (!decoded) {
                    self.warn(`error scope was not pushed: filter ${filter >>> 0} is ` +
                        `not a member of ${enumName("error_filter")}. The matching pop will not ` +
                        `report what this scope was meant to catch.`);
                    return;
                }
                if (dev) {
                    dev.pushErrorScope(decoded.name);
                }
            },
            wgpu_device_pop_error_scope(deviceId, futureId) {
                const fid = asU64(futureId);
                const dev = self.handles.get(deviceId);
                if (!dev) {
                    const p = Promise.resolve().then(() => {
                        const [mp, ml] = self.allocStr("Invalid WGPUDevice handle");
                        host.callHandler("sdlop_webgpu_on_pop_error_scope", fid,
                            ENUM_VAL.pop_error_scope_status.error,
                            ENUM_VAL.error_type.unknown, mp, ml);
                    });
                    self.trackFuture(fid, p);
                    return;
                }
                let raw;
                try {
                    raw = dev.popErrorScope();
                } catch (err) {
                    raw = Promise.reject(err);
                }
                const p = Promise.resolve(raw).then((err) => {
                    const errType = classifyError(err);
                    const [mp, ml] = err ? self.allocStr(errorMessage(err)) : [0, 0];
                    host.callHandler("sdlop_webgpu_on_pop_error_scope", fid,
                        ENUM_VAL.pop_error_scope_status.success, errType, mp, ml);
                }, (err) => {
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_pop_error_scope", fid,
                        ENUM_VAL.pop_error_scope_status.error,
                        ENUM_VAL.error_type.unknown, mp, ml);
                });
                self.trackFuture(fid, p);
            },
            wgpu_device_create_buffer(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                desc.usage = r.u32();
                desc.size = Number(r.u64());
                desc.mappedAtCreation = r.u8val() !== 0;
                try {
                    return self.handles.intern(dev.createBuffer(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createBuffer failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_texture(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                /* The format is needed later, when this texture is used as a
                 * depth/stencil attachment: a format with no stencil aspect
                 * rejects any stencil op, so the bridge has to know which
                 * aspects exist. remembered below once decoded. */
                let rememberedFormat;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                desc.usage = r.u32();
                const ctx = self.decodeContext("texture");
                const dim = optionalEnum("texture_dimension", r.u32());
                if (dim) desc.dimension = dim.name;
                desc.size = {
                    width: r.u32(),
                    height: r.u32(),
                    depthOrArrayLayers: r.u32(),
                };
                /* The format is required and is remembered for the depth/
                 * stencil aspect logic below: an undecodable one must not
                 * become a texture that createTexture() then rejects for
                 * "required member format is undefined", and must not be
                 * remembered as if it were a real format either. */
                desc.format = requiredEnum(ctx, "texture_format", r.u32(), "format");
                rememberedFormat = desc.format;
                if (ctx.badDescriptor) {
                    /* Still consume the rest of the descriptor so the reader is
                     * not left mid-structure, but do not create anything. */
                    return 0;
                }
                const mipLevelCount = r.u32();
                if (mipLevelCount > 0) desc.mipLevelCount = mipLevelCount;
                const sampleCount = r.u32();
                if (sampleCount > 0) desc.sampleCount = sampleCount;
                const vfCount = r.u32();
                if (vfCount > 0) {
                    const viewFormats = [];
                    for (let i = 0; i < vfCount; i++) {
                        const code = r.u32();
                        const f = requiredEnum(ctx, "texture_format", code,
                            `viewFormats[${i}]`);
                        if (f !== undefined) viewFormats.push(f);
                    }
                    desc.viewFormats = viewFormats;
                }
                const tbvd = optionalEnum("texture_view_dimension", r.u32());
                if (tbvd) desc.textureBindingViewDimension = tbvd.name;
                try {
                    const texture = dev.createTexture(desc);
                    /* Tag it: a later depth/stencil attachment needs to know
                     * whether this format even has a stencil aspect. A property
                     * on the texture is enough - it survives into createView(),
                     * which gets its view from the same texture. */
                    if (texture && rememberedFormat) texture.__sdlopFormat = rememberedFormat;
                    return self.handles.intern(texture);
                } catch (err) {
                    host.emit(`sdlop: device.createTexture failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_sampler(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                let desc;
                if (descPtr && descLen > 0) {
                    const r = self.reader(descPtr, descLen);
                    desc = {};
                    self.decodeLabel(r, desc);
                    /* Address and filter modes have an _Undefined member but
                     * no default the device will accept: 'clamp-to-edge' is
                     * the sensible default and 'undefined' is a real member,
                     * so an undecodable code is refused rather than turned
                     * into whichever mode happens to be listed first. */
                    const ctx = self.decodeContext("sampler");
                    const amU = requiredEnum(ctx, "address_mode", r.u32(), "addressModeU");
                    const amV = requiredEnum(ctx, "address_mode", r.u32(), "addressModeV");
                    const amW = requiredEnum(ctx, "address_mode", r.u32(), "addressModeW");
                    const mag = requiredEnum(ctx, "filter_mode", r.u32(), "magFilter");
                    const min = requiredEnum(ctx, "filter_mode", r.u32(), "minFilter");
                    const mip = requiredEnum(ctx, "mipmap_filter_mode", r.u32(), "mipmapFilter");
                    const lodMin = r.f32();
                    const lodMax = r.f32();
                    const cmp = optionalEnum("compare_function", r.u32());
                    const maxAniso = r.u32();
                    if (amU !== undefined) desc.addressModeU = amU;
                    if (amV !== undefined) desc.addressModeV = amV;
                    if (amW !== undefined) desc.addressModeW = amW;
                    if (mag !== undefined) desc.magFilter = mag;
                    if (min !== undefined) desc.minFilter = min;
                    if (mip !== undefined) desc.mipmapFilter = mip;
                    if (!Number.isNaN(lodMin)) desc.lodMinClamp = lodMin;
                    if (!Number.isNaN(lodMax)) desc.lodMaxClamp = lodMax;
                    if (cmp) desc.compare = cmp.name;
                    if (maxAniso > 0) desc.maxAnisotropy = maxAniso;
                    if (ctx.badDescriptor) return 0;
                }
                try {
                    return self.handles.intern(desc ? dev.createSampler(desc) : dev.createSampler());
                } catch (err) {
                    host.emit(`sdlop: device.createSampler failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_bind_group_layout(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                const ctx = self.decodeContext("bind group layout");
                const count = r.u32();
                const entries = [];
                for (let i = 0; i < count; i++) {
                    const binding = r.u32();
                    const visibility = r.u32();
                    const bindingArraySize = r.u32();
                    const kind = r.u8val();
                    const entry = { binding, visibility };
                    if (bindingArraySize > 0) {
                        entry.bindingArraySize = bindingArraySize;
                    }
                    if (kind === 1) {
                        const type = optionalEnum("buffer_binding_type", r.u32());
                        const hasDynamicOffset = r.u8val() !== 0;
                        const minBindingSize = Number(r.u64());
                        const b = { hasDynamicOffset, minBindingSize };
                        if (type) b.type = type.name;
                        entry.buffer = b;
                    } else if (kind === 2) {
                        const type = optionalEnum("sampler_binding_type", r.u32());
                        const s = {};
                        if (type) s.type = type.name;
                        entry.sampler = s;
                    } else if (kind === 3) {
                        const sampleType = optionalEnum("texture_sample_type", r.u32());
                        const viewDimension = optionalEnum("texture_view_dimension", r.u32());
                        const multisampled = r.u8val() !== 0;
                        const t = { multisampled };
                        if (sampleType) t.sampleType = sampleType.name;
                        if (viewDimension) t.viewDimension = viewDimension.name;
                        entry.texture = t;
                    } else if (kind === 4) {
                        const access = optionalEnum("storage_texture_access", r.u32());
                        /* format is required on a storage texture binding and
                         * was being written as undefined - the device then
                         * rejects the LAYOUT with an error that names the JS
                         * member rather than the WGPUTextureFormat code. */
                        const format = requiredEnum(ctx, "texture_format", r.u32(),
                            `storage texture binding ${binding} format`);
                        const viewDimension = optionalEnum("texture_view_dimension", r.u32());
                        const st = { format };
                        if (access) st.access = access.name;
                        if (viewDimension) st.viewDimension = viewDimension.name;
                        entry.storageTexture = st;
                    } else if (kind === 5) {
                        entry.externalTexture = {};
                    }
                    entries.push(entry);
                }
                desc.entries = entries;
                if (ctx.badDescriptor) return 0;
                try {
                    return self.handles.intern(dev.createBindGroupLayout(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createBindGroupLayout failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_bind_group(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                desc.layout = self.handles.get(r.u32());
                const count = r.u32();
                const entries = [];
                for (let i = 0; i < count; i++) {
                    const binding = r.u32();
                    const kind = r.u8val();
                    let resource = null;
                    if (kind === 1) {
                        const buffer = self.handles.get(r.u32());
                        const offset = Number(r.u64());
                        const size = u64ToOptNum(r.u64());
                        resource = size === undefined ? { buffer, offset } : { buffer, offset, size };
                    } else if (kind === 2 || kind === 3 || kind === 4) {
                        resource = self.handles.get(r.u32());
                    }
                    entries.push({ binding, resource });
                }
                desc.entries = entries;
                try {
                    return self.handles.intern(dev.createBindGroup(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createBindGroup failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_pipeline_layout(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                const count = r.u32();
                const bindGroupLayouts = [];
                for (let i = 0; i < count; i++) {
                    const id = r.u32();
                    bindGroupLayouts.push(id ? self.handles.get(id) : null);
                }
                desc.bindGroupLayouts = bindGroupLayouts;
                const immediateSize = r.u32();
                if (immediateSize > 0) {
                    desc.immediateSize = immediateSize;
                }
                try {
                    return self.handles.intern(dev.createPipelineLayout(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createPipelineLayout failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_shader_module(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                const srcKind = r.u8val();
                if (srcKind === 1) {
                    desc.code = r.str() || "";
                } else if (srcKind === 2) {
                    host.emit("sdlop: browser WebGPU does not support SPIR-V shader sources (use WGSL)\n");
                    return 0;
                } else {
                    desc.code = "";
                }
                try {
                    return self.handles.intern(dev.createShaderModule(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createShaderModule failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_compute_pipeline(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                try {
                    const ctx = self.decodeContext("compute pipeline");
                    const desc = self.decodeComputePipelineDesc(descPtr, descLen, ctx);
                    if (ctx.badDescriptor) return 0;
                    return self.handles.intern(dev.createComputePipeline(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createComputePipeline failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_compute_pipeline_async(deviceId, futureId, descPtr, descLen) {
                const fid = asU64(futureId);
                const dev = self.handles.get(deviceId);
                let raw;
                if (!dev) {
                    raw = Promise.reject(new Error("Invalid WGPUDevice handle"));
                } else {
                    try {
                        const ctx = self.decodeContext("compute pipeline");
                        const desc = self.decodeComputePipelineDesc(descPtr, descLen, ctx);
                        /* Reported by requiredEnum(); the future is resolved
                         * with a failure the same way a device-side compile
                         * error would be, because that is what the caller is
                         * already prepared to handle. */
                        raw = ctx.badDescriptor
                            ? Promise.reject(new Error(`${ctx.descriptorOwner} descriptor ` +
                                `could not be translated (see the log)`))
                            : dev.createComputePipelineAsync(desc);
                    } catch (err) {
                        raw = Promise.reject(err);
                    }
                }
                const p = Promise.resolve(raw).then((pipeline) => {
                    const id = self.handles.intern(pipeline);
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.create_pipeline_async_status.success, id, 0, 0);
                }, (err) => {
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        pipelineErrorStatus(err), 0, mp, ml);
                });
                self.trackFuture(fid, p);
            },
            wgpu_device_create_render_pipeline(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                try {
                    const ctx = self.decodeContext("render pipeline");
                    const desc = self.decodeRenderPipelineDesc(descPtr, descLen, ctx);
                    if (ctx.badDescriptor) return 0;
                    return self.handles.intern(dev.createRenderPipeline(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createRenderPipeline failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_render_pipeline_async(deviceId, futureId, descPtr, descLen) {
                const fid = asU64(futureId);
                const dev = self.handles.get(deviceId);
                let raw;
                if (!dev) {
                    raw = Promise.reject(new Error("Invalid WGPUDevice handle"));
                } else {
                    try {
                        const ctx = self.decodeContext("render pipeline");
                        const desc = self.decodeRenderPipelineDesc(descPtr, descLen, ctx);
                        raw = ctx.badDescriptor
                            ? Promise.reject(new Error(`${ctx.descriptorOwner} descriptor ` +
                                `could not be translated (see the log)`))
                            : dev.createRenderPipelineAsync(desc);
                    } catch (err) {
                        raw = Promise.reject(err);
                    }
                }
                const p = Promise.resolve(raw).then((pipeline) => {
                    const id = self.handles.intern(pipeline);
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.create_pipeline_async_status.success, id, 0, 0);
                }, (err) => {
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        pipelineErrorStatus(err), 0, mp, ml);
                });
                self.trackFuture(fid, p);
            },
            wgpu_device_create_command_encoder(deviceId, labelPtr, labelLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const label = self.readStr(labelPtr, labelLen);
                const enc = label ? dev.createCommandEncoder({ label }) : dev.createCommandEncoder();
                return self.handles.intern(enc);
            },
            wgpu_device_create_render_bundle_encoder(deviceId, descPtr, descLen) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                const count = r.u32();
                const colorFormats = [];
                const ctx = self.decodeContext("render bundle encoder");
                for (let i = 0; i < count; i++) {
                    const f = r.u32();
                    /* 0 is the sentinel for "no attachment at this slot"; any
                     * other value must name a format. */
                    colorFormats.push(f ? requiredEnum(ctx, "texture_format", f,
                        `colorFormats[${i}]`) : null);
                }
                desc.colorFormats = colorFormats;
                const dsFmt = optionalEnum("texture_format", r.u32());
                if (dsFmt) desc.depthStencilFormat = dsFmt.name;
                const sampleCount = r.u32();
                if (sampleCount > 0) desc.sampleCount = sampleCount;
                if (r.u8val()) desc.depthReadOnly = true;
                if (r.u8val()) desc.stencilReadOnly = true;
                if (ctx.badDescriptor) return 0;
                try {
                    return self.handles.intern(dev.createRenderBundleEncoder(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createRenderBundleEncoder failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_create_query_set(deviceId, labelPtr, labelLen, type, count) {
                const dev = self.handles.get(deviceId);
                if (!dev) return 0;
                const ctx = self.decodeContext("query set");
                const desc = {
                    type: requiredEnum(ctx, "query_type", type, "type"),
                    count: count >>> 0,
                };
                const label = self.readStr(labelPtr, labelLen);
                if (label) desc.label = label;
                if (ctx.badDescriptor) return 0;
                try {
                    return self.handles.intern(dev.createQuerySet(desc));
                } catch (err) {
                    host.emit(`sdlop: device.createQuerySet failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_device_import_external_texture(deviceId, labelPtr, labelLen, sourceExtId, colorSpace) {
                const dev = self.handles.get(deviceId);
                const source = self.external.get(sourceExtId);
                if (!dev || !source || typeof dev.importExternalTexture !== "function") {
                    return 0;
                }
                const desc = { source };
                const label = self.readStr(labelPtr, labelLen);
                if (label) desc.label = label;
                const cs = optionalEnum("predefined_color_space", colorSpace);
                if (cs) desc.colorSpace = cs.name;
                try {
                    return self.handles.intern(dev.importExternalTexture(desc));
                } catch (err) {
                    host.emit(`sdlop: device.importExternalTexture failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },

            /* buffer */
            wgpu_buffer_map_async(bufferId, futureId, mode, offset, size) {
                const fid = asU64(futureId);
                const buf = self.handles.get(bufferId);
                let raw;
                if (!buf) {
                    raw = Promise.reject(new Error("Invalid WGPUBuffer handle"));
                } else {
                    const offNum = Number(asU64(offset));
                    const sizeNum = u64ToOptNum(size);
                    try {
                        raw = sizeNum === undefined
                            ? buf.mapAsync(mode >>> 0, offNum)
                            : buf.mapAsync(mode >>> 0, offNum, sizeNum);
                    } catch (err) {
                        raw = Promise.reject(err);
                    }
                }
                const p = Promise.resolve(raw).then(() => {
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.map_async_status.success, 0, 0, 0);
                }, (err) => {
                    const status = err && err.name === "AbortError"
                        ? ENUM_VAL.map_async_status.aborted
                        : ENUM_VAL.map_async_status.error;
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_future_obj", fid, status, 0, mp, ml);
                });
                self.trackFuture(fid, p);
            },
            wgpu_buffer_get_mapped_range(bufferId, offset, size, dstPtr) {
                const buf = self.handles.get(bufferId);
                if (!buf) return 0;
                const offNum = Number(asU64(offset));
                const sizeNum = Number(asU64(size));
                let ab;
                try {
                    ab = buf.getMappedRange(offNum, sizeNum);
                } catch (err) {
                    /* getMappedRange throws for an unmapped buffer, a range
                     * outside the mapped area, or a detach. Returning 0 and
                     * saying nothing leaves the caller with a null pointer and
                     * no way to tell which of those it was. */
                    self.warn(`getMappedRange(${offNum}, ${sizeNum}) failed: ` +
                        `${errorMessage(err)}`);
                    return 0;
                }
                if (sizeNum > 0 && dstPtr) {
                    host.memory.u8.set(new Uint8Array(ab, 0, sizeNum), dstPtr >>> 0);
                }
                return self.mappedRanges.intern(ab);
            },
            wgpu_buffer_flush_mapped_range(rangeId, srcPtr, size) {
                const ab = self.mappedRanges.get(rangeId);
                const n = size >>> 0;
                if (ab && n > 0 && srcPtr) {
                    try {
                        new Uint8Array(ab, 0, n).set(host.memory.bytes(srcPtr >>> 0, n));
                    } catch {
                        /* ArrayBuffer already detached (e.g. device lost) */
                    }
                }
                self.mappedRanges.release(rangeId);
            },
            wgpu_buffer_drop_mapped_range(rangeId) {
                self.mappedRanges.release(rangeId);
            },
            wgpu_buffer_read_mapped_range(bufferId, offset, dstPtr, size) {
                const buf = self.handles.get(bufferId);
                if (!buf) return 0;
                const offNum = Number(asU64(offset));
                const n = size >>> 0;
                try {
                    const ab = buf.getMappedRange(offNum, n);
                    if (n > 0 && dstPtr) {
                        host.memory.u8.set(new Uint8Array(ab, 0, n), dstPtr >>> 0);
                    }
                    return 1;
                } catch {
                    return 0;
                }
            },
            wgpu_buffer_write_mapped_range(bufferId, offset, srcPtr, size) {
                const buf = self.handles.get(bufferId);
                if (!buf) return 0;
                const offNum = Number(asU64(offset));
                const n = size >>> 0;
                try {
                    const ab = buf.getMappedRange(offNum, n);
                    if (n > 0 && srcPtr) {
                        new Uint8Array(ab, 0, n).set(host.memory.bytes(srcPtr >>> 0, n));
                    }
                    return 1;
                } catch {
                    return 0;
                }
            },
            wgpu_buffer_unmap(bufferId) {
                const buf = self.handles.get(bufferId);
                if (buf) buf.unmap();
            },
            wgpu_buffer_destroy(bufferId) {
                const buf = self.handles.get(bufferId);
                if (buf) buf.destroy();
            },
            wgpu_buffer_get_size(bufferId) {
                const buf = self.handles.get(bufferId);
                return buf ? BigInt(buf.size) : 0n;
            },
            wgpu_buffer_get_usage(bufferId) {
                const buf = self.handles.get(bufferId);
                return buf ? (buf.usage >>> 0) : 0;
            },
            wgpu_buffer_get_map_state(bufferId) {
                const buf = self.handles.get(bufferId);
                return buf
                    ? strEnum("buffer_map_state", buf.mapState, ENUM_VAL.buffer_map_state.unmapped)
                    : ENUM_VAL.buffer_map_state.unmapped;
            },

            /* texture */
            wgpu_texture_create_view(textureId, descPtr, descLen) {
                const tex = self.handles.get(textureId);
                if (!tex) return 0;
                let desc;
                /* The decoded aspect NAME, or undefined when the caller did not
                 * name one. Declared out here because it is recorded on the view
                 * below, which happens whether or not a descriptor was passed. */
                let aspect;
                if (descPtr && descLen > 0) {
                    const r = self.reader(descPtr, descLen);
                    desc = {};
                    self.decodeLabel(r, desc);
                    /* Undefined (0) is a real member here and means "inherit
                     * the texture's format", which is the common case - but a
                     * code that is not in the table at all must not take that
                     * same branch, or a view asking for a specific format
                     * silently gets the texture's. */
                    const fmtCode = r.u32();
                    const fmt = enumStr("texture_format", fmtCode);
                    if (fmt !== undefined) {
                        desc.format = fmt;
                    } else if ((fmtCode >>> 0) !== 0) {
                        self.warn(`texture view cannot be created: format ` +
                            `${fmtCode >>> 0} is not a member of ${enumName("texture_format")}.`);
                        return 0;
                    }
                    const dim = optionalEnum("texture_view_dimension", r.u32());
                    if (dim) desc.dimension = dim.name;
                    desc.baseMipLevel = r.u32();
                    const mipCount = r.u32();
                    if (mipCount !== U32_UNDEFINED) desc.mipLevelCount = mipCount;
                    desc.baseArrayLayer = r.u32();
                    const layerCount = r.u32();
                    if (layerCount !== U32_UNDEFINED) desc.arrayLayerCount = layerCount;
                    const aspectCode = r.u32();
                    aspect = enumStr("texture_aspect", aspectCode);
                    if (aspect !== undefined) {
                        desc.aspect = aspect;
                    } else if ((aspectCode >>> 0) !== 0) {
                        /* Omitting it means 'all'. A code outside the table
                         * would therefore silently widen the view to every
                         * aspect instead of selecting one - the opposite of
                         * what was asked. */
                        self.warn(`texture view cannot be created: aspect code ` +
                            `${aspectCode >>> 0} is not a member of ${enumName("texture_aspect")} ` +
                            `('all' would not be what the descriptor asked for).`);
                        return 0;
                    }
                    const usage = r.u32();
                    if (usage !== 0) desc.usage = usage;
                    if (r.u8val()) {
                        /* Undefined swizzles are the identity swizzle ("rgba"),
                         * which is the default anyway; a code outside the table
                         * is not identity and must not quietly become it. */
                        const ident = ["r", "g", "b", "a"];
                        let bad = 0;
                        const parts = ident.map((fallback, k) => {
                            const code = r.u32();
                            const name = enumStr("component_swizzle", code);
                            if (name !== undefined) return name;
                            if ((code >>> 0) !== 0) bad++;
                            return fallback;
                        });
                        if (bad > 0) {
                            self.warn(`texture view cannot be created: ${bad} swizzle ` +
                                `component(s) are not members of ${enumName("component_swizzle")}; ` +
                                `an identity swizzle is not what the descriptor said.`);
                            return 0;
                        }
                        desc.swizzle = parts.join("");
                    }
                }
                try {
                    const view = desc ? tex.createView(desc) : tex.createView();
                    /* The view carries its OWN effective format and aspect, not
                     * the texture's. A view may override the format (through a
                     * viewFormats entry on the texture) and may select a subset
                     * of the aspects, and a render pass has to describe the
                     * aspects the view it is given actually exposes - so the
                     * base format is the wrong thing to consult. */
                    if (view) {
                        view.__sdlopFormat = (desc && desc.format) || tex.__sdlopFormat;
                        view.__sdlopAspect = (desc && desc.aspect) || "all";
                        /* The raw code too. A code outside the table means
                         * createView() fell back to 'all', which would read as
                         * "the view exposes everything" when in fact the
                         * caller asked for something that does not exist. */
                        view.__sdlopAspectName = aspect;
                    }
                    return self.handles.intern(view);
                } catch (err) {
                    host.emit(`sdlop: texture.createView failed: ${errorMessage(err)}\n`);
                    return 0;
                }
            },
            wgpu_texture_destroy(textureId) {
                const tex = self.handles.get(textureId);
                if (tex) tex.destroy();
            },
            wgpu_texture_get_width(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? (tex.width >>> 0) : 0;
            },
            wgpu_texture_get_height(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? (tex.height >>> 0) : 0;
            },
            wgpu_texture_get_depth_or_array_layers(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? (tex.depthOrArrayLayers >>> 0) : 0;
            },
            wgpu_texture_get_mip_level_count(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? (tex.mipLevelCount >>> 0) : 0;
            },
            wgpu_texture_get_sample_count(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? (tex.sampleCount >>> 0) : 0;
            },
            wgpu_texture_get_dimension(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? strEnum("texture_dimension", tex.dimension, 0) : 0;
            },
            wgpu_texture_get_texture_binding_view_dimension(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? strEnum("texture_view_dimension", tex.textureBindingViewDimension, 0) : 0;
            },
            wgpu_texture_get_format(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? strEnum("texture_format", tex.format, 0) : 0;
            },
            wgpu_texture_get_usage(textureId) {
                const tex = self.handles.get(textureId);
                return tex ? (tex.usage >>> 0) : 0;
            },

            /* shader module / pipeline / query set */
            wgpu_shader_module_get_compilation_info(shaderId, futureId) {
                const fid = asU64(futureId);
                const mod = self.handles.get(shaderId);
                let raw;
                if (!mod || typeof mod.getCompilationInfo !== "function") {
                    raw = Promise.resolve({ messages: [] });
                } else {
                    try {
                        raw = mod.getCompilationInfo();
                    } catch (err) {
                        raw = Promise.reject(err);
                    }
                }
                const p = Promise.resolve(raw).then((info) => {
                    const [dp, dl] = self.allocBytes(self.encodeCompilationInfo(info));
                    host.callHandler("sdlop_webgpu_on_compilation_info", fid,
                        ENUM_VAL.compilation_info_request_status.success, dp, dl);
                }, () => {
                    const [dp, dl] = self.allocBytes(self.encodeCompilationInfo(null));
                    host.callHandler("sdlop_webgpu_on_compilation_info", fid,
                        ENUM_VAL.compilation_info_request_status.success, dp, dl);
                });
                self.trackFuture(fid, p);
            },
            wgpu_pipeline_get_bind_group_layout(pipelineId, groupIndex) {
                const pipe = self.handles.get(pipelineId);
                if (!pipe) return 0;
                try {
                    return self.handles.intern(pipe.getBindGroupLayout(groupIndex >>> 0));
                } catch {
                    return 0;
                }
            },
            wgpu_query_set_destroy(qsId) {
                const qs = self.handles.get(qsId);
                if (qs) qs.destroy();
            },
            wgpu_query_set_get_type(qsId) {
                const qs = self.handles.get(qsId);
                return qs ? strEnum("query_type", qs.type, 0) : 0;
            },
            wgpu_query_set_get_count(qsId) {
                const qs = self.handles.get(qsId);
                return qs ? (qs.count >>> 0) : 0;
            },

            /* queue */
            wgpu_queue_submit(queueId, cmdIdsPtr, count) {
                const queue = self.handles.get(queueId);
                if (!queue) return;
                const n = count >>> 0;
                const cmds = new Array(n);
                if (n > 0 && cmdIdsPtr) {
                    const ids = host.memory.u32(cmdIdsPtr >>> 0, n);
                    for (let i = 0; i < n; i++) {
                        cmds[i] = self.handles.get(ids[i]);
                    }
                }
                queue.submit(cmds);
            },
            wgpu_queue_on_submitted_work_done(queueId, futureId) {
                const fid = asU64(futureId);
                const queue = self.handles.get(queueId);
                let raw;
                if (!queue) {
                    raw = Promise.reject(new Error("Invalid WGPUQueue handle"));
                } else {
                    try {
                        raw = queue.onSubmittedWorkDone();
                    } catch (err) {
                        raw = Promise.reject(err);
                    }
                }
                const p = Promise.resolve(raw).then(() => {
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.queue_work_done_status.success, 0, 0, 0);
                }, (err) => {
                    const [mp, ml] = self.allocStr(errorMessage(err));
                    host.callHandler("sdlop_webgpu_on_future_obj", fid,
                        ENUM_VAL.queue_work_done_status.error, 0, mp, ml);
                });
                self.trackFuture(fid, p);
            },
            wgpu_queue_write_buffer(queueId, bufferId, bufferOffset, dataPtr, size) {
                const queue = self.handles.get(queueId);
                const buf = self.handles.get(bufferId);
                if (!queue || !buf) return;
                const n = size >>> 0;
                const data = n > 0 && dataPtr
                    ? host.memory.bytes(dataPtr >>> 0, n)
                    : new Uint8Array(0);
                queue.writeBuffer(buf, Number(asU64(bufferOffset)), data, 0, n);
            },
            wgpu_queue_write_texture(queueId, texId, mip, ox, oy, oz, aspect,
                                     dataPtr, dataSize, dataOffset, bpr, rpi, w, h, d) {
                const queue = self.handles.get(queueId);
                if (!queue) return;
                const dst = self.decodeTexelCopyTexture(texId, mip, ox, oy, oz, aspect);
                const n = dataSize >>> 0;
                const data = n > 0 && dataPtr
                    ? host.memory.bytes(dataPtr >>> 0, n)
                    : new Uint8Array(0);
                const layout = self.decodeTexelCopyLayout(dataOffset, bpr, rpi);
                queue.writeTexture(dst, data, layout, {
                    width: w >>> 0,
                    height: h >>> 0,
                    depthOrArrayLayers: d >>> 0,
                });
            },
            wgpu_queue_copy_external_image_to_texture(queueId, srcExtId, sx, sy, flipY,
                                                      dstTexId, mip, dx, dy, dz, aspect,
                                                      colorSpace, premulAlpha, w, h, d) {
                const queue = self.handles.get(queueId);
                const source = self.external.get(srcExtId);
                if (!queue || !source || typeof queue.copyExternalImageToTexture !== "function") {
                    return;
                }
                const srcInfo = {
                    source,
                    origin: { x: sx >>> 0, y: sy >>> 0 },
                    flipY: flipY !== 0,
                };
                const dstInfo = self.decodeTexelCopyTexture(dstTexId, mip, dx, dy, dz, aspect);
                const cs = optionalEnum("predefined_color_space", colorSpace);
                if (cs) dstInfo.colorSpace = cs.name;
                dstInfo.premultipliedAlpha = premulAlpha !== 0;
                queue.copyExternalImageToTexture(srcInfo, dstInfo, {
                    width: w >>> 0,
                    height: h >>> 0,
                    depthOrArrayLayers: d >>> 0,
                });
            },

            /* command encoder */
            wgpu_cmd_enc_finish(encId, labelPtr, labelLen) {
                const enc = self.handles.get(encId);
                if (!enc) return 0;
                const label = self.readStr(labelPtr, labelLen);
                const cb = label ? enc.finish({ label }) : enc.finish();
                return self.handles.intern(cb);
            },
            wgpu_cmd_enc_begin_compute_pass(encId, labelPtr, labelLen, tsQsId, tsBegin, tsEnd) {
                const enc = self.handles.get(encId);
                if (!enc) return 0;
                const label = self.readStr(labelPtr, labelLen);
                let desc;
                if (label || tsQsId) {
                    desc = {};
                    if (label) desc.label = label;
                    if (tsQsId) {
                        const tw = { querySet: self.handles.get(tsQsId) };
                        if ((tsBegin >>> 0) !== U32_UNDEFINED) {
                            tw.beginningOfPassWriteIndex = tsBegin >>> 0;
                        }
                        if ((tsEnd >>> 0) !== U32_UNDEFINED) {
                            tw.endOfPassWriteIndex = tsEnd >>> 0;
                        }
                        desc.timestampWrites = tw;
                    }
                }
                return self.handles.intern(desc ? enc.beginComputePass(desc) : enc.beginComputePass());
            },
            wgpu_cmd_enc_begin_render_pass(encId, descPtr, descLen) {
                const enc = self.handles.get(encId);
                if (!enc) return 0;
                const r = self.reader(descPtr, descLen);
                const desc = {};
                self.decodeLabel(r, desc);
                const colorCount = r.u32();
                const colorAttachments = [];
                /* Set when the descriptor cannot be translated faithfully. The
                 * pass is then refused as a whole; see the notes on the colour
                 * and depth/stencil decode paths. */
                let badDescriptor = false;
                for (let i = 0; i < colorCount; i++) {
                    const viewId = r.u32();
                    if (!viewId) {
                        colorAttachments.push(null);
                        continue;
                    }
                    const att = { view: self.handles.get(viewId) };
                    const depthSlice = r.u32();
                    if (depthSlice !== U32_UNDEFINED) att.depthSlice = depthSlice;
                    const resolveId = r.u32();
                    if (resolveId) att.resolveTarget = self.handles.get(resolveId);
                    const loadOpCode = r.u32();
                    const storeOpCode = r.u32();
                    const cr = r.f64();
                    const cg = r.f64();
                    const cb = r.f64();
                    const ca = r.f64();
                    /* A color attachment with no ops at all is not a pass
                     * that preserves the target, it is a TypeError inside
                     * beginRenderPass ("required member ... is undefined") -
                     * the one place in this bridge where a malformed
                     * descriptor throws instead of going quiet. Same decoding
                     * rule as the depth/stencil aspects: only an explicit
                     * Undefined is filled in, and an unrecognised code refuses
                     * the pass rather than running something the caller never
                     * asked for. */
                    const load = enumCodec("load_op", loadOpCode);
                    const store = enumCodec("store_op", storeOpCode);
                    if (load.kind === "unknown") {
                        self.warn(`color attachment has an unrecognised load operation ` +
                            `code (${load.code}); no such WGPULoadOp exists, so the pass ` +
                            `cannot be translated and is refused instead of drawing ` +
                            `something the descriptor does not describe.`);
                    }
                    if (store.kind === "unknown") {
                        self.warn(`color attachment has an unrecognised store operation ` +
                            `code (${store.code}); no such WGPUStoreOp exists, so the pass ` +
                            `cannot be translated and is refused instead of drawing ` +
                            `something the descriptor does not describe.`);
                    }
                    if (load.kind === "unknown" || store.kind === "unknown") {
                        /* Refuse the pass, don't half-build one. Leaving the
                         * key out makes the browser throw a TypeError out of
                         * beginRenderPass - which is not a validation error the
                         * caller can observe, it is an exception crossing the
                         * wasm boundary - and filling the key in makes the
                         * malformed descriptor run. Returning no pass is the
                         * same shape as any other pass that could not be
                         * created, and it is already reported above. */
                        badDescriptor = true;
                        colorAttachments.push(att);
                        continue;
                    }
                    att.loadOp = load.kind === "known" ? load.name : "clear";
                    att.storeOp = store.kind === "known" ? store.name : "store";
                    /* The clear value describes what loadOp=clear means, so it
                     * is carried whenever the caller set one up. */
                    if (loadOpCode === ENUM_VAL.load_op.clear) {
                        att.clearValue = { r: cr, g: cg, b: cb, a: ca };
                    }
                    colorAttachments.push(att);
                }
                desc.colorAttachments = colorAttachments;

                if (r.u8val()) {
                    const ds = { view: self.handles.get(r.u32()) };
                    const dLoadCode = r.u32();
                    const dStoreCode = r.u32();
                    const dClear = r.f32();
                    const dRO = r.u8val() !== 0;
                    const sLoadCode = r.u32();
                    const sStoreCode = r.u32();
                    const sClear = r.u32();
                    const sRO = r.u8val() !== 0;
                    /* Turning a WGPURenderPassDepthStencilAttachment into a
                     * GPU one is harder than it looks, for three reasons.
                     *
                     * 1. WGPULoadOp_Undefined / WGPUStoreOp_Undefined are 0,
                     *    and ENUM_TO_STR deliberately omits zero-valued names,
                     *    so enumStr() returns undefined for them. Omitting a
                     *    key is not the same as sending "undefined": an aspect
                     *    with neither an op pair nor its read-only flag is
                     *    rejected, which invalidates the command buffer and
                     *    makes the pass draw nothing at all - a blank canvas
                     *    with no error the caller can see.
                     *
                     * 2. A lone op is not a smaller version of a pair. A load
                     *    with no store, or a store with no load, is rejected.
                     *    Both are completed here from the caller's own fields
                     *    instead of being dropped.
                     *
                     * 3. Which aspects exist depends on the format, and the
                     *    formats disagree (measured on Chromium 156):
                     *      depth24plus       + stencil ops -> rejected
                     *      depth24plus-stencil8, depth told about only -> rejected
                     *    so a depth-only format must carry no stencil fields and
                     *    a stencil format must describe both aspects.
                     *
                     * 4. An op code that names nothing is not the same as an op
                     *    code that is merely unset. Rewriting an unknown code into
                     *    "clear" makes a malformed descriptor run - so an
                     *    unknown code refuses the pass and is reported, never
                     *    guessed at. See enumCodec().
                     *
                     * Each emitted aspect ends in exactly one of two shapes: a
                     * read-only flag with no ops, or a complete load/store pair.
                     * An undecodable code means no pass at all (badDescriptor). */
                    const view = ds.view;
                    const fmt = view && typeof view.__sdlopFormat === "string"
                        ? view.__sdlopFormat
                        : undefined;
                    /* The aspects the VIEW exposes, which is what the pass has
                     * to describe - not necessarily every aspect the format
                     * has. A view that names a single aspect exposes only that
                     * one. */
                    const viewAspect = view && typeof view.__sdlopAspect === "string"
                        ? view.__sdlopAspect
                        : "all";
                    /* undefined when the caller's aspect code was not in the
                     * table; createView() then fell back to 'all' and the view
                     * does NOT mean what the descriptor said. */
                    const unknownAspect = view &&
                        typeof view.__sdlopAspectName !== "string" &&
                        view.__sdlopAspectName !== undefined;
                    const formatHasDepth = fmt === undefined ? undefined : fmt.indexOf("depth") === 0;
                    const formatHasStencil = fmt === undefined
                        ? undefined
                        : fmt.indexOf("stencil") !== -1;
                    /* Two different things are refused by the device, and they
                     * are refused at different moments (measured on Chromium 156):
                     *
                     *   a view naming an aspect the format does not have -
                     *     depth-only of depth24plus, stencil-only of depth24plus,
                     *     stencil-only of stencil8 - is refused when the VIEW is
                     *     created ("Texture format ... does not have the texture
                     *     view's selected aspect"), before any pass exists. Such
                     *     a view describes nothing this bridge can draw into.
                     *
                     *   a view that drops an aspect the format DOES have -
                     *     depth-only of depth24plus-stencil8 - is a legal view and
                     *     an illegal depth/stencil attachment ("must encompass all
                     *     aspects of its texture's format").
                     *
                     * Neither can be repaired here. The first is not a pass at
                     * all; the second has no descriptor that the device accepts
                     * while the view excludes an aspect the pass is required to
                     * describe. Both are reported for what they are, and only
                     * when they are actually true: a depth-only view of
                     * depth24plus is perfectly valid and used to be warned
                     * about, which is a diagnostic pointing at a working pass. */
                    const viewExcludesNothing = viewAspect === "all" ||
                        (viewAspect === "depth-only" && formatHasStencil === false) ||
                        (viewAspect === "stencil-only" && formatHasDepth === false);
                    let hasDepthAspect;
                    let hasStencilAspect;
                    if (viewAspect === "depth-only") {
                        hasDepthAspect = true;
                        hasStencilAspect = false;
                    } else if (viewAspect === "stencil-only") {
                        hasDepthAspect = false;
                        hasStencilAspect = true;
                    } else {
                        hasDepthAspect = formatHasDepth === undefined ? true : formatHasDepth;
                        hasStencilAspect = formatHasStencil === undefined
                            ? (sLoadCode !== 0 || sStoreCode !== 0 || sRO)
                            : formatHasStencil;
                    }
                    if (unknownAspect) {
                        self.warn("depth/stencil attachment view names a texture aspect code " +
                            `that does not exist; the view was created with aspect 'all' ` +
                            `instead of what the descriptor said.`);
                    }
                    if (!viewExcludesNothing && fmt !== undefined) {
                        const missing = (viewAspect === "all" ? "" :
                            `the '${viewAspect}' aspect was left out`);
                        if ((viewAspect === "depth-only" && formatHasDepth === false) ||
                            (viewAspect === "stencil-only" && formatHasStencil === false)) {
                            self.warn(`depth/stencil attachment view selects the ` +
                                `'${viewAspect}' aspect of '${fmt}', which has no ` +
                                `such aspect. The device refuses that view when it is created ` +
                                `("does not have the texture view's selected aspect"), so no pass ` +
                                `can be recorded with it. Create the view with aspect 'all'.`);
                        } else {
                            self.warn(`depth/stencil attachment view is limited to ` +
                                `${missing ? `'${viewAspect}'` : "part"} of ` +
                                `'${fmt}', but WebGPU requires a depth/stencil attachment view to ` +
                                `encompass every aspect of its format, so the pass will be ` +
                                `rejected. Create the view with aspect 'all'. (A shadow pass ` +
                                `wants a depth-only FORMAT such as depth24plus; restricting ` +
                                `the view's aspect is not the same thing and is not allowed ` +
                                `when the format also has a stencil aspect.)`);
                        }
                    }
                    if (fmt === undefined) {
                        /* Without the format the safe fallback is the caller's
                         * own intent: emit an aspect only if they mentioned it.
                         * Say so, because the descriptor may still be wrong. */
                        self.warn("depth/stencil attachment view has no known format; " +
                            "inferring aspects from the descriptor. Stencil ops on a " +
                            "depth-only format, or their absence on a stencil format, " +
                            "will be rejected by the browser.");
                    }
                    /* fallbackLoad/fallbackStore complete a lone op: a load with
                     * no store is stored (the caller's load was explicit, and
                     * discarding it is never what they asked for), a store with
                     * no load is cleared (the only reading that keeps their
                     * clear value meaningful), and an untouched writable aspect
                     * is cleared then stored, the default for a new pass target.
                     *
                     * Only an explicitly Undefined code gets a fallback. A code
                     * that is not in the table at all refuses the pass: inventing
                     * an operation for it turns a broken descriptor into a pass
                     * that runs and silently does something the caller did not
                     * ask for, which is the failure this whole translation
                     * exists to prevent. */
                    const aspect = (which, loadCode, storeCode, readOnly,
                                    fallbackLoad, fallbackStore) => {
                        const load = enumCodec("load_op", loadCode);
                        const store = enumCodec("store_op", storeCode);
                        if (readOnly) {
                            return { readOnly: true };
                        }
                        if (load.kind === "unknown") {
                            self.warn(`depth/stencil attachment has an unrecognised ${which} ` +
                                `load operation code (${load.code}); no such WGPULoadOp ` +
                                `exists, so the descriptor cannot be translated and the pass ` +
                                `is refused. A descriptor built from memory the bridge does ` +
                                `not own is the usual cause.`);
                        }
                        if (store.kind === "unknown") {
                            self.warn(`depth/stencil attachment has an unrecognised ${which} ` +
                                `store operation code (${store.code}); no such WGPUStoreOp ` +
                                `exists, so the descriptor cannot be translated and the pass ` +
                                `is refused. A descriptor built from memory the bridge does ` +
                                `not own is the usual cause.`);
                        }
                        if (load.kind === "unknown" || store.kind === "unknown") {
                            /* Reported above. Not a guessed op and not a
                             * read-only reinterpretation - the caller asked to
                             * write this aspect, and quietly turning that into
                             * "do not touch it" changes what the pass does.
                             * The pass is refused instead. */
                            return { rejected: true };
                        }
                        const loadOp = load.kind === "known" ? load.name : fallbackLoad;
                        const storeOp = store.kind === "known" ? store.name : fallbackStore;
                        return { readOnly: false, loadOp, storeOp };
                    };
                    /* An aspect marked read-only that also carries ops is a
                     * contradiction. WebGPU rejects it, so resolve it the only
                     * way that is valid - read-only wins - but say so, because
                     * the caller believes it is writing depth and is not. */
                    if (dRO && (dLoadCode !== 0 || dStoreCode !== 0)) {
                        self.warn("depth/stencil attachment marks the depth aspect read-only " +
                            "but also sets depth load/store ops; the ops were dropped. " +
                            "A read-only aspect cannot write.");
                    }
                    if (sRO && (sLoadCode !== 0 || sStoreCode !== 0)) {
                        self.warn("depth/stencil attachment marks the stencil aspect read-only " +
                            "but also sets stencil load/store ops; the ops were dropped. " +
                            "A read-only aspect cannot write.");
                    }
                    if (hasDepthAspect) {
                        const a = aspect("depth", dLoadCode, dStoreCode, dRO, "clear", "store");
                        if (a.rejected) {
                            badDescriptor = true;
                        } else if (a.readOnly) {
                            ds.depthReadOnly = true;
                        } else {
                            ds.depthLoadOp = a.loadOp;
                            ds.depthStoreOp = a.storeOp;
                            ds.depthClearValue = Number.isNaN(dClear) ? 1.0 : dClear;
                        }
                    }
                    if (!hasDepthAspect && fmt !== undefined &&
                        (dLoadCode !== 0 || dStoreCode !== 0 || dRO)) {
                        /* Symmetric with the stencil case below: the caller
                         * asked for depth work on a format that has no depth
                         * aspect. Forwarding it invalidates the pass, so it is
                         * dropped - and reported, because they are not getting
                         * the depth test they asked for. */
                        self.warn(`depth/stencil attachment format '${fmt}' has no depth ` +
                            `aspect; the depth load/store/read-only fields were dropped. ` +
                            `Use a depth-bearing format (e.g. depth24plus) if the pass ` +
                            `needs the depth test.`);
                    }
                    if (!hasStencilAspect && fmt !== undefined &&
                        (sLoadCode !== 0 || sStoreCode !== 0 || sRO)) {
                        /* The caller described a stencil aspect that this
                         * format does not have. Sending it is a validation
                         * error that invalidates the whole pass, so drop it -
                         * but never quietly: they asked for stencil work and
                         * are not getting it. */
                        self.warn(`depth/stencil attachment format '${fmt}' has no stencil ` +
                            `aspect; the stencil load/store/read-only fields were dropped. ` +
                            `Use a stencil-bearing format (e.g. depth24plus-stencil8) if the ` +
                            `pass needs the stencil test.`);
                    }
                    if (hasStencilAspect) {
                        const a = aspect("stencil", sLoadCode, sStoreCode, sRO, "clear", "store");
                        if (a.rejected) {
                            badDescriptor = true;
                        } else if (a.readOnly) {
                            ds.stencilReadOnly = true;
                        } else {
                            ds.stencilLoadOp = a.loadOp;
                            ds.stencilStoreOp = a.storeOp;
                            ds.stencilClearValue = sClear >>> 0;
                        }
                    }
                    desc.depthStencilAttachment = ds;
                }

                const occId = r.u32();
                if (occId) desc.occlusionQuerySet = self.handles.get(occId);
                if (r.u8val()) {
                    const tw = { querySet: self.handles.get(r.u32()) };
                    const bIdx = r.u32();
                    const eIdx = r.u32();
                    if (bIdx !== U32_UNDEFINED) tw.beginningOfPassWriteIndex = bIdx;
                    if (eIdx !== U32_UNDEFINED) tw.endOfPassWriteIndex = eIdx;
                    desc.timestampWrites = tw;
                }
                if (r.u8val()) {
                    desc.maxDrawCount = Number(r.u64());
                }
                if (badDescriptor) {
                    /* One untranslatable field refuses the whole pass. Half a
                     * pass is not a smaller pass: the device would either
                     * reject it for a reason the caller cannot see, or accept
                     * it and do something else. The reason was reported at the
                     * field that caused it. */
                    return 0;
                }
                return self.handles.intern(enc.beginRenderPass(desc));
            },
            wgpu_cmd_enc_copy_buffer_to_buffer(encId, srcId, srcOff, dstId, dstOff, size) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const src = self.handles.get(srcId);
                const dst = self.handles.get(dstId);
                const sizeNum = u64ToOptNum(size);
                if (sizeNum === undefined) {
                    enc.copyBufferToBuffer(src, Number(asU64(srcOff)), dst, Number(asU64(dstOff)));
                } else {
                    enc.copyBufferToBuffer(src, Number(asU64(srcOff)), dst, Number(asU64(dstOff)), sizeNum);
                }
            },
            wgpu_cmd_enc_copy_buffer_to_texture(encId, srcBufId, offset, bpr, rpi,
                                                 dstTexId, mip, ox, oy, oz, aspect, w, h, d) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const src = self.decodeTexelCopyLayout(offset, bpr, rpi);
                src.buffer = self.handles.get(srcBufId);
                const dst = self.decodeTexelCopyTexture(dstTexId, mip, ox, oy, oz, aspect);
                enc.copyBufferToTexture(src, dst, {
                    width: w >>> 0,
                    height: h >>> 0,
                    depthOrArrayLayers: d >>> 0,
                });
            },
            wgpu_cmd_enc_copy_texture_to_buffer(encId, srcTexId, mip, ox, oy, oz, aspect,
                                                 dstBufId, offset, bpr, rpi, w, h, d) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const src = self.decodeTexelCopyTexture(srcTexId, mip, ox, oy, oz, aspect);
                const dst = self.decodeTexelCopyLayout(offset, bpr, rpi);
                dst.buffer = self.handles.get(dstBufId);
                enc.copyTextureToBuffer(src, dst, {
                    width: w >>> 0,
                    height: h >>> 0,
                    depthOrArrayLayers: d >>> 0,
                });
            },
            wgpu_cmd_enc_copy_texture_to_texture(encId, srcTexId, smip, sox, soy, soz, saspect,
                                                  dstTexId, dmip, dox, doy, doz, daspect, w, h, d) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const src = self.decodeTexelCopyTexture(srcTexId, smip, sox, soy, soz, saspect);
                const dst = self.decodeTexelCopyTexture(dstTexId, dmip, dox, doy, doz, daspect);
                enc.copyTextureToTexture(src, dst, {
                    width: w >>> 0,
                    height: h >>> 0,
                    depthOrArrayLayers: d >>> 0,
                });
            },
            wgpu_cmd_enc_clear_buffer(encId, bufId, offset, size) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const buf = self.handles.get(bufId);
                const sizeNum = u64ToOptNum(size);
                if (sizeNum === undefined) {
                    enc.clearBuffer(buf, Number(asU64(offset)));
                } else {
                    enc.clearBuffer(buf, Number(asU64(offset)), sizeNum);
                }
            },
            wgpu_cmd_enc_resolve_query_set(encId, qsId, first, count, dstId, dstOff) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                enc.resolveQuerySet(
                    self.handles.get(qsId),
                    first >>> 0,
                    count >>> 0,
                    self.handles.get(dstId),
                    Number(asU64(dstOff)),
                );
            },
            wgpu_cmd_enc_write_timestamp(encId, qsId, queryIndex) {
                const enc = self.handles.get(encId);
                if (enc && typeof enc.writeTimestamp === "function") {
                    enc.writeTimestamp(self.handles.get(qsId), queryIndex >>> 0);
                }
            },

            /* shared debug / binding / pass mixins */
            wgpu_push_debug_group(id, ptr, len) {
                const obj = self.handles.get(id);
                if (obj) obj.pushDebugGroup(self.readStr(ptr, len) || "");
            },
            wgpu_pop_debug_group(id) {
                const obj = self.handles.get(id);
                if (obj) obj.popDebugGroup();
            },
            wgpu_insert_debug_marker(id, ptr, len) {
                const obj = self.handles.get(id);
                if (obj) obj.insertDebugMarker(self.readStr(ptr, len) || "");
            },
            wgpu_pass_set_pipeline(passId, pipeId) {
                const pass = self.handles.get(passId);
                if (pass) pass.setPipeline(self.handles.get(pipeId));
            },
            wgpu_pass_set_bind_group(passId, groupIndex, groupId, dynPtr, dynCount) {
                const pass = self.handles.get(passId);
                if (!pass) return;
                const group = groupId ? self.handles.get(groupId) : null;
                const n = dynCount >>> 0;
                if (n > 0 && dynPtr) {
                    const offsets = host.memory.u32(dynPtr >>> 0, n);
                    pass.setBindGroup(groupIndex >>> 0, group, offsets, 0, n);
                } else {
                    pass.setBindGroup(groupIndex >>> 0, group);
                }
            },
            wgpu_pass_set_immediates(passId, offset, dataPtr, size) {
                const pass = self.handles.get(passId);
                if (!pass || typeof pass.setImmediates !== "function") return;
                const n = size >>> 0;
                const data = n > 0 && dataPtr
                    ? host.memory.bytes(dataPtr >>> 0, n)
                    : new Uint8Array(0);
                pass.setImmediates(offset >>> 0, data, 0, n);
            },
            wgpu_pass_end(passId) {
                const pass = self.handles.get(passId);
                if (pass) pass.end();
            },

            /* compute pass */
            wgpu_compute_dispatch(passId, x, y, z) {
                const pass = self.handles.get(passId);
                if (pass) pass.dispatchWorkgroups(x >>> 0, y >>> 0, z >>> 0);
            },
            wgpu_compute_dispatch_indirect(passId, bufId, offset) {
                const pass = self.handles.get(passId);
                if (pass) pass.dispatchWorkgroupsIndirect(self.handles.get(bufId), Number(asU64(offset)));
            },

            /* render pass & render bundle mixins */
            wgpu_render_set_vertex_buffer(encId, slot, bufId, offset, size) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const buf = bufId ? self.handles.get(bufId) : null;
                if (!buf) {
                    enc.setVertexBuffer(slot >>> 0, null);
                    return;
                }
                const sizeNum = u64ToOptNum(size);
                if (sizeNum === undefined) {
                    enc.setVertexBuffer(slot >>> 0, buf, Number(asU64(offset)));
                } else {
                    enc.setVertexBuffer(slot >>> 0, buf, Number(asU64(offset)), sizeNum);
                }
            },
            wgpu_render_set_index_buffer(encId, bufId, format, offset, size) {
                const enc = self.handles.get(encId);
                if (!enc) return;
                const buf = self.handles.get(bufId);
                /* setIndexBuffer THROWS on an undefined format rather than
                 * raising a validation error, so an undecodable code used to
                 * become an exception crossing the wasm boundary. Nothing is
                 * recorded and the reason is logged instead. */
                const decodedFmt = optionalEnum("index_format", format);
                if (!decodedFmt) {
                    self.warn(`render pass cannot set an index buffer: format ` +
                        `${format >>> 0} is not a member of ${enumName("index_format")} (only ` +
                        `uint16 and uint32 exist). The call was dropped.`);
                    return;
                }
                const fmt = decodedFmt.name;
                const sizeNum = u64ToOptNum(size);
                if (sizeNum === undefined) {
                    enc.setIndexBuffer(buf, fmt, Number(asU64(offset)));
                } else {
                    enc.setIndexBuffer(buf, fmt, Number(asU64(offset)), sizeNum);
                }
            },
            wgpu_render_draw(encId, vtxCount, instCount, firstVtx, firstInst) {
                const enc = self.handles.get(encId);
                if (enc) enc.draw(vtxCount >>> 0, instCount >>> 0, firstVtx >>> 0, firstInst >>> 0);
            },
            wgpu_render_draw_indexed(encId, idxCount, instCount, firstIdx, baseVtx, firstInst) {
                const enc = self.handles.get(encId);
                if (enc) {
                    enc.drawIndexed(idxCount >>> 0, instCount >>> 0, firstIdx >>> 0, baseVtx | 0, firstInst >>> 0);
                }
            },
            wgpu_render_draw_indirect(encId, bufId, offset) {
                const enc = self.handles.get(encId);
                if (enc) enc.drawIndirect(self.handles.get(bufId), Number(asU64(offset)));
            },
            wgpu_render_draw_indexed_indirect(encId, bufId, offset) {
                const enc = self.handles.get(encId);
                if (enc) enc.drawIndexedIndirect(self.handles.get(bufId), Number(asU64(offset)));
            },

            /* render pass */
            wgpu_render_pass_execute_bundles(passId, bundleIdsPtr, count) {
                const pass = self.handles.get(passId);
                if (!pass) return;
                const n = count >>> 0;
                const bundles = new Array(n);
                if (n > 0 && bundleIdsPtr) {
                    const ids = host.memory.u32(bundleIdsPtr >>> 0, n);
                    for (let i = 0; i < n; i++) {
                        bundles[i] = self.handles.get(ids[i]);
                    }
                }
                pass.executeBundles(bundles);
            },
            wgpu_render_pass_set_stencil_reference(passId, ref) {
                const pass = self.handles.get(passId);
                if (pass) pass.setStencilReference(ref >>> 0);
            },
            wgpu_render_pass_set_blend_constant(passId, r, g, b, a) {
                const pass = self.handles.get(passId);
                if (pass) pass.setBlendConstant({ r, g, b, a });
            },
            wgpu_render_pass_set_viewport(passId, x, y, w, h, minD, maxD) {
                const pass = self.handles.get(passId);
                if (pass) pass.setViewport(x, y, w, h, minD, maxD);
            },
            wgpu_render_pass_set_scissor_rect(passId, x, y, w, h) {
                const pass = self.handles.get(passId);
                if (pass) pass.setScissorRect(x >>> 0, y >>> 0, w >>> 0, h >>> 0);
            },
            wgpu_render_pass_begin_occlusion_query(passId, queryIndex) {
                const pass = self.handles.get(passId);
                if (pass) pass.beginOcclusionQuery(queryIndex >>> 0);
            },
            wgpu_render_pass_end_occlusion_query(passId) {
                const pass = self.handles.get(passId);
                if (pass) pass.endOcclusionQuery();
            },

            /* render bundle encoder */
            wgpu_render_bundle_enc_finish(encId, labelPtr, labelLen) {
                const enc = self.handles.get(encId);
                if (!enc) return 0;
                const label = self.readStr(labelPtr, labelLen);
                const rb = label ? enc.finish({ label }) : enc.finish();
                return self.handles.intern(rb);
            },
        };
    }
}
