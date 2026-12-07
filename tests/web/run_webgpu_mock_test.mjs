#!/usr/bin/env node
/* End-to-end WebGPU bridge test using a deliberately small browser mock. */
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";

class MockTexture {
    constructor(width = 80, height = 60, format = "bgra8unorm") {
        this.width = width; this.height = height; this.format = format;
        this.usage = 0x10; this.mipLevelCount = 1; this.sampleCount = 1;
        this.depthOrArrayLayers = 1; this.dimension = "2d";
        this.textureBindingViewDimension = "2d";
    }
    createView() { return {}; }
    destroy() {}
    set label(value) { this._label = value; }
}

class MockBuffer {
    constructor(desc) {
        this.size = desc.size; this.usage = desc.usage >>> 0;
        this.data = new ArrayBuffer(this.size); this.mapState = desc.mappedAtCreation ? "mapped" : "unmapped";
        if (desc.mappedAtCreation && !globalThis.__webgpuMappedBuffer) globalThis.__webgpuMappedBuffer = this;
    }
    getMappedRange(offset = 0, size = this.size - offset) {
        if (this.mapState !== "mapped") throw new Error("not mapped");
        return offset === 0 && size === this.size ? this.data : this.data.slice(offset, offset + size);
    }
    async mapAsync(mode, offset, size) {
        globalThis.__webgpuMapAsyncArgs = [this.usage, this.size, mode, offset, size];
        this.mapState = "mapped";
    }
    unmap() {
        this.mapState = "unmapped";
        if (this === globalThis.__webgpuMappedBuffer)
            globalThis.__webgpuMappedValue = new DataView(this.data).getUint32(0, true);
    }
    destroy() { this.mapState = "unmapped"; }
    set label(value) { this._label = value; }
}

class MockDevice {
    constructor() {
        this.features = new Set();
        this.limits = { maxStorageBuffersInVertexStage: 8, maxStorageTexturesInVertexStage: 4 };
        this.adapterInfo = { vendor: "mock", architecture: "test", device: "mock-gpu", description: "Mock WebGPU" };
        this.lost = new Promise((resolve) => { this._lost = resolve; });
        this.queue = {
            submit(commands) {
                if (!Array.isArray(commands) || commands.length !== 1) throw new Error("invalid queue submit");
                for (const command of commands) if (command && command.execute) command.execute();
                globalThis.__webgpuSubmits = (globalThis.__webgpuSubmits || 0) + 1;
            },
            writeBuffer() {}, writeTexture() {}, onSubmittedWorkDone: async () => {},
        };
    }
    createBuffer(desc) { return new MockBuffer(desc); }
    createTexture(desc) { return new MockTexture(desc.size.width, desc.size.height, desc.format); }
    createSampler() { return {}; }
    createShaderModule(desc) { return { code: desc.code, getCompilationInfo: async () => ({ messages: [] }) }; }
    createCommandEncoder() {
        const operations = [];
        return {
            finish: () => ({ execute() { for (const operation of operations) operation(); } }),
            copyBufferToBuffer(source, sourceOffset, destination, destinationOffset, size) {
                operations.push(() => {
                    new Uint8Array(destination.data, destinationOffset, size).set(
                        new Uint8Array(source.data, sourceOffset, size));
                    globalThis.__webgpuCopyValue = new DataView(destination.data).getUint32(destinationOffset, true);
                });
            },
            beginRenderPass(desc) {
                if (!desc.colorAttachments || desc.colorAttachments.length !== 1 || !desc.colorAttachments[0].view)
                    throw new Error("invalid render pass descriptor");
                return {
                    end() {}, setPipeline(p) { if (!p) throw new Error("missing pipeline"); },
                    draw(vertexCount) { if (vertexCount !== 3) throw new Error("unexpected draw count"); globalThis.__webgpuDraws = (globalThis.__webgpuDraws || 0) + 1; },
                };
            },
            beginComputePass() {
                let pipeline = null;
                let group = null;
                return {
                    end() {},
                    setPipeline(value) { pipeline = value; },
                    setBindGroup(index, value) {
                        if (index !== 0) throw new Error("unexpected compute bind group index");
                        group = value;
                    },
                    dispatchWorkgroups(x, y, z) {
                        if (!pipeline || !group || x !== 1 || y !== 1 || z !== 1)
                            throw new Error("invalid compute dispatch setup");
                        globalThis.__webgpuDispatches = (globalThis.__webgpuDispatches || 0) + 1;
                    },
                };
            },
        };
    }
    createBindGroupLayout(desc) {
        if (!desc.entries || desc.entries.length !== 1 || desc.entries[0].binding !== 0 ||
            desc.entries[0].visibility !== 4 || desc.entries[0].buffer?.type !== "storage")
            throw new Error("invalid compute bind-group layout");
        return { kind: "compute-layout" };
    }
    createBindGroup(desc) {
        if (desc.layout?.kind !== "compute-layout" || desc.entries?.length !== 1 ||
            desc.entries[0].binding !== 0 || !desc.entries[0].resource?.buffer)
            throw new Error("invalid compute bind group");
        return { kind: "compute-group" };
    }
    createPipelineLayout() { return {}; }
    createComputePipeline(desc) {
        if (desc.compute?.module?.code?.includes("@compute") !== true ||
            desc.compute.entryPoint !== "compute_main")
            throw new Error("invalid compute pipeline descriptor");
        return { kind: "compute-pipeline" };
    }
    async createComputePipelineAsync() { return {}; }
    createRenderPipeline(desc) {
        if (!desc.vertex?.module || desc.vertex.entryPoint !== "vs_main" ||
            !desc.fragment?.module || desc.fragment.entryPoint !== "fs_main" ||
            desc.fragment.targets?.[0]?.format !== "bgra8unorm")
            throw new Error("invalid render pipeline descriptor");
        return { label: "mock-pipeline" };
    }
    async createRenderPipelineAsync() { return {}; }
    createRenderBundleEncoder() { return { finish: () => ({}) }; }
    createQuerySet() { return { destroy() {}, count: 1, type: "occlusion" }; }
    pushErrorScope() {}
    async popErrorScope() { return null; }
    importExternalTexture() { return {}; }
    destroy() { this._lost({ reason: "destroyed", message: "destroyed by test" }); }
    addEventListener() {}
    set label(value) { this._label = value; }
}

const device = new MockDevice();
const adapter = {
    features: new Set(), limits: { maxStorageBuffersInVertexStage: 6, maxStorageTexturesInVertexStage: 3 },
    info: { vendor: "mock", architecture: "test", device: "mock-gpu", description: "Mock WebGPU" },
    async requestDevice(desc) { globalThis.__webgpuDeviceDescriptor = desc; return device; },
};
const gpu = {
    wgslLanguageFeatures: new Set(),
    getPreferredCanvasFormat() { return "bgra8unorm"; },
    async requestAdapter(options) { globalThis.__webgpuAdapterOptions = options; return adapter; },
};

const context = {
    _configuration: null,
    configure(cfg) { this._configuration = cfg; },
    unconfigure() { this._configuration = null; },
    getConfiguration() {
        if (!this._configuration) return null;
        const c = this._configuration;
        return { format: c.format, usage: c.usage, viewFormats: c.viewFormats,
            colorSpace: c.colorSpace || "srgb", toneMapping: c.toneMapping || { mode: "standard" },
            alphaMode: c.alphaMode || "opaque" };
    },
    getCurrentTexture() { return new MockTexture(); },
};
const canvas = {
    id: "webgpu-test-canvas", width: 80, height: 60,
    getContext(kind) { return kind === "webgpu" ? context : null; },
    addEventListener() {},
};
const doc = {
    body: { appendChild() {} }, documentElement: { appendChild() {} },
    getElementById(id) { return id === "canvas" ? canvas : null; },
    querySelector(selector) { return selector === "#webgpu-test-canvas" ? canvas : null; },
    createElement() { return canvas; },
};
Object.defineProperty(globalThis, "navigator", { configurable: true, value: { gpu, userAgent: "SDLop WebGPU mock" } });
Object.defineProperty(globalThis, "document", { configurable: true, value: doc });

async function main() {
    const wasmPath = resolve(process.cwd(), process.argv[2] || "test_web_webgpu.wasm");
    const runtime = await import(resolve(process.cwd(), "web/sdlop.mjs"));
    const app = await runtime.loadSDLop({ wasm: await readFile(wasmPath), jspi: false });
    const exitCode = await app.start();
    await new Promise((resolveDelay) => setTimeout(resolveDelay, 10));
    const callbackBeforePump = app.instance.exports.wgpu_test_adapter_callback_called();
    const waitAnyBeforePump = app.instance.exports.wgpu_test_wait_any_callback_called();
    for (let i = 0; i < 3; i++) {
        app.instance.exports.wgpu_test_pump();
        await new Promise((resolveDelay) => setTimeout(resolveDelay, 10));
    }
    const callbackAfterPump = app.instance.exports.wgpu_test_adapter_callback_called();
    const waitAnyAfterPump = app.instance.exports.wgpu_test_wait_any_callback_called();
    const asyncMapValue = app.instance.exports.wgpu_test_async_map_value();
    const asyncMapStatus = app.instance.exports.wgpu_test_async_map_status();
    const result = app.instance.exports.wgpu_test_result();
    const adapterOptions = globalThis.__webgpuAdapterOptions;
    const compatibilityLimits = globalThis.__webgpuDeviceDescriptor?.requiredLimits;
    if (exitCode !== 0 || callbackBeforePump !== 0 || waitAnyBeforePump !== 0 ||
        callbackAfterPump !== 1 || waitAnyAfterPump !== 1 || result !== 1 ||
        adapterOptions?.featureLevel !== "core" || adapterOptions?.powerPreference !== "high-performance" ||
        adapterOptions?.forceFallbackAdapter !== true || adapterOptions?.xrCompatible !== true ||
        compatibilityLimits?.maxStorageBuffersInVertexStage !== 4 ||
        compatibilityLimits?.maxStorageTexturesInVertexStage !== 2 ||
        globalThis.__webgpuMappedValue !== 0x53444c57 ||
        asyncMapStatus !== 1 || asyncMapValue !== 0x57475055 || globalThis.__webgpuCopyValue !== 0x57475055 ||
        globalThis.__webgpuDraws !== 1 || globalThis.__webgpuDispatches !== 1 ||
        globalThis.__webgpuSubmits !== 3 ||
        app.webgpu.handles.size !== 0) {
        console.error(`FAIL WebGPU mock: exit=${exitCode}, result=${result}, mapped=${globalThis.__webgpuMappedValue}, asyncMapStatus=${asyncMapStatus}, asyncMap=${asyncMapValue}, copy=${globalThis.__webgpuCopyValue}, draws=${globalThis.__webgpuDraws}, dispatches=${globalThis.__webgpuDispatches}, submits=${globalThis.__webgpuSubmits}, mapArgs=${JSON.stringify(globalThis.__webgpuMapAsyncArgs)}, liveHandles=${app.webgpu.handles.size}`);
        if (app.error) console.error(app.error);
        return 1;
    }
    console.log("PASS WebGPU mock: proc addresses, callbacks, render/compute, buffer copy and async map readback, surface");
    return 0;
}

main().then((code) => { process.exitCode = code; }).catch((error) => { console.error(error); process.exitCode = 1; });
