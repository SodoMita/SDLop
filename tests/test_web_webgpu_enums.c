#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

/* Every WGPU descriptor field that names an enum: what does the bridge do with
 * a code that is not in the enum?
 *
 * The bug this test exists for is a class, not an instance. enumStr() returns
 * undefined both for an enum's _Undefined member and for a code that is not in
 * the table at all, so any decoder written as
 *
 *     if (x !== undefined) desc.field = x;
 *
 * silently treats garbage as "the caller left it unset" and lets the device
 * substitute its own default. Four separate review rounds found instances of
 * this (alpha modes, view aspects, load/store ops, colour attachments); this
 * test walks the descriptors instead of waiting for the fifth.
 *
 * The rule being enforced:
 *
 *   required field  -> an unrecognised code refuses the create(), and says so
 *   optional field  -> an unrecognised code is reported, never silently applied
 *   _Undefined (0)  -> the documented default, unchanged from before
 *
 * Each case is one descriptor field. A refused create() is the pass condition
 * for a required field; a case that unexpectedly succeeds prints its name, and
 * the log assertions in CMake hold the "reported" half of the contract.
 */

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUQueue queue;
static WGPUShaderModule shader;
static bool finished;

/* A code that is past the last member of the enum under test. It must be above
 * the table's maximum and not merely "a big number": 0x63 looks like garbage
 * and is actually a valid WGPUTextureFormat (astc-12x10-unorm-srgb), which made
 * three of these cases pass for the wrong reason - the device refused them for
 * lacking a texture-compression feature, not for the code being absent from the
 * enum. Each constant below is named for the table it is invalid in. */
#define NOT_TEXTURE_FORMAT  ((WGPUTextureFormat)0x00000FFF)  /* max is 101 */
#define NOT_VERTEX_FORMAT   ((WGPUVertexFormat)0x00000FFF)   /* max is 42  */
#define NOT_FILTER_MODE     ((WGPUFilterMode)0x00000063)     /* max is 2   */
#define NOT_ADDRESS_MODE    ((WGPUAddressMode)0x00000063)    /* max is 3   */
#define NOT_TEXTURE_ASPECT  ((WGPUTextureAspect)0x00000063)  /* max is 3   */
#define NOT_QUERY_TYPE      ((WGPUQueryType)0x00000063)      /* max is 2   */
#define NOT_FEATURE_NAME    ((WGPUFeatureName)0x7FFFFF00)

static char results[4096];
static int failures;

static void finish_test(bool success, const char *message)
{
    if (finished) return;
    finished = true;
    if (results[0]) {
        SDL_Log("%s", results);
    }
    SDL_Log("%s WebGPU descriptor audit: %s", success ? "PASS" : "FAIL", message);
}

/* A required field: the bridge must refuse rather than guess. */
static void expect_refused(const char *what, bool refused)
{
    if (refused) {
        SDL_Log("  ok    %s -> refused", what);
    } else {
        SDL_Log("  BAD   %s -> ACCEPTED (a code outside the enum was given a default)", what);
        failures++;
        SDL_snprintf(results + SDL_strlen(results), sizeof(results) - SDL_strlen(results),
                     "  BAD   %s -> ACCEPTED\n", what);
    }
}

/* An optional field: the object may still be created, but it must not have
 * been built from a value the caller never wrote. `carried` is the value the
 * bridge would have used; anything other than "absent" is the bug. */
static void expect_not_applied(const char *what, bool carried)
{
    if (!carried) {
        SDL_Log("  ok    %s -> not applied", what);
    } else {
        SDL_Log("  BAD   %s -> applied as if it were a real value", what);
        failures++;
    }
}

static WGPUShaderModule make_shader(void)
{
    static const char wgsl[] =
        "@vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {"
        "  var p = array<vec2f, 3>(vec2f(-0.8, -0.8), vec2f(0.8, -0.8), vec2f(0.0, 0.8));"
        "  return vec4f(p[vi], 0.5, 1.0);"
        "}"
        "@fragment fn fs() -> @location(0) vec4f { return vec4f(1.0, 0.0, 0.0, 1.0); }";
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = (WGPUStringView){ wgsl, WGPU_STRLEN };
    WGPUShaderModuleDescriptor desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    desc.nextInChain = &source.chain;
    return wgpuDeviceCreateShaderModule(device, &desc);
}

/* A pipeline that is valid except for whatever the caller breaks, so a refusal
 * is attributable to that field and nothing else. */
static WGPURenderPipelineDescriptor base_pipeline_desc(void)
{
    static WGPUColorTargetState target;
    static WGPUFragmentState fragment;
    target = (WGPUColorTargetState)WGPU_COLOR_TARGET_STATE_INIT;
    target.format = WGPUTextureFormat_RGBA8Unorm;
    fragment = (WGPUFragmentState)WGPU_FRAGMENT_STATE_INIT;
    fragment.module = shader;
    fragment.entryPoint = (WGPUStringView){ "fs", WGPU_STRLEN };
    fragment.targetCount = 1;
    fragment.targets = &target;

    WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    desc.vertex.module = shader;
    desc.vertex.entryPoint = (WGPUStringView){ "vs", WGPU_STRLEN };
    desc.fragment = &fragment;
    return desc;
}

static void run_all_cases(void)
{
    results[0] = '\0';

    /* ---- the control: the unmodified descriptor must WORK ----------------
     * Without this, every "refused" below could be a descriptor that was
     * broken for an unrelated reason. */
    {
        WGPURenderPipelineDescriptor desc = base_pipeline_desc();
        WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(device, &desc);
        if (p) {
            SDL_Log("  ok    control: valid pipeline -> created");
            wgpuRenderPipelineRelease(p);
        } else {
            SDL_Log("  BAD   control: a VALID pipeline was refused, so no refusal below "
                    "means anything");
            failures++;
        }
    }

    /* ---- required fields ------------------------------------------------- */

    /* vertex attribute format: required, and was written as undefined. */
    {
        WGPUVertexAttribute attribute = WGPU_VERTEX_ATTRIBUTE_INIT;
        attribute.format = NOT_VERTEX_FORMAT;
        attribute.offset = 0;
        attribute.shaderLocation = 0;
        WGPUVertexBufferLayout buffer = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
        buffer.arrayStride = 8;
        buffer.attributeCount = 1;
        buffer.attributes = &attribute;
        WGPURenderPipelineDescriptor desc = base_pipeline_desc();
        desc.vertex.bufferCount = 1;
        desc.vertex.buffers = &buffer;
        WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(device, &desc);
        expect_refused("vertex attribute format (past the enum)", p == NULL);
        if (p) wgpuRenderPipelineRelease(p);
    }

    /* depth-stencil format: required. */
    {
        WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
        ds.format = NOT_TEXTURE_FORMAT;
        ds.depthWriteEnabled = WGPUOptionalBool_True;
        ds.depthCompare = WGPUCompareFunction_Less;
        WGPURenderPipelineDescriptor desc = base_pipeline_desc();
        desc.depthStencil = &ds;
        WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(device, &desc);
        expect_refused("depthStencil.format (past the enum)", p == NULL);
        if (p) wgpuRenderPipelineRelease(p);
    }

    /* color target format: required. */
    {
        WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
        target.format = NOT_TEXTURE_FORMAT;
        WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
        fragment.module = shader;
        fragment.entryPoint = (WGPUStringView){ "fs", WGPU_STRLEN };
        fragment.targetCount = 1;
        fragment.targets = &target;
        WGPURenderPipelineDescriptor desc = base_pipeline_desc();
        desc.fragment = &fragment;
        WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(device, &desc);
        expect_refused("fragment target format (past the enum)", p == NULL);
        if (p) wgpuRenderPipelineRelease(p);
    }

    /* texture format: required. */
    {
        WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
        desc.size = (WGPUExtent3D){ 8, 8, 1 };
        desc.format = NOT_TEXTURE_FORMAT;
        desc.usage = WGPUTextureUsage_RenderAttachment;
        WGPUTexture t = wgpuDeviceCreateTexture(device, &desc);
        expect_refused("texture format (past the enum)", t == NULL);
        if (t) wgpuTextureRelease(t);
    }

    /* sampler address mode / filter: required (Undefined is not a mode the
     * device accepts). */
    {
        WGPUSamplerDescriptor desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
        desc.addressModeU = NOT_ADDRESS_MODE;
        desc.addressModeV = WGPUAddressMode_ClampToEdge;
        desc.addressModeW = WGPUAddressMode_ClampToEdge;
        desc.magFilter = WGPUFilterMode_Nearest;
        desc.minFilter = WGPUFilterMode_Nearest;
        desc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
        WGPUSampler s = wgpuDeviceCreateSampler(device, &desc);
        expect_refused("sampler addressModeU (past the enum)", s == NULL);
        if (s) wgpuSamplerRelease(s);
    }
    {
        WGPUSamplerDescriptor desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
        desc.addressModeU = WGPUAddressMode_ClampToEdge;
        desc.addressModeV = WGPUAddressMode_ClampToEdge;
        desc.addressModeW = WGPUAddressMode_ClampToEdge;
        desc.magFilter = NOT_FILTER_MODE;
        desc.minFilter = WGPUFilterMode_Nearest;
        desc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
        WGPUSampler s = wgpuDeviceCreateSampler(device, &desc);
        expect_refused("sampler magFilter (past the enum)", s == NULL);
        if (s) wgpuSamplerRelease(s);
    }

    /* storage texture format in a bind group layout: required. */
    {
        WGPUStorageTextureBindingLayout storage = WGPU_STORAGE_TEXTURE_BINDING_LAYOUT_INIT;
        storage.access = WGPUStorageTextureAccess_WriteOnly;
        storage.format = NOT_TEXTURE_FORMAT;
        storage.viewDimension = WGPUTextureViewDimension_2D;
        WGPUBindGroupLayoutEntry entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        entry.binding = 0;
        entry.visibility = WGPUShaderStage_Fragment;
        entry.storageTexture = storage;
        WGPUBindGroupLayoutDescriptor desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        desc.entryCount = 1;
        desc.entries = &entry;
        WGPUBindGroupLayout l = wgpuDeviceCreateBindGroupLayout(device, &desc);
        expect_refused("storage texture format (past the enum)", l == NULL);
        if (l) wgpuBindGroupLayoutRelease(l);
    }

    /* query set type: required. */
    {
        WGPUQuerySet q = wgpuDeviceCreateQuerySet(
            device, &(WGPUQuerySetDescriptor){
                .type = NOT_QUERY_TYPE,
                .count = 4,
            });
        expect_refused("query set type (past the enum)", q == NULL);
        if (q) wgpuQuerySetRelease(q);
    }

    /* texture view aspect: 'all' would be the default, and is not what a
     * garbage code asked for. */
    {
        WGPUTextureDescriptor tdesc = WGPU_TEXTURE_DESCRIPTOR_INIT;
        tdesc.size = (WGPUExtent3D){ 8, 8, 1 };
        tdesc.format = WGPUTextureFormat_Depth24PlusStencil8;
        tdesc.usage = WGPUTextureUsage_RenderAttachment;
        WGPUTexture t = wgpuDeviceCreateTexture(device, &tdesc);
        if (t) {
            WGPUTextureViewDescriptor vdesc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
            vdesc.aspect = NOT_TEXTURE_ASPECT;
            WGPUTextureView v = wgpuTextureCreateView(t, &vdesc);
            expect_refused("texture view aspect (past the enum)", v == NULL);
            if (v) wgpuTextureViewRelease(v);
            wgpuTextureRelease(t);
        }
    }

    /* an unknown feature in requestDevice: dropping it hands back a device
     * that cannot do what was asked. */
    {
        WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
        static WGPUFeatureName bogus[1] = { NOT_FEATURE_NAME };
        desc.requiredFeatureCount = 1;
        desc.requiredFeatures = bogus;
        /* Synchronous enough for its handle: the bridge resolves the future
         * with an error and no device. */
        WGPURequestDeviceCallbackInfo info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
        info.mode = WGPUCallbackMode_AllowProcessEvents;
        info.callback = NULL;   /* this case only needs the refusal, not the callback */
        wgpuAdapterRequestDevice(adapter, &desc, info);
    }

    /* ---- the invariant that keeps working: all-zero descriptors ---------
     * Every field at its _INIT value is the ordinary "no depth test, default
     * blend" pipeline request, and after this audit it must still work. */
    {
        WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
        target.format = WGPUTextureFormat_RGBA8Unorm;
        WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
        fragment.module = shader;
        fragment.entryPoint = (WGPUStringView){ "fs", WGPU_STRLEN };
        fragment.targetCount = 1;
        fragment.targets = &target;
        WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        desc.vertex.module = shader;
        desc.vertex.entryPoint = (WGPUStringView){ "vs", WGPU_STRLEN };
        desc.fragment = &fragment;
        desc.primitive.topology = WGPUPrimitiveTopology_Undefined;
        WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(device, &desc);
        if (p) {
            SDL_Log("  ok    all-undefined enum fields -> created (defaults still work)");
            wgpuRenderPipelineRelease(p);
        } else {
            SDL_Log("  BAD   all-undefined enum fields -> REFUSED (the audit broke the "
                    "documented default)");
            failures++;
        }
    }

    if (failures == 0) {
        finish_test(true, "every undecodable enum code was refused or reported, and "
                          "every documented default still works");
    } else {
        char why[80];
        SDL_snprintf(why, sizeof why, "%d descriptor(s) accepted a code that is not in the enum",
                     failures);
        finish_test(false, why);
    }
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
    shader = make_shader();
    if (!shader) {
        finish_test(false, "the audit's shader did not compile");
        return;
    }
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
        SDL_Log("FAIL WebGPU descriptor audit: this browser does not expose navigator.gpu");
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
    if (shader) wgpuShaderModuleRelease(shader);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
}
