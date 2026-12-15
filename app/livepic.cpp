// The Timeline's live picture. While the Timeline is live and on screen, the recorder puts a small copy of the
// newest captured frame here about 30 times a second, and the Timeline draws it in place of the footage's still
// frames. A mapping the two processes share by name, as the webcam's picture is.

enum { LP_W = 1280, LP_H = 720, LP_FIT_W = 960, LP_FIT_H = 540, LP_EVERY_MS = 30 };

struct LiveShared {
    volatile LONG64 want_tick; // when the Timeline last asked (GetTickCount64); copied only while it's recent
    volatile LONG64 put_us;    // when the recorder last put a picture, on the shared clock (now_us)
    volatile LONG64 seq;       // counts pictures
    volatile LONG   cur;       // the buffer holding the newest; the recorder fills the other
    i32 w[2], h[2];
    u32 px[2][LP_W * LP_H];    // BGRA
};
static LiveShared *g_live;
static bool        g_live_tried;

// Maps g_live: the home's (`shared`), or one of this process's own (the tests).
static bool live_attach(bool shared)
{
    if (g_live) return true;
    if (g_live_tried) return false;
    g_live_tried = true;
    wchar_t name[64] = L"";
    if (shared) {
        wchar_t home[16] = L"";
        if (u32 h = test_home_hash()) swprintf(home, COUNT(home), L".%08x", h);
        swprintf(name, COUNT(name), L"Local\\rekodr.live%s", home);
    }
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE, 0, sizeof(LiveShared), shared ? name : 0);
    void *view = map ? MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LiveShared)) : 0;
    if (!view) {
        log_line("live picture: couldn't share it (%lu)", GetLastError());
        return false;
    }
    g_live = (LiveShared *)view; // a new mapping is all zeros
    return true;
}

// The buffer the reader isn't on, for the next picture; live_publish makes it the newest.
static u32 *live_next(LONG *next)
{
    *next = 1 - g_live->cur;
    return g_live->px[*next];
}

static void live_publish(LONG next, i32 w, i32 h)
{
    g_live->w[next] = w, g_live->h[next] = h;
    MemoryBarrier();
    InterlockedExchange(&g_live->cur, next);
    InterlockedIncrement64(&g_live->seq);
    InterlockedExchange64(&g_live->put_us, (LONG64)now_us());
}

// The recorder's side. A frame on the GPU is copied into a texture with smaller levels, the largest level that fits
// LP_W x LP_H read back through two staging textures in turn (each read a picture late, so it never waits on the
// GPU). A frame in memory is scaled to fit LP_FIT_W x LP_FIT_H.
static struct {
    u64              last;   // when the last picture was taken
    bool             failed; // this capture's frames can't be copied; tried again the next time the Timeline asks
    ID3D11Device    *device; // the textures' device
    ID3D11Texture2D *mip;    // the frame and its smaller levels; none when the frame fits as it is
    ID3D11ShaderResourceView *mip_srv;
    ID3D11Texture2D *stage[2];
    bool             staged[2];
    i32              w, h, level, at; // the frame's size, the level read, the staging texture copied to last
    SwsContext      *sws;
} g_lp;

static void live_gpu_free()
{
    if (g_lp.mip_srv) g_lp.mip_srv->Release();
    if (g_lp.mip) g_lp.mip->Release();
    for (ID3D11Texture2D *&t : g_lp.stage)
        if (t) t->Release(), t = 0;
    g_lp.mip_srv = 0, g_lp.mip = 0, g_lp.device = 0;
    g_lp.staged[0] = g_lp.staged[1] = false;
}

static bool live_put_gpu(AVFrame *f)
{
    AVHWFramesContext *fc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    if (fc->format != AV_PIX_FMT_D3D11 || fc->sw_format != AV_PIX_FMT_BGRA) return false;
    AVD3D11VADeviceContext *hw = (AVD3D11VADeviceContext *)fc->device_ctx->hwctx;
    ID3D11Texture2D *src = (ID3D11Texture2D *)f->data[0];
    UINT slice = (UINT)(intptr_t)f->data[1];
    if (hw->device != g_lp.device || f->width != g_lp.w || f->height != g_lp.h) {
        live_gpu_free();
        D3D11_TEXTURE2D_DESC sd;
        src->GetDesc(&sd);
        if (sd.Format != DXGI_FORMAT_B8G8R8A8_UNORM && sd.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS) return false;
        i32 level = 0;
        while ((f->width >> level) > LP_W || (f->height >> level) > LP_H) level++;
        HRESULT hr = S_OK;
        if (level) {
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = (UINT)f->width, d.Height = (UINT)f->height;
            d.MipLevels = (UINT)level + 1, d.ArraySize = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            hr = hw->device->CreateTexture2D(&d, 0, &g_lp.mip);
            if (SUCCEEDED(hr)) hr = hw->device->CreateShaderResourceView(g_lp.mip, 0, &g_lp.mip_srv);
        }
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = (UINT)(f->width >> level), d.Height = (UINT)(f->height >> level);
        d.MipLevels = 1, d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (ID3D11Texture2D *&t : g_lp.stage)
            if (SUCCEEDED(hr)) hr = hw->device->CreateTexture2D(&d, 0, &t);
        if (FAILED(hr)) {
            live_gpu_free();
            return false;
        }
        g_lp.device = hw->device;
        g_lp.w = f->width, g_lp.h = f->height, g_lp.level = level;
    }
    i32 lw = g_lp.w >> g_lp.level, lh = g_lp.h >> g_lp.level, k = g_lp.at = 1 - g_lp.at;
    ID3D11DeviceContext *ctx = hw->device_context;
    D3D11_BOX box = {0, 0, 0, (UINT)f->width, (UINT)f->height, 1};
    hw->lock(hw->lock_ctx);
    if (g_lp.level) {
        ctx->CopySubresourceRegion(g_lp.mip, 0, 0, 0, 0, src, slice, &box);
        ctx->GenerateMips(g_lp.mip_srv);
        ctx->CopySubresourceRegion(g_lp.stage[k], 0, 0, 0, 0, g_lp.mip, (UINT)g_lp.level, 0);
    } else {
        ctx->CopySubresourceRegion(g_lp.stage[k], 0, 0, 0, 0, src, slice, &box);
    }
    g_lp.staged[k] = true;
    D3D11_MAPPED_SUBRESOURCE m;
    if (g_lp.staged[1 - k] &&
        SUCCEEDED(ctx->Map(g_lp.stage[1 - k], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
        LONG next;
        u32 *dst = live_next(&next);
        for (i32 y = 0; y < lh; y++)
            memcpy(dst + (size_t)y * lw, (u8 *)m.pData + (size_t)y * m.RowPitch, (size_t)lw * 4);
        ctx->Unmap(g_lp.stage[1 - k], 0);
        g_lp.staged[1 - k] = false;
        live_publish(next, lw, lh);
    }
    hw->unlock(hw->lock_ctx);
    return true;
}

static bool live_put_cpu(AVFrame *f)
{
    i32 w = f->width, h = f->height;
    if (w <= 0 || h <= 0) return false;
    i32 dw = LP_FIT_W, dh = (i32)((i64)h * dw / w);
    if (dh > LP_FIT_H) dh = LP_FIT_H, dw = (i32)((i64)w * dh / h);
    dw &= ~1, dh &= ~1;
    if (dw < 2 || dh < 2) return false;
    g_lp.sws = sws_getCachedContext(g_lp.sws, w, h, (AVPixelFormat)f->format, dw, dh, AV_PIX_FMT_BGRA,
                                    SWS_FAST_BILINEAR, 0, 0, 0);
    if (!g_lp.sws) return false;
    LONG next;
    u8 *dst[4] = {(u8 *)live_next(&next)};
    int stride[4] = {dw * 4};
    sws_scale(g_lp.sws, f->data, f->linesize, 0, h, dst, stride);
    live_publish(next, dw, dh);
    return true;
}

// A captured frame, from the capture's thread: copied while the Timeline asks, at most once every LP_EVERY_MS.
static void livepic_put(AVFrame *f)
{
    if (!g_live && !live_attach(true)) return;
    u64 now = GetTickCount64();
    if (now - (u64)g_live->want_tick > 1500) {
        if (g_lp.device) live_gpu_free();
        g_lp.failed = false;
        return;
    }
    if (g_lp.failed || now - g_lp.last < LP_EVERY_MS) return;
    g_lp.last = now;
    if (f->hw_frames_ctx ? live_put_gpu(f) : live_put_cpu(f)) return;
    g_lp.failed = true;
    log_line("live picture: this capture's frames can't be copied");
}
