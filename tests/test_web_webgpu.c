#include <SDL3/SDLop_webgpu.h>
#include <stdio.h>
#include <stdint.h>

static WGPUInstance instance;
static int result;
static WGPUFuture adapter_future;
static WGPUFuture wait_any_adapter_future;
static int adapter_callback_called;
static int wait_any_callback_called;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUBuffer async_readback;
static int async_map_value;
static int async_map_status;
static int async_map_pending;

static void on_readback_mapped(WGPUMapAsyncStatus status, WGPUStringView message,
                               void *userdata1, void *userdata2)
{
    (void)message; (void)userdata1; (void)userdata2;
    async_map_status = (int)status;
    if (status != WGPUMapAsyncStatus_Success) {
        result = -19;
    } else {
        const uint32_t *value = (const uint32_t *)wgpuBufferGetConstMappedRange(async_readback, 0, sizeof(uint32_t));
        if (!value || *value != 0x57475055u) result = -20;
        else async_map_value = (int)*value;
        wgpuBufferUnmap(async_readback);
    }
    wgpuBufferRelease(async_readback);
    async_readback = NULL;
    if (async_map_pending) {
        async_map_pending = 0;
        wgpuInstanceRelease(instance);
    }
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice received, WGPUStringView message, void *ud1, void *ud2)
{
    (void)message; (void)ud1; (void)ud2;
    if (status != WGPURequestDeviceStatus_Success || !received) { result = -2; return; }
    device = received;
    WGPUAdapterInfo device_info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuDeviceGetAdapterInfo(device, &device_info) != WGPUStatus_Success ||
        device_info.backendType != WGPUBackendType_WebGPU) result = -11;
    wgpuAdapterInfoFreeMembers(device_info);
    WGPULimits device_limits = WGPU_LIMITS_INIT;
    WGPUCompatibilityModeLimits device_compat = WGPU_COMPATIBILITY_MODE_LIMITS_INIT;
    device_limits.nextInChain = &device_compat.chain;
    if (wgpuDeviceGetLimits(device, &device_limits) != WGPUStatus_Success ||
        device_compat.maxStorageBuffersInVertexStage != 8 ||
        device_compat.maxStorageTexturesInVertexStage != 4) result = -15;
    WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    desc.label = (WGPUStringView){ "mapped-check", WGPU_STRLEN };
    desc.size = 16;
    desc.usage = WGPUBufferUsage_MapWrite | WGPUBufferUsage_CopySrc;
    desc.mappedAtCreation = WGPU_TRUE;
    WGPUBuffer buffer = wgpuDeviceCreateBuffer(device, &desc);
    if (!buffer) { result = -3; return; }
    uint32_t *mapped = (uint32_t *)wgpuBufferGetMappedRange(buffer, 0, WGPU_WHOLE_MAP_SIZE);
    if (!mapped) { result = -4; wgpuBufferRelease(buffer); return; }
    mapped[0] = 0x53444c57u;
    wgpuBufferUnmap(buffer);

    WGPUSurface surface = SDLop_WebGPUCreateSurfaceForSelector(instance, "#webgpu-test-canvas");
    if (!surface) { result = -5; wgpuBufferRelease(buffer); return; }
    WGPUSurfaceCapabilities capabilities = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(surface, adapter, &capabilities) != WGPUStatus_Success ||
        capabilities.formatCount == 0 || capabilities.formats[0] != SDLop_WebGPUGetPreferredCanvasFormat()) result = -13;
    wgpuSurfaceCapabilitiesFreeMembers(capabilities);
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = device;
    config.format = SDLop_WebGPUGetPreferredCanvasFormat();
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = 80;
    config.height = 60;
    wgpuSurfaceConfigure(surface, &config);
    WGPUTextureFormat canvas_format = WGPUTextureFormat_Undefined;
    SDLop_WGPUSurfaceConfigurationInfo info = {0};
    if (SDLop_WebGPUSurfaceGetConfiguration(surface, &info) != WGPUStatus_Success ||
        info.format != config.format) {
        result = -6;
    } else {
        canvas_format = info.format;
        result = (canvas_format == config.format) ? 1 : -7;
    }
    SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(info);
    static const char shader_code[] =
        "@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {"
        " var p = array<vec2f, 3>(vec2f(0.0, 0.6), vec2f(-0.6, -0.6), vec2f(0.6, -0.6));"
        " return vec4f(p[i], 0.0, 1.0); }"
        "@fragment fn fs_main() -> @location(0) vec4f { return vec4f(1.0, 0.2, 0.1, 1.0); }";
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ shader_code, sizeof(shader_code) - 1 };
    WGPUShaderModuleDescriptor shader_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    shader_desc.nextInChain = &wgsl.chain;
    WGPUShaderModule shader = wgpuDeviceCreateShaderModule(device, &shader_desc);
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = config.format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = shader;
    fragment.entryPoint = (WGPUStringView){ "fs_main", WGPU_STRLEN };
    fragment.targetCount = 1;
    fragment.targets = &target;
    WGPURenderPipelineDescriptor pipeline_desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pipeline_desc.vertex.module = shader;
    pipeline_desc.vertex.entryPoint = (WGPUStringView){ "vs_main", WGPU_STRLEN };
    pipeline_desc.fragment = &fragment;
    WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(device, &pipeline_desc);
    if (!shader || !pipeline) result = -8;
    WGPUSurfaceTexture current = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(surface, &current);
    if (!current.texture || current.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal) result = -9;
    else if (wgpuTextureGetWidth(current.texture) != config.width ||
             wgpuTextureGetHeight(current.texture) != config.height ||
             wgpuTextureGetFormat(current.texture) != config.format ||
             wgpuTextureGetUsage(current.texture) != config.usage) result = -14;
    if (current.texture && pipeline) {
        WGPUTextureView view = wgpuTextureCreateView(current.texture, NULL);
        WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        attachment.view = view;
        attachment.loadOp = WGPULoadOp_Clear;
        attachment.storeOp = WGPUStoreOp_Store;
        attachment.clearValue = (WGPUColor){ 0.0, 0.0, 0.0, 1.0 };
        WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        pass_desc.colorAttachmentCount = 1;
        pass_desc.colorAttachments = &attachment;
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
        WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc);
        wgpuRenderPassEncoderSetPipeline(pass, pipeline);
        wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
        wgpuRenderPassEncoderEnd(pass);
        WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
        WGPUQueue q = wgpuDeviceGetQueue(device);
        wgpuQueueSubmit(q, 1, &commands);
        if (wgpuSurfacePresent(surface) != WGPUStatus_Success) result = -10;
        wgpuCommandBufferRelease(commands);
        wgpuRenderPassEncoderRelease(pass);
        wgpuCommandEncoderRelease(encoder);
        wgpuQueueRelease(q);
        wgpuTextureViewRelease(view);
    }
    /* Exercise the separate compute pipeline, storage binding, and dispatch path. */
    {
        static const char compute_code[] =
            "@group(0) @binding(0) var<storage, read_write> values: array<u32>;"
            "@compute @workgroup_size(1) fn compute_main() { values[0] = 7u; }";
        WGPUShaderSourceWGSL compute_wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
        compute_wgsl.code = (WGPUStringView){ compute_code, sizeof(compute_code) - 1 };
        WGPUShaderModuleDescriptor compute_shader_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        compute_shader_desc.nextInChain = &compute_wgsl.chain;
        WGPUShaderModule compute_shader = wgpuDeviceCreateShaderModule(device, &compute_shader_desc);
        WGPUBindGroupLayoutEntry layout_entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        layout_entry.binding = 0;
        layout_entry.visibility = WGPUShaderStage_Compute;
        layout_entry.buffer.type = WGPUBufferBindingType_Storage;
        WGPUBindGroupLayoutDescriptor layout_desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        layout_desc.entryCount = 1;
        layout_desc.entries = &layout_entry;
        WGPUBindGroupLayout compute_layout = wgpuDeviceCreateBindGroupLayout(device, &layout_desc);
        WGPUPipelineLayoutDescriptor pipeline_layout_desc = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pipeline_layout_desc.bindGroupLayoutCount = 1;
        pipeline_layout_desc.bindGroupLayouts = &compute_layout;
        WGPUPipelineLayout compute_pipeline_layout = compute_layout
            ? wgpuDeviceCreatePipelineLayout(device, &pipeline_layout_desc) : NULL;
        WGPUComputePipelineDescriptor compute_pipeline_desc = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        compute_pipeline_desc.layout = compute_pipeline_layout;
        compute_pipeline_desc.compute.module = compute_shader;
        compute_pipeline_desc.compute.entryPoint = (WGPUStringView){ "compute_main", WGPU_STRLEN };
        WGPUComputePipeline compute_pipeline = compute_shader && compute_pipeline_layout
            ? wgpuDeviceCreateComputePipeline(device, &compute_pipeline_desc) : NULL;
        WGPUBufferDescriptor storage_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
        storage_desc.size = sizeof(uint32_t);
        storage_desc.usage = WGPUBufferUsage_Storage;
        WGPUBuffer storage = wgpuDeviceCreateBuffer(device, &storage_desc);
        WGPUBindGroupEntry compute_entry = WGPU_BIND_GROUP_ENTRY_INIT;
        compute_entry.binding = 0;
        compute_entry.buffer = storage;
        compute_entry.size = WGPU_WHOLE_SIZE;
        WGPUBindGroupDescriptor compute_group_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        compute_group_desc.layout = compute_layout;
        compute_group_desc.entryCount = 1;
        compute_group_desc.entries = &compute_entry;
        WGPUBindGroup compute_group = compute_layout && storage
            ? wgpuDeviceCreateBindGroup(device, &compute_group_desc) : NULL;
        WGPUCommandEncoder compute_encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
        WGPUComputePassEncoder compute_pass = compute_encoder
            ? wgpuCommandEncoderBeginComputePass(compute_encoder, NULL) : NULL;
        if (!compute_shader || !compute_pipeline || !compute_layout || !storage ||
            !compute_group || !compute_encoder || !compute_pass) {
            result = -17;
        } else {
            wgpuComputePassEncoderSetPipeline(compute_pass, compute_pipeline);
            wgpuComputePassEncoderSetBindGroup(compute_pass, 0, compute_group, 0, NULL);
            wgpuComputePassEncoderDispatchWorkgroups(compute_pass, 1, 1, 1);
            wgpuComputePassEncoderEnd(compute_pass);
            WGPUCommandBuffer compute_commands = wgpuCommandEncoderFinish(compute_encoder, NULL);
            WGPUQueue compute_queue = wgpuDeviceGetQueue(device);
            if (!compute_commands || !compute_queue) {
                result = -18;
            } else {
                wgpuQueueSubmit(compute_queue, 1, &compute_commands);
            }
            if (compute_queue) wgpuQueueRelease(compute_queue);
            if (compute_commands) wgpuCommandBufferRelease(compute_commands);
        }
        if (compute_pass) wgpuComputePassEncoderRelease(compute_pass);
        if (compute_encoder) wgpuCommandEncoderRelease(compute_encoder);
        if (compute_group) wgpuBindGroupRelease(compute_group);
        if (storage) wgpuBufferRelease(storage);
        if (compute_pipeline) wgpuComputePipelineRelease(compute_pipeline);
        if (compute_pipeline_layout) wgpuPipelineLayoutRelease(compute_pipeline_layout);
        if (compute_layout) wgpuBindGroupLayoutRelease(compute_layout);
        if (compute_shader) wgpuShaderModuleRelease(compute_shader);
    }
    /* Round-trip a mapped write through a GPU buffer copy and asynchronous map. */
    {
        WGPUBufferDescriptor source_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
        source_desc.size = sizeof(uint32_t);
        source_desc.usage = WGPUBufferUsage_CopySrc;
        source_desc.mappedAtCreation = WGPU_TRUE;
        WGPUBuffer source = wgpuDeviceCreateBuffer(device, &source_desc);
        WGPUBufferDescriptor readback_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
        readback_desc.size = sizeof(uint32_t);
        readback_desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
        async_readback = wgpuDeviceCreateBuffer(device, &readback_desc);
        if (!source || !async_readback) {
            result = -21;
            if (async_readback) {
                wgpuBufferRelease(async_readback);
                async_readback = NULL;
            }
        } else {
            uint32_t *source_value = (uint32_t *)wgpuBufferGetMappedRange(source, 0, sizeof(uint32_t));
            if (!source_value) {
                result = -22;
                wgpuBufferRelease(async_readback);
                async_readback = NULL;
            } else {
                *source_value = 0x57475055u;
                wgpuBufferUnmap(source);
                WGPUCommandEncoder copy_encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
                if (!copy_encoder) {
                    result = -23;
                    wgpuBufferRelease(async_readback);
                    async_readback = NULL;
                } else {
                    wgpuCommandEncoderCopyBufferToBuffer(copy_encoder, source, 0, async_readback, 0, sizeof(uint32_t));
                    WGPUCommandBuffer copy_commands = wgpuCommandEncoderFinish(copy_encoder, NULL);
                    if (!copy_commands) {
                        result = -24;
                        wgpuBufferRelease(async_readback);
                        async_readback = NULL;
                    } else {
                        WGPUQueue copy_queue = wgpuDeviceGetQueue(device);
                        if (!copy_queue) {
                            result = -25;
                            wgpuBufferRelease(async_readback);
                            async_readback = NULL;
                        } else {
                            wgpuQueueSubmit(copy_queue, 1, &copy_commands);
                            WGPUBufferMapCallbackInfo map_cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
                            map_cb.mode = WGPUCallbackMode_AllowSpontaneous;
                            map_cb.callback = on_readback_mapped;
                            WGPUFuture map_future = wgpuBufferMapAsync(async_readback, WGPUMapMode_Read, 0, sizeof(uint32_t), map_cb);
                            if (!map_future.id) {
                                result = -26;
                                wgpuBufferRelease(async_readback);
                                async_readback = NULL;
                            } else {
                                async_map_pending = 1;
                            }
                            wgpuQueueRelease(copy_queue);
                        }
                        wgpuCommandBufferRelease(copy_commands);
                    }
                    wgpuCommandEncoderRelease(copy_encoder);
                }
            }
        }
        if (source) wgpuBufferRelease(source);
    }
    if (current.texture) wgpuTextureRelease(current.texture);
    if (pipeline) wgpuRenderPipelineRelease(pipeline);
    if (shader) wgpuShaderModuleRelease(shader);
    wgpuSurfaceRelease(surface);
    wgpuBufferRelease(buffer);
    wgpuDeviceRelease(device);
    wgpuAdapterRelease(adapter);
    if (!async_map_pending) wgpuInstanceRelease(instance);
}

static void on_wait_any_adapter(WGPURequestAdapterStatus status, WGPUAdapter received, WGPUStringView message, void *ud1, void *ud2)
{
    (void)message; (void)ud1; (void)ud2;
    wait_any_callback_called = (status == WGPURequestAdapterStatus_Success && received) ? 1 : -1;
    if (received) wgpuAdapterRelease(received);
}

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter received, WGPUStringView message, void *ud1, void *ud2)
{
    (void)message; (void)ud1; (void)ud2;
    adapter_callback_called = 1;
    if (status != WGPURequestAdapterStatus_Success || !received) { result = -1; return; }
    adapter = received;
    WGPUAdapterInfo adapter_info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &adapter_info) != WGPUStatus_Success ||
        adapter_info.backendType != WGPUBackendType_WebGPU || !adapter_info.vendor.data) result = -12;
    wgpuAdapterInfoFreeMembers(adapter_info);
    WGPULimits adapter_limits = WGPU_LIMITS_INIT;
    WGPUCompatibilityModeLimits adapter_compat = WGPU_COMPATIBILITY_MODE_LIMITS_INIT;
    adapter_limits.nextInChain = &adapter_compat.chain;
    if (wgpuAdapterGetLimits(adapter, &adapter_limits) != WGPUStatus_Success ||
        adapter_compat.maxStorageBuffersInVertexStage != 6 ||
        adapter_compat.maxStorageTexturesInVertexStage != 3) result = -16;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPULimits required_limits = WGPU_LIMITS_INIT;
    WGPUCompatibilityModeLimits compat_limits = WGPU_COMPATIBILITY_MODE_LIMITS_INIT;
    compat_limits.maxStorageBuffersInVertexStage = 4;
    compat_limits.maxStorageTexturesInVertexStage = 2;
    required_limits.nextInChain = &compat_limits.chain;
    desc.requiredLimits = &required_limits;
    WGPURequestDeviceCallbackInfo cb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_device;
    (void)wgpuAdapterRequestDevice(adapter, &desc, cb);
}

int main(void)
{
#define SDLOP_WGPU_PROC(name) if (!wgpuGetProcAddress((WGPUStringView){ #name, WGPU_STRLEN })) return 23;
#include "webgpu_procs.inc"
#undef SDLOP_WGPU_PROC
    if (!SDLop_WebGPUAvailable()) return 20;
    WGPUInstanceDescriptor idesc = WGPU_INSTANCE_DESCRIPTOR_INIT;
    instance = wgpuCreateInstance(&idesc);
    if (!instance) return 21;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.featureLevel = WGPUFeatureLevel_Core;
    options.powerPreference = WGPUPowerPreference_HighPerformance;
    options.forceFallbackAdapter = WGPU_TRUE;
    options.backendType = WGPUBackendType_WebGPU;
    WGPURequestAdapterWebXROptions xr_options = WGPU_REQUEST_ADAPTER_WEBXR_OPTIONS_INIT;
    xr_options.xrCompatible = WGPU_TRUE;
    options.nextInChain = &xr_options.chain;
    WGPURequestAdapterCallbackInfo cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = on_adapter;
    adapter_future = wgpuInstanceRequestAdapter(instance, &options, cb);
    if (!adapter_future.id) return 22;
    WGPURequestAdapterCallbackInfo wait_cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    wait_cb.mode = WGPUCallbackMode_WaitAnyOnly;
    wait_cb.callback = on_wait_any_adapter;
    wait_any_adapter_future = wgpuInstanceRequestAdapter(instance, &options, wait_cb);
    if (!wait_any_adapter_future.id) return 24;
    return 0;
}

__attribute__((export_name("wgpu_test_result")))
int wgpu_test_result(void)
{
    return result;
}

__attribute__((export_name("wgpu_test_pump")))
void wgpu_test_pump(void)
{
    wgpuInstanceProcessEvents(instance);
    WGPUFutureWaitInfo wait = {0};
    wait.future = wait_any_adapter_future;
    (void)wgpuInstanceWaitAny(instance, 1, &wait, 0);
}

__attribute__((export_name("wgpu_test_adapter_callback_called")))
int wgpu_test_adapter_callback_called(void)
{
    return adapter_callback_called;
}

__attribute__((export_name("wgpu_test_wait_any_callback_called")))
int wgpu_test_wait_any_callback_called(void)
{
    return wait_any_callback_called;
}

__attribute__((export_name("wgpu_test_async_map_value")))
int wgpu_test_async_map_value(void)
{
    return async_map_value;
}

__attribute__((export_name("wgpu_test_async_map_status")))
int wgpu_test_async_map_status(void)
{
    return async_map_status;
}
