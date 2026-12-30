// The visuals' side of the GPU on Linux, through wgpu (Vulkan). As in page/site/screen.js two pictures take turns: the one
// being drawn, and the last one it may look at. What is finished is read back, and the window gets its pixels.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#define LEVELS 15
#define PARAMS 4096
#define HEARD (8832 * 4)

typedef struct {
    WGPUTexture texture;
    WGPUTextureView views[LEVELS], all;
    WGPUBindGroup shrink[LEVELS], shown, seen; // `seen`: by the visual that draws the other one
} Picture;

typedef struct {
    WGPUInstance instance;
    WGPUAdapter adapter;
    WGPUDevice device;
    WGPUQueue queue;
    WGPUBuffer frame, params, heard, count, back;
    WGPUSampler smooth;
    WGPURenderPipeline draws, show, half;
    WGPUTexture out;
    WGPUTextureView out_view;
    Picture pictures[2];
    uint32_t w, h, levels, row;
    uint64_t bytes; // of the visual's settings
    bool blurs, lost;
    uint64_t n;
    char why[1024];
} Stage;

static WGPUStringView view(const char *s) { return (WGPUStringView){ s, strlen(s) }; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static void say(Stage *s, WGPUStringView m) {
    if (s->why[0]) return; // the first is the cause of the others
    size_t n = m.length == WGPU_STRLEN ? (m.data ? strlen(m.data) : 0) : m.length;
    if (n >= sizeof s->why) n = sizeof s->why - 1;
    if (n) memcpy(s->why, m.data, n);
    s->why[n] = 0;
}
static void on_adapter(WGPURequestAdapterStatus st, WGPUAdapter a, WGPUStringView m, void *x, void *y) { (void)y; Stage *s = x; if (st == WGPURequestAdapterStatus_Success) s->adapter = a; else say(s, m); }
static void on_device(WGPURequestDeviceStatus st, WGPUDevice d, WGPUStringView m, void *x, void *y) { (void)y; Stage *s = x; if (st == WGPURequestDeviceStatus_Success) s->device = d; else say(s, m); }
static void on_error(WGPUDevice const *d, WGPUErrorType t, WGPUStringView m, void *x, void *y) { (void)d; (void)t; (void)y; say(x, m); }
static void on_lost(WGPUDevice const *d, WGPUDeviceLostReason r, WGPUStringView m, void *x, void *y) { (void)d; (void)y; Stage *s = x; if (r != WGPUDeviceLostReason_Destroyed) { s->lost = true; say(s, m); } }

static WGPUBuffer room(Stage *s, uint64_t size, WGPUBufferUsage use) {
    return wgpuDeviceCreateBuffer(s->device, &(WGPUBufferDescriptor){ .size = size, .usage = use | WGPUBufferUsage_CopyDst });
}

static WGPURenderPipeline line(Stage *s, const char *code, size_t len, const char *v, const char *f, WGPUTextureFormat format) {
    WGPUShaderSourceWGSL source = { .chain = { .sType = WGPUSType_ShaderSourceWGSL }, .code = { code, len } };
    WGPUShaderModule m = wgpuDeviceCreateShaderModule(s->device, &(WGPUShaderModuleDescriptor){ .nextInChain = &source.chain });
    if (!m || s->why[0]) { if (m) wgpuShaderModuleRelease(m); return NULL; }
    WGPUColorTargetState target = { .format = format, .writeMask = WGPUColorWriteMask_All };
    WGPUFragmentState fragment = { .module = m, .entryPoint = view(f), .targetCount = 1, .targets = &target };
    WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(s->device, &(WGPURenderPipelineDescriptor){
        .vertex = { .module = m, .entryPoint = view(v) }, .fragment = &fragment,
        .primitive = { .topology = WGPUPrimitiveTopology_TriangleList }, .multisample = { .count = 1, .mask = 0xffffffff } });
    wgpuShaderModuleRelease(m);
    if (p && s->why[0]) { wgpuRenderPipelineRelease(p); p = NULL; }
    return p;
}

static WGPUBindGroup group(Stage *s, WGPURenderPipeline p, const WGPUBindGroupEntry *e, size_t n) {
    WGPUBindGroupLayout l = wgpuRenderPipelineGetBindGroupLayout(p, 0);
    WGPUBindGroup g = wgpuDeviceCreateBindGroup(s->device, &(WGPUBindGroupDescriptor){ .layout = l, .entryCount = n, .entries = e });
    wgpuBindGroupLayoutRelease(l);
    return g;
}
static WGPUBindGroup seen(Stage *s, WGPURenderPipeline draws, Picture *p, uint64_t bytes) {
    return group(s, draws, (WGPUBindGroupEntry[]){ { .binding = 0, .buffer = s->frame, .size = 32 }, { .binding = 1, .buffer = s->params, .size = bytes },
        { .binding = 2, .buffer = s->heard, .size = HEARD }, { .binding = 3, .textureView = p->all }, { .binding = 4, .sampler = s->smooth } }, 5);
}

static void drop_picture(Picture *p) {
    if (p->seen) wgpuBindGroupRelease(p->seen);
    if (p->shown) wgpuBindGroupRelease(p->shown);
    for (int i = 0; i < LEVELS; i++) { if (p->shrink[i]) wgpuBindGroupRelease(p->shrink[i]); if (p->views[i]) wgpuTextureViewRelease(p->views[i]); }
    if (p->all) wgpuTextureViewRelease(p->all);
    if (p->texture) wgpuTextureRelease(p->texture);
    memset(p, 0, sizeof *p);
}

static void pass(WGPUCommandEncoder e, WGPUTextureView to, WGPURenderPipeline p, WGPUBindGroup g, bool clear, const uint32_t *only) {
    WGPURenderPassColorAttachment c = { .view = to, .depthSlice = WGPU_DEPTH_SLICE_UNDEFINED, .loadOp = clear ? WGPULoadOp_Clear : WGPULoadOp_Load, .storeOp = WGPUStoreOp_Store };
    WGPURenderPassEncoder r = wgpuCommandEncoderBeginRenderPass(e, &(WGPURenderPassDescriptor){ .colorAttachmentCount = 1, .colorAttachments = &c });
    if (p) {
        wgpuRenderPassEncoderSetPipeline(r, p);
        wgpuRenderPassEncoderSetBindGroup(r, 0, g, 0, NULL);
        if (only) wgpuRenderPassEncoderSetScissorRect(r, only[0], only[1], only[2], only[3]);
        wgpuRenderPassEncoderDraw(r, 3, 1, 0, 0);
    }
    wgpuRenderPassEncoderEnd(r);
    wgpuRenderPassEncoderRelease(r);
}
// For tests on a computer without a graphics card: BLOODIFY_SLOW_GPU=50 makes the processor count as 50 times as fast, so
// that nothing is refused for being slow.
static double ease(void) {
    static double e;
    if (e == 0) { const char *v = getenv("BLOODIFY_SLOW_GPU"); e = v && atof(v) > 1 ? atof(v) : 1; }
    return e;
}
// Hands the work over and waits. Answers the seconds that took.
static double go(Stage *s, WGPUCommandEncoder e) {
    WGPUCommandBuffer b = wgpuCommandEncoderFinish(e, NULL);
    wgpuCommandEncoderRelease(e);
    double from = now();
    if (b) { wgpuQueueSubmit(s->queue, 1, &b); wgpuCommandBufferRelease(b); }
    wgpuDevicePoll(s->device, true, NULL);
    return (now() - from) / ease();
}

static bool picture(Stage *s, Picture *p, uint32_t w, uint32_t h, uint32_t levels) {
    p->texture = wgpuDeviceCreateTexture(s->device, &(WGPUTextureDescriptor){ .size = { w, h, 1 }, .format = WGPUTextureFormat_RGBA16Float, .mipLevelCount = levels,
        .sampleCount = 1, .dimension = WGPUTextureDimension_2D, .usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding });
    if (!p->texture || s->why[0]) return false;
    p->all = wgpuTextureCreateView(p->texture, NULL);
    for (uint32_t i = 0; i < levels; i++) p->views[i] = wgpuTextureCreateView(p->texture, &(WGPUTextureViewDescriptor){ .format = WGPUTextureFormat_RGBA16Float,
        .dimension = WGPUTextureViewDimension_2D, .baseMipLevel = i, .mipLevelCount = 1, .baseArrayLayer = 0, .arrayLayerCount = 1, .aspect = WGPUTextureAspect_All });
    for (uint32_t i = 0; i + 1 < levels; i++) p->shrink[i] = group(s, s->half, (WGPUBindGroupEntry[]){ { .binding = 0, .textureView = p->views[i] }, { .binding = 1, .sampler = s->smooth } }, 2);
    p->shown = group(s, s->show, (WGPUBindGroupEntry[]){ { .binding = 0, .textureView = p->views[0] }, { .binding = 1, .sampler = s->smooth }, { .binding = 2, .buffer = s->count, .size = 16 } }, 3);
    return !s->why[0];
}

static const char COPY[] = "@group(0) @binding(0) var from_: texture_2d<f32>;\n@group(0) @binding(1) var smooth_: sampler;\n"
    "struct V { @builtin(position) at: vec4f, @location(0) uv: vec2f }\n"
    "@vertex fn copy_vs(@builtin(vertex_index) i: u32) -> V { let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u)); return V(vec4f(p * 2.0 - 1.0, 0.0, 1.0), vec2f(p.x, 1.0 - p.y)); }\n"
    "@fragment fn copy_fs(v: V) -> @location(0) vec4f { return textureSampleLevel(from_, smooth_, v.uv, 0.0); }\n";

static bool size(Stage *s, uint32_t w, uint32_t h) {
    uint32_t levels = 1;
    while (levels < LEVELS && ((w > h ? w : h) >> levels)) levels++;
    Picture fresh[2] = { 0 };
    WGPUTexture out = NULL;
    uint32_t row = (w * 4 + 255) / 256 * 256;
    if (picture(s, &fresh[0], w, h, levels) && picture(s, &fresh[1], w, h, levels))
        out = wgpuDeviceCreateTexture(s->device, &(WGPUTextureDescriptor){ .size = { w, h, 1 }, .format = WGPUTextureFormat_RGBA8Unorm, .mipLevelCount = 1, .sampleCount = 1,
            .dimension = WGPUTextureDimension_2D, .usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc });
    WGPUBuffer back = out ? wgpuDeviceCreateBuffer(s->device, &(WGPUBufferDescriptor){ .size = (uint64_t)row * h, .usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead }) : NULL;
    if (!back || s->why[0]) { drop_picture(&fresh[0]); drop_picture(&fresh[1]); if (out) wgpuTextureRelease(out); if (back) wgpuBufferRelease(back); return false; }
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->device, NULL);
    for (int i = 0; i < 2; i++) for (uint32_t k = 0; k < levels; k++) pass(e, fresh[i].views[k], NULL, NULL, true, NULL);
    if (s->pictures[0].texture && s->n) {
        // The last picture comes along: a visual that paints on it goes on as if nothing was.
        WGPURenderPipeline copy = line(s, COPY, sizeof COPY - 1, "copy_vs", "copy_fs", WGPUTextureFormat_RGBA16Float);
        int last = (s->n + 1) % 2;
        if (copy) {
            WGPUBindGroup g = group(s, copy, (WGPUBindGroupEntry[]){ { .binding = 0, .textureView = s->pictures[last].views[0] }, { .binding = 1, .sampler = s->smooth } }, 2);
            pass(e, fresh[last].views[0], copy, g, true, NULL);
            for (uint32_t k = 0; k + 1 < levels; k++) pass(e, fresh[last].views[k + 1], s->half, fresh[last].shrink[k], true, NULL);
            go(s, e);
            e = NULL;
            wgpuBindGroupRelease(g);
            wgpuRenderPipelineRelease(copy);
        }
    }
    if (e) go(s, e);
    for (int i = 0; i < 2; i++) {
        drop_picture(&s->pictures[i]);
        s->pictures[i] = fresh[i];
        s->pictures[i].seen = seen(s, s->draws, &s->pictures[i], s->bytes);
    }
    if (s->out) { wgpuTextureViewRelease(s->out_view); wgpuTextureRelease(s->out); wgpuBufferRelease(s->back); }
    s->out = out;
    s->out_view = wgpuTextureCreateView(out, NULL);
    s->back = back;
    s->w = w; s->h = h; s->levels = levels; s->row = row;
    return !s->why[0];
}

static uint64_t tell(Stage *s, uint8_t *why, uint64_t cap) {
    uint64_t n = strlen(s->why);
    if (n > cap) n = cap;
    memcpy(why, s->why, n);
    s->why[0] = 0;
    return n;
}

void vl_close(uint64_t h) {
    Stage *s = (Stage *)(uintptr_t)h;
    if (!s) return;
    for (int i = 0; i < 2; i++) drop_picture(&s->pictures[i]);
    if (s->out_view) wgpuTextureViewRelease(s->out_view);
    if (s->out) wgpuTextureRelease(s->out);
    WGPUBuffer bs[] = { s->frame, s->params, s->heard, s->count, s->back };
    for (int i = 0; i < 5; i++) if (bs[i]) wgpuBufferRelease(bs[i]);
    WGPURenderPipeline ps[] = { s->draws, s->show, s->half };
    for (int i = 0; i < 3; i++) if (ps[i]) wgpuRenderPipelineRelease(ps[i]);
    if (s->smooth) wgpuSamplerRelease(s->smooth);
    if (s->queue) wgpuQueueRelease(s->queue);
    if (s->device) wgpuDeviceRelease(s->device);
    if (s->adapter) wgpuAdapterRelease(s->adapter);
    if (s->instance) wgpuInstanceRelease(s->instance);
    free(s);
}

// `why` gets the reason and `wn` its length when the answer is 0.
uint64_t vl_open(const uint8_t *code, uint64_t cn, const uint8_t *shows, uint64_t sn, uint64_t bytes, uint64_t w, uint64_t h, uint8_t *why, uint64_t cap, uint64_t *wn) {
    Stage *s = calloc(1, sizeof *s);
    if (!s) return 0;
    WGPUInstanceExtras only = { .chain = { .sType = (WGPUSType)WGPUSType_InstanceExtras }, .backends = WGPUInstanceBackend_Vulkan };
    s->instance = wgpuCreateInstance(&(WGPUInstanceDescriptor){ .nextInChain = &only.chain });
    if (s->instance) wgpuInstanceRequestAdapter(s->instance, &(WGPURequestAdapterOptions){ .powerPreference = WGPUPowerPreference_HighPerformance, .backendType = WGPUBackendType_Vulkan },
        (WGPURequestAdapterCallbackInfo){ .mode = WGPUCallbackMode_AllowSpontaneous, .callback = on_adapter, .userdata1 = s });
    WGPULimits limits = { 0 };
    if (s->adapter) {
        wgpuAdapterGetLimits(s->adapter, &limits);
        limits.nextInChain = NULL;
        wgpuAdapterRequestDevice(s->adapter, &(WGPUDeviceDescriptor){ .requiredLimits = &limits,
            .deviceLostCallbackInfo = { .mode = WGPUCallbackMode_AllowSpontaneous, .callback = on_lost, .userdata1 = s },
            .uncapturedErrorCallbackInfo = { .callback = on_error, .userdata1 = s } },
            (WGPURequestDeviceCallbackInfo){ .mode = WGPUCallbackMode_AllowSpontaneous, .callback = on_device, .userdata1 = s });
    }
    if (!s->device) say(s, view("no graphics card with a Vulkan driver was found"));
    if (s->device) {
        s->queue = wgpuDeviceGetQueue(s->device);
        s->frame = room(s, 32, WGPUBufferUsage_Uniform);
        s->params = room(s, PARAMS, WGPUBufferUsage_Uniform);
        s->heard = room(s, HEARD, WGPUBufferUsage_Uniform);
        s->count = room(s, 16, WGPUBufferUsage_Uniform);
        s->smooth = wgpuDeviceCreateSampler(s->device, &(WGPUSamplerDescriptor){ .addressModeU = WGPUAddressMode_ClampToEdge, .addressModeV = WGPUAddressMode_ClampToEdge,
            .addressModeW = WGPUAddressMode_ClampToEdge, .magFilter = WGPUFilterMode_Linear, .minFilter = WGPUFilterMode_Linear, .mipmapFilter = WGPUMipmapFilterMode_Linear,
            .lodMaxClamp = 32, .maxAnisotropy = 1 });
        s->bytes = bytes;
        s->show = line(s, (const char *)shows, sn, "show_vs", "show_fs", WGPUTextureFormat_RGBA8Unorm);
        s->half = line(s, (const char *)shows, sn, "show_vs", "half_fs", WGPUTextureFormat_RGBA16Float);
        s->draws = line(s, (const char *)code, cn, "shader_vs", "vis_fs", WGPUTextureFormat_RGBA16Float);
        if (s->show && s->half && s->draws && bytes <= PARAMS && size(s, (uint32_t)w, (uint32_t)h)) return (uint64_t)(uintptr_t)s;
        say(s, view("the graphics card cannot draw it"));
    }
    *wn = tell(s, why, cap);
    vl_close((uint64_t)(uintptr_t)s);
    return 0;
}

int32_t vl_resize(uint64_t h, uint64_t w, uint64_t high, uint8_t *why, uint64_t cap, uint64_t *wn) {
    Stage *s = (Stage *)(uintptr_t)h;
    if (size(s, (uint32_t)w, (uint32_t)high)) return 1;
    *wn = tell(s, why, cap);
    return 0;
}

// Another visual on the same stage; the last picture stays, so one melts into the other.
int32_t vl_change(uint64_t h, const uint8_t *code, uint64_t cn, uint64_t bytes, uint8_t *why, uint64_t cap, uint64_t *wn) {
    Stage *s = (Stage *)(uintptr_t)h;
    WGPURenderPipeline p = bytes <= PARAMS ? line(s, (const char *)code, cn, "shader_vs", "vis_fs", WGPUTextureFormat_RGBA16Float) : NULL;
    if (!p) { say(s, view("the graphics card cannot draw it")); *wn = tell(s, why, cap); return 0; }
    wgpuRenderPipelineRelease(s->draws);
    s->draws = p;
    s->bytes = bytes;
    for (int i = 0; i < 2; i++) { wgpuBindGroupRelease(s->pictures[i].seen); s->pictures[i].seen = seen(s, p, &s->pictures[i], bytes); }
    return 1;
}

// What the next picture is drawn from.
void vl_hear(uint64_t h, const uint8_t *frame, uint64_t fn, const uint8_t *params, uint64_t pn, const float *heard, uint64_t hn) {
    Stage *s = (Stage *)(uintptr_t)h;
    wgpuQueueWriteBuffer(s->queue, s->frame, 0, frame, fn < 32 ? fn : 32);
    wgpuQueueWriteBuffer(s->queue, s->params, 0, params, pn < PARAMS ? pn : PARAMS);
    wgpuQueueWriteBuffer(s->queue, s->heard, 0, heard, hn * 4 < HEARD ? hn * 4 : HEARD);
}

// Draws a piece of the next picture and waits. Answers the seconds it took, or -1.
double vl_piece(uint64_t h, uint32_t x, uint32_t y, uint32_t w, uint32_t high) {
    Stage *s = (Stage *)(uintptr_t)h;
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->device, NULL);
    pass(e, s->pictures[s->n % 2].views[0], s->draws, s->pictures[(s->n + 1) % 2].seen, false, (uint32_t[]){ x, y, w, high });
    double took = go(s, e);
    return s->why[0] ? -1 : took;
}

static void on_map(WGPUMapAsyncStatus st, WGPUStringView m, void *x, void *y) { (void)m; (void)y; *(int *)x = st == WGPUMapAsyncStatus_Success ? 1 : -1; }

// ---- the finished pictures: plain memory that the visuals' thread fills and the window's thread sends off

typedef struct Sheet { struct Sheet *next; uint32_t w, h, room; uint8_t *p; } Sheet;
static Sheet *g_sheets;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Sheet *sheet(uint64_t id) { for (Sheet *s = g_sheets; s; s = s->next) if ((uint64_t)(uintptr_t)s == id) return s; return NULL; }

// As on the Mac `out` holds the ones for the window, then the ones to draw on; here they are the same.
int32_t vl_sheets(uint64_t w, uint64_t h, uint64_t *out, uint64_t n) {
    pthread_mutex_lock(&g_lock);
    for (uint64_t i = 0; i < n / 2; i++) {
        Sheet *s = calloc(1, sizeof *s);
        uint8_t *p = s ? calloc(w * h, 4) : NULL;
        if (!p) abort();
        *s = (Sheet){ g_sheets, (uint32_t)w, (uint32_t)h, (uint32_t)(w * h * 4), p };
        g_sheets = s;
        out[i] = out[i + n / 2] = (uint64_t)(uintptr_t)s;
    }
    pthread_mutex_unlock(&g_lock);
    return 1;
}
void vl_sheet_free(uint64_t id) {
    pthread_mutex_lock(&g_lock);
    for (Sheet **at = &g_sheets; *at; at = &(*at)->next) if ((uint64_t)(uintptr_t)*at == id) { Sheet *s = *at; *at = s->next; free(s->p); free(s); break; }
    pthread_mutex_unlock(&g_lock);
}
// Calls `f` with the pixels, unless the sheet is gone.
void vl_sheet_use(uint64_t id, void (*f)(void *, const uint8_t *, uint32_t, uint32_t), void *x) {
    pthread_mutex_lock(&g_lock);
    Sheet *s = sheet(id);
    if (s) f(x, s->p, s->w, s->h);
    pthread_mutex_unlock(&g_lock);
}

// Ends the picture: its smaller copies when they are asked for, and what is seen of it, onto the sheet `to` when it is not 0
// and into `out` when that has room. Answers the seconds it took, or -1.
double vl_show(uint64_t h, int32_t blurs, uint64_t to, uint8_t *out, uint64_t cap) {
    Stage *s = (Stage *)(uintptr_t)h;
    Picture *p = &s->pictures[s->n % 2];
    wgpuQueueWriteBuffer(s->queue, s->count, 0, (uint32_t[]){ (uint32_t)(s->n % 4096), 0, 0, 0 }, 16);
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->device, NULL);
    if (blurs) for (uint32_t i = 0; i + 1 < s->levels; i++) pass(e, p->views[i + 1], s->half, p->shrink[i], true, NULL);
    pass(e, s->out_view, s->show, p->shown, true, NULL);
    wgpuCommandEncoderCopyTextureToBuffer(e, &(WGPUTexelCopyTextureInfo){ .texture = s->out, .aspect = WGPUTextureAspect_All },
        &(WGPUTexelCopyBufferInfo){ .buffer = s->back, .layout = { .bytesPerRow = s->row, .rowsPerImage = s->h } }, &(WGPUExtent3D){ s->w, s->h, 1 });
    double took = go(s, e);
    s->n++;
    int mapped = 0;
    uint64_t all = (uint64_t)s->row * s->h, row = (uint64_t)s->w * 4;
    wgpuBufferMapAsync(s->back, WGPUMapMode_Read, 0, all, (WGPUBufferMapCallbackInfo){ .mode = WGPUCallbackMode_AllowSpontaneous, .callback = on_map, .userdata1 = &mapped });
    wgpuDevicePoll(s->device, true, NULL);
    if (mapped != 1 || s->why[0]) return -1;
    const uint8_t *px = wgpuBufferGetConstMappedRange(s->back, 0, all);
    if (px) {
        pthread_mutex_lock(&g_lock);
        Sheet *t = sheet(to);
        if (t && t->w == s->w && t->h == s->h) for (uint32_t y = 0; y < s->h; y++) memcpy(t->p + y * row, px + (uint64_t)y * s->row, row);
        pthread_mutex_unlock(&g_lock);
        if (cap >= row * s->h) for (uint32_t y = 0; y < s->h; y++) memcpy(out + y * row, px + (uint64_t)y * s->row, row);
    }
    wgpuBufferUnmap(s->back);
    return took;
}
uint64_t vl_why(uint64_t h, uint8_t *out, uint64_t cap) { return tell((Stage *)(uintptr_t)h, out, cap); }
void vl_nap(uint32_t us) { usleep(us); }
