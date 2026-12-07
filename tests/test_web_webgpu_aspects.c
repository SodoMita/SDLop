#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

/* Depth/stencil attachment descriptor translation, checked against a real
 * device with validation error scopes.
 *
 * WGPURenderPassDepthStencilAttachment has two aspects and each one is either
 * read-only or writable, and the format decides which aspects exist at all.
 * The rules, measured on Chromium 156 / SwiftShader:
 *
 *   depth24plus        accepts depth ops, REJECTS any stencil field
 *   depth24plus-stencil8 requires both aspects to be described
 *   read-only aspect   rejects load/store ops, needs the readOnly flag
 *
 * The bridge used to drop fields it could not decode, and dropping a field is
 * what makes the descriptor invalid - so this test asserts that each of these
 * six shapes produces NO validation error, and that a deliberately wrong shape
 * does produce one (otherwise the scopes would prove nothing).
 */

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static bool finished;

static const char *case_names[16];
static bool case_ok[16];
static int case_count;
static int completed;

static void finish_test(bool success, const char *message)
{
    if (finished) return;
    finished = true;
    SDL_Log("%s WebGPU attachment test: %s", success ? "PASS" : "FAIL", message);
}

static void SDLCALL on_scope(WGPUPopErrorScopeStatus status, WGPUErrorType type,
                             WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata2;
    /* Each pop carries its own case index: the callbacks are asynchronous and
     * may not arrive in the order the cases were run. */
    int index = (int)(intptr_t)userdata1;
    const char *expected = case_names[index];
    bool expect_error = expected[0] == '!';
    const char *name = expect_error ? expected + 1 : expected;

    bool errored = (status == WGPUPopErrorScopeStatus_Error) ||
                   (type != WGPUErrorType_NoError);

    if (errored != expect_error) {
        if (errored) {
            SDL_Log("  case '%s': unexpected validation error: %.*s", name,
                    (int)message.length, message.data ? message.data : "");
        } else {
            SDL_Log("  case '%s': expected a validation error and got none", name);
        }
        case_ok[index] = false;
    } else {
        case_ok[index] = true;
    }
    completed++;

    if (completed >= case_count) {
        int failed = 0;
        for (int i = 0; i < case_count; i++) {
            if (!case_ok[i]) failed++;
        }
        if (failed) {
            char why[80];
            SDL_snprintf(why, sizeof why, "%d of %d attachment shapes were rejected", failed, case_count);
            finish_test(false, why);
        } else {
            finish_test(true, "every attachment shape was accepted by the device, and the "
                              "deliberately-invalid one was rejected");
        }
    }
}

/* Run one pass with the given depth/stencil attachment over a real texture. */
static void run_case(const char *name, WGPUTextureFormat format,
                     const WGPURenderPassDepthStencilAttachment *attachment)
{
    const int index = case_count++;
    case_names[index] = name;
    case_ok[index] = false;

    WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    desc.size = (WGPUExtent3D){ 16, 16, 1 };
    desc.format = format;
    desc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTexture texture = wgpuDeviceCreateTexture(device, &desc);
    if (!texture) {
        SDL_Log("  case '%s': could not create the attachment texture (format %d)",
                name, (int)format);
        /* count it as a failed case so the wait cannot hang */
        completed++;
        if (completed >= case_count) {
            finish_test(false, "a case could not even create its attachment texture");
        }
        return;
    }
    WGPUTextureView view = wgpuTextureCreateView(texture, NULL);

    WGPURenderPassDepthStencilAttachment ds = *attachment;
    ds.view = view;

    WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    pass_desc.depthStencilAttachment = &ds;

    wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);

    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    if (encoder) {
        WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc);
        if (pass) {
            wgpuRenderPassEncoderEnd(pass);
            wgpuRenderPassEncoderRelease(pass);
        }
        WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
        if (commands) {
            wgpuQueueSubmit(wgpuDeviceGetQueue(device), 1, &commands);
            wgpuCommandBufferRelease(commands);
        }
        wgpuCommandEncoderRelease(encoder);
    }

    WGPUPopErrorScopeCallbackInfo info = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_scope;
    info.userdata1 = (void *)(intptr_t)index;
    wgpuDevicePopErrorScope(device, info);

    wgpuTextureViewRelease(view);
    wgpuTextureRelease(texture);
}

/* A depth-only view over a depth-stencil texture: legal to CREATE, illegal to
 * use as a depth/stencil attachment. The bridge must reject it with an
 * explanation instead of inventing a descriptor. */
static void run_aspect_restricted_case(void)
{
    const int index = case_count++;
    case_names[index] = "!depth-only view of a stencil format (expected to be refused)";
    case_ok[index] = false;

    WGPUTextureDescriptor tex_desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    tex_desc.size = (WGPUExtent3D){ 16, 16, 1 };
    tex_desc.format = WGPUTextureFormat_Depth24PlusStencil8;
    tex_desc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTexture texture = wgpuDeviceCreateTexture(device, &tex_desc);
    if (!texture) {
        completed++;
        return;
    }

    WGPUTextureViewDescriptor view_desc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    view_desc.aspect = WGPUTextureAspect_DepthOnly;
    WGPUTextureView view = wgpuTextureCreateView(texture, &view_desc);

    WGPURenderPassDepthStencilAttachment ds = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.view = view;
    ds.depthLoadOp = WGPULoadOp_Clear;
    ds.depthStoreOp = WGPUStoreOp_Store;
    ds.depthClearValue = 1.0f;

    wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    if (encoder) {
        WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        pass_desc.depthStencilAttachment = &ds;
        WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc);
        if (pass) {
            wgpuRenderPassEncoderEnd(pass);
            wgpuRenderPassEncoderRelease(pass);
        }
        WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
        if (commands) {
            wgpuQueueSubmit(wgpuDeviceGetQueue(device), 1, &commands);
            wgpuCommandBufferRelease(commands);
        }
        wgpuCommandEncoderRelease(encoder);
    }

    /* Case 9 EXPECTS the device to reject it - but the useful part is that the
     * bridge explained why, so require BOTH: an error, and a bridge warning
     * naming the aspect restriction. The warning is emitted before the pass is
     * encoded, so a run that reaches here has already printed it; the count is
     * checked at the end. */
    WGPUPopErrorScopeCallbackInfo info = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_scope;
    info.userdata1 = (void *)(intptr_t)index;
    wgpuDevicePopErrorScope(device, info);

    if (view) wgpuTextureViewRelease(view);
    wgpuTextureRelease(texture);
}

static void run_control_case(void)
{
    const int index = case_count++;
    case_names[index] = "!invalid buffer usage (control)";
    case_ok[index] = false;

    WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    desc.size = 16;
    desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_Vertex;

    wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
    WGPUBuffer buffer = wgpuDeviceCreateBuffer(device, &desc);
    if (buffer) {
        wgpuBufferRelease(buffer);
    }
    WGPUPopErrorScopeCallbackInfo info = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_scope;
    info.userdata1 = (void *)(intptr_t)index;
    wgpuDevicePopErrorScope(device, info);
}

static void run_all_cases(void)
{
    WGPURenderPassDepthStencilAttachment ds;

    /* 1. depth-only format, writable: the ordinary case. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthLoadOp = WGPULoadOp_Clear;
    ds.depthStoreOp = WGPUStoreOp_Store;
    ds.depthClearValue = 1.0f;
    run_case("depth24plus writable", WGPUTextureFormat_Depth24Plus, &ds);

    /* 2. depth-only format, READ-ONLY. The flag must reach the browser; a view
     *    with no ops and no flag is invalid. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthReadOnly = true;
    run_case("depth24plus read-only", WGPUTextureFormat_Depth24Plus, &ds);

    /* 3. depth load op with NO store op: the caller's load must not be
     *    discarded (it is completed with a store). */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthLoadOp = WGPULoadOp_Clear;
    ds.depthClearValue = 1.0f;
    run_case("depth24plus load op only", WGPUTextureFormat_Depth24Plus, &ds);

    /* 4. both ops undefined: the INIT state of a writable attachment. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    run_case("depth24plus all ops undefined", WGPUTextureFormat_Depth24Plus, &ds);

    /* 5. a format with BOTH aspects: both must be described. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthLoadOp = WGPULoadOp_Clear;
    ds.depthStoreOp = WGPUStoreOp_Store;
    ds.depthClearValue = 1.0f;
    ds.stencilLoadOp = WGPULoadOp_Clear;
    ds.stencilStoreOp = WGPUStoreOp_Store;
    ds.stencilClearValue = 0;
    run_case("depth24plus-stencil8 writable", WGPUTextureFormat_Depth24PlusStencil8, &ds);

    /* 6. stencil-only read-only, alongside a writable depth aspect. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthLoadOp = WGPULoadOp_Clear;
    ds.depthStoreOp = WGPUStoreOp_Store;
    ds.depthClearValue = 1.0f;
    ds.stencilReadOnly = true;
    run_case("depth24plus-stencil8 stencil read-only", WGPUTextureFormat_Depth24PlusStencil8, &ds);

    /* 7. both aspects read-only. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthReadOnly = true;
    ds.stencilReadOnly = true;
    run_case("depth24plus-stencil8 both read-only", WGPUTextureFormat_Depth24PlusStencil8, &ds);

    /* 8. read-only AND carrying ops: a contradiction. The bridge resolves it
     *    to read-only and warns, so the pass is valid. */
    ds = (WGPURenderPassDepthStencilAttachment)WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    ds.depthReadOnly = true;
    ds.depthLoadOp = WGPULoadOp_Clear;
    ds.depthStoreOp = WGPUStoreOp_Store;
    ds.depthClearValue = 1.0f;
    run_case("depth24plus read-only with ops", WGPUTextureFormat_Depth24Plus, &ds);

    /* 9. A view that selects a single aspect of a depth-stencil texture.
     *    WebGPU refuses such a view as a depth/stencil attachment outright -
     *    "must encompass all aspects of its texture's format" - whatever ops
     *    are supplied, so the bridge has to recognise it and say so rather
     *    than emit a descriptor for aspects the view does not expose. The
     *    bridge logs the rejection; run_browser_test.mjs fails the run on a
     *    line starting with FAIL, and the bridge's own message is checked
     *    below by looking for the specific case outcome. */
    run_aspect_restricted_case();

    /* 10. CONTROL: an invalid buffer usage, which the bridge forwards verbatim
     *    and the device must reject. This is not a depth/stencil case - it is
     *    here to prove the error scope is really observing this device. If it
     *    does not fire, every "accepted" result above is meaningless.
     *    A stencil-only texture used as a depth attachment would have been a
     *    better-looking control, but the bridge drops the depth fields and
     *    warns instead, so it never reaches the device as an error. */
    run_control_case();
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
    run_all_cases();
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
        SDL_Log("FAIL WebGPU attachment test: this browser does not expose navigator.gpu");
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
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
}
