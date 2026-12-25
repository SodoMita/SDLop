/*
 * SDLop browser WebGPU implementation.
 *
 * The WebGPU C ABI is implemented here without Emscripten. Objects are small
 * C wrappers around opaque browser-side handles; descriptor data crosses the
 * wasm boundary through the binary protocol in web/webgpu.mjs.
 */
#include "internal/sdlop_internal.h"
#include "SDL3/SDLop_webgpu.h"
#include "video/web/sdlop_webgpu_host.h"
#include "video/web/sdlop_web_host.h"
#include "internal/sdlop_platform.h"

#if SDLOP_WEB
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define U64_UNDEFINED UINT64_MAX
#define U32_UNDEFINED UINT32_MAX
#define STR_NULL UINT32_MAX

typedef struct WgpuObjectHeader {
    uint32_t js_id;
    uint32_t refs;
    uint32_t kind;
    struct WgpuObjectHeader *next;
} WgpuObjectHeader;

typedef struct WgpuBaseImpl { WgpuObjectHeader hdr; } WgpuBaseImpl;
struct WGPUInstanceImpl { WgpuObjectHeader hdr; uint32_t ext_refs; uint32_t total_refs; uint32_t features; size_t wait_max; };
struct WGPUAdapterImpl { WgpuObjectHeader hdr; WGPUInstance instance; };
struct WGPUDeviceImpl { WgpuObjectHeader hdr; WGPUInstance instance; WGPUFuture lost; WGPUDeviceLostCallbackInfo lost_cb; WGPUUncapturedErrorCallbackInfo uncaptured; uint32_t ext_refs; uint8_t destroyed; };
typedef struct WgpuMappedRange { struct WgpuMappedRange *next; uint32_t host_id; void *allocation; void *aligned; size_t size; uint64_t offset; uint8_t writable; } WgpuMappedRange;
struct WGPUBufferImpl { WgpuObjectHeader hdr; WGPUInstance instance; uint64_t size; uint32_t usage; WGPUBufferMapState map_state; uint32_t map_mode; uint64_t map_offset, map_size; WgpuMappedRange *ranges; };
struct WGPUSurfaceImpl { WgpuObjectHeader hdr; WGPUDevice configured_device; WGPUTextureFormat format; WGPUTextureUsage usage; uint32_t width, height, current; };
struct WGPUQueueImpl { WgpuObjectHeader hdr; WGPUInstance instance; };
struct WGPUShaderModuleImpl { WgpuObjectHeader hdr; WGPUInstance instance; };

#define KIND_INSTANCE 1
#define KIND_ADAPTER 2
#define KIND_DEVICE 3
#define KIND_BUFFER 4
#define KIND_SURFACE 5
#define KIND_OTHER 6
#define KIND_QUEUE 7
#define KIND_SHADER 8

typedef struct WgpuWriter { uint8_t *data; size_t len, cap; uint8_t local[256]; int failed; } WgpuWriter;
typedef struct WgpuReader { const uint8_t *data; size_t len, pos; int failed; } WgpuReader;
static uint64_t g_future_id = 1;
static SDL_SpinLock g_futures_lock;
static SDL_SpinLock g_objects_lock;

typedef enum FutureKind { FUTURE_ADAPTER, FUTURE_DEVICE, FUTURE_LOST, FUTURE_MAP, FUTURE_QUEUE, FUTURE_SCOPE, FUTURE_COMPILATION, FUTURE_PIPELINE } FutureKind;
typedef enum PendingKind { PENDING_NONE, PENDING_OBJECT, PENDING_SCOPE, PENDING_COMPILATION } PendingKind;
typedef struct WgpuFutureNode {
    struct WgpuFutureNode *next;
    uint64_t id;
    WGPUInstance instance;
    FutureKind kind;
    WGPUCallbackMode mode;
    void *ud1, *ud2;
    union { WGPURequestAdapterCallback adapter; WGPURequestDeviceCallback device; WGPUBufferMapCallback map; WGPUQueueWorkDoneCallback queue; WGPUPopErrorScopeCallback scope; WGPUCompilationInfoCallback compilation; WGPUCreateComputePipelineAsyncCallback compute; WGPUCreateRenderPipelineAsyncCallback render; WGPUDeviceLostCallback lost; } cb;
    WGPUBuffer buffer;
    WGPUDevice owner_device;
    WGPUDeviceLostCallbackInfo lost_cb;
    uint64_t lost_future_id;
    uint8_t pipeline_is_render;
    WGPUUncapturedErrorCallbackInfo uncaptured;
    uint8_t pending_kind;
    uint32_t pending_status, pending_value;
    uint32_t pending_ptr, pending_len;
} WgpuFutureNode;
static WgpuFutureNode *g_futures;
static WgpuObjectHeader *g_objects;

static void *wgpu_calloc(size_t n, size_t size) { return SDL_calloc(n, size); }
static void wgpu_free(void *p) { SDL_free(p); }
static uint32_t obj_id(const void *p) { return p ? ((const WgpuObjectHeader *)p)->js_id : 0; }
static WGPUStringView string_view(const char *p, size_t n) { WGPUStringView s; s.data=p; s.length=n; return s; }
static void wr_reserve(WgpuWriter *w, size_t n) {
    if (w->failed || n > SIZE_MAX - w->len) { w->failed=1; return; }
    size_t need=w->len+n; if (need<=w->cap) return;
    size_t cap=w->cap ? w->cap : sizeof(w->local); while(cap<need) { if(cap>SIZE_MAX/2){w->failed=1;return;} cap*=2; }
    uint8_t *p=(uint8_t *)wgpu_calloc(cap,1); if(!p){w->failed=1;return;} if(w->len) memcpy(p,w->data,w->len); if(w->data!=w->local) wgpu_free(w->data); w->data=p; w->cap=cap;
}
static void wr_init(WgpuWriter *w) { memset(w,0,sizeof(*w)); w->data=w->local; w->cap=sizeof(w->local); }
static void wr_raw(WgpuWriter *w,const void *p,size_t n){wr_reserve(w,n);if(!w->failed&&n){memcpy(w->data+w->len,p,n);w->len+=n;}}
static void wr_u8(WgpuWriter*w,uint8_t v){wr_raw(w,&v,1);}
static void wr_u32(WgpuWriter*w,uint32_t v){uint8_t b[4]={(uint8_t)v,(uint8_t)(v>>8),(uint8_t)(v>>16),(uint8_t)(v>>24)};wr_raw(w,b,4);}
static void wr_i32(WgpuWriter*w,int32_t v){wr_u32(w,(uint32_t)v);}
static void wr_u64(WgpuWriter*w,uint64_t v){wr_u32(w,(uint32_t)v);wr_u32(w,(uint32_t)(v>>32));}
static void wr_f32(WgpuWriter*w,float v){uint32_t u;memcpy(&u,&v,4);wr_u32(w,u);}
static void wr_f64(WgpuWriter*w,double v){uint64_t u;memcpy(&u,&v,8);wr_u64(w,u);}
static void wr_str(WgpuWriter*w,WGPUStringView s){ if(!s.data && s.length==WGPU_STRLEN){wr_u32(w,STR_NULL);return;} size_t n=s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length; if(n>UINT32_MAX){w->failed=1;return;} wr_u32(w,(uint32_t)n);wr_raw(w,s.data,n); }
static void wr_free(WgpuWriter*w){if(w->data!=w->local)wgpu_free(w->data);}
static void rd_init(WgpuReader*r,const void*p,size_t n){r->data=p;r->len=n;r->pos=0;r->failed=0;}
static uint32_t rd_u32(WgpuReader*r){uint32_t v=0;if(r->pos+4>r->len){r->failed=1;return 0;} const uint8_t*p=r->data+r->pos;r->pos+=4;v=(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);return v;}
static uint64_t rd_u64(WgpuReader*r){uint64_t a=rd_u32(r),b=rd_u32(r);return a|(b<<32);}
static void instance_ref(WGPUInstance i);
static void instance_unref(WGPUInstance i);
static uint64_t future_new(WGPUInstance instance, FutureKind kind, WGPUCallbackMode mode, void *ud1, void *ud2) {
    if (mode < WGPUCallbackMode_WaitAnyOnly || mode > WGPUCallbackMode_AllowSpontaneous) return 0;
    WgpuFutureNode *n=(WgpuFutureNode*)wgpu_calloc(1,sizeof(*n)); if(!n)return 0;
    SDL_LockSpinlock(&g_futures_lock);
    n->id=g_future_id++; if(!n->id)n->id=g_future_id++;
    n->instance=instance; n->kind=kind;n->mode=mode;n->ud1=ud1;n->ud2=ud2;
    n->next=g_futures;g_futures=n;
    SDL_UnlockSpinlock(&g_futures_lock);
    instance_ref(instance);
    return n->id;
}
static WgpuFutureNode *future_find(uint64_t id){
    SDL_LockSpinlock(&g_futures_lock);
    WgpuFutureNode *found=NULL;
    for(WgpuFutureNode*n=g_futures;n;n=n->next)if(n->id==id){found=n;break;}
    SDL_UnlockSpinlock(&g_futures_lock);
    return found;
}
static WgpuFutureNode *future_take(uint64_t id){
    SDL_LockSpinlock(&g_futures_lock);
    WgpuFutureNode **p=&g_futures; WgpuFutureNode *found=NULL;
    while(*p){if((*p)->id==id){found=*p;*p=found->next;found->next=NULL;break;}p=&(*p)->next;}
    SDL_UnlockSpinlock(&g_futures_lock);
    return found;
}
static void future_dispose(WgpuFutureNode*n){if(n){if(n->pending_kind==PENDING_OBJECT&&n->pending_value)wgpu_release(n->pending_value);if(n->pending_ptr)wgpu_free((void*)(uintptr_t)n->pending_ptr);if(n->buffer)wgpuBufferRelease(n->buffer);instance_unref(n->instance);wgpu_free(n);}}
static WGPUFuture future_ret(uint64_t id){WGPUFuture f={0};f.id=id;return f;}
static void instance_ref(WGPUInstance i){if(i)i->hdr.refs++,i->total_refs++;}
static void instance_unref(WGPUInstance i){if(i&&i->total_refs&&!--i->total_refs)wgpu_free(i);}
static void *object_new(size_t size,uint32_t kind,uint32_t id){
    SDL_LockSpinlock(&g_objects_lock);
    if(id){for(WgpuObjectHeader*h=g_objects;h;h=h->next)if(h->js_id==id&&h->kind==kind){h->refs++;SDL_UnlockSpinlock(&g_objects_lock);return h;}}
    SDL_UnlockSpinlock(&g_objects_lock);
    WgpuBaseImpl*p=(WgpuBaseImpl*)wgpu_calloc(1,size);
    if(p){
        p->hdr.js_id=id;p->hdr.refs=1;p->hdr.kind=kind;
        if(id){
            SDL_LockSpinlock(&g_objects_lock);
            /* Another instance may have wrapped this same host id since the
             * first lookup. Recheck before publishing into shared C memory. */
            for(WgpuObjectHeader*h=g_objects;h;h=h->next)if(h->js_id==id&&h->kind==kind){h->refs++;SDL_UnlockSpinlock(&g_objects_lock);wgpu_free(p);return h;}
            p->hdr.next=g_objects;g_objects=&p->hdr;
            SDL_UnlockSpinlock(&g_objects_lock);
        }
    }else if(id){if(kind==KIND_DEVICE)wgpu_device_destroy(id);wgpu_release(id);}
    return p;
}
static void obj_add(void*p){if(p){SDL_LockSpinlock(&g_objects_lock);((WgpuBaseImpl*)p)->hdr.refs++;SDL_UnlockSpinlock(&g_objects_lock);}}
static int obj_release(void*p){
    if(!p)return 0;
    WgpuBaseImpl*b=p;
    SDL_LockSpinlock(&g_objects_lock);
    if(!b->hdr.refs||--b->hdr.refs){SDL_UnlockSpinlock(&g_objects_lock);return 0;}
    if(b->hdr.js_id){WgpuObjectHeader**link=&g_objects;while(*link&&*link!=&b->hdr)link=&(*link)->next;if(*link)*link=b->hdr.next;}
    SDL_UnlockSpinlock(&g_objects_lock);
    if(b->hdr.kind==KIND_ADAPTER)instance_unref(((WGPUAdapter)p)->instance);
    if(b->hdr.kind==KIND_DEVICE){WGPUDevice d=(WGPUDevice)p;SDL_LockSpinlock(&g_futures_lock);for(WgpuFutureNode*n=g_futures;n;n=n->next)if(n->kind==FUTURE_LOST&&n->owner_device==d)n->owner_device=NULL;SDL_UnlockSpinlock(&g_futures_lock);SDL_LockSpinlock(&g_objects_lock);for(WgpuObjectHeader*h=g_objects;h;h=h->next)if(h->kind==KIND_SURFACE&&((WGPUSurface)h)->configured_device==d)((WGPUSurface)h)->configured_device=NULL;SDL_UnlockSpinlock(&g_objects_lock);if(!d->destroyed){wgpu_device_destroy(d->hdr.js_id);d->destroyed=1;}instance_unref(d->instance);}
    if(b->hdr.kind==KIND_BUFFER){WGPUBuffer buf=(WGPUBuffer)p;WgpuMappedRange*r=buf->ranges;while(r){WgpuMappedRange*n=r->next;wgpu_buffer_drop_mapped_range(r->host_id);wgpu_free(r->allocation);wgpu_free(r);r=n;}instance_unref(buf->instance);}
    if(b->hdr.kind==KIND_QUEUE)instance_unref(((WGPUQueue)p)->instance);
    if(b->hdr.kind==KIND_SHADER)instance_unref(((WGPUShaderModule)p)->instance);
    wgpu_free(p);return 1;
}
static void free_blob(uint32_t p){if(p)wgpu_free((void*)(uintptr_t)p);}

void *SDLOP_WebGPUAlloc(uint32_t size){return wgpu_calloc(size?size:1,1);}

static void callback_cancelled(WgpuFutureNode *n)
{
    WGPUStringView msg = string_view("callback cancelled", 18);
    switch (n->kind) {
    case FUTURE_ADAPTER: if (n->cb.adapter) n->cb.adapter(WGPURequestAdapterStatus_CallbackCancelled, NULL, msg, n->ud1, n->ud2); break;
    case FUTURE_DEVICE: if (n->cb.device) n->cb.device(WGPURequestDeviceStatus_CallbackCancelled, NULL, msg, n->ud1, n->ud2); break;
    case FUTURE_LOST: if (n->cb.lost) { WGPUDevice d = NULL; n->cb.lost(&d, WGPUDeviceLostReason_CallbackCancelled, msg, n->ud1, n->ud2); } break;
    case FUTURE_MAP: if (n->cb.map) n->cb.map(WGPUMapAsyncStatus_CallbackCancelled, msg, n->ud1, n->ud2); break;
    case FUTURE_QUEUE: if (n->cb.queue) n->cb.queue(WGPUQueueWorkDoneStatus_CallbackCancelled, msg, n->ud1, n->ud2); break;
    case FUTURE_SCOPE: if (n->cb.scope) n->cb.scope(WGPUPopErrorScopeStatus_CallbackCancelled, WGPUErrorType_NoError, msg, n->ud1, n->ud2); break;
    case FUTURE_COMPILATION: if (n->cb.compilation) n->cb.compilation(WGPUCompilationInfoRequestStatus_CallbackCancelled, NULL, n->ud1, n->ud2); break;
    case FUTURE_PIPELINE: if (n->pipeline_is_render) { if (n->cb.render) n->cb.render(WGPUCreatePipelineAsyncStatus_CallbackCancelled, NULL, msg, n->ud1, n->ud2); } else if (n->cb.compute) n->cb.compute(WGPUCreatePipelineAsyncStatus_CallbackCancelled, NULL, msg, n->ud1, n->ud2); break;
    default: break;
    }
}
static void dispatch_future_obj(uint64_t id, uint32_t status, uint32_t object_id, const char *msg, uint32_t msg_len)
{
    WgpuFutureNode *n = future_take(id);
    if (!n) { if (object_id) wgpu_release(object_id); free_blob((uint32_t)(uintptr_t)msg); return; }
    WGPUStringView m = string_view(msg, msg_len);
    if (n->kind == FUTURE_ADAPTER) {
        WGPUAdapter a = NULL;
        if (object_id) { a = (WGPUAdapter)object_new(sizeof(*a), KIND_ADAPTER, object_id); if (a) { a->instance = n->instance; instance_ref(a->instance); } }
        if (n->cb.adapter) n->cb.adapter((WGPURequestAdapterStatus)status, a, m, n->ud1, n->ud2); else if (a) wgpuAdapterRelease(a);
    } else if (n->kind == FUTURE_DEVICE) {
        WGPUDevice d = NULL;
        if (object_id) {
            d = (WGPUDevice)object_new(sizeof(*d), KIND_DEVICE, object_id);
            if (d) { d->instance = n->instance; instance_ref(d->instance); d->lost = future_ret(n->lost_future_id); d->lost_cb = n->lost_cb; d->uncaptured = n->uncaptured; d->ext_refs = 1; }
        }
        if (n->lost_future_id) { WgpuFutureNode *lost = future_find(n->lost_future_id); if (lost) lost->owner_device = d; }
        if (n->cb.device) n->cb.device((WGPURequestDeviceStatus)status, d, m, n->ud1, n->ud2);
        else if (d) wgpuDeviceRelease(d);
        if ((!d || status != WGPURequestDeviceStatus_Success) && n->lost_future_id) {
            WgpuFutureNode *lost = future_take(n->lost_future_id);
            if (lost) { WGPUDevice null_device = NULL; if (lost->cb.lost) lost->cb.lost(&null_device, WGPUDeviceLostReason_FailedCreation, m, lost->ud1, lost->ud2); future_dispose(lost); }
        }
    } else if (n->kind == FUTURE_LOST) {
        WGPUDevice d = n->owner_device;
        if (n->cb.lost) n->cb.lost(&d, (WGPUDeviceLostReason)status, m, n->ud1, n->ud2);
    } else if (n->kind == FUTURE_MAP) {
        if (n->buffer) n->buffer->map_state = (status == WGPUMapAsyncStatus_Success) ? WGPUBufferMapState_Mapped : WGPUBufferMapState_Unmapped;
        if (n->cb.map) n->cb.map((WGPUMapAsyncStatus)status, m, n->ud1, n->ud2);
    } else if (n->kind == FUTURE_QUEUE) {
        if (n->cb.queue) n->cb.queue((WGPUQueueWorkDoneStatus)status, m, n->ud1, n->ud2);
    } else if (n->kind == FUTURE_PIPELINE) {
        if (n->pipeline_is_render) { WGPURenderPipeline p = object_id ? (WGPURenderPipeline)object_new(sizeof(WgpuObjectHeader), KIND_OTHER, object_id) : NULL; if (n->cb.render) n->cb.render((WGPUCreatePipelineAsyncStatus)status, p, m, n->ud1, n->ud2); else if (p) wgpuRenderPipelineRelease(p); }
        else { WGPUComputePipeline p = object_id ? (WGPUComputePipeline)object_new(sizeof(WgpuObjectHeader), KIND_OTHER, object_id) : NULL; if (n->cb.compute) n->cb.compute((WGPUCreatePipelineAsyncStatus)status, p, m, n->ud1, n->ud2); else if (p) wgpuComputePipelineRelease(p); }
    }
    free_blob((uint32_t)(uintptr_t)msg);
    future_dispose(n);
}
static void dispatch_pop_error_scope(uint64_t id,uint32_t status,uint32_t type,const char*msg,uint32_t len)
{
    WgpuFutureNode*n=future_take(id);
    if(n){if(n->cb.scope)n->cb.scope((WGPUPopErrorScopeStatus)status,(WGPUErrorType)type,string_view(msg,len),n->ud1,n->ud2);future_dispose(n);}
    free_blob((uint32_t)(uintptr_t)msg);
}
static void dispatch_compilation_info(uint64_t id,uint32_t status,const uint8_t*data,uint32_t len)
{
    WgpuFutureNode*n=future_take(id);if(!n){free_blob((uint32_t)(uintptr_t)data);return;}
    WGPUCompilationInfo info=WGPU_COMPILATION_INFO_INIT;WGPUCompilationMessage*messages=NULL;
    if(data&&len){WgpuReader r;rd_init(&r,data,len);uint32_t count=rd_u32(&r);if(count<=(r.len-r.pos)/4){messages=(WGPUCompilationMessage*)wgpu_calloc(count?count:1,sizeof(*messages));if(messages){for(uint32_t k=0;k<count;k++){uint32_t z=rd_u32(&r);if(z>r.len-r.pos){r.failed=1;break;}char*text=(char*)wgpu_calloc((size_t)z+1,1);if(!text){r.failed=1;break;}memcpy(text,r.data+r.pos,z);r.pos+=z;messages[k].message=string_view(text,z);messages[k].type=(WGPUCompilationMessageType)rd_u32(&r);messages[k].lineNum=rd_u64(&r);messages[k].linePos=rd_u64(&r);messages[k].offset=rd_u64(&r);messages[k].length=rd_u64(&r);}if(!r.failed){info.messages=messages;info.messageCount=count;}else{for(uint32_t k=0;k<count;k++)wgpu_free((void*)messages[k].message.data);wgpu_free(messages);messages=NULL;}}}}
    if(n->cb.compilation)n->cb.compilation((WGPUCompilationInfoRequestStatus)status,&info,n->ud1,n->ud2);
    if(messages){for(size_t k=0;k<info.messageCount;k++)wgpu_free((void*)messages[k].message.data);wgpu_free(messages);}
    free_blob((uint32_t)(uintptr_t)data);future_dispose(n);
}
static void complete_or_queue(uint64_t id, PendingKind kind, uint32_t status, uint32_t value, const void *ptr, uint32_t len)
{
    WgpuFutureNode *n = future_find(id);
    if (!n) {
        if (kind == PENDING_OBJECT && value) wgpu_release(value);
        free_blob((uint32_t)(uintptr_t)ptr);
        return;
    }
    if (n->mode == WGPUCallbackMode_AllowSpontaneous) {
        if (kind == PENDING_OBJECT) dispatch_future_obj(id, status, value, (const char *)ptr, len);
        else if (kind == PENDING_SCOPE) dispatch_pop_error_scope(id, status, value, (const char *)ptr, len);
        else if (kind == PENDING_COMPILATION) dispatch_compilation_info(id, status, (const uint8_t *)ptr, len);
        return;
    }
    if (n->pending_kind != PENDING_NONE) {
        if (kind == PENDING_OBJECT && value) wgpu_release(value);
        free_blob((uint32_t)(uintptr_t)ptr);
        return;
    }
    n->pending_kind = (uint8_t)kind;
    n->pending_status = status;
    n->pending_value = value;
    n->pending_ptr = (uint32_t)(uintptr_t)ptr;
    n->pending_len = len;
}
static void dispatch_pending(uint64_t id)
{
    WgpuFutureNode *n = future_find(id);
    if (!n || n->pending_kind == PENDING_NONE) return;
    PendingKind kind = (PendingKind)n->pending_kind;
    uint32_t status = n->pending_status, value = n->pending_value;
    uint32_t ptr = n->pending_ptr, len = n->pending_len;
    n->pending_kind = PENDING_NONE;
    n->pending_value = n->pending_ptr = n->pending_len = n->pending_status = 0;
    if (kind == PENDING_OBJECT) dispatch_future_obj(id, status, value, (const char *)(uintptr_t)ptr, len);
    else if (kind == PENDING_SCOPE) dispatch_pop_error_scope(id, status, value, (const char *)(uintptr_t)ptr, len);
    else if (kind == PENDING_COMPILATION) dispatch_compilation_info(id, status, (const uint8_t *)(uintptr_t)ptr, len);
}
static void dispatch_ready(WGPUInstance instance, const uint64_t *ids, size_t count, int process_events)
{
    size_t capacity = 0;
    for (WgpuFutureNode *n = g_futures; n; n = n->next) {
        int selected = !ids;
        if (ids) for (size_t k = 0; k < count; ++k) selected |= ids[k] == n->id;
        if (selected && n->instance == instance && n->pending_kind != PENDING_NONE &&
            (process_events ? n->mode == WGPUCallbackMode_AllowProcessEvents
                            : (n->mode == WGPUCallbackMode_WaitAnyOnly || n->mode == WGPUCallbackMode_AllowProcessEvents)))
            capacity++;
    }
    if (!capacity) return;
    uint64_t *ready = (uint64_t *)wgpu_calloc(capacity, sizeof(*ready));
    if (!ready) return;
    size_t used = 0;
    for (WgpuFutureNode *n = g_futures; n && used < capacity; n = n->next) {
        int selected = !ids;
        if (ids) for (size_t k = 0; k < count; ++k) selected |= ids[k] == n->id;
        if (selected && n->instance == instance && n->pending_kind != PENDING_NONE &&
            (process_events ? n->mode == WGPUCallbackMode_AllowProcessEvents
                            : (n->mode == WGPUCallbackMode_WaitAnyOnly || n->mode == WGPUCallbackMode_AllowProcessEvents)))
            ready[used++] = n->id;
    }
    for (size_t k = 0; k < used; ++k) dispatch_pending(ready[k]);
    wgpu_free(ready);
}
void SDLOP_WebGPUOnFutureObj(uint64_t id, uint32_t status, uint32_t object_id, const char *msg, uint32_t msg_len)
{
    complete_or_queue(id, PENDING_OBJECT, status, object_id, msg, msg_len);
}
void SDLOP_WebGPUOnPopErrorScope(uint64_t id, uint32_t status, uint32_t type, const char *msg, uint32_t len)
{
    complete_or_queue(id, PENDING_SCOPE, status, type, msg, len);
}
void SDLOP_WebGPUOnCompilationInfo(uint64_t id, uint32_t status, const uint8_t *data, uint32_t len)
{
    complete_or_queue(id, PENDING_COMPILATION, status, 0, data, len);
}
void SDLOP_WebGPUOnUncapturedError(uint32_t device_id,uint32_t type,const char*msg,uint32_t len)
{
    for(WgpuObjectHeader*h=g_objects;h;h=h->next){if(h->kind==KIND_DEVICE&&h->js_id==device_id){WGPUDevice d=(WGPUDevice)h;if(d->uncaptured.callback)d->uncaptured.callback(&d,(WGPUErrorType)type,string_view(msg,len),d->uncaptured.userdata1,d->uncaptured.userdata2);break;}}
    free_blob((uint32_t)(uintptr_t)msg);
}

WGPUInstance wgpuCreateInstance(WGPUInstanceDescriptor const *descriptor){if(!wgpu_available())return NULL;uint32_t requested=0;if(descriptor){for(size_t k=0;k<descriptor->requiredFeatureCount;k++){if(descriptor->requiredFeatures[k]!=WGPUInstanceFeatureName_TimedWaitAny||!wgpu_has_jspi())return NULL;requested|=1u;}if(descriptor->requiredLimits&&descriptor->requiredLimits->timedWaitAnyMaxCount>64)return NULL;}WGPUInstance i=(WGPUInstance)object_new(sizeof(*i),KIND_INSTANCE,0);if(i){i->ext_refs=1;i->total_refs=1;i->hdr.refs=1;i->features=requested;i->wait_max=(requested&1u)?(descriptor&&descriptor->requiredLimits&&descriptor->requiredLimits->timedWaitAnyMaxCount?descriptor->requiredLimits->timedWaitAnyMaxCount:64):0;}return i;}

WGPUStatus wgpuGetInstanceLimits(WGPUInstanceLimits *limits){if(!limits)return WGPUStatus_Error;limits->timedWaitAnyMaxCount=wgpu_has_jspi()?64:0;return WGPUStatus_Success;}
WGPUBool wgpuHasInstanceFeature(WGPUInstanceFeatureName feature){return (feature==WGPUInstanceFeatureName_TimedWaitAny && wgpu_has_jspi())?WGPU_TRUE:WGPU_FALSE;}
WGPUProc wgpuGetProcAddress(WGPUStringView procName){if(!procName.data)return NULL;size_t n=procName.length==WGPU_STRLEN?strlen(procName.data):procName.length;char tmp[96];if(n>=sizeof(tmp))return NULL;memcpy(tmp,procName.data,n);tmp[n]=0;typedef struct WgpuProcEntry{const char*name;WGPUProc proc;}WgpuProcEntry;static const WgpuProcEntry entries[]={
#define SDLOP_WGPU_PROC(name) {#name,(WGPUProc)(uintptr_t)&name},
#include "webgpu_procs.inc"
#undef SDLOP_WGPU_PROC
};size_t lo=0,hi=sizeof(entries)/sizeof(entries[0]);while(lo<hi){size_t mid=lo+(hi-lo)/2;int c=strcmp(tmp,entries[mid].name);if(c==0)return entries[mid].proc;if(c<0)hi=mid;else lo=mid+1;}return NULL;}
static void decode_features_blob(uint32_t ptr,uint32_t len,WGPUFeatureName const **out,size_t *count){*out=NULL;*count=0;if(!ptr)return;WgpuReader r;rd_init(&r,(void*)(uintptr_t)ptr,len);uint32_t n=rd_u32(&r);if(n>(r.len-r.pos)/4){free_blob(ptr);return;}WGPUFeatureName *v=(WGPUFeatureName*)wgpu_calloc(n?n:1,sizeof(*v));if(!v){free_blob(ptr);return;}for(uint32_t i=0;i<n;i++)v[i]=(WGPUFeatureName)rd_u32(&r);*out=v;*count=n;free_blob(ptr);}
void wgpuAdapterGetFeatures(WGPUAdapter a,WGPUSupportedFeatures*f){if(!f)return;f->featureCount=0;f->features=NULL;if(!a)return;uint32_t p=0,n=0;wgpu_adapter_get_features(obj_id(a),&p,&n);decode_features_blob(p,n,&f->features,&f->featureCount);}
void wgpuSupportedFeaturesFreeMembers(WGPUSupportedFeatures f){wgpu_free((void*)f.features);}
void wgpuSupportedInstanceFeaturesFreeMembers(WGPUSupportedInstanceFeatures f){wgpu_free((void*)f.features);}
void wgpuSupportedWGSLLanguageFeaturesFreeMembers(WGPUSupportedWGSLLanguageFeatures f){wgpu_free((void*)f.features);}
void wgpuAdapterInfoFreeMembers(WGPUAdapterInfo i){wgpu_free((void*)i.vendor.data);wgpu_free((void*)i.architecture.data);wgpu_free((void*)i.device.data);wgpu_free((void*)i.description.data);}
static WGPUStatus read_limits_blob(int ok,uint32_t ptr,uint32_t len,WGPULimits *limits)
{
    if (!limits) { free_blob(ptr); return WGPUStatus_Error; }
    if (!ok || !ptr) { free_blob(ptr); return WGPUStatus_Error; }
    WgpuReader r;
    rd_init(&r, (void *)(uintptr_t)ptr, len);
#define SDLOP_WGPU_LIMIT_U32(field) limits->field = rd_u32(&r);
#define SDLOP_WGPU_LIMIT_U64(field) limits->field = (size_t)rd_u64(&r);
#include "webgpu_limits.inc"
#undef SDLOP_WGPU_LIMIT_U32
#undef SDLOP_WGPU_LIMIT_U64
    WGPUCompatibilityModeLimits *compat = NULL;
    for (WGPUChainedStruct *chain = limits->nextInChain; chain; chain = chain->next) {
        if (chain->sType == WGPUSType_CompatibilityModeLimits) {
            compat = (WGPUCompatibilityModeLimits *)chain;
            break;
        }
    }
#define SDLOP_WGPU_COMPAT_LIMIT_U32(field) do { uint32_t value = rd_u32(&r); if (compat) compat->field = value; } while (0);
#include "webgpu_limits.inc"
#undef SDLOP_WGPU_COMPAT_LIMIT_U32
    free_blob(ptr);
    return r.failed ? WGPUStatus_Error : WGPUStatus_Success;
}
static void get_features_from_import(void(*fn)(uint32_t,uint32_t*,uint32_t*),uint32_t id,WGPUSupportedFeatures*f){f->featureCount=0;f->features=NULL;uint32_t p=0,n=0;fn(id,&p,&n);decode_features_blob(p,n,&f->features,&f->featureCount);}
static WGPUStatus decode_adapter_info_blob(int ok,uint32_t ptr,uint32_t len,WGPUAdapterInfo *info)
{
    if (!info) { free_blob(ptr); return WGPUStatus_Error; }
    WGPUChainedStruct *chain = info->nextInChain;
    memset(info, 0, sizeof(*info));
    info->nextInChain = chain;
    info->backendType = WGPUBackendType_WebGPU;
    if (!ok || !ptr) { free_blob(ptr); return WGPUStatus_Error; }

    WgpuReader r;
    rd_init(&r, (void *)(uintptr_t)ptr, len);
    WGPUStringView *fields[] = { &info->vendor, &info->architecture, &info->device, &info->description };
    for (size_t k = 0; k < SDL_arraysize(fields); ++k) {
        uint32_t n = rd_u32(&r);
        if (r.failed || n > r.len - r.pos) { r.failed = 1; break; }
        char *text = (char *)wgpu_calloc((size_t)n + 1, 1);
        if (!text) { r.failed = 1; break; }
        memcpy(text, r.data + r.pos, n);
        r.pos += n;
        fields[k]->data = text;
        fields[k]->length = n;
    }
    info->adapterType = (WGPUAdapterType)rd_u32(&r);
    info->subgroupMinSize = rd_u32(&r);
    info->subgroupMaxSize = rd_u32(&r);
    free_blob(ptr);
    if (!r.failed) return WGPUStatus_Success;

    wgpuAdapterInfoFreeMembers(*info);
    memset(info, 0, sizeof(*info));
    info->nextInChain = chain;
    info->backendType = WGPUBackendType_WebGPU;
    return WGPUStatus_Error;
}
WGPUStatus wgpuAdapterGetInfo(WGPUAdapter a,WGPUAdapterInfo*info)
{
    if (!a || !info) return WGPUStatus_Error;
    uint32_t ptr = 0, len = 0;
    int ok = wgpu_adapter_get_info(obj_id(a), &ptr, &len);
    return decode_adapter_info_blob(ok, ptr, len, info);
}
WGPUStatus wgpuAdapterGetLimits(WGPUAdapter a,WGPULimits*l){if(!a||!l)return WGPUStatus_Error;uint32_t p=0,n=0;int ok=wgpu_adapter_get_limits(obj_id(a),&p,&n);return read_limits_blob(ok,p,n,l);}
WGPUBool wgpuAdapterHasFeature(WGPUAdapter a,WGPUFeatureName f){return a&&wgpu_adapter_has_feature(obj_id(a),(uint32_t)f)?WGPU_TRUE:WGPU_FALSE;}
void wgpuGetInstanceFeatures(WGPUSupportedInstanceFeatures *features){if(!features)return;features->featureCount=0;features->features=NULL;if(!wgpu_has_jspi())return;WGPUInstanceFeatureName*v=(WGPUInstanceFeatureName*)wgpu_calloc(1,sizeof(*v));if(v){v[0]=WGPUInstanceFeatureName_TimedWaitAny;features->features=v;features->featureCount=1;}}
void wgpuInstanceGetWGSLLanguageFeatures(WGPUInstance i,WGPUSupportedWGSLLanguageFeatures*f){(void)i;if(!f)return;f->featureCount=0;f->features=NULL;uint32_t p=0,n=0;wgpu_get_wgsl_language_features(&p,&n);if(!p)return;WgpuReader r;rd_init(&r,(void*)(uintptr_t)p,n);uint32_t count=rd_u32(&r);if(count>(r.len-r.pos)/4){free_blob(p);return;}WGPUWGSLLanguageFeatureName*v=(WGPUWGSLLanguageFeatureName*)wgpu_calloc(count?count:1,sizeof(*v));if(!v){free_blob(p);return;}for(uint32_t k=0;k<count;k++)v[k]=(WGPUWGSLLanguageFeatureName)rd_u32(&r);f->features=v;f->featureCount=count;free_blob(p);}
WGPUBool wgpuInstanceHasWGSLLanguageFeature(WGPUInstance i,WGPUWGSLLanguageFeatureName f){(void)i;return wgpu_has_wgsl_language_feature(f)?WGPU_TRUE:WGPU_FALSE;}
void wgpuDeviceGetFeatures(WGPUDevice d,WGPUSupportedFeatures*f){if(!f)return;f->featureCount=0;f->features=NULL;if(d)get_features_from_import(wgpu_device_get_features,obj_id(d),f);}
WGPUBool wgpuDeviceHasFeature(WGPUDevice d,WGPUFeatureName f){return d&&wgpu_device_has_feature(obj_id(d),f)?WGPU_TRUE:WGPU_FALSE;}
WGPUStatus wgpuDeviceGetLimits(WGPUDevice d,WGPULimits*l){if(!d||!l)return WGPUStatus_Error;uint32_t p=0,n=0;int ok=wgpu_device_get_limits(obj_id(d),&p,&n);return read_limits_blob(ok,p,n,l);}
WGPUStatus wgpuDeviceGetAdapterInfo(WGPUDevice d,WGPUAdapterInfo*i)
{
    if (!d || !i) return WGPUStatus_Error;
    uint32_t ptr = 0, len = 0;
    int ok = wgpu_device_get_adapter_info(obj_id(d), &ptr, &len);
    return decode_adapter_info_blob(ok, ptr, len, i);
}
WGPUQueue wgpuDeviceGetQueue(WGPUDevice d){if(!d)return NULL;uint32_t id=wgpu_device_get_queue(obj_id(d));if(!id)return NULL;WGPUQueue q=(WGPUQueue)object_new(sizeof(*q),KIND_QUEUE,id);if(q&&!q->instance){q->instance=d->instance;instance_ref(q->instance);}return q;}
WGPUFuture wgpuDeviceGetLostFuture(WGPUDevice d){return d?d->lost:future_ret(0);}
void wgpuDeviceDestroy(WGPUDevice d){if(d&&!d->destroyed){wgpu_device_destroy(obj_id(d));d->destroyed=1;}}
void wgpuDevicePushErrorScope(WGPUDevice d,WGPUErrorFilter filter){if(d)wgpu_device_push_error_scope(obj_id(d),filter);}
WGPUFuture wgpuDevicePopErrorScope(WGPUDevice d,WGPUPopErrorScopeCallbackInfo cb){if(!d)return future_ret(0);uint64_t id=future_new(d->instance,FUTURE_SCOPE,cb.mode,cb.userdata1,cb.userdata2);WgpuFutureNode*n=future_find(id);if(!n)return future_ret(0);n->cb.scope=cb.callback;wgpu_device_pop_error_scope(obj_id(d),id);return future_ret(id);}
WGPUFuture wgpuShaderModuleGetCompilationInfo(WGPUShaderModule s,WGPUCompilationInfoCallbackInfo cb){if(!s)return future_ret(0);uint64_t id=future_new(s->instance,FUTURE_COMPILATION,cb.mode,cb.userdata1,cb.userdata2);WgpuFutureNode*n=future_find(id);if(!n)return future_ret(0);n->cb.compilation=cb.callback;wgpu_shader_module_get_compilation_info(obj_id(s),id);return future_ret(id);}

/* Buffer mapping keeps C-owned shadows: returned pointers are ordinary wasm
 * addresses, while mapped GPU memory remains a JavaScript ArrayBuffer. */
WGPUBuffer wgpuDeviceCreateBuffer(WGPUDevice d,WGPUBufferDescriptor const*desc){if(!d||!desc)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,desc->label);wr_u32(&w,desc->usage);wr_u64(&w,desc->size);wr_u8(&w,desc->mappedAtCreation?1:0);uint32_t id=wgpu_device_create_buffer(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);if(!id)return NULL;WGPUBuffer b=(WGPUBuffer)object_new(sizeof(*b),KIND_BUFFER,id);if(b){b->instance=d->instance;instance_ref(b->instance);b->size=desc->size;b->usage=desc->usage;b->map_state=desc->mappedAtCreation?WGPUBufferMapState_Mapped:WGPUBufferMapState_Unmapped;b->map_mode=desc->mappedAtCreation?WGPUMapMode_Write:0;b->map_offset=0;b->map_size=desc->mappedAtCreation?desc->size:0;}return b;}
void wgpuBufferDestroy(WGPUBuffer b){if(b)wgpu_buffer_destroy(obj_id(b));}
uint64_t wgpuBufferGetSize(WGPUBuffer b){return b?b->size:0;}
WGPUBufferUsage wgpuBufferGetUsage(WGPUBuffer b){return b?(WGPUBufferUsage)b->usage:0;}
WGPUBufferMapState wgpuBufferGetMapState(WGPUBuffer b){return b?b->map_state:WGPUBufferMapState_Unmapped;}
WGPUFuture wgpuBufferMapAsync(WGPUBuffer b,WGPUMapMode mode,size_t offset,size_t size,WGPUBufferMapCallbackInfo cb){if(!b)return future_ret(0);uint64_t id=future_new(b->instance,FUTURE_MAP,cb.mode,cb.userdata1,cb.userdata2);WgpuFutureNode*n=future_find(id);if(!n)return future_ret(0);n->cb.map=cb.callback;n->buffer=b;obj_add(b);b->map_state=WGPUBufferMapState_Pending;b->map_mode=mode;b->map_offset=offset;b->map_size=(size==WGPU_WHOLE_MAP_SIZE&&offset<=b->size)?b->size-offset:size;wgpu_buffer_map_async(obj_id(b),id,mode,offset,size);return future_ret(id);}
static WgpuMappedRange *mapped_overlap(WGPUBuffer b,uint64_t off,uint64_t len){for(WgpuMappedRange*r=b->ranges;r;r=r->next)if(off<r->offset+r->size&&r->offset<off+len)return r;return NULL;}
static void *buffer_get_range(WGPUBuffer b,size_t off,size_t size,int write){if(!b||b->map_state!=WGPUBufferMapState_Mapped)return NULL;if(size==WGPU_WHOLE_MAP_SIZE){if(off>b->size)return NULL;size=(size_t)(b->size-off);}if(off>b->size||size>b->size-off||off<b->map_offset||off>b->map_offset+b->map_size||size>b->map_offset+b->map_size-off)return NULL;if(write&&!(b->map_mode&WGPUMapMode_Write))return NULL;if(!write&&!(b->map_mode&(WGPUMapMode_Read|WGPUMapMode_Write)))return NULL;if(mapped_overlap(b,off,size))return NULL;if(size>UINT32_MAX)return NULL;WgpuMappedRange*r=(WgpuMappedRange*)wgpu_calloc(1,sizeof(*r));if(!r)return NULL;size_t alloc=size+16;r->allocation=wgpu_calloc(alloc?alloc:1,1);if(!r->allocation){wgpu_free(r);return NULL;}uintptr_t base=(uintptr_t)r->allocation;uintptr_t aligned=(base+15)&~(uintptr_t)15;aligned|=(uintptr_t)(off&15);if(aligned<base)aligned+=16;r->aligned=(void*)aligned;r->offset=off;r->size=size;r->writable=(uint8_t)write;r->host_id=wgpu_buffer_get_mapped_range(obj_id(b),off,size,r->aligned);if(!r->host_id){wgpu_free(r->allocation);wgpu_free(r);return NULL;}r->next=b->ranges;b->ranges=r;return r->aligned;}
void *wgpuBufferGetMappedRange(WGPUBuffer b,size_t o,size_t n){return buffer_get_range(b,o,n,1);}
void const *wgpuBufferGetConstMappedRange(WGPUBuffer b,size_t o,size_t n){return buffer_get_range(b,o,n,0);}
WGPUStatus wgpuBufferReadMappedRange(WGPUBuffer b,size_t off,void*data,size_t size){if(!b||!data||size==WGPU_WHOLE_MAP_SIZE||size>UINT32_MAX)return WGPUStatus_Error;return wgpu_buffer_read_mapped_range(obj_id(b),off,data,(uint32_t)size)?WGPUStatus_Success:WGPUStatus_Error;}
WGPUStatus wgpuBufferWriteMappedRange(WGPUBuffer b,size_t off,void const*data,size_t size){if(!b||!data||size==WGPU_WHOLE_MAP_SIZE||size>UINT32_MAX)return WGPUStatus_Error;return wgpu_buffer_write_mapped_range(obj_id(b),off,data,(uint32_t)size)?WGPUStatus_Success:WGPUStatus_Error;}
void wgpuBufferUnmap(WGPUBuffer b){if(!b)return;WgpuMappedRange*r=b->ranges;b->ranges=NULL;while(r){WgpuMappedRange*n=r->next;if(r->writable)wgpu_buffer_flush_mapped_range(r->host_id,r->aligned,(uint32_t)r->size);else wgpu_buffer_drop_mapped_range(r->host_id);wgpu_free(r->allocation);wgpu_free(r);r=n;}wgpu_buffer_unmap(obj_id(b));b->map_state=WGPUBufferMapState_Unmapped;b->map_mode=0;b->map_size=0;}

/* Additional opaque types share the same first-member object header. */
struct WGPUBindGroupImpl { WgpuObjectHeader hdr; };
struct WGPUBindGroupLayoutImpl { WgpuObjectHeader hdr; };
struct WGPUCommandBufferImpl { WgpuObjectHeader hdr; };
struct WGPUCommandEncoderImpl { WgpuObjectHeader hdr; };
struct WGPUComputePassEncoderImpl { WgpuObjectHeader hdr; };
struct WGPUComputePipelineImpl { WgpuObjectHeader hdr; };
struct WGPUExternalTextureImpl { WgpuObjectHeader hdr; };
struct WGPUPipelineLayoutImpl { WgpuObjectHeader hdr; };
struct WGPUQuerySetImpl { WgpuObjectHeader hdr; };
struct WGPURenderBundleImpl { WgpuObjectHeader hdr; };
struct WGPURenderBundleEncoderImpl { WgpuObjectHeader hdr; };
struct WGPURenderPassEncoderImpl { WgpuObjectHeader hdr; };
struct WGPURenderPipelineImpl { WgpuObjectHeader hdr; };
struct WGPUSamplerImpl { WgpuObjectHeader hdr; };
struct WGPUTextureImpl { WgpuObjectHeader hdr; uint32_t width,height,depth,mips,samples,dimension,format,usage,view_dimension; };
struct WGPUTextureViewImpl { WgpuObjectHeader hdr; };

#define DEFINE_OBJECT_REFS(Type, type) \
void wgpu##Type##AddRef(WGPU##Type o){obj_add(o);} \
void wgpu##Type##Release(WGPU##Type o){if(o){uint32_t id=obj_id(o);if(obj_release(o))wgpu_release(id);}}
DEFINE_OBJECT_REFS(Adapter, adapter)
DEFINE_OBJECT_REFS(BindGroup, bindGroup)
DEFINE_OBJECT_REFS(BindGroupLayout, bindGroupLayout)
DEFINE_OBJECT_REFS(Buffer, buffer)
DEFINE_OBJECT_REFS(CommandBuffer, commandBuffer)
DEFINE_OBJECT_REFS(CommandEncoder, commandEncoder)
DEFINE_OBJECT_REFS(ComputePassEncoder, computePassEncoder)
DEFINE_OBJECT_REFS(ComputePipeline, computePipeline)
DEFINE_OBJECT_REFS(ExternalTexture, externalTexture)
DEFINE_OBJECT_REFS(PipelineLayout, pipelineLayout)
DEFINE_OBJECT_REFS(QuerySet, querySet)
DEFINE_OBJECT_REFS(Queue, queue)
DEFINE_OBJECT_REFS(RenderBundle, renderBundle)
DEFINE_OBJECT_REFS(RenderBundleEncoder, renderBundleEncoder)
DEFINE_OBJECT_REFS(RenderPassEncoder, renderPassEncoder)
DEFINE_OBJECT_REFS(RenderPipeline, renderPipeline)
DEFINE_OBJECT_REFS(Sampler, sampler)
DEFINE_OBJECT_REFS(ShaderModule, shaderModule)
DEFINE_OBJECT_REFS(Surface, surface)
DEFINE_OBJECT_REFS(Texture, texture)
DEFINE_OBJECT_REFS(TextureView, textureView)
#undef DEFINE_OBJECT_REFS
void wgpuDeviceAddRef(WGPUDevice d){obj_add(d);if(d)d->ext_refs++;}
void wgpuDeviceRelease(WGPUDevice d){if(d){uint32_t id=obj_id(d);if(d->ext_refs)d->ext_refs--;if(obj_release(d))wgpu_release(id);}}

#define DEFINE_LABEL(Type, type) \
void wgpu##Type##SetLabel(WGPU##Type o,WGPUStringView label){if(o){uint32_t id=obj_id(o);wgpu_set_label(id,label.data,(uint32_t)(label.length==WGPU_STRLEN?(label.data?strlen(label.data):0):label.length));}}
DEFINE_LABEL(BindGroup, bindGroup)
DEFINE_LABEL(BindGroupLayout, bindGroupLayout)
DEFINE_LABEL(Buffer, buffer)
DEFINE_LABEL(CommandBuffer, commandBuffer)
DEFINE_LABEL(CommandEncoder, commandEncoder)
DEFINE_LABEL(ComputePassEncoder, computePassEncoder)
DEFINE_LABEL(ComputePipeline, computePipeline)
DEFINE_LABEL(Device, device)
DEFINE_LABEL(ExternalTexture, externalTexture)
DEFINE_LABEL(PipelineLayout, pipelineLayout)
DEFINE_LABEL(QuerySet, querySet)
DEFINE_LABEL(Queue, queue)
DEFINE_LABEL(RenderBundle, renderBundle)
DEFINE_LABEL(RenderBundleEncoder, renderBundleEncoder)
DEFINE_LABEL(RenderPassEncoder, renderPassEncoder)
DEFINE_LABEL(RenderPipeline, renderPipeline)
DEFINE_LABEL(Sampler, sampler)
DEFINE_LABEL(ShaderModule, shaderModule)
DEFINE_LABEL(Surface, surface)
DEFINE_LABEL(Texture, texture)
DEFINE_LABEL(TextureView, textureView)
#undef DEFINE_LABEL
void wgpuInstanceAddRef(WGPUInstance i){if(i){i->ext_refs++;instance_ref(i);}}
void wgpuInstanceRelease(WGPUInstance i){if(!i||!i->ext_refs)return;if(--i->ext_refs==0){for(;;){WgpuFutureNode*n=NULL;for(WgpuFutureNode*p=g_futures;p;p=p->next)if(p->instance==i){n=future_take(p->id);break;}if(!n)break;wgpu_drop_future(n->id);callback_cancelled(n);future_dispose(n);}}instance_unref(i);}

WGPUFuture wgpuInstanceRequestAdapter(WGPUInstance i,WGPURequestAdapterOptions const *o,WGPURequestAdapterCallbackInfo cb)
{
    if (!i) return future_ret(0);
    uint64_t id = future_new(i, FUTURE_ADAPTER, cb.mode, cb.userdata1, cb.userdata2);
    WgpuFutureNode *n = future_find(id);
    if (!n) return future_ret(0);
    n->cb.adapter = cb.callback;

    WgpuWriter w;
    wr_init(&w);
    wr_u32(&w, o ? (uint32_t)o->featureLevel : 0);
    wr_u32(&w, o ? (uint32_t)o->powerPreference : 0);
    wr_u8(&w, o && o->forceFallbackAdapter ? 1 : 0);
    wr_u32(&w, o ? (uint32_t)o->backendType : WGPUBackendType_Undefined);
    wr_u32(&w, o ? obj_id(o->compatibleSurface) : 0);
    int xr_compatible = 0;
    if (o) {
        for (WGPUChainedStruct *chain = o->nextInChain; chain; chain = chain->next) {
            if (chain->sType == WGPUSType_RequestAdapterWebXROptions) {
                xr_compatible = ((const WGPURequestAdapterWebXROptions *)chain)->xrCompatible != 0;
                break;
            }
        }
    }
    wr_u8(&w, xr_compatible ? 1 : 0);
    if (w.failed) {
        WgpuFutureNode *cancelled = future_take(id);
        if (cancelled) future_dispose(cancelled);
        wr_free(&w);
        return future_ret(0);
    }
    wgpu_request_adapter(id, w.data, (uint32_t)w.len);
    wr_free(&w);
    return future_ret(id);
}
void wgpuInstanceProcessEvents(WGPUInstance i)
{
    if (i) dispatch_ready(i, NULL, 0, 1);
}
WGPUWaitStatus wgpuInstanceWaitAny(WGPUInstance i,size_t count,WGPUFutureWaitInfo*f,uint64_t timeout)
{
    if (!i) return WGPUWaitStatus_Error;
    if (!count) return WGPUWaitStatus_Success;
    if (!f) return WGPUWaitStatus_Error;
    if (timeout == 0) {
        for (size_t k = 0; k < count; ++k) {
            uint64_t id = f[k].future.id;
            dispatch_ready(i, &id, 1, 0);
        }
        int any = 0;
        for (size_t k = 0; k < count; ++k) {
            f[k].completed = future_find(f[k].future.id) ? WGPU_FALSE : WGPU_TRUE;
            any |= f[k].completed != 0;
        }
        return any ? WGPUWaitStatus_Success : WGPUWaitStatus_TimedOut;
    }
    if (!(i->features & 1u) || !sdlop_host_can_suspend() || !wgpu_has_jspi() || count > i->wait_max)
        return WGPUWaitStatus_Error;
    uint64_t *ids = (uint64_t *)wgpu_calloc(count, sizeof(*ids));
    if (!ids) return WGPUWaitStatus_Error;
    for (size_t k = 0; k < count; ++k) ids[k] = f[k].future.id;
    wgpu_wait_any_suspend(ids, (uint32_t)count, timeout);
    dispatch_ready(i, ids, count, 0);
    wgpu_free(ids);
    int any = 0;
    for (size_t k = 0; k < count; ++k) {
        f[k].completed = future_find(f[k].future.id) ? WGPU_FALSE : WGPU_TRUE;
        any |= f[k].completed != 0;
    }
    return any ? WGPUWaitStatus_Success : WGPUWaitStatus_TimedOut;
}
WGPUFuture wgpuAdapterRequestDevice(WGPUAdapter a,WGPUDeviceDescriptor const*d,WGPURequestDeviceCallbackInfo cb)
{
    if (!a) return future_ret(0);
    uint64_t id = future_new(a->instance, FUTURE_DEVICE, cb.mode, cb.userdata1, cb.userdata2);
    WgpuFutureNode *n = future_find(id);
    if (!n) return future_ret(0);
    n->cb.device = cb.callback;
    WGPUDeviceLostCallbackInfo lc = d ? d->deviceLostCallbackInfo
        : (WGPUDeviceLostCallbackInfo)WGPU_DEVICE_LOST_CALLBACK_INFO_INIT;
    WGPUUncapturedErrorCallbackInfo uc = d ? d->uncapturedErrorCallbackInfo
        : (WGPUUncapturedErrorCallbackInfo)WGPU_UNCAPTURED_ERROR_CALLBACK_INFO_INIT;
    uint64_t lost_id = future_new(a->instance, FUTURE_LOST, lc.mode, lc.userdata1, lc.userdata2);
    WgpuFutureNode *lost = future_find(lost_id);
    if (lost) { lost->cb.lost = lc.callback; lost->lost_cb = lc; }
    n->lost_cb = lc;
    n->uncaptured = uc;
    n->lost_future_id = lost_id;

    WgpuWriter w;
    wr_init(&w);
    if (d) {
        wr_str(&w, d->label);
        wr_u32(&w, (uint32_t)d->requiredFeatureCount);
        for (size_t k = 0; k < d->requiredFeatureCount; ++k)
            wr_u32(&w, (uint32_t)d->requiredFeatures[k]);
        wr_u8(&w, d->requiredLimits ? 1 : 0);
        if (d->requiredLimits) {
#define SDLOP_WGPU_LIMIT_U32(field) wr_u32(&w, d->requiredLimits->field);
#define SDLOP_WGPU_LIMIT_U64(field) wr_u64(&w, d->requiredLimits->field);
#include "webgpu_limits.inc"
#undef SDLOP_WGPU_LIMIT_U32
#undef SDLOP_WGPU_LIMIT_U64
            const WGPUCompatibilityModeLimits *compat = NULL;
            for (WGPUChainedStruct *chain = d->requiredLimits->nextInChain; chain; chain = chain->next) {
                if (chain->sType == WGPUSType_CompatibilityModeLimits) {
                    compat = (const WGPUCompatibilityModeLimits *)chain;
                    break;
                }
            }
            wr_u8(&w, compat ? 1 : 0);
            if (compat) {
#define SDLOP_WGPU_COMPAT_LIMIT_U32(field) wr_u32(&w, compat->field);
#include "webgpu_limits.inc"
#undef SDLOP_WGPU_COMPAT_LIMIT_U32
            }
        }
        wr_str(&w, d->defaultQueue.label);
    } else {
        wr_u32(&w, 0); wr_u32(&w, 0); wr_u8(&w, 0); wr_u32(&w, 0);
    }
    if (w.failed) {
        WgpuFutureNode *cancelled = future_take(id);
        if (cancelled) future_dispose(cancelled);
        if (lost_id) {
            WgpuFutureNode *cancelled_lost = future_take(lost_id);
            if (cancelled_lost) future_dispose(cancelled_lost);
        }
        wr_free(&w);
        return future_ret(0);
    }
    wgpu_adapter_request_device(obj_id(a), id, lost_id, uc.callback ? 1 : 0,
                                w.data, (uint32_t)w.len);
    wr_free(&w);
    return future_ret(id);
}

WGPUSurface wgpuInstanceCreateSurface(WGPUInstance i,WGPUSurfaceDescriptor const*d){if(!i||!d)return NULL;const WGPUChainedStruct*c=d->nextInChain;uint32_t id=0;while(c){if(c->sType==(WGPUSType)SDLop_WGPUSType_SurfaceSourceCanvasHandle){const SDLop_WGPUSurfaceSourceCanvasHandle*h=(const void*)c;id=wgpu_surface_create_from_canvas_handle(h->canvasHandle);break;}if(c->sType==(WGPUSType)SDLop_WGPUSType_SurfaceSourceCanvasHTMLSelector){const SDLop_WGPUSurfaceSourceCanvasHTMLSelector*s=(const void*)c;size_t n=s->selector.length==WGPU_STRLEN?(s->selector.data?strlen(s->selector.data):0):s->selector.length;id=wgpu_surface_create_from_selector(s->selector.data,(uint32_t)n);break;}c=c->next;}if(!id)return NULL;WGPUSurface s=(WGPUSurface)object_new(sizeof(*s),KIND_SURFACE,id);return s;}
void wgpuSurfaceConfigure(WGPUSurface s,WGPUSurfaceConfiguration const*c){if(!s||!c)return;WgpuWriter w;wr_init(&w);wr_u32(&w,obj_id(c->device));wr_u32(&w,c->format);wr_u32(&w,c->usage);wr_u32(&w,c->width);wr_u32(&w,c->height);wr_u32(&w,(uint32_t)c->viewFormatCount);for(size_t k=0;k<c->viewFormatCount;k++)wr_u32(&w,c->viewFormats[k]);wr_u32(&w,c->alphaMode);wr_u8(&w,c->nextInChain?1:0);if(c->nextInChain){const WGPUChainedStruct*ch=c->nextInChain;while(ch){if(ch->sType==WGPUSType_SurfaceColorManagement){const WGPUSurfaceColorManagement*cm=(const void*)ch;wr_u32(&w,cm->colorSpace);wr_u32(&w,cm->toneMappingMode);break;}ch=ch->next;}if(!ch){wr_u32(&w,WGPUPredefinedColorSpace_SRGB);wr_u32(&w,WGPUPredefinedColorSpace_SRGB);}}wgpu_surface_configure(obj_id(s),w.data,(uint32_t)w.len);wr_free(&w);s->configured_device=c->device;s->format=c->format;s->usage=c->usage;s->width=c->width;s->height=c->height;s->current=0;}
void wgpuSurfaceUnconfigure(WGPUSurface s){if(s){wgpu_surface_unconfigure(obj_id(s));s->configured_device=NULL;s->current=0;}}
WGPUStatus wgpuSurfacePresent(WGPUSurface s){if(!s||!s->current)return WGPUStatus_Error;s->current=0;return WGPUStatus_Success;}
WGPUStatus wgpuSurfaceGetCapabilities(WGPUSurface s,WGPUAdapter a,WGPUSurfaceCapabilities*c){(void)a;if(!s||!c)return WGPUStatus_Error;memset(c,0,sizeof(*c));WGPUTextureFormat*f=(WGPUTextureFormat*)wgpu_calloc(1,sizeof(*f));WGPUPresentMode*p=(WGPUPresentMode*)wgpu_calloc(1,sizeof(*p));WGPUCompositeAlphaMode*alpha=(WGPUCompositeAlphaMode*)wgpu_calloc(2,sizeof(*alpha));if(!f||!p||!alpha){wgpu_free(f);wgpu_free(p);wgpu_free(alpha);return WGPUStatus_Error;}f[0]=(WGPUTextureFormat)wgpu_get_preferred_canvas_format();p[0]=WGPUPresentMode_Fifo;alpha[0]=WGPUCompositeAlphaMode_Opaque;alpha[1]=WGPUCompositeAlphaMode_Premultiplied;c->usages=WGPUTextureUsage_RenderAttachment;if(f[0]==WGPUTextureFormat_Undefined){wgpu_free(f);wgpu_free(p);wgpu_free(alpha);return WGPUStatus_Error;}c->formatCount=1;c->formats=f;c->presentModeCount=1;c->presentModes=p;c->alphaModeCount=2;c->alphaModes=alpha;return WGPUStatus_Success;}
void wgpuSurfaceGetCurrentTexture(WGPUSurface s,WGPUSurfaceTexture*t){if(!t)return;memset(t,0,sizeof(*t));t->status=WGPUSurfaceGetCurrentTextureStatus_Error;if(!s)return;uint32_t status=0,id=wgpu_surface_get_current_texture(obj_id(s),&status);t->status=(WGPUSurfaceGetCurrentTextureStatus)status;if(id){WGPUTexture texture=(WGPUTexture)object_new(sizeof(*texture),KIND_OTHER,id);if(texture){texture->width=s->width;texture->height=s->height;texture->depth=1;texture->mips=1;texture->samples=1;texture->dimension=WGPUTextureDimension_2D;texture->format=s->format;texture->usage=s->usage;texture->view_dimension=WGPUTextureViewDimension_2D;t->texture=texture;s->current=1;}}}
void wgpuSurfaceCapabilitiesFreeMembers(WGPUSurfaceCapabilities c){SDL_free((void*)c.formats);SDL_free((void*)c.presentModes);SDL_free((void*)c.alphaModes);}
WGPUStatus SDLop_WebGPUSurfaceGetConfiguration(WGPUSurface s,SDLop_WGPUSurfaceConfigurationInfo*out){if(!s||!out)return WGPUStatus_Error;memset(out,0,sizeof(*out));uint32_t p=0,n=0;if(!wgpu_surface_get_configuration(obj_id(s),&p,&n)||!p)return WGPUStatus_Error;WgpuReader r;rd_init(&r,(void*)(uintptr_t)p,n);out->format=(WGPUTextureFormat)rd_u32(&r);out->usage=rd_u32(&r);out->colorSpace=(WGPUPredefinedColorSpace)rd_u32(&r);out->toneMappingMode=(WGPUToneMappingMode)rd_u32(&r);out->alphaMode=(WGPUCompositeAlphaMode)rd_u32(&r);out->viewFormatCount=rd_u32(&r);out->viewFormats=(WGPUTextureFormat*)wgpu_calloc(out->viewFormatCount,sizeof(*out->viewFormats));for(size_t k=0;k<out->viewFormatCount;k++)out->viewFormats[k]=(WGPUTextureFormat)rd_u32(&r);out->device=s->configured_device;free_blob(p);return r.failed?WGPUStatus_Error:WGPUStatus_Success;}
void SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(SDLop_WGPUSurfaceConfigurationInfo i){wgpu_free(i.viewFormats);}
bool SDLop_WebGPUAvailable(void){return wgpu_available()!=0;}
WGPUTextureFormat SDLop_WebGPUGetPreferredCanvasFormat(void){return (WGPUTextureFormat)wgpu_get_preferred_canvas_format();}
WGPUSurface SDLop_WebGPUCreateSurface(SDL_Window*w,WGPUInstance i){int h=SDLOP_WebWindowHost(w);if(h<0){SDL_SetError("Invalid SDL window");return NULL;}SDLop_WGPUSurfaceSourceCanvasHandle src={0};src.chain.sType=(WGPUSType)SDLop_WGPUSType_SurfaceSourceCanvasHandle;src.canvasHandle=h;WGPUSurfaceDescriptor d=WGPU_SURFACE_DESCRIPTOR_INIT;d.nextInChain=&src.chain;return wgpuInstanceCreateSurface(i,&d);}
WGPUSurface SDLop_WebGPUCreateSurfaceForSelector(WGPUInstance i,const char*selector){if(!selector){SDL_SetError("Selector must not be NULL");return NULL;}SDLop_WGPUSurfaceSourceCanvasHTMLSelector src={0};src.chain.sType=(WGPUSType)SDLop_WGPUSType_SurfaceSourceCanvasHTMLSelector;src.selector=string_view(selector,WGPU_STRLEN);WGPUSurfaceDescriptor d=WGPU_SURFACE_DESCRIPTOR_INIT;d.nextInChain=&src.chain;return wgpuInstanceCreateSurface(i,&d);}
uint32_t SDLop_WebGPUObjectHandle(const void*p){return obj_id(p);}
uint32_t SDLop_WebGPUGetWindowCanvasHandle(SDL_Window*w){int h=SDLOP_WebWindowHost(w);return h<0?0:wgpu_ext_from_canvas_handle(h);}
uint32_t SDLop_WebGPUQuerySelectorExternal(const char*s){return s?wgpu_ext_query_selector(s,(uint32_t)strlen(s)):0;}
void SDLop_WebGPUReleaseExternal(uint32_t h){wgpu_ext_release(h);}
WGPUExternalTexture SDLop_WebGPUDeviceImportExternalTexture(WGPUDevice d,const SDLop_WGPUExternalTextureDescriptor*x){if(!d||!x||!x->source)return NULL;size_t n=x->label.length==WGPU_STRLEN?(x->label.data?strlen(x->label.data):0):x->label.length;uint32_t id=wgpu_device_import_external_texture(obj_id(d),x->label.data,(uint32_t)n,x->source,x->colorSpace);return id?(WGPUExternalTexture)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
void SDLop_WebGPUQueueCopyExternalImageToTexture(WGPUQueue q,const SDLop_WGPUCopyExternalImageSourceInfo*s,const SDLop_WGPUCopyExternalImageDestInfo*d,const WGPUExtent3D*e){if(!q||!s||!d||!e)return;wgpu_queue_copy_external_image_to_texture(obj_id(q),s->source,s->origin.x,s->origin.y,s->flipY?1:0,obj_id(d->texture),d->mipLevel,d->origin.x,d->origin.y,d->origin.z,d->aspect,d->colorSpace,d->premultipliedAlpha?1:0,e->width,e->height,e->depthOrArrayLayers);}


WGPUTexture wgpuDeviceCreateTexture(WGPUDevice d,WGPUTextureDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,x->usage);wr_u32(&w,x->dimension);wr_u32(&w,x->size.width);wr_u32(&w,x->size.height);wr_u32(&w,x->size.depthOrArrayLayers);wr_u32(&w,x->format);wr_u32(&w,x->mipLevelCount);wr_u32(&w,x->sampleCount);wr_u32(&w,(uint32_t)x->viewFormatCount);for(size_t k=0;k<x->viewFormatCount;k++)wr_u32(&w,x->viewFormats[k]);uint32_t vd=0;for(WGPUChainedStruct*c=x->nextInChain;c;c=c->next)if(c->sType==WGPUSType_TextureBindingViewDimension)vd=((const WGPUTextureBindingViewDimension*)c)->textureBindingViewDimension;wr_u32(&w,vd);uint32_t id=wgpu_device_create_texture(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);if(!id)return NULL;WGPUTexture t=(WGPUTexture)object_new(sizeof(*t),KIND_OTHER,id);if(t){t->width=x->size.width;t->height=x->size.height;t->depth=x->size.depthOrArrayLayers;t->mips=x->mipLevelCount;t->samples=x->sampleCount;t->dimension=x->dimension;t->format=x->format;t->usage=x->usage;t->view_dimension=vd;}return t;}
WGPUTextureView wgpuTextureCreateView(WGPUTexture t,WGPUTextureViewDescriptor const*x){if(!t)return NULL;uint32_t id;if(!x){id=wgpu_texture_create_view(obj_id(t),NULL,0);}else{WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,x->format);wr_u32(&w,x->dimension);wr_u32(&w,x->baseMipLevel);wr_u32(&w,x->mipLevelCount);wr_u32(&w,x->baseArrayLayer);wr_u32(&w,x->arrayLayerCount);wr_u32(&w,x->aspect);wr_u32(&w,x->usage);const WGPUTextureComponentSwizzle*sw=NULL;for(WGPUChainedStruct*c=x->nextInChain;c;c=c->next)if(c->sType==WGPUSType_TextureComponentSwizzleDescriptor){sw=&((const WGPUTextureComponentSwizzleDescriptor*)c)->swizzle;break;}wr_u8(&w,sw?1:0);if(sw){wr_u32(&w,sw->r);wr_u32(&w,sw->g);wr_u32(&w,sw->b);wr_u32(&w,sw->a);}id=wgpu_texture_create_view(obj_id(t),w.data,(uint32_t)w.len);wr_free(&w);}return id?(WGPUTextureView)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
void wgpuTextureDestroy(WGPUTexture t){if(t)wgpu_texture_destroy(obj_id(t));}
uint32_t wgpuTextureGetWidth(WGPUTexture t){return t?t->width:0;}
uint32_t wgpuTextureGetHeight(WGPUTexture t){return t?t->height:0;}
uint32_t wgpuTextureGetDepthOrArrayLayers(WGPUTexture t){return t?t->depth:0;}
uint32_t wgpuTextureGetMipLevelCount(WGPUTexture t){return t?t->mips:0;}
uint32_t wgpuTextureGetSampleCount(WGPUTexture t){return t?t->samples:0;}
WGPUTextureDimension wgpuTextureGetDimension(WGPUTexture t){return t?(WGPUTextureDimension)t->dimension:WGPUTextureDimension_Undefined;}
WGPUTextureFormat wgpuTextureGetFormat(WGPUTexture t){return t?(WGPUTextureFormat)t->format:WGPUTextureFormat_Undefined;}
WGPUTextureUsage wgpuTextureGetUsage(WGPUTexture t){return t?(WGPUTextureUsage)t->usage:0;}
WGPUTextureViewDimension wgpuTextureGetTextureBindingViewDimension(WGPUTexture t){return t?(WGPUTextureViewDimension)t->view_dimension:WGPUTextureViewDimension_Undefined;}
WGPUSampler wgpuDeviceCreateSampler(WGPUDevice d,WGPUSamplerDescriptor const*x){if(!d)return NULL;WgpuWriter w;wr_init(&w);if(x){wr_str(&w,x->label);wr_u32(&w,x->addressModeU);wr_u32(&w,x->addressModeV);wr_u32(&w,x->addressModeW);wr_u32(&w,x->magFilter);wr_u32(&w,x->minFilter);wr_u32(&w,x->mipmapFilter);wr_f32(&w,x->lodMinClamp);wr_f32(&w,x->lodMaxClamp);wr_u32(&w,x->compare);wr_u32(&w,x->maxAnisotropy);}uint32_t id=wgpu_device_create_sampler(obj_id(d),x?w.data:NULL,(uint32_t)w.len);wr_free(&w);return id?(WGPUSampler)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUShaderModule wgpuDeviceCreateShaderModule(WGPUDevice d,WGPUShaderModuleDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);uint8_t kind=0;const WGPUChainedStruct*c=x->nextInChain;for(;c;c=c->next){if(c->sType==WGPUSType_ShaderSourceWGSL){kind=1;break;}if(c->sType==WGPUSType_ShaderSourceSPIRV){kind=2;break;}}wr_u8(&w,kind);if(kind==1){const WGPUShaderSourceWGSL*wgsl=(const WGPUShaderSourceWGSL*)c;wr_str(&w,wgsl->code);}else if(kind==2){const WGPUShaderSourceSPIRV*spv=(const WGPUShaderSourceSPIRV*)c;wr_u32(&w,(uint32_t)spv->codeSize);for(size_t k=0;k<spv->codeSize;k++)wr_u32(&w,spv->code[k]);}uint32_t id=wgpu_device_create_shader_module(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);if(!id)return NULL;WGPUShaderModule shader=(WGPUShaderModule)object_new(sizeof(*shader),KIND_SHADER,id);if(shader&&!shader->instance){shader->instance=d->instance;instance_ref(shader->instance);}return shader;}
WGPUCommandEncoder wgpuDeviceCreateCommandEncoder(WGPUDevice d,WGPUCommandEncoderDescriptor const*x){if(!d)return NULL;const char*p=NULL;uint32_t n=0;if(x){p=x->label.data;n=(uint32_t)(x->label.length==WGPU_STRLEN?(p?strlen(p):0):x->label.length);}uint32_t id=wgpu_device_create_command_encoder(obj_id(d),p,n);return id?(WGPUCommandEncoder)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUCommandBuffer wgpuCommandEncoderFinish(WGPUCommandEncoder e,WGPUCommandBufferDescriptor const*x){if(!e)return NULL;const char*p=NULL;uint32_t n=0;if(x){p=x->label.data;n=(uint32_t)(x->label.length==WGPU_STRLEN?(p?strlen(p):0):x->label.length);}uint32_t id=wgpu_cmd_enc_finish(obj_id(e),p,n);return id?(WGPUCommandBuffer)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
void wgpuQueueSubmit(WGPUQueue q,size_t count,WGPUCommandBuffer const*cmds){if(!q||count>UINT32_MAX)return;uint32_t*ids=(uint32_t*)wgpu_calloc(count?count:1,sizeof(*ids));if(!ids)return;for(size_t k=0;k<count;k++)ids[k]=obj_id(cmds[k]);wgpu_queue_submit(obj_id(q),ids,(uint32_t)count);wgpu_free(ids);}
void wgpuQueueWriteBuffer(WGPUQueue q,WGPUBuffer b,uint64_t offset,void const*data,size_t size){if(q&&b&&data&&size<=UINT32_MAX)wgpu_queue_write_buffer(obj_id(q),obj_id(b),offset,data,(uint32_t)size);}
WGPUFuture wgpuQueueOnSubmittedWorkDone(WGPUQueue q,WGPUQueueWorkDoneCallbackInfo cb){if(!q)return future_ret(0);uint64_t id=future_new(q->instance,FUTURE_QUEUE,cb.mode,cb.userdata1,cb.userdata2);WgpuFutureNode*n=future_find(id);if(!n)return future_ret(0);n->cb.queue=cb.callback;wgpu_queue_on_submitted_work_done(obj_id(q),id);return future_ret(id);}


WGPUComputePassEncoder wgpuCommandEncoderBeginComputePass(WGPUCommandEncoder e,WGPUComputePassDescriptor const*d){if(!e)return NULL;const char*p=NULL;uint32_t len=0,qs=0,begin=U32_UNDEFINED,end=U32_UNDEFINED;if(d){p=d->label.data;len=(uint32_t)(d->label.length==WGPU_STRLEN?(p?strlen(p):0):d->label.length);if(d->timestampWrites){qs=obj_id(d->timestampWrites->querySet);begin=d->timestampWrites->beginningOfPassWriteIndex;end=d->timestampWrites->endOfPassWriteIndex;}}uint32_t id=wgpu_cmd_enc_begin_compute_pass(obj_id(e),p,len,qs,begin,end);return id?(WGPUComputePassEncoder)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPURenderPassEncoder wgpuCommandEncoderBeginRenderPass(WGPUCommandEncoder e,WGPURenderPassDescriptor const*d){if(!e||!d)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,d->label);wr_u32(&w,(uint32_t)d->colorAttachmentCount);for(size_t k=0;k<d->colorAttachmentCount;k++){const WGPURenderPassColorAttachment*a=&d->colorAttachments[k];wr_u32(&w,obj_id(a->view));if(!a->view)continue;wr_u32(&w,a->depthSlice);wr_u32(&w,obj_id(a->resolveTarget));wr_u32(&w,a->loadOp);wr_u32(&w,a->storeOp);wr_f64(&w,a->clearValue.r);wr_f64(&w,a->clearValue.g);wr_f64(&w,a->clearValue.b);wr_f64(&w,a->clearValue.a);}wr_u8(&w,d->depthStencilAttachment?1:0);if(d->depthStencilAttachment){const WGPURenderPassDepthStencilAttachment*a=d->depthStencilAttachment;wr_u32(&w,obj_id(a->view));wr_u32(&w,a->depthLoadOp);wr_u32(&w,a->depthStoreOp);wr_f32(&w,a->depthClearValue);wr_u8(&w,a->depthReadOnly);wr_u32(&w,a->stencilLoadOp);wr_u32(&w,a->stencilStoreOp);wr_u32(&w,a->stencilClearValue);wr_u8(&w,a->stencilReadOnly);}wr_u32(&w,obj_id(d->occlusionQuerySet));wr_u8(&w,d->timestampWrites?1:0);if(d->timestampWrites){wr_u32(&w,obj_id(d->timestampWrites->querySet));wr_u32(&w,d->timestampWrites->beginningOfPassWriteIndex);wr_u32(&w,d->timestampWrites->endOfPassWriteIndex);}uint64_t maxdraw=0;int has_maxdraw=0;for(WGPUChainedStruct*c=d->nextInChain;c;c=c->next)if(c->sType==WGPUSType_RenderPassMaxDrawCount){maxdraw=((const WGPURenderPassMaxDrawCount*)c)->maxDrawCount;has_maxdraw=1;break;}wr_u8(&w,has_maxdraw?1:0);if(has_maxdraw)wr_u64(&w,maxdraw);uint32_t id=wgpu_cmd_enc_begin_render_pass(obj_id(e),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPURenderPassEncoder)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
void wgpuCommandEncoderCopyBufferToBuffer(WGPUCommandEncoder e,WGPUBuffer s,uint64_t so,WGPUBuffer d,uint64_t doff,uint64_t n){if(e&&s&&d)wgpu_cmd_enc_copy_buffer_to_buffer(obj_id(e),obj_id(s),so,obj_id(d),doff,n);}
void wgpuCommandEncoderCopyBufferToTexture(WGPUCommandEncoder e,WGPUTexelCopyBufferInfo const*s,WGPUTexelCopyTextureInfo const*d,WGPUExtent3D const*z){if(!e||!s||!d||!z)return;wgpu_cmd_enc_copy_buffer_to_texture(obj_id(e),obj_id(s->buffer),s->layout.offset,s->layout.bytesPerRow,s->layout.rowsPerImage,obj_id(d->texture),d->mipLevel,d->origin.x,d->origin.y,d->origin.z,d->aspect,z->width,z->height,z->depthOrArrayLayers);}
void wgpuCommandEncoderCopyTextureToBuffer(WGPUCommandEncoder e,WGPUTexelCopyTextureInfo const*s,WGPUTexelCopyBufferInfo const*d,WGPUExtent3D const*z){if(!e||!s||!d||!z)return;wgpu_cmd_enc_copy_texture_to_buffer(obj_id(e),obj_id(s->texture),s->mipLevel,s->origin.x,s->origin.y,s->origin.z,s->aspect,obj_id(d->buffer),d->layout.offset,d->layout.bytesPerRow,d->layout.rowsPerImage,z->width,z->height,z->depthOrArrayLayers);}
void wgpuCommandEncoderCopyTextureToTexture(WGPUCommandEncoder e,WGPUTexelCopyTextureInfo const*s,WGPUTexelCopyTextureInfo const*d,WGPUExtent3D const*z){if(!e||!s||!d||!z)return;wgpu_cmd_enc_copy_texture_to_texture(obj_id(e),obj_id(s->texture),s->mipLevel,s->origin.x,s->origin.y,s->origin.z,s->aspect,obj_id(d->texture),d->mipLevel,d->origin.x,d->origin.y,d->origin.z,d->aspect,z->width,z->height,z->depthOrArrayLayers);}
void wgpuCommandEncoderClearBuffer(WGPUCommandEncoder e,WGPUBuffer b,uint64_t o,uint64_t n){if(e&&b)wgpu_cmd_enc_clear_buffer(obj_id(e),obj_id(b),o,n);}
void wgpuCommandEncoderResolveQuerySet(WGPUCommandEncoder e,WGPUQuerySet q,uint32_t first,uint32_t count,WGPUBuffer dst,uint64_t off){if(e&&q&&dst)wgpu_cmd_enc_resolve_query_set(obj_id(e),obj_id(q),first,count,obj_id(dst),off);}
void wgpuCommandEncoderWriteTimestamp(WGPUCommandEncoder e,WGPUQuerySet q,uint32_t index){if(e&&q)wgpu_cmd_enc_write_timestamp(obj_id(e),obj_id(q),index);}
void wgpuCommandEncoderPushDebugGroup(WGPUCommandEncoder e,WGPUStringView s){if(e)wgpu_push_debug_group(obj_id(e),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuCommandEncoderPopDebugGroup(WGPUCommandEncoder e){if(e)wgpu_pop_debug_group(obj_id(e));}
void wgpuCommandEncoderInsertDebugMarker(WGPUCommandEncoder e,WGPUStringView s){if(e)wgpu_insert_debug_marker(obj_id(e),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuComputePassEncoderDispatchWorkgroups(WGPUComputePassEncoder p,uint32_t x,uint32_t y,uint32_t z){if(p)wgpu_compute_dispatch(obj_id(p),x,y,z);}
void wgpuComputePassEncoderDispatchWorkgroupsIndirect(WGPUComputePassEncoder p,WGPUBuffer b,uint64_t o){if(p&&b)wgpu_compute_dispatch_indirect(obj_id(p),obj_id(b),o);}
void wgpuComputePassEncoderEnd(WGPUComputePassEncoder p){if(p)wgpu_pass_end(obj_id(p));}
void wgpuComputePassEncoderSetPipeline(WGPUComputePassEncoder p,WGPUComputePipeline q){if(p&&q)wgpu_pass_set_pipeline(obj_id(p),obj_id(q));}
void wgpuComputePassEncoderSetBindGroup(WGPUComputePassEncoder p,uint32_t ix,WGPUBindGroup b,size_t n,uint32_t const*o){if(p&&n<=UINT32_MAX)wgpu_pass_set_bind_group(obj_id(p),ix,obj_id(b),o,(uint32_t)n);}
void wgpuComputePassEncoderSetImmediates(WGPUComputePassEncoder p,uint32_t o,void const*d,size_t n){if(p&&n<=UINT32_MAX)wgpu_pass_set_immediates(obj_id(p),o,d,(uint32_t)n);}
void wgpuComputePassEncoderPushDebugGroup(WGPUComputePassEncoder p,WGPUStringView s){if(p)wgpu_push_debug_group(obj_id(p),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuComputePassEncoderPopDebugGroup(WGPUComputePassEncoder p){if(p)wgpu_pop_debug_group(obj_id(p));}
void wgpuComputePassEncoderInsertDebugMarker(WGPUComputePassEncoder p,WGPUStringView s){if(p)wgpu_insert_debug_marker(obj_id(p),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuRenderPassEncoderEnd(WGPURenderPassEncoder p){if(p)wgpu_pass_end(obj_id(p));}
void wgpuRenderPassEncoderPushDebugGroup(WGPURenderPassEncoder p,WGPUStringView s){if(p)wgpu_push_debug_group(obj_id(p),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuRenderPassEncoderPopDebugGroup(WGPURenderPassEncoder p){if(p)wgpu_pop_debug_group(obj_id(p));}
void wgpuRenderPassEncoderInsertDebugMarker(WGPURenderPassEncoder p,WGPUStringView s){if(p)wgpu_insert_debug_marker(obj_id(p),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuRenderPassEncoderSetPipeline(WGPURenderPassEncoder p,WGPURenderPipeline q){if(p&&q)wgpu_pass_set_pipeline(obj_id(p),obj_id(q));}
void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder p,uint32_t ix,WGPUBindGroup b,size_t n,uint32_t const*o){if(p&&n<=UINT32_MAX)wgpu_pass_set_bind_group(obj_id(p),ix,obj_id(b),o,(uint32_t)n);}
void wgpuRenderPassEncoderSetImmediates(WGPURenderPassEncoder p,uint32_t o,void const*d,size_t n){if(p&&n<=UINT32_MAX)wgpu_pass_set_immediates(obj_id(p),o,d,(uint32_t)n);}
void wgpuRenderPassEncoderSetVertexBuffer(WGPURenderPassEncoder p,uint32_t slot,WGPUBuffer b,uint64_t o,uint64_t z){if(p)wgpu_render_set_vertex_buffer(obj_id(p),slot,obj_id(b),o,z);}
void wgpuRenderPassEncoderSetIndexBuffer(WGPURenderPassEncoder p,WGPUBuffer b,WGPUIndexFormat f,uint64_t o,uint64_t z){if(p&&b)wgpu_render_set_index_buffer(obj_id(p),obj_id(b),f,o,z);}
void wgpuRenderPassEncoderDraw(WGPURenderPassEncoder p,uint32_t a,uint32_t b,uint32_t c,uint32_t d){if(p)wgpu_render_draw(obj_id(p),a,b,c,d);}
void wgpuRenderPassEncoderDrawIndexed(WGPURenderPassEncoder p,uint32_t a,uint32_t b,uint32_t c,int32_t d,uint32_t e){if(p)wgpu_render_draw_indexed(obj_id(p),a,b,c,d,e);}
void wgpuRenderPassEncoderDrawIndirect(WGPURenderPassEncoder p,WGPUBuffer b,uint64_t o){if(p&&b)wgpu_render_draw_indirect(obj_id(p),obj_id(b),o);}
void wgpuRenderPassEncoderDrawIndexedIndirect(WGPURenderPassEncoder p,WGPUBuffer b,uint64_t o){if(p&&b)wgpu_render_draw_indexed_indirect(obj_id(p),obj_id(b),o);}
void wgpuRenderPassEncoderSetBlendConstant(WGPURenderPassEncoder p,WGPUColor const*c){if(p&&c)wgpu_render_pass_set_blend_constant(obj_id(p),c->r,c->g,c->b,c->a);}
void wgpuRenderPassEncoderSetStencilReference(WGPURenderPassEncoder p,uint32_t r){if(p)wgpu_render_pass_set_stencil_reference(obj_id(p),r);}
void wgpuRenderPassEncoderSetViewport(WGPURenderPassEncoder p,float x,float y,float w,float h,float mn,float mx){if(p)wgpu_render_pass_set_viewport(obj_id(p),x,y,w,h,mn,mx);}
void wgpuRenderPassEncoderSetScissorRect(WGPURenderPassEncoder p,uint32_t x,uint32_t y,uint32_t w,uint32_t h){if(p)wgpu_render_pass_set_scissor_rect(obj_id(p),x,y,w,h);}
void wgpuRenderPassEncoderBeginOcclusionQuery(WGPURenderPassEncoder p,uint32_t q){if(p)wgpu_render_pass_begin_occlusion_query(obj_id(p),q);}
void wgpuRenderPassEncoderEndOcclusionQuery(WGPURenderPassEncoder p){if(p)wgpu_render_pass_end_occlusion_query(obj_id(p));}
void wgpuRenderPassEncoderExecuteBundles(WGPURenderPassEncoder p,size_t n,WGPURenderBundle const*b){if(!p||n>UINT32_MAX)return;uint32_t*ids=(uint32_t*)wgpu_calloc(n?n:1,sizeof(*ids));if(!ids)return;for(size_t k=0;k<n;k++)ids[k]=obj_id(b[k]);wgpu_render_pass_execute_bundles(obj_id(p),ids,(uint32_t)n);wgpu_free(ids);}


static void wr_constants(WgpuWriter*w,size_t n,const WGPUConstantEntry*c){wr_u32(w,(uint32_t)n);for(size_t k=0;k<n;k++){wr_str(w,c[k].key);wr_f64(w,c[k].value);}}
WGPUBindGroupLayout wgpuDeviceCreateBindGroupLayout(WGPUDevice d,WGPUBindGroupLayoutDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,(uint32_t)x->entryCount);for(size_t k=0;k<x->entryCount;k++){const WGPUBindGroupLayoutEntry*e=&x->entries[k];wr_u32(&w,e->binding);wr_u32(&w,e->visibility);wr_u32(&w,e->bindingArraySize);uint8_t kind=0;uint32_t ext=0;for(WGPUChainedStruct*c=e->nextInChain;c;c=c->next)if(c->sType==WGPUSType_ExternalTextureBindingLayout){kind=5;ext=1;}if(!kind){if(e->buffer.type>WGPUBufferBindingType_Undefined)kind=1;else if(e->sampler.type>WGPUSamplerBindingType_Undefined)kind=2;else if(e->texture.sampleType>WGPUTextureSampleType_Undefined)kind=3;else if(e->storageTexture.access>WGPUStorageTextureAccess_Undefined)kind=4;}wr_u8(&w,kind);switch(kind){case 1:wr_u32(&w,e->buffer.type);wr_u8(&w,e->buffer.hasDynamicOffset);wr_u64(&w,e->buffer.minBindingSize);break;case 2:wr_u32(&w,e->sampler.type);break;case 3:wr_u32(&w,e->texture.sampleType);wr_u32(&w,e->texture.viewDimension);wr_u8(&w,e->texture.multisampled);break;case 4:wr_u32(&w,e->storageTexture.access);wr_u32(&w,e->storageTexture.format);wr_u32(&w,e->storageTexture.viewDimension);break;default:(void)ext;break;}}uint32_t id=wgpu_device_create_bind_group_layout(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPUBindGroupLayout)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice d,WGPUBindGroupDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,obj_id(x->layout));wr_u32(&w,(uint32_t)x->entryCount);for(size_t k=0;k<x->entryCount;k++){const WGPUBindGroupEntry*e=&x->entries[k];wr_u32(&w,e->binding);uint8_t kind=e->buffer?1:e->sampler?2:e->textureView?3:0;const WGPUExternalTextureBindingEntry*external_entry=NULL;for(WGPUChainedStruct*c=e->nextInChain;c;c=c->next)if(c->sType==WGPUSType_ExternalTextureBindingEntry){kind=4;external_entry=(const WGPUExternalTextureBindingEntry*)c;}wr_u8(&w,kind);if(kind==1){wr_u32(&w,obj_id(e->buffer));wr_u64(&w,e->offset);wr_u64(&w,e->size);}else if(kind==2)wr_u32(&w,obj_id(e->sampler));else if(kind==3)wr_u32(&w,obj_id(e->textureView));else if(kind==4)wr_u32(&w,external_entry?obj_id(external_entry->externalTexture):0);}uint32_t id=wgpu_device_create_bind_group(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPUBindGroup)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUPipelineLayout wgpuDeviceCreatePipelineLayout(WGPUDevice d,WGPUPipelineLayoutDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,(uint32_t)x->bindGroupLayoutCount);for(size_t k=0;k<x->bindGroupLayoutCount;k++)wr_u32(&w,obj_id(x->bindGroupLayouts[k]));wr_u32(&w,x->immediateSize);uint32_t id=wgpu_device_create_pipeline_layout(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPUPipelineLayout)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUComputePipeline wgpuDeviceCreateComputePipeline(WGPUDevice d,WGPUComputePipelineDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,obj_id(x->layout));wr_u32(&w,obj_id(x->compute.module));wr_str(&w,x->compute.entryPoint);wr_constants(&w,x->compute.constantCount,x->compute.constants);uint32_t id=wgpu_device_create_compute_pipeline(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPUComputePipeline)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUFuture wgpuDeviceCreateComputePipelineAsync(WGPUDevice d,WGPUComputePipelineDescriptor const*x,WGPUCreateComputePipelineAsyncCallbackInfo cb){if(!d||!x)return future_ret(0);uint64_t id=future_new(d->instance,FUTURE_PIPELINE,cb.mode,cb.userdata1,cb.userdata2);WgpuFutureNode*n=future_find(id);if(!n)return future_ret(0);n->cb.compute=cb.callback;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,obj_id(x->layout));wr_u32(&w,obj_id(x->compute.module));wr_str(&w,x->compute.entryPoint);wr_constants(&w,x->compute.constantCount,x->compute.constants);wgpu_device_create_compute_pipeline_async(obj_id(d),id,w.data,(uint32_t)w.len);wr_free(&w);return future_ret(id);}
WGPUBindGroupLayout wgpuComputePipelineGetBindGroupLayout(WGPUComputePipeline p,uint32_t ix){if(!p)return NULL;uint32_t id=wgpu_pipeline_get_bind_group_layout(obj_id(p),ix);return id?(WGPUBindGroupLayout)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUBindGroupLayout wgpuRenderPipelineGetBindGroupLayout(WGPURenderPipeline p,uint32_t ix){if(!p)return NULL;uint32_t id=wgpu_pipeline_get_bind_group_layout(obj_id(p),ix);return id?(WGPUBindGroupLayout)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUQuerySet wgpuDeviceCreateQuerySet(WGPUDevice d,WGPUQuerySetDescriptor const*x){if(!d||!x)return NULL;size_t n=x->label.length==WGPU_STRLEN?(x->label.data?strlen(x->label.data):0):x->label.length;uint32_t id=wgpu_device_create_query_set(obj_id(d),x->label.data,(uint32_t)n,x->type,x->count);return id?(WGPUQuerySet)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
void wgpuQuerySetDestroy(WGPUQuerySet q){if(q)wgpu_query_set_destroy(obj_id(q));}
uint32_t wgpuQuerySetGetCount(WGPUQuerySet q){return q?wgpu_query_set_get_count(obj_id(q)):0;}
WGPUQueryType wgpuQuerySetGetType(WGPUQuerySet q){return q?(WGPUQueryType)wgpu_query_set_get_type(obj_id(q)):(WGPUQueryType)0;}
void wgpuQueueWriteTexture(WGPUQueue q,WGPUTexelCopyTextureInfo const*d,void const*data,size_t size,WGPUTexelCopyBufferLayout const*l,WGPUExtent3D const*z){if(!q||!d||!data||!l||!z||size>UINT32_MAX)return;wgpu_queue_write_texture(obj_id(q),obj_id(d->texture),d->mipLevel,d->origin.x,d->origin.y,d->origin.z,d->aspect,data,(uint32_t)size,l->offset,l->bytesPerRow,l->rowsPerImage,z->width,z->height,z->depthOrArrayLayers);}


static void wr_blend_component(WgpuWriter*w,const WGPUBlendComponent*c){wr_u32(w,c->operation);wr_u32(w,c->srcFactor);wr_u32(w,c->dstFactor);}
static void wr_stencil_face(WgpuWriter*w,const WGPUStencilFaceState*s){wr_u32(w,s->compare);wr_u32(w,s->failOp);wr_u32(w,s->depthFailOp);wr_u32(w,s->passOp);}
static void wr_render_pipeline(WgpuWriter*w,const WGPURenderPipelineDescriptor*x){wr_str(w,x->label);wr_u32(w,obj_id(x->layout));const WGPUVertexState*v=&x->vertex;wr_u32(w,obj_id(v->module));wr_str(w,v->entryPoint);wr_constants(w,v->constantCount,v->constants);wr_u32(w,(uint32_t)v->bufferCount);for(size_t k=0;k<v->bufferCount;k++){const WGPUVertexBufferLayout*b=&v->buffers[k];wr_u8(w,0);wr_u32(w,b->stepMode);wr_u64(w,b->arrayStride);wr_u32(w,(uint32_t)b->attributeCount);for(size_t j=0;j<b->attributeCount;j++){wr_u32(w,b->attributes[j].format);wr_u64(w,b->attributes[j].offset);wr_u32(w,b->attributes[j].shaderLocation);}}wr_u32(w,x->primitive.topology);wr_u32(w,x->primitive.stripIndexFormat);wr_u32(w,x->primitive.frontFace);wr_u32(w,x->primitive.cullMode);wr_u8(w,x->primitive.unclippedDepth);wr_u8(w,x->depthStencil?1:0);if(x->depthStencil){const WGPUDepthStencilState*d=x->depthStencil;wr_u32(w,d->format);wr_u32(w,d->depthWriteEnabled);wr_u32(w,d->depthCompare);wr_stencil_face(w,&d->stencilFront);wr_stencil_face(w,&d->stencilBack);wr_u32(w,d->stencilReadMask);wr_u32(w,d->stencilWriteMask);wr_i32(w,d->depthBias);wr_f32(w,d->depthBiasSlopeScale);wr_f32(w,d->depthBiasClamp);}wr_u32(w,x->multisample.count);wr_u32(w,x->multisample.mask);wr_u8(w,x->multisample.alphaToCoverageEnabled);wr_u8(w,x->fragment?1:0);if(x->fragment){const WGPUFragmentState*f=x->fragment;wr_u32(w,obj_id(f->module));wr_str(w,f->entryPoint);wr_constants(w,f->constantCount,f->constants);wr_u32(w,(uint32_t)f->targetCount);for(size_t k=0;k<f->targetCount;k++){const WGPUColorTargetState*t=&f->targets[k];wr_u32(w,t->format);if(t->format==WGPUTextureFormat_Undefined)continue;wr_u8(w,t->blend?1:0);if(t->blend){wr_blend_component(w,&t->blend->color);wr_blend_component(w,&t->blend->alpha);}wr_u32(w,t->writeMask);}}}
WGPURenderPipeline wgpuDeviceCreateRenderPipeline(WGPUDevice d,WGPURenderPipelineDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_render_pipeline(&w,x);uint32_t id=wgpu_device_create_render_pipeline(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPURenderPipeline)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPUFuture wgpuDeviceCreateRenderPipelineAsync(WGPUDevice d,WGPURenderPipelineDescriptor const*x,WGPUCreateRenderPipelineAsyncCallbackInfo cb){if(!d||!x)return future_ret(0);uint64_t id=future_new(d->instance,FUTURE_PIPELINE,cb.mode,cb.userdata1,cb.userdata2);WgpuFutureNode*n=future_find(id);if(!n)return future_ret(0);n->cb.render=cb.callback;n->pipeline_is_render=1;WgpuWriter w;wr_init(&w);wr_render_pipeline(&w,x);wgpu_device_create_render_pipeline_async(obj_id(d),id,w.data,(uint32_t)w.len);wr_free(&w);return future_ret(id);}
WGPURenderBundleEncoder wgpuDeviceCreateRenderBundleEncoder(WGPUDevice d,WGPURenderBundleEncoderDescriptor const*x){if(!d||!x)return NULL;WgpuWriter w;wr_init(&w);wr_str(&w,x->label);wr_u32(&w,(uint32_t)x->colorFormatCount);for(size_t k=0;k<x->colorFormatCount;k++)wr_u32(&w,x->colorFormats[k]);wr_u32(&w,x->depthStencilFormat);wr_u32(&w,x->sampleCount);wr_u8(&w,x->depthReadOnly);wr_u8(&w,x->stencilReadOnly);uint32_t id=wgpu_device_create_render_bundle_encoder(obj_id(d),w.data,(uint32_t)w.len);wr_free(&w);return id?(WGPURenderBundleEncoder)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
WGPURenderBundle wgpuRenderBundleEncoderFinish(WGPURenderBundleEncoder e,WGPURenderBundleDescriptor const*x){if(!e)return NULL;const char*p=NULL;uint32_t n=0;if(x){p=x->label.data;n=(uint32_t)(x->label.length==WGPU_STRLEN?(p?strlen(p):0):x->label.length);}uint32_t id=wgpu_render_bundle_enc_finish(obj_id(e),p,n);return id?(WGPURenderBundle)object_new(sizeof(WgpuObjectHeader),KIND_OTHER,id):NULL;}
void wgpuRenderBundleEncoderDraw(WGPURenderBundleEncoder e,uint32_t a,uint32_t b,uint32_t c,uint32_t d){if(e)wgpu_render_draw(obj_id(e),a,b,c,d);}
void wgpuRenderBundleEncoderDrawIndexed(WGPURenderBundleEncoder e,uint32_t a,uint32_t b,uint32_t c,int32_t d,uint32_t f){if(e)wgpu_render_draw_indexed(obj_id(e),a,b,c,d,f);}
void wgpuRenderBundleEncoderDrawIndirect(WGPURenderBundleEncoder e,WGPUBuffer b,uint64_t o){if(e&&b)wgpu_render_draw_indirect(obj_id(e),obj_id(b),o);}
void wgpuRenderBundleEncoderDrawIndexedIndirect(WGPURenderBundleEncoder e,WGPUBuffer b,uint64_t o){if(e&&b)wgpu_render_draw_indexed_indirect(obj_id(e),obj_id(b),o);}
void wgpuRenderBundleEncoderSetPipeline(WGPURenderBundleEncoder e,WGPURenderPipeline p){if(e&&p)wgpu_pass_set_pipeline(obj_id(e),obj_id(p));}
void wgpuRenderBundleEncoderSetBindGroup(WGPURenderBundleEncoder e,uint32_t ix,WGPUBindGroup b,size_t n,uint32_t const*o){if(e&&n<=UINT32_MAX)wgpu_pass_set_bind_group(obj_id(e),ix,obj_id(b),o,(uint32_t)n);}
void wgpuRenderBundleEncoderSetImmediates(WGPURenderBundleEncoder e,uint32_t off,void const*d,size_t n){if(e&&n<=UINT32_MAX)wgpu_pass_set_immediates(obj_id(e),off,d,(uint32_t)n);}
void wgpuRenderBundleEncoderSetVertexBuffer(WGPURenderBundleEncoder e,uint32_t slot,WGPUBuffer b,uint64_t off,uint64_t n){if(e)wgpu_render_set_vertex_buffer(obj_id(e),slot,obj_id(b),off,n);}
void wgpuRenderBundleEncoderSetIndexBuffer(WGPURenderBundleEncoder e,WGPUBuffer b,WGPUIndexFormat f,uint64_t off,uint64_t n){if(e&&b)wgpu_render_set_index_buffer(obj_id(e),obj_id(b),f,off,n);}
void wgpuRenderBundleEncoderPushDebugGroup(WGPURenderBundleEncoder e,WGPUStringView s){if(e)wgpu_push_debug_group(obj_id(e),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}
void wgpuRenderBundleEncoderPopDebugGroup(WGPURenderBundleEncoder e){if(e)wgpu_pop_debug_group(obj_id(e));}
void wgpuRenderBundleEncoderInsertDebugMarker(WGPURenderBundleEncoder e,WGPUStringView s){if(e)wgpu_insert_debug_marker(obj_id(e),s.data,(uint32_t)(s.length==WGPU_STRLEN?(s.data?strlen(s.data):0):s.length));}

#endif /* SDLOP_WEB */
