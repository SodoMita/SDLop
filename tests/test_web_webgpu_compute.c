#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUQueue queue;
static WGPUShaderModule shader;
static WGPUComputePipeline pipeline;
static WGPUPipelineLayout pipeline_layout;
static WGPUBindGroupLayout bind_group_layout;
static WGPUBindGroup bind_group;
static WGPUBuffer storage_buffer;
static WGPUBuffer readback_buffer;
static bool finished;
static bool passed;

static void finish_test(bool success, const char *message)
{
    if (finished) return;
    passed = success;
    finished = true;
    SDL_Log("%s WebGPU compute readback: %s", success ? "PASS" : "FAIL", message);
}

static void SDLCALL on_readback(WGPUMapAsyncStatus status, WGPUStringView message,
                                void *userdata1, void *userdata2)
{
    (void)message; (void)userdata1; (void)userdata2;
    if (status != WGPUMapAsyncStatus_Success) {
        finish_test(false, "mapAsync did not succeed");
        return;
    }
    const uint32_t *value = (const uint32_t *)wgpuBufferGetConstMappedRange(readback_buffer, 0, sizeof(uint32_t));
    if (!value || *value != 0x53444c57u) {
        finish_test(false, "compute result did not survive copy and map");
        return;
    }
    wgpuBufferUnmap(readback_buffer);
    finish_test(true, "compute dispatch, copyBufferToBuffer, async mapAsync");
}

static void SDLCALL on_device(WGPURequestDeviceStatus status, WGPUDevice received,
                              WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestDeviceStatus_Success || !received) {
        SDL_Log("device request: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "requestDevice failed");
        return;
    }
    device = received;
    queue = wgpuDeviceGetQueue(device);
    if (!queue) {
        finish_test(false, "device queue unavailable");
        return;
    }

    static const char source[] =
        "@group(0) @binding(0) var<storage, read_write> output: array<u32>;"
        "@compute @workgroup_size(1) fn main() { output[0] = 0x53444c57u; }";
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ source, sizeof(source) - 1 };
    WGPUShaderModuleDescriptor shader_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    shader_desc.nextInChain = &wgsl.chain;
    shader = wgpuDeviceCreateShaderModule(device, &shader_desc);

    WGPUBindGroupLayoutEntry layout_entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    layout_entry.binding = 0;
    layout_entry.visibility = WGPUShaderStage_Compute;
    layout_entry.buffer.type = WGPUBufferBindingType_Storage;
    layout_entry.buffer.minBindingSize = sizeof(uint32_t);
    WGPUBindGroupLayoutDescriptor layout_desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    layout_desc.entryCount = 1;
    layout_desc.entries = &layout_entry;
    bind_group_layout = wgpuDeviceCreateBindGroupLayout(device, &layout_desc);

    WGPUPipelineLayoutDescriptor pipeline_layout_desc = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pipeline_layout_desc.bindGroupLayoutCount = 1;
    pipeline_layout_desc.bindGroupLayouts = &bind_group_layout;
    pipeline_layout = wgpuDeviceCreatePipelineLayout(device, &pipeline_layout_desc);

    WGPUComputePipelineDescriptor pipeline_desc = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    pipeline_desc.layout = pipeline_layout;
    pipeline_desc.compute.module = shader;
    pipeline_desc.compute.entryPoint = (WGPUStringView){ "main", WGPU_STRLEN };
    pipeline = wgpuDeviceCreateComputePipeline(device, &pipeline_desc);

    WGPUBufferDescriptor storage_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    storage_desc.size = sizeof(uint32_t);
    storage_desc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    storage_buffer = wgpuDeviceCreateBuffer(device, &storage_desc);
    WGPUBufferDescriptor readback_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    readback_desc.size = sizeof(uint32_t);
    readback_desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    readback_buffer = wgpuDeviceCreateBuffer(device, &readback_desc);

    WGPUBindGroupEntry bind_entry = WGPU_BIND_GROUP_ENTRY_INIT;
    bind_entry.binding = 0;
    bind_entry.buffer = storage_buffer;
    bind_entry.size = sizeof(uint32_t);
    WGPUBindGroupDescriptor bind_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bind_desc.layout = bind_group_layout;
    bind_desc.entryCount = 1;
    bind_desc.entries = &bind_entry;
    bind_group = wgpuDeviceCreateBindGroup(device, &bind_desc);

    if (!shader || !bind_group_layout || !pipeline_layout || !pipeline ||
        !storage_buffer || !readback_buffer || !bind_group) {
        finish_test(false, "resource or pipeline creation failed");
        return;
    }

    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    WGPUComputePassEncoder pass = encoder ? wgpuCommandEncoderBeginComputePass(encoder, NULL) : NULL;
    if (!encoder || !pass) {
        finish_test(false, "compute pass creation failed");
        if (pass) wgpuComputePassEncoderRelease(pass);
        if (encoder) wgpuCommandEncoderRelease(encoder);
        return;
    }
    wgpuComputePassEncoderSetPipeline(pass, pipeline);
    wgpuComputePassEncoderSetBindGroup(pass, 0, bind_group, 0, NULL);
    wgpuComputePassEncoderDispatchWorkgroups(pass, 1, 1, 1);
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    wgpuCommandEncoderCopyBufferToBuffer(encoder, storage_buffer, 0,
                                         readback_buffer, 0, sizeof(uint32_t));
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
    wgpuCommandEncoderRelease(encoder);
    if (!commands) {
        finish_test(false, "command buffer creation failed");
        return;
    }
    wgpuQueueSubmit(queue, 1, &commands);
    wgpuCommandBufferRelease(commands);

    WGPUBufferMapCallbackInfo map_cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    map_cb.mode = WGPUCallbackMode_AllowSpontaneous;
    map_cb.callback = on_readback;
    if (!wgpuBufferMapAsync(readback_buffer, WGPUMapMode_Read, 0,
                            sizeof(uint32_t), map_cb).id) {
        finish_test(false, "mapAsync future creation failed");
    }
}

static void SDLCALL on_adapter(WGPURequestAdapterStatus status, WGPUAdapter received,
                               WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestAdapterStatus_Success || !received) {
        SDL_Log("adapter request: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "requestAdapter failed");
        return;
    }
    adapter = received;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPURequestDeviceCallbackInfo cb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_device;
    if (!wgpuAdapterRequestDevice(adapter, &desc, cb).id) {
        finish_test(false, "requestDevice future creation failed");
    }
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv)
{
    (void)appstate; (void)argc; (void)argv;
    if (!SDLop_WebGPUAvailable()) {
        finish_test(false, "navigator.gpu unavailable");
        return SDL_APP_FAILURE;
    }
    if (!SDL_Init(0)) {
        finish_test(false, "SDL initialization failed");
        return SDL_APP_FAILURE;
    }
    instance = wgpuCreateInstance(NULL);
    if (!instance) {
        finish_test(false, "WebGPU instance creation failed");
        return SDL_APP_FAILURE;
    }
    WGPURequestAdapterCallbackInfo cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_adapter;
    if (!wgpuInstanceRequestAdapter(instance, NULL, cb).id) {
        finish_test(false, "requestAdapter future creation failed");
        return SDL_APP_FAILURE;
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    if (instance) wgpuInstanceProcessEvents(instance);
    if (!finished) return SDL_APP_CONTINUE;
    return passed ? SDL_APP_SUCCESS : SDL_APP_FAILURE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    return event->type == SDL_EVENT_QUIT ? SDL_APP_FAILURE : SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate; (void)result;
    if (bind_group) wgpuBindGroupRelease(bind_group);
    if (storage_buffer) wgpuBufferRelease(storage_buffer);
    if (readback_buffer) wgpuBufferRelease(readback_buffer);
    if (pipeline) wgpuComputePipelineRelease(pipeline);
    if (pipeline_layout) wgpuPipelineLayoutRelease(pipeline_layout);
    if (bind_group_layout) wgpuBindGroupLayoutRelease(bind_group_layout);
    if (shader) wgpuShaderModuleRelease(shader);
    if (queue) wgpuQueueRelease(queue);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
    SDL_Quit();
}
