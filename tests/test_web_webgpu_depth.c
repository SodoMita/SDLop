#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

/* A real depth-tested render pass, read back pixel by pixel.
 *
 * Two triangles are drawn into a depth24plus attachment with the SAME x/y
 * coverage but different depth: red at z=0.25 and green at z=0.75. With a
 * working depth test only the nearer one (red) survives. The centre pixel is
 * read back through copyTextureToBuffer and must be red - so this asserts
 * depth testing end to end, not just that a frame was submitted.
 *
 * It exists because the depth/stencil path is generic descriptor marshalling
 * with no dedicated helper: the C adapter fills in a
 * WGPURenderPassDepthStencilAttachment, the JS side decodes it, and a single
 * dropped field turns the whole pass into an invalid command buffer that
 * silently draws nothing. A mock cannot catch that; only a real device can.
 */

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUQueue queue;
static WGPUShaderModule shader;
static WGPURenderPipeline pipeline;
static WGPUTexture color_target;
static WGPUTexture depth_target;
static WGPUBuffer readback;
static bool finished;

#define WIDTH 64
#define HEIGHT 64

static void finish_test(bool success, const char *message)
{
    if (finished) return;
    finished = true;
    SDL_Log("%s WebGPU depth test: %s", success ? "PASS" : "FAIL", message);
}

static void SDLCALL on_readback(WGPUMapAsyncStatus status, WGPUStringView message,
                                void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPUMapAsyncStatus_Success) {
        SDL_Log("readback mapAsync: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "the readback could not be mapped");
        return;
    }
    const uint8_t *pixels = (const uint8_t *)wgpuBufferGetConstMappedRange(readback, 0, WIDTH * HEIGHT * 4);
    if (!pixels) {
        finish_test(false, "the readback produced no readable range");
        return;
    }
    const uint8_t *centre = pixels + ((HEIGHT / 2) * WIDTH + (WIDTH / 2)) * 4;
    const uint8_t r = centre[0], g = centre[1], b = centre[2], a = centre[3];
    SDL_Log("centre pixel: r=%u g=%u b=%u a=%u", r, g, b, a);

    bool ok;
    const char *why;
    if (a == 0) {
        ok = false;
        why = "the centre pixel is transparent - nothing was drawn into the pass";
    } else if (r > 200 && g < 60 && b < 60) {
        ok = true;
        why = "the nearer (red) triangle won the depth test";
    } else if (g > 200 && r < 60 && b < 60) {
        ok = false;
        why = "the farther (green) triangle won - the depth attachment was not honoured";
    } else {
        ok = false;
        why = "the centre pixel is neither triangle colour";
    }
    wgpuBufferUnmap(readback);
    finish_test(ok, why);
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

    /* Two overlapping triangles: z=0.25 red, z=0.75 green. The vertex shader
     * picks the depth from the instance index, so one draw call each. */
    static const char wgsl[] =
        "@vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {"
        "  var p = array<vec2f, 3>(vec2f(-0.8, -0.8), vec2f(0.8, -0.8), vec2f(0.0, 0.8));"
        "  return vec4f(p[vi], 0.25, 1.0);"
        "}"
        "@fragment fn fs_near() -> @location(0) vec4f { return vec4f(1.0, 0.0, 0.0, 1.0); }";
    static const char wgsl_far[] =
        "@vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {"
        "  var p = array<vec2f, 3>(vec2f(-0.8, -0.8), vec2f(0.8, -0.8), vec2f(0.0, 0.8));"
        "  return vec4f(p[vi], 0.75, 1.0);"
        "}"
        "@fragment fn fs_far() -> @location(0) vec4f { return vec4f(0.0, 1.0, 0.0, 1.0); }";

    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = (WGPUStringView){ wgsl, WGPU_STRLEN };
    WGPUShaderModuleDescriptor shader_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    shader_desc.nextInChain = &source.chain;
    shader = wgpuDeviceCreateShaderModule(device, &shader_desc);
    if (!shader) {
        finish_test(false, "the near-triangle shader did not compile");
        return;
    }

    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = WGPUTextureFormat_RGBA8Unorm;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = shader;
    fragment.entryPoint = (WGPUStringView){ "fs_near", WGPU_STRLEN };
    fragment.targetCount = 1;
    fragment.targets = &target;

    WGPUDepthStencilState depth_state = WGPU_DEPTH_STENCIL_STATE_INIT;
    depth_state.format = WGPUTextureFormat_Depth24Plus;
    depth_state.depthWriteEnabled = WGPUOptionalBool_True;
    depth_state.depthCompare = WGPUCompareFunction_Less;

    WGPURenderPipelineDescriptor pipeline_desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pipeline_desc.vertex.module = shader;
    pipeline_desc.vertex.entryPoint = (WGPUStringView){ "vs", WGPU_STRLEN };
    pipeline_desc.fragment = &fragment;
    pipeline_desc.depthStencil = &depth_state;
    pipeline = wgpuDeviceCreateRenderPipeline(device, &pipeline_desc);
    if (!pipeline) {
        finish_test(false, "the depth-tested pipeline was rejected");
        return;
    }

    /* second shader for the far triangle */
    WGPUShaderSourceWGSL source_far = WGPU_SHADER_SOURCE_WGSL_INIT;
    source_far.code = (WGPUStringView){ wgsl_far, WGPU_STRLEN };
    WGPUShaderModuleDescriptor desc_far = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    desc_far.nextInChain = &source_far.chain;
    WGPUShaderModule shader_far = wgpuDeviceCreateShaderModule(device, &desc_far);
    if (!shader_far) {
        finish_test(false, "the far-triangle shader did not compile");
        return;
    }
    WGPUFragmentState fragment_far = fragment;
    fragment_far.module = shader_far;
    fragment_far.entryPoint = (WGPUStringView){ "fs_far", WGPU_STRLEN };
    WGPURenderPipelineDescriptor pipeline_desc_far = pipeline_desc;
    pipeline_desc_far.fragment = &fragment_far;
    WGPURenderPipeline pipeline_far = wgpuDeviceCreateRenderPipeline(device, &pipeline_desc_far);
    wgpuShaderModuleRelease(shader_far);
    if (!pipeline_far) {
        finish_test(false, "the far-triangle pipeline was rejected");
        return;
    }

    WGPUTextureDescriptor color_desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    color_desc.size = (WGPUExtent3D){ WIDTH, HEIGHT, 1 };
    color_desc.format = WGPUTextureFormat_RGBA8Unorm;
    color_desc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    color_target = wgpuDeviceCreateTexture(device, &color_desc);

    WGPUTextureDescriptor depth_desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    depth_desc.size = (WGPUExtent3D){ WIDTH, HEIGHT, 1 };
    depth_desc.format = WGPUTextureFormat_Depth24Plus;
    depth_desc.usage = WGPUTextureUsage_RenderAttachment;
    depth_target = wgpuDeviceCreateTexture(device, &depth_desc);

    WGPUBufferDescriptor buffer_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    buffer_desc.size = WIDTH * HEIGHT * 4;
    buffer_desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    readback = wgpuDeviceCreateBuffer(device, &buffer_desc);

    if (!color_target || !depth_target || !readback) {
        finish_test(false, "render target or readback creation failed");
        return;
    }

    /* draw BOTH triangles into the pass: near first, then far. If depth is
     * not honoured the far (green) one lands on top and the pixel is green. */
    WGPUTextureView color_view = wgpuTextureCreateView(color_target, NULL);
    WGPUTextureView depth_view = wgpuTextureCreateView(depth_target, NULL);

    WGPURenderPassDepthStencilAttachment depth_attachment =
        WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    depth_attachment.view = depth_view;
    /* depthLoadOp is deliberately left at its INIT value (Undefined) and only
     * the store op and clear value are set - the shape a caller gets from the
     * INIT macro with "store it, clearing to 1.0". WebGPU refuses a depth
     * attachment in that state, and the bridge used to drop the undefined load
     * op entirely instead of resolving it, so the pass became invalid. */
    depth_attachment.depthStoreOp = WGPUStoreOp_Store;
    depth_attachment.depthClearValue = 1.0f;

    WGPURenderPassColorAttachment color_attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    color_attachment.view = color_view;
    color_attachment.loadOp = WGPULoadOp_Clear;
    color_attachment.storeOp = WGPUStoreOp_Store;
    color_attachment.clearValue = (WGPUColor){ 0.0, 0.0, 0.0, 1.0 };

    WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    pass_desc.colorAttachmentCount = 1;
    pass_desc.colorAttachments = &color_attachment;
    pass_desc.depthStencilAttachment = &depth_attachment;

    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    WGPURenderPassEncoder pass = encoder ? wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc) : NULL;
    if (!encoder || !pass) {
        finish_test(false, "creating the depth-tested pass failed");
        return;
    }
    wgpuRenderPassEncoderSetPipeline(pass, pipeline);
    wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    wgpuRenderPassEncoderSetPipeline(pass, pipeline_far);
    wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(pass);
    wgpuRenderPassEncoderRelease(pass);

    const WGPUTexelCopyTextureInfo src = {
        .texture = color_target, .mipLevel = 0,
        .origin = { 0, 0, 0 }, .aspect = WGPUTextureAspect_All,
    };
    const WGPUTexelCopyBufferInfo dst = {
        .buffer = readback,
        .layout = { .offset = 0, .bytesPerRow = WIDTH * 4, .rowsPerImage = HEIGHT },
    };
    const WGPUExtent3D extent = { WIDTH, HEIGHT, 1 };
    wgpuCommandEncoderCopyTextureToBuffer(encoder, &src, &dst, &extent);

    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
    wgpuCommandEncoderRelease(encoder);
    if (!commands) {
        finish_test(false, "command buffer creation failed");
        return;
    }
    wgpuQueueSubmit(queue, 1, &commands);
    wgpuCommandBufferRelease(commands);

    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_readback;
    wgpuBufferMapAsync(readback, WGPUMapMode_Read, 0, WIDTH * HEIGHT * 4, info);
}

static void SDLCALL on_adapter(WGPURequestAdapterStatus status, WGPUAdapter result,
                               WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestAdapterStatus_Success || !result) {
        SDL_Log("adapter request: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "requestAdapter failed");
        return;
    }
    adapter = result;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPURequestDeviceCallbackInfo info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_device;
    wgpuAdapterRequestDevice(adapter, &desc, info);
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv)
{
    (void)appstate; (void)argc; (void)argv;
    if (!SDLop_WebGPUAvailable()) {
        SDL_Log("FAIL WebGPU depth test: this browser does not expose navigator.gpu");
        return SDL_APP_FAILURE;
    }
    instance = wgpuCreateInstance(NULL);
    if (!instance) {
        finish_test(false, "createInstance failed");
        return SDL_APP_FAILURE;
    }
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    WGPURequestAdapterCallbackInfo info = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_adapter;
    wgpuInstanceRequestAdapter(instance, &options, info);
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    return finished ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    return event->type == SDL_EVENT_QUIT ? SDL_APP_FAILURE : SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate; (void)result;
    if (readback) wgpuBufferRelease(readback);
    if (color_target) wgpuTextureRelease(color_target);
    if (depth_target) wgpuTextureRelease(depth_target);
    if (pipeline) wgpuRenderPipelineRelease(pipeline);
    if (shader) wgpuShaderModuleRelease(shader);
    if (queue) wgpuQueueRelease(queue);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
}
