// The GPU's picture work outside the encoders: the D3D11 video processor scaling and converting frames (the
// recorder's NV12 for AMF, Play's BGRA), the scrub worker's shrink of decoded frames, and the GPU encoder's load.

// ---------------------------------------------------------------------------------------------------------------
// The GPU's encoder load (NVML's, NVIDIA only): the percent of the last sample period the encoder was busy, all of
// its sessions together. -1 when it can't be read.

typedef int (*NvmlInit)();
typedef int (*NvmlHandle)(unsigned, void **);
typedef int (*NvmlEncUtil)(void *, unsigned *, unsigned *);

static i32 gpu_encoder_load()
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static NvmlEncUtil util;
    static void *dev;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID, PVOID *) -> BOOL {
        HMODULE m = LoadLibraryExW(L"nvml.dll", 0, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return TRUE;
        NvmlInit init = (NvmlInit)(void *)GetProcAddress(m, "nvmlInit_v2");
        NvmlHandle handle = (NvmlHandle)(void *)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
        NvmlEncUtil u = (NvmlEncUtil)(void *)GetProcAddress(m, "nvmlDeviceGetEncoderUtilization");
        if (init && handle && u && init() == 0 && handle(0, &dev) == 0) util = u;
        return TRUE;
    }, 0, 0);
    unsigned pct = 0, period = 0;
    return util && util(dev, &pct, &period) == 0 ? (i32)pct : -1;
}

// ---------------------------------------------------------------------------------------------------------------
// The GPU scaler: the D3D11 video processor, from a BGRA or NV12 (or P010) texture into an NV12 texture of the
// encoder's pool, converting the colours to BT.709 limited range on the way. A YUV picture goes to RGB at its own size
// first (`pre`): converting YUV straight to YUV of another matrix gets the brightness wrong on NVIDIA's.

struct PvView {
    void *tex;
    UINT  slice;
    void *view;
};

struct PvScaler {
    AVD3D11VADeviceContext         *hw;
    ID3D11VideoDevice              *vdev;
    ID3D11VideoContext1            *vctx;
    ID3D11VideoProcessorEnumerator *en, *pre_en;
    ID3D11VideoProcessor           *vp, *pre_vp;
    ID3D11Texture2D                *mid;     // pre's RGB picture
    ID3D11VideoProcessorOutputView *mid_out;
    ID3D11VideoProcessorInputView  *mid_in;
    i32                             in_w, in_h, out_w, out_h;
    DXGI_FORMAT                     in_fmt;
    PvView                          ins[32], outs[32];
    i32                             in_n, out_n;
    ID3D11Texture2D                *copy;  // a texture of our own the input is copied into, when the input's own
    bool                            copying; // can't be the video processor's input
};

static void pv_views_free(PvView *v, i32 *n, bool out)
{
    for (i32 i = 0; i < *n; i++) {
        if (out) ((ID3D11VideoProcessorOutputView *)v[i].view)->Release();
        else ((ID3D11VideoProcessorInputView *)v[i].view)->Release();
    }
    *n = 0;
}

static void pv_scaler_free(PvScaler *s)
{
    pv_views_free(s->ins, &s->in_n, false);
    pv_views_free(s->outs, &s->out_n, true);
    if (s->copy) s->copy->Release();
    if (s->mid_in) s->mid_in->Release();
    if (s->mid_out) s->mid_out->Release();
    if (s->mid) s->mid->Release();
    if (s->pre_vp) s->pre_vp->Release();
    if (s->pre_en) s->pre_en->Release();
    if (s->vp) s->vp->Release();
    if (s->en) s->en->Release();
    if (s->vctx) s->vctx->Release();
    if (s->vdev) s->vdev->Release();
    *s = {};
}

// A video processor from in_w x in_h `in_fmt` (colours `in_cs`) to out_w x out_h `out_fmt` (`out_cs`).
static bool pv_vp_make(PvScaler *s, i32 in_w, i32 in_h, DXGI_FORMAT in_fmt, DXGI_COLOR_SPACE_TYPE in_cs, i32 out_w,
                       i32 out_h, DXGI_FORMAT out_fmt, DXGI_COLOR_SPACE_TYPE out_cs,
                       ID3D11VideoProcessorEnumerator **en, ID3D11VideoProcessor **vp)
{
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC d = {};
    d.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    d.InputWidth = (UINT)in_w, d.InputHeight = (UINT)in_h;
    d.OutputWidth = (UINT)out_w, d.OutputHeight = (UINT)out_h;
    d.InputFrameRate = {60, 1}, d.OutputFrameRate = {60, 1};
    d.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    UINT in_ok = 0, out_ok = 0;
    if (FAILED(s->vdev->CreateVideoProcessorEnumerator(&d, en)) ||
        FAILED((*en)->CheckVideoProcessorFormat(in_fmt, &in_ok)) ||
        !(in_ok & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ||
        FAILED((*en)->CheckVideoProcessorFormat(out_fmt, &out_ok)) ||
        !(out_ok & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) || FAILED(s->vdev->CreateVideoProcessor(*en, 0, vp)))
        return false;
    s->hw->lock(s->hw->lock_ctx);
    s->vctx->VideoProcessorSetStreamColorSpace1(*vp, 0, in_cs);
    s->vctx->VideoProcessorSetOutputColorSpace1(*vp, out_cs);
    s->vctx->VideoProcessorSetStreamAutoProcessingMode(*vp, 0, FALSE);
    RECT src = {0, 0, in_w, in_h}, dst = {0, 0, out_w, out_h};
    s->vctx->VideoProcessorSetStreamSourceRect(*vp, 0, TRUE, &src);
    s->vctx->VideoProcessorSetStreamDestRect(*vp, 0, TRUE, &dst);
    s->vctx->VideoProcessorSetOutputTargetRect(*vp, TRUE, &dst);
    s->hw->unlock(s->hw->lock_ctx);
    return true;
}

// The scaler for in_w x in_h textures of `fmt` (colours as `cs` says) into out_w x out_h NV12. False if the GPU
// can't.
static bool pv_scaler_open(PvScaler *s, AVD3D11VADeviceContext *hw, i32 in_w, i32 in_h, DXGI_FORMAT fmt,
                           DXGI_COLOR_SPACE_TYPE cs, i32 out_w, i32 out_h)
{
    *s = {};
    s->hw = hw;
    s->in_w = in_w, s->in_h = in_h, s->out_w = out_w, s->out_h = out_h, s->in_fmt = fmt;
    if (FAILED(hw->device->QueryInterface(IID_PPV_ARGS(&s->vdev))) ||
        FAILED(hw->device_context->QueryInterface(IID_PPV_ARGS(&s->vctx))))
        return pv_scaler_free(s), false;
    const DXGI_COLOR_SPACE_TYPE rgb = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (cs != rgb) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)in_w, td.Height = (UINT)in_h, td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM, td.SampleDesc.Count = 1, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {D3D11_VPOV_DIMENSION_TEXTURE2D};
        if (!pv_vp_make(s, in_w, in_h, fmt, cs, in_w, in_h, DXGI_FORMAT_B8G8R8A8_UNORM, rgb, &s->pre_en, &s->pre_vp) ||
            FAILED(hw->device->CreateTexture2D(&td, 0, &s->mid)) ||
            FAILED(s->vdev->CreateVideoProcessorOutputView(s->mid, s->pre_en, &od, &s->mid_out)))
            return pv_scaler_free(s), false;
    }
    if (!pv_vp_make(s, in_w, in_h, s->mid ? DXGI_FORMAT_B8G8R8A8_UNORM : fmt, rgb, out_w, out_h, DXGI_FORMAT_NV12,
                    DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, &s->en, &s->vp))
        return pv_scaler_free(s), false;
    if (s->mid) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id = {};
        id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(s->vdev->CreateVideoProcessorInputView(s->mid, s->en, &id, &s->mid_in)))
            return pv_scaler_free(s), false;
    }
    return true;
}

// An input view of (tex, slice), made once. 0 if the texture can't be one.
static ID3D11VideoProcessorInputView *pv_in_view(PvScaler *s, ID3D11Texture2D *tex, UINT slice)
{
    for (i32 i = 0; i < s->in_n; i++)
        if (s->ins[i].tex == tex && s->ins[i].slice == slice)
            return (ID3D11VideoProcessorInputView *)s->ins[i].view;
    if (s->in_n == COUNT(s->ins)) pv_views_free(s->ins, &s->in_n, false); // a new pool: the old textures are gone
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d = {};
    d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    d.Texture2D.ArraySlice = slice;
    ID3D11VideoProcessorInputView *v = 0;
    if (FAILED(s->vdev->CreateVideoProcessorInputView(tex, s->pre_en ? s->pre_en : s->en, &d, &v))) return 0;
    s->ins[s->in_n++] = {tex, slice, v};
    return v;
}

static ID3D11VideoProcessorOutputView *pv_out_view(PvScaler *s, ID3D11Texture2D *tex, UINT slice)
{
    for (i32 i = 0; i < s->out_n; i++)
        if (s->outs[i].tex == tex && s->outs[i].slice == slice)
            return (ID3D11VideoProcessorOutputView *)s->outs[i].view;
    if (s->out_n == COUNT(s->outs)) pv_views_free(s->outs, &s->out_n, true);
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC d = {};
    if (td.ArraySize > 1) {
        d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.FirstArraySlice = slice;
        d.Texture2DArray.ArraySize = 1;
    } else {
        d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    }
    ID3D11VideoProcessorOutputView *v = 0;
    if (FAILED(s->vdev->CreateVideoProcessorOutputView(tex, s->en, &d, &v))) return 0;
    s->outs[s->out_n++] = {tex, slice, v};
    return v;
}

// `in` (a D3D11 frame) scaled into `out` (a frame of the encoder's NV12 pool). An input texture the video processor
// can't read from (one a capture made without the binds it wants) is copied into one of our own first, from then on.
static bool pv_scale(PvScaler *s, const AVFrame *in, AVFrame *out)
{
    ID3D11Texture2D *tex = (ID3D11Texture2D *)in->data[0];
    UINT slice = (UINT)(intptr_t)in->data[1];
    AVD3D11VADeviceContext *hw = s->hw;
    hw->lock(hw->lock_ctx);
    ID3D11VideoProcessorInputView *iv = s->copying ? 0 : pv_in_view(s, tex, slice);
    if (!iv && !s->copying) {
        D3D11_TEXTURE2D_DESC td;
        tex->GetDesc(&td);
        td.Width = (UINT)s->in_w, td.Height = (UINT)s->in_h;
        td.MipLevels = td.ArraySize = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.CPUAccessFlags = td.MiscFlags = 0;
        s->copying = SUCCEEDED(hw->device->CreateTexture2D(&td, 0, &s->copy));
        if (s->copying) log_line("preview: the frames are copied before scaling (the video processor can't read them)");
    }
    if (s->copying) {
        D3D11_BOX box = {0, 0, 0, (UINT)s->in_w, (UINT)s->in_h, 1};
        hw->device_context->CopySubresourceRegion(s->copy, 0, 0, 0, 0, tex, slice, &box);
        iv = pv_in_view(s, s->copy, 0);
    }
    ID3D11VideoProcessorOutputView *ov =
        iv ? pv_out_view(s, (ID3D11Texture2D *)out->data[0], (UINT)(intptr_t)out->data[1]) : 0;
    bool ok = false;
    if (ov) {
        D3D11_VIDEO_PROCESSOR_STREAM st = {};
        st.Enable = TRUE;
        st.pInputSurface = iv;
        ok = !s->pre_vp || SUCCEEDED(s->vctx->VideoProcessorBlt(s->pre_vp, s->mid_out, 0, 1, &st));
        if (s->pre_vp) st.pInputSurface = s->mid_in;
        ok = ok && SUCCEEDED(s->vctx->VideoProcessorBlt(s->vp, ov, 0, 1, &st));
    }
    hw->unlock(hw->lock_ctx);
    return ok;
}

// The video processor's colour space for frames like `f`, textures of `fmt`.
static DXGI_COLOR_SPACE_TYPE pv_in_colours(const AVFrame *f, DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM)
        return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool hd, full;
    media_yuv_colours(f, &hd, &full);
    if (hd) return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
}

// ---------------------------------------------------------------------------------------------------------------
// The scrub worker's shrink (media.cpp): a decoded D3D11 frame scaled and turned to BGRA by the video processor, and
// only that small picture copied down, where copying the whole frame down and scaling it on the CPU takes far longer.

struct PvShrink {
    PvScaler                        s; // its vp, from the frames to BGRA at out_w x out_h, and the input views
    ID3D11Texture2D                *out, *staging;
    ID3D11VideoProcessorOutputView *out_view;
    ID3D11Query                    *done; // passed once the GPU has the small picture
    DXGI_COLOR_SPACE_TYPE           cs;
};

static PvShrink *pv_shrink_new() { return (PvShrink *)calloc(1, sizeof(PvShrink)); }

static void pv_shrink_free(PvShrink *k)
{
    if (!k) return;
    if (k->out_view) k->out_view->Release();
    if (k->done) k->done->Release();
    if (k->staging) k->staging->Release();
    if (k->out) k->out->Release();
    pv_scaler_free(&k->s);
    *k = {};
}

// `in`, a D3D11 frame, as w x h BGRA pixels in `bgra`. False if the GPU can't: the caller copies it down instead.
// *wait_ms gets the time spent waiting for the GPU to finish its work up to the picture (the frames decoded before
// it, which the GPU may still be decoding); the rest is the copy.
static bool pv_shrink(PvShrink *k, const AVFrame *in, i32 w, i32 h, u8 *bgra, f32 *wait_ms)
{
    AVHWFramesContext *fc = in->hw_frames_ctx ? (AVHWFramesContext *)in->hw_frames_ctx->data : 0;
    if (!fc) return false;
    AVD3D11VADeviceContext *hw = (AVD3D11VADeviceContext *)fc->device_ctx->hwctx;
    DXGI_FORMAT fmt = fc->sw_format == AV_PIX_FMT_NV12 ? DXGI_FORMAT_NV12 : fc->sw_format == AV_PIX_FMT_P010 ?
                                                                                DXGI_FORMAT_P010 : DXGI_FORMAT_UNKNOWN;
    if (fmt == DXGI_FORMAT_UNKNOWN) return false;
    DXGI_COLOR_SPACE_TYPE cs = pv_in_colours(in, fmt);
    if (k->s.hw != hw || k->s.in_w != in->width || k->s.in_h != in->height || k->s.in_fmt != fmt ||
        k->s.out_w != w || k->s.out_h != h || k->cs != cs) {
        pv_shrink_free(k);
        k->cs = cs;
        k->s.hw = hw;
        k->s.in_w = in->width, k->s.in_h = in->height, k->s.out_w = w, k->s.out_h = h, k->s.in_fmt = fmt;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)w, td.Height = (UINT)h, td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM, td.SampleDesc.Count = 1, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {D3D11_VPOV_DIMENSION_TEXTURE2D};
        D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT};
        if (FAILED(hw->device->QueryInterface(IID_PPV_ARGS(&k->s.vdev))) ||
            FAILED(hw->device_context->QueryInterface(IID_PPV_ARGS(&k->s.vctx))) ||
            !pv_vp_make(&k->s, in->width, in->height, fmt, cs, w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                        DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, &k->s.en, &k->s.vp) ||
            FAILED(hw->device->CreateTexture2D(&td, 0, &k->out)) ||
            FAILED(hw->device->CreateTexture2D(&sd, 0, &k->staging)) ||
            FAILED(hw->device->CreateQuery(&qd, &k->done)) ||
            FAILED(k->s.vdev->CreateVideoProcessorOutputView(k->out, k->s.en, &od, &k->out_view))) {
            pv_shrink_free(k);
            return false;
        }
    }
    hw->lock(hw->lock_ctx);
    ID3D11VideoProcessorInputView *iv = pv_in_view(&k->s, (ID3D11Texture2D *)in->data[0], (UINT)(intptr_t)in->data[1]);
    D3D11_VIDEO_PROCESSOR_STREAM st = {};
    st.Enable = TRUE;
    st.pInputSurface = iv;
    D3D11_MAPPED_SUBRESOURCE m = {};
    bool ok = iv && SUCCEEDED(k->s.vctx->VideoProcessorBlt(k->s.vp, k->out_view, 0, 1, &st));
    if (ok) {
        hw->device_context->CopyResource(k->staging, k->out);
        hw->device_context->End(k->done);
        hw->device_context->Flush();
    }
    hw->unlock(hw->lock_ctx);
    // The device is let go while the GPU works, so other decoders on it go on
    f64 w0 = scrub_ms();
    for (bool passed = !ok; !passed;) {
        hw->lock(hw->lock_ctx);
        HRESULT r = hw->device_context->GetData(k->done, 0, 0, 0);
        hw->unlock(hw->lock_ctx);
        passed = r != S_FALSE;
        if (!passed) Sleep(0);
    }
    if (wait_ms) *wait_ms += (f32)(scrub_ms() - w0);
    hw->lock(hw->lock_ctx);
    ok = ok && SUCCEEDED(hw->device_context->Map(k->staging, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        for (i32 y = 0; y < h; y++)
            memcpy(bgra + (size_t)y * w * 4, (u8 *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
        hw->device_context->Unmap(k->staging, 0);
    }
    hw->unlock(hw->lock_ctx);
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// The buffer's p_NNNNN.mkv files (scrub copies some runs have beside their segments) go with their masters.

// The p_ file of segment `num` of `run_dir`, gone with its master.
static void pv_delete(const Path &run_dir, i32 num)
{
    wchar_t name[32];
    swprintf(name, COUNT(name), L"p_%05d.mkv", num);
    DeleteFileW(path_join(run_dir, name).s);
}
