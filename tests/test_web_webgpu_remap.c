#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

/* A buffer that is mapped, unmapped, and mapped again.
 *
 * WebGPU lets a buffer be mapped any number of times in sequence, and the
 * second map must succeed and see what the first one left behind. A buffer the
 * host forgot to release - a mapping that Unmap did not really hand back -
 * rejects the next mapAsync with a validation error instead.
 *
 * WebGPU will not let one buffer be both MapWrite and MapRead (MapWrite must be
 * alone; MapRead may only add CopyDst), so the cycle is exercised on two
 * buffers, each remapped after its own unmap:
 *
 *   A: MapWrite -> write MAGIC -> Unmap -> MapWrite again -> verify -> Unmap
 *   B: MapRead  -> Unmap -> copy MAGIC into it -> MapRead again -> verify
 *
 * B's second map is the interesting one: the data it must see was written by
 * the GPU rather than through a mapping, so it also proves the remap reaches
 * real buffer contents and not a stale host-side copy.
 */

#define MAGIC 0x53444c57u /* "SDLW" */

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUQueue queue;
static WGPUBuffer write_buffer;
static WGPUBuffer read_buffer;
static bool finished;

static void finish_test(bool success, const char *message)
{
    if (finished) return;
    finished = true;
    SDL_Log("%s WebGPU remap: %s", success ? "PASS" : "FAIL", message);
}

static void map_read_again(void);
static void map_write_again(void);
static void SDLCALL on_read_mapped(WGPUMapAsyncStatus status, WGPUStringView message,
                                   void *userdata1, void *userdata2);

static void SDLCALL on_read_mapped_again(WGPUMapAsyncStatus status, WGPUStringView message,
                                         void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPUMapAsyncStatus_Success) {
        SDL_Log("second MapRead: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "a MapRead buffer could not be mapped again after unmap");
        return;
    }
    const uint32_t *value = (const uint32_t *)wgpuBufferGetConstMappedRange(read_buffer, 0, sizeof(uint32_t));
    if (!value) {
        finish_test(false, "the second MapRead produced no readable range");
        return;
    }
    if (*value != MAGIC) {
        SDL_Log("expected %08x, got %08x", MAGIC, *value);
        finish_test(false, "the second map did not see the data written to the buffer");
        return;
    }
    wgpuBufferUnmap(read_buffer);
    finish_test(true, "map, unmap, map again (MapWrite and MapRead buffers)");
}

static void SDLCALL on_write_mapped_again(WGPUMapAsyncStatus status, WGPUStringView message,
                                          void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPUMapAsyncStatus_Success) {
        SDL_Log("second MapWrite: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "a MapWrite buffer could not be mapped again after unmap");
        return;
    }
    uint32_t *value = (uint32_t *)wgpuBufferGetMappedRange(write_buffer, 0, sizeof(uint32_t));
    if (!value) {
        finish_test(false, "the second MapWrite produced no writable range");
        return;
    }
    if (*value != MAGIC) {
        SDL_Log("expected %08x, got %08x", MAGIC, *value);
        finish_test(false, "the second MapWrite lost what the first one wrote");
        return;
    }
    wgpuBufferUnmap(write_buffer);

    /* now the read buffer's own cycle: map it, unmap it immediately */
    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_read_mapped;
    wgpuBufferMapAsync(read_buffer, WGPUMapMode_Read, 0, sizeof(uint32_t), info);
}

static void SDLCALL on_written(WGPUQueueWorkDoneStatus status, WGPUStringView message,
                               void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPUQueueWorkDoneStatus_Success) {
        SDL_Log("onSubmittedWorkDone: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "onSubmittedWorkDone failed");
        return;
    }
    map_read_again();
}

static void map_read_again(void)
{
    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_read_mapped_again;
    wgpuBufferMapAsync(read_buffer, WGPUMapMode_Read, 0, sizeof(uint32_t), info);
}

static void map_write_again(void)
{
    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_write_mapped_again;
    wgpuBufferMapAsync(write_buffer, WGPUMapMode_Write, 0, sizeof(uint32_t), info);
}

/* first MapRead: immediately unmap, then fill the buffer on the GPU side */
static void SDLCALL on_read_mapped(WGPUMapAsyncStatus status, WGPUStringView message,
                                   void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPUMapAsyncStatus_Success) {
        SDL_Log("first MapRead: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "the first MapRead failed");
        return;
    }
    wgpuBufferUnmap(read_buffer);

    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    if (!encoder) {
        finish_test(false, "command encoder creation failed");
        return;
    }
    wgpuCommandEncoderCopyBufferToBuffer(encoder, write_buffer, 0, read_buffer, 0, sizeof(uint32_t));
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
    wgpuCommandEncoderRelease(encoder);
    if (!commands) {
        finish_test(false, "command buffer creation failed");
        return;
    }
    wgpuQueueSubmit(queue, 1, &commands);
    wgpuCommandBufferRelease(commands);

    WGPUQueueWorkDoneCallbackInfo done = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    done.mode = WGPUCallbackMode_AllowSpontaneous;
    done.callback = on_written;
    wgpuQueueOnSubmittedWorkDone(queue, done);
}

/* first MapWrite: write the magic, unmap, then map it again */
static void SDLCALL on_write_mapped(WGPUMapAsyncStatus status, WGPUStringView message,
                                    void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPUMapAsyncStatus_Success) {
        SDL_Log("first MapWrite: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "the first MapWrite failed");
        return;
    }
    uint32_t *value = (uint32_t *)wgpuBufferGetMappedRange(write_buffer, 0, sizeof(uint32_t));
    if (!value) {
        finish_test(false, "the first MapWrite produced no writable range");
        return;
    }
    *value = MAGIC;
    wgpuBufferUnmap(write_buffer);

    /* the buffer is fully unmapped now: mapping it again must be allowed */
    map_write_again();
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

    WGPUBufferDescriptor write_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    write_desc.size = 16;
    write_desc.usage = WGPUBufferUsage_MapWrite | WGPUBufferUsage_CopySrc;
    write_buffer = wgpuDeviceCreateBuffer(device, &write_desc);

    WGPUBufferDescriptor read_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    read_desc.size = 16;
    read_desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    read_buffer = wgpuDeviceCreateBuffer(device, &read_desc);

    if (!write_buffer || !read_buffer) {
        finish_test(false, "createBuffer failed");
        return;
    }

    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_write_mapped;
    wgpuBufferMapAsync(write_buffer, WGPUMapMode_Write, 0, sizeof(uint32_t), info);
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
        SDL_Log("FAIL WebGPU remap: this browser does not expose navigator.gpu");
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
    if (write_buffer) wgpuBufferRelease(write_buffer);
    if (read_buffer) wgpuBufferRelease(read_buffer);
    if (queue) wgpuQueueRelease(queue);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
}
