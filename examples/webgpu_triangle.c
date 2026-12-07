#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

static SDL_Window *window;
static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUQueue queue;
static WGPUSurface surface;
static WGPURenderPipeline pipeline;
static WGPUTextureFormat surface_format;
static bool ready;
static uint32_t submitted_frames;

static void SDLCALL on_device(WGPURequestDeviceStatus status, WGPUDevice result,
                              WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestDeviceStatus_Success || !result) {
        SDL_Log("WebGPU device request failed: %.*s", (int)message.length,
                message.data ? message.data : "");
        return;
    }
    device = result;
    queue = wgpuDeviceGetQueue(device);
    surface = SDLop_WebGPUCreateSurface(window, instance);
    if (!surface) {
        SDL_Log("Could not create the WebGPU canvas surface: %s", SDL_GetError());
        return;
    }
    surface_format = SDLop_WebGPUGetPreferredCanvasFormat();
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = device;
    config.format = surface_format;
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = 640;
    config.height = 480;
    wgpuSurfaceConfigure(surface, &config);

    static const char shader_code[] =
        "@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {"
        "  var p = array<vec2f, 3>(vec2f(0.0, 0.65), vec2f(-0.65, -0.55), vec2f(0.65, -0.55));"
        "  return vec4f(p[i], 0.0, 1.0);"
        "}"
        "@fragment fn fs_main() -> @location(0) vec4f { return vec4f(0.12, 0.72, 0.94, 1.0); }";
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ shader_code, sizeof(shader_code) - 1 };
    WGPUShaderModuleDescriptor shader_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    shader_desc.nextInChain = &wgsl.chain;
    WGPUShaderModule shader = wgpuDeviceCreateShaderModule(device, &shader_desc);
    if (!shader) {
        SDL_Log("Could not create WGSL shader module");
        return;
    }

    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = surface_format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = shader;
    fragment.entryPoint = (WGPUStringView){ "fs_main", WGPU_STRLEN };
    fragment.targetCount = 1;
    fragment.targets = &target;
    WGPURenderPipelineDescriptor pipeline_desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pipeline_desc.vertex.module = shader;
    pipeline_desc.vertex.entryPoint = (WGPUStringView){ "vs_main", WGPU_STRLEN };
    pipeline_desc.fragment = &fragment;
    pipeline = wgpuDeviceCreateRenderPipeline(device, &pipeline_desc);
    wgpuShaderModuleRelease(shader);
    if (!pipeline) {
        SDL_Log("Could not create render pipeline");
        return;
    }
    ready = true;
}

static void SDLCALL on_adapter(WGPURequestAdapterStatus status, WGPUAdapter result,
                               WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestAdapterStatus_Success || !result) {
        SDL_Log("WebGPU adapter request failed: %.*s", (int)message.length,
                message.data ? message.data : "");
        return;
    }
    adapter = result;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPURequestDeviceCallbackInfo cb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_device;
    (void)wgpuAdapterRequestDevice(adapter, &desc, cb);
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv)
{
    (void)appstate; (void)argc; (void)argv;
    if (!SDLop_WebGPUAvailable()) {
        SDL_Log("This browser does not expose navigator.gpu");
        return SDL_APP_FAILURE;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) return SDL_APP_FAILURE;
    window = SDL_CreateWindow("SDLop WebGPU triangle", 640, 480, 0);
    if (!window) return SDL_APP_FAILURE;
    instance = wgpuCreateInstance(NULL);
    if (!instance) return SDL_APP_FAILURE;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    WGPURequestAdapterCallbackInfo cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_adapter;
    (void)wgpuInstanceRequestAdapter(instance, &options, cb);
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    if (!ready) return SDL_APP_CONTINUE;
    WGPUSurfaceTexture current = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(surface, &current);
    if (!current.texture || (current.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
                             current.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal)) {
        return SDL_APP_CONTINUE;
    }
    WGPUTextureView view = wgpuTextureCreateView(current.texture, NULL);
    WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    attachment.view = view;
    attachment.loadOp = WGPULoadOp_Clear;
    attachment.storeOp = WGPUStoreOp_Store;
    attachment.clearValue = (WGPUColor){ 0.025, 0.035, 0.08, 1.0 };
    WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    pass_desc.colorAttachmentCount = 1;
    pass_desc.colorAttachments = &attachment;
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc);
    wgpuRenderPassEncoderSetPipeline(pass, pipeline);
    wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(pass);
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
    wgpuQueueSubmit(queue, 1, &commands);
    (void)wgpuSurfacePresent(surface);
    ++submitted_frames;
    wgpuCommandBufferRelease(commands);
    wgpuRenderPassEncoderRelease(pass);
    wgpuCommandEncoderRelease(encoder);
    wgpuTextureViewRelease(view);
    wgpuTextureRelease(current.texture);
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    return event->type == SDL_EVENT_QUIT ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

__attribute__((export_name("webgpu_triangle_ready")))
int webgpu_triangle_ready(void)
{
    return ready ? 1 : 0;
}

__attribute__((export_name("webgpu_triangle_submitted_frames")))
uint32_t webgpu_triangle_submitted_frames(void)
{
    return submitted_frames;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate; (void)result;
    if (pipeline) wgpuRenderPipelineRelease(pipeline);
    if (surface) wgpuSurfaceRelease(surface);
    if (queue) wgpuQueueRelease(queue);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
}
