// Preview copies: light copies of the footage for the Timeline and the editor to scrub through. H.264, 8-bit 4:2:0,
// 540 lines (the width to the aspect, even), BT.709 at limited range and tagged so, no B-frames, a keyframe every
// 0.1 s, video only, at the master's frame rate up to 60, with the master's timestamps frame for frame. The masters
// stay as they are; saving, exporting and sharing use them.
// - The buffer: the capture (recorder.cpp) writes one beside each 2 s segment, <run>\p_NNNNN.mkv for v_NNNNN.mkv,
//   as p_NNNNN.mkv.part until its master's segment ends, then renamed. The pruner and erase delete it with its
//   master.
// - A saved clip or session, or any video the library opens: <local>\thumbs\c-<lib_file_key>.preview.mp4, built
//   by a worker after a save, or when first asked for (preview_clip). It has the file's audio streams as they are
//   (the editor's player plays it with its sound).
// Frames that are D3D11 textures are scaled and converted on the GPU (the D3D11 video processor) and go to the GPU's
// encoder (NVENC or AMF) as textures; frames in memory go through swscale, to the GPU's encoder or libx264. A file's
// GPU frames that neither GPU encoder takes (an Intel GPU's) are copied into memory for libx264.

#define PREVIEW_H       540
#define PREVIEW_MAX_FPS 60
#define PREVIEW_GOP_HZ  10 // keyframes a second

static i64 qpc_100ns(); // audio.cpp
static void ui_wake(i32 frames); // ui.cpp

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
// The encoder, and the scaling into it.

enum PvFamily : u8 { PV_NVENC, PV_AMF, PV_X264 };

struct PvEnc {
    AVCodecContext *enc;
    AVBufferRef    *pool;   // the NV12 textures the scaler writes, on the frames' device
    PvScaler        scaler;
    SwsContext     *sws;
    i32             sws_w, sws_h, sws_fmt;
    AVFrame        *tmp;
    i32             w, h;   // the preview's size
    bool            gpu;    // D3D11 frames in
};

// The preview's size for a w x h picture.
static void pv_size(i32 w, i32 h, i32 *ow, i32 *oh)
{
    *oh = h < PREVIEW_H ? h & ~1 : PREVIEW_H;
    *ow = (i32)((i64)w * *oh / h + 1) & ~1;
}

static void pv_enc_free(PvEnc *p)
{
    avcodec_free_context(&p->enc);
    av_buffer_unref(&p->pool);
    pv_scaler_free(&p->scaler);
    sws_freeContext(p->sws);
    av_frame_free(&p->tmp);
    *p = {};
}

// The encoder for frames like `like`, with time base `tb` and frame rate `rate`. GPU frames need NVENC or AMF;
// frames in memory go to the family asked for, or libx264 when it can't open.
static bool pv_enc_open(PvEnc *p, PvFamily fam, const AVFrame *like, AVRational tb, AVRational rate, char *why,
                        i32 why_cap)
{
    *p = {};
    p->gpu = like->format == AV_PIX_FMT_D3D11;
    pv_size(like->width, like->height, &p->w, &p->h);
    if (p->w < 16 || p->h < 16) return snprintf(why, why_cap, "the picture is too small"), false;
    if (p->gpu && fam == PV_X264) return snprintf(why, why_cap, "no GPU encoder for GPU frames"), false;
    if (p->gpu) {
        AVHWFramesContext *src = (AVHWFramesContext *)like->hw_frames_ctx->data;
        AVD3D11VADeviceContext *hw = (AVD3D11VADeviceContext *)src->device_ctx->hwctx;
        D3D11_TEXTURE2D_DESC td;
        ((ID3D11Texture2D *)like->data[0])->GetDesc(&td);
        if (!pv_scaler_open(&p->scaler, hw, like->width, like->height, td.Format, pv_in_colours(like, td.Format), p->w,
                            p->h))
            return snprintf(why, why_cap, "the GPU's video processor can't scale these frames"), pv_enc_free(p), false;
        p->pool = av_hwframe_ctx_alloc(src->device_ref);
        if (!p->pool) return snprintf(why, why_cap, "out of memory"), pv_enc_free(p), false;
        AVHWFramesContext *fc = (AVHWFramesContext *)p->pool->data;
        fc->format = AV_PIX_FMT_D3D11;
        fc->sw_format = AV_PIX_FMT_NV12;
        fc->width = p->w, fc->height = p->h;
        ((AVD3D11VAFramesContext *)fc->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
        if (av_hwframe_ctx_init(p->pool) < 0)
            return snprintf(why, why_cap, "the GPU textures"), pv_enc_free(p), false;
    }
    for (i32 tries = 0; tries < 2; tries++) {
        PvFamily f = tries ? PV_X264 : fam;
        if (tries && (p->gpu || fam == PV_X264)) break;
        const char *name = f == PV_NVENC ? "h264_nvenc" : f == PV_AMF ? "h264_amf" : "libx264";
        const AVCodec *codec = test_gpu_encoder_missing(name) ? 0 : avcodec_find_encoder_by_name(name);
        if (!codec) {
            snprintf(why, why_cap, "no %s", name);
            continue;
        }
        AVCodecContext *e = p->enc = avcodec_alloc_context3(codec);
        if (!e) break;
        e->width = p->w, e->height = p->h;
        e->pix_fmt = p->gpu ? AV_PIX_FMT_D3D11 : AV_PIX_FMT_YUV420P;
        if (p->pool) e->hw_frames_ctx = av_buffer_ref(p->pool);
        e->time_base = tb;
        e->framerate = rate;
        e->sample_aspect_ratio = AVRational{1, 1};
        e->color_range = AVCOL_RANGE_MPEG;
        e->colorspace = AVCOL_SPC_BT709;
        e->color_primaries = AVCOL_PRI_BT709;
        e->color_trc = AVCOL_TRC_BT709;
        i32 gop = (i32)(av_q2d(rate) / PREVIEW_GOP_HZ + 0.5);
        e->gop_size = gop > 1 ? gop : 1;
        e->max_b_frames = 0;
        e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        AVDictionary *d = 0;
        if (f == PV_NVENC) {
            av_dict_set(&d, "preset", "p1", 0);
            av_dict_set(&d, "tune", "ll", 0);
            av_dict_set(&d, "rc", "vbr", 0);
            av_dict_set(&d, "cq", "30", 0);
            av_dict_set(&d, "forced-idr", "1", 0);
            av_dict_set(&d, "delay", "0", 0);
            e->bit_rate = 0;
            e->rc_max_rate = 4000000, e->rc_buffer_size = 4000000;
        } else if (f == PV_AMF) {
            av_dict_set(&d, "usage", "lowlatency", 0);
            av_dict_set(&d, "quality", "speed", 0);
            av_dict_set(&d, "rc", "cqp", 0);
            av_dict_set(&d, "qp_i", "28", 0);
            av_dict_set(&d, "qp_p", "30", 0);
        } else {
            av_dict_set(&d, "preset", "ultrafast", 0);
            av_dict_set(&d, "tune", "zerolatency", 0);
            av_dict_set(&d, "crf", "28", 0);
            av_dict_set(&d, "forced-idr", "1", 0);
        }
        int err = avcodec_open2(e, codec, &d);
        av_dict_free(&d);
        if (err >= 0) return true;
        char b[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(err, b, sizeof b);
        snprintf(why, why_cap, "%s: %s", name, b);
        avcodec_free_context(&p->enc);
    }
    pv_enc_free(p);
    return false;
}

// Frame `f` scaled into the encoder at `pts`, a keyframe with `key`.
static bool pv_enc_send(PvEnc *p, const AVFrame *f, i64 pts, bool key)
{
    if (!p->tmp && !(p->tmp = av_frame_alloc())) return false;
    AVFrame *o = p->tmp;
    bool ok;
    if (p->gpu) {
        ok = f->format == AV_PIX_FMT_D3D11 && av_hwframe_get_buffer(p->pool, o, 0) >= 0 && pv_scale(&p->scaler, f, o);
    } else {
        if (!p->sws || p->sws_w != f->width || p->sws_h != f->height || p->sws_fmt != f->format) {
            sws_freeContext(p->sws);
            p->sws = sws_getContext(f->width, f->height, (AVPixelFormat)f->format, p->w, p->h, AV_PIX_FMT_YUV420P,
                                    SWS_BILINEAR, 0, 0, 0);
            if (!p->sws) return false;
            p->sws_w = f->width, p->sws_h = f->height, p->sws_fmt = f->format;
            bool hd, full;
            media_yuv_colours(f, &hd, &full);
            sws_setColorspaceDetails(p->sws, sws_getCoefficients(hd ? SWS_CS_ITU709 : SWS_CS_ITU601), full,
                                     sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16);
        }
        o->format = AV_PIX_FMT_YUV420P, o->width = p->w, o->height = p->h;
        ok = av_frame_get_buffer(o, 0) >= 0 &&
             sws_scale(p->sws, f->data, f->linesize, 0, f->height, o->data, o->linesize) == p->h;
    }
    if (ok) {
        o->pts = pts;
        o->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        o->color_range = AVCOL_RANGE_MPEG, o->colorspace = AVCOL_SPC_BT709;
        o->color_primaries = AVCOL_PRI_BT709, o->color_trc = AVCOL_TRC_BT709;
        ok = avcodec_send_frame(p->enc, o) >= 0;
    }
    av_frame_unref(o);
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// A file being written as <name>.part, renamed to <name> once it's complete: the preview's video as stream 0, and
// with `in`, its audio streams copied as they are, in order, their titles and flags kept.

struct PvFile {
    AVFormatContext *oc;
    AVStream        *st;
    Path             final_path, part;
    i32              audio[64]; // an input stream's stream here, -1 for none
};

static bool pv_file_open(PvFile *f, const Path &final_path, const char *format, const AVCodecContext *enc,
                         const AVFormatContext *in = 0)
{
    *f = {};
    f->final_path = final_path;
    for (i32 &a : f->audio) a = -1;
    swprintf(f->part.s, MAX_PATH, L"%s.part", final_path.s);
    char u8[MAX_PATH * 3];
    wide_to_utf8(f->part.s, u8, sizeof u8);
    if (avformat_alloc_output_context2(&f->oc, 0, format, u8) < 0) return false;
    f->st = avformat_new_stream(f->oc, 0);
    bool ok = f->st && avcodec_parameters_from_context(f->st->codecpar, enc) >= 0;
    if (ok) f->st->time_base = enc->time_base;
    for (u32 i = 0; ok && in && i < in->nb_streams && i < COUNT(f->audio); i++) {
        const AVStream *is = in->streams[i];
        if (is->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        AVStream *os = avformat_new_stream(f->oc, 0);
        ok = os && avcodec_parameters_copy(os->codecpar, is->codecpar) >= 0;
        if (!ok) break;
        os->codecpar->codec_tag = 0;
        os->time_base = is->time_base;
        os->disposition = is->disposition;
        av_dict_copy(&os->metadata, is->metadata, 0);
        // An MP4 keeps a track's name as its handler's, as the saves write it
        if (const AVDictionaryEntry *t = av_dict_get(is->metadata, "title", 0, 0))
            av_dict_set(&os->metadata, "handler_name", t->value, 0);
        f->audio[i] = os->index;
    }
    if (ok) ok = avio_open(&f->oc->pb, u8, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(f->oc, 0) >= 0;
    if (!ok) {
        if (f->oc && f->oc->pb) avio_closep(&f->oc->pb);
        avformat_free_context(f->oc);
        f->oc = 0;
        DeleteFileW(f->part.s);
    }
    return ok;
}

// A packet of time base `tb` into stream `to`
static bool pv_file_write(PvFile *f, AVPacket *pkt, AVRational tb, i32 to = 0)
{
    av_packet_rescale_ts(pkt, tb, f->oc->streams[to]->time_base);
    pkt->stream_index = to;
    return av_interleaved_write_frame(f->oc, pkt) >= 0;
}

// Closes the file: renamed into place with `keep`, else deleted.
static bool pv_file_close(PvFile *f, bool keep)
{
    if (!f->oc) return false;
    bool ok = keep && av_write_trailer(f->oc) >= 0;
    avio_closep(&f->oc->pb);
    avformat_free_context(f->oc);
    f->oc = 0;
    ok = ok && replace_file(f->part.s, f->final_path.s);
    if (!ok) DeleteFileW(f->part.s);
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// The buffer's previews, written by the capture thread beside its segments.

struct PvCapture {
    PvEnc  enc;
    PvFile file;
    Path   run_dir;
    i32    fps, step;   // the master's frame rate; every step-th slot is kept
    i64    seg_slots;   // slots per segment
    i64    file_seg;    // the segment the open file is, -1 none
    i64    last_seg;    // the newest segment a frame went in for
    bool   on, off;     // started; given up for this run
    i64    frames, failed;
    f64    ms;          // time spent putting frames, since the last report
    i64    ms_frames;
};

static void pv_cap_stop(PvCapture *p, const char *why)
{
    if (!p->off) log_line("preview: off for this run: %s", why);
    p->off = true;
    pv_file_close(&p->file, false);
    pv_enc_free(&p->enc);
}

static bool pv_cap_packets(PvCapture *p, bool flushing)
{
    AVPacket *pkt = av_packet_alloc();
    if (!pkt) return false;
    for (;;) {
        int e = avcodec_receive_packet(p->enc.enc, pkt);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) break;
        if (e < 0) {
            av_packet_free(&pkt);
            return false;
        }
        i64 seg = pkt->pts / p->seg_slots;
        if (seg != p->file_seg) {
            if (p->file.oc) pv_file_close(&p->file, true);
            wchar_t name[32];
            swprintf(name, COUNT(name), L"p_%05lld.mkv", seg);
            if (!pv_file_open(&p->file, path_join(p->run_dir, name), "matroska", p->enc.enc)) {
                av_packet_free(&pkt);
                return false;
            }
            p->file_seg = seg;
        }
        if (!pv_file_write(&p->file, pkt, p->enc.enc->time_base)) {
            av_packet_free(&pkt);
            return false;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    if (flushing) pv_file_close(&p->file, true);
    return true;
}

// The capture's frame `f` in slot `slot` (the master's pts, in 1/fps), its encoder's name `master` choosing ours.
// The master's segments are `seg_slots` slots long.
static void pv_cap_put(PvCapture *p, const Path &run_dir, i32 fps, i64 seg_slots, const char *master, const AVFrame *f,
                       i64 slot)
{
    if (p->off) return;
    i64 t0 = qpc_100ns();
    if (!p->on) {
        p->on = true;
        p->run_dir = run_dir;
        p->fps = fps;
        p->step = (fps + PREVIEW_MAX_FPS - 1) / PREVIEW_MAX_FPS;
        p->seg_slots = seg_slots;
        p->file_seg = p->last_seg = -1;
        if (strstr(master, "_qsv")) return pv_cap_stop(p, "Quick Sync's frames can't be scaled for it");
        PvFamily fam = strstr(master, "_nvenc") ? PV_NVENC : strstr(master, "_amf") ? PV_AMF : PV_X264;
        char why[160] = "";
        if (!pv_enc_open(&p->enc, fam, f, AVRational{1, fps}, AVRational{fps, p->step}, why, sizeof why))
            return pv_cap_stop(p, why);
        log_line("preview: %s, %dx%d at %d fps, a keyframe every %d frames", p->enc.enc->codec->name, p->enc.w,
                 p->enc.h, fps / p->step, p->enc.enc->gop_size);
    }
    i64 seg = slot / p->seg_slots;
    bool first = seg != p->last_seg; // the first frame of a segment: always kept, a keyframe
    if (!first && slot % p->step) return;
    if (!pv_enc_send(&p->enc, f, slot, first)) {
        if (++p->failed == 1) log_line("preview: a frame couldn't be encoded");
        if (p->failed > 30) pv_cap_stop(p, "frames keep failing");
        return;
    }
    p->last_seg = seg;
    p->frames++;
    if (!pv_cap_packets(p, false)) return pv_cap_stop(p, "writing its file failed");
    p->ms += (qpc_100ns() - t0) / 1e4;
    p->ms_frames++;
}

// The run ended: what the encoder holds, and the last file closed into place. Once; again does nothing.
static void pv_cap_end(PvCapture *p)
{
    if (p->on && !p->off && avcodec_send_frame(p->enc.enc, 0) >= 0) pv_cap_packets(p, true);
    pv_file_close(&p->file, false);
    pv_enc_free(&p->enc);
    p->off = true;
}

// The preview of segment `num` of `run_dir`, gone with its master.
static void pv_delete(const Path &run_dir, i32 num)
{
    wchar_t name[32];
    swprintf(name, COUNT(name), L"p_%05d.mkv", num);
    DeleteFileW(path_join(run_dir, name).s);
}

// ---------------------------------------------------------------------------------------------------------------
// Previews of whole files (saved clips and sessions, and any video the library opens), on a worker of their own,
// one at a time.

static volatile LONG g_pv_stop; // the app is closing: the build in hand gives up

// The preview of `src` into `dst`, at most `fps` frames a second. False if it couldn't be made.
static bool pv_build_file(const Path &src, const Path &dst, i32 max_fps = PREVIEW_MAX_FPS)
{
    char u8[MAX_PATH * 3], why[160] = "";
    wide_to_utf8(src.s, u8, sizeof u8);
    i64 t0 = qpc_100ns();
    AVFormatContext *in = 0;
    AVCodecContext *dec = 0;
    AVBufferRef *dev = 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc(), *mem = av_frame_alloc();
    PvEnc enc = {};
    PvFile out = {};
    bool ok = false, opened = false;
    bool to_memory = false; // GPU frames copied into memory first: no GPU encoder here takes them
    i64 frames = 0, next_keep = INT64_MIN, keep_gap = 0;
    i32 vs = -1;
    AVPacket *early[256]; // audio read before the first frame opened the file
    i32 early_n = 0;
    AVRational tb = {1, 1000};
    // Encodes what's decoded, the encoder made for the first frame
    auto take = [&](AVFrame *f) -> bool {
        i64 pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
        if (pts == AV_NOPTS_VALUE || pts < next_keep) return true;
        next_keep = pts + keep_gap;
        AVRational rate = in->streams[vs]->avg_frame_rate;
        if (rate.num <= 0 || rate.den <= 0) rate = {60, 1};
        if (av_q2d(rate) > max_fps) rate = {max_fps, 1};
        // GPU frames go to NVENC, else AMF; where neither opens (an Intel GPU, say) they're copied into memory for
        // libx264. Frames in memory go to NVENC, else libx264 (pv_enc_open).
        if (!opened && !pv_enc_open(&enc, PV_NVENC, f, tb, rate, why, sizeof why)) {
            if (f->format != AV_PIX_FMT_D3D11) return false;
            if (!pv_enc_open(&enc, PV_AMF, f, tb, rate, why, sizeof why)) {
                log_line("preview: no GPU encoder takes the decoded frames (%s): copying them to the CPU's", why);
                to_memory = true;
            }
        }
        if (to_memory) {
            av_frame_unref(mem);
            if (av_hwframe_transfer_data(mem, f, 0) < 0 || av_frame_copy_props(mem, f) < 0)
                return snprintf(why, sizeof why, "copying a frame from the GPU"), false;
            f = mem;
        }
        if (!opened) {
            if (to_memory && !pv_enc_open(&enc, PV_X264, f, tb, rate, why, sizeof why)) return false;
            if (!pv_file_open(&out, dst, "mp4", enc.enc, in)) return snprintf(why, sizeof why, "the file"), false;
            opened = true;
            for (i32 i = 0; i < early_n; i++) {
                AVPacket *a = early[i];
                bool w = pv_file_write(&out, a, in->streams[a->stream_index]->time_base, out.audio[a->stream_index]);
                av_packet_free(&early[i]);
                if (!w) return snprintf(why, sizeof why, "writing"), false;
            }
            early_n = 0;
        }
        if (!pv_enc_send(&enc, f, pts, false)) return snprintf(why, sizeof why, "encoding a frame"), false;
        frames++;
        for (;;) {
            int e = avcodec_receive_packet(enc.enc, pkt);
            if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
            if (e < 0 || !pv_file_write(&out, pkt, enc.enc->time_base))
                return snprintf(why, sizeof why, "writing"), false;
            av_packet_unref(pkt);
        }
    };
    auto drain = [&](bool last) -> bool {
        for (;;) {
            int e = avcodec_receive_frame(dec, fr);
            if (e == AVERROR(EAGAIN) || (e == AVERROR_EOF && !last)) return true;
            if (e == AVERROR_EOF) return true;
            if (e < 0) return snprintf(why, sizeof why, "decoding"), false;
            bool good = take(fr);
            av_frame_unref(fr);
            if (!good) return false;
        }
    };
    if (!pkt || !fr || !mem) goto done;
    if (avformat_open_input(&in, u8, 0, 0) < 0 || avformat_find_stream_info(in, 0) < 0) {
        snprintf(why, sizeof why, "it can't be read");
        goto done;
    }
    {
        const AVCodec *codec = 0;
        vs = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (vs < 0 || !codec) {
            snprintf(why, sizeof why, "it has no video");
            goto done;
        }
        tb = in->streams[vs]->time_base;
        keep_gap = av_rescale_q(1, AVRational{1, max_fps}, tb) * 9 / 10; // a frame's worth at max_fps, with slack
        if (gpu_device_new(&dev) < 0) dev = 0;
        codec = media_decoder(codec->id, dev);
        dec = avcodec_alloc_context3(codec);
        if (!dec || avcodec_parameters_to_context(dec, in->streams[vs]->codecpar) < 0) goto done;
        dec->pkt_timebase = tb;
        if (dev) {
            dec->hw_device_ctx = av_buffer_ref(dev);
            dec->get_format = media_hw_format;
        } else {
            dec->thread_count = 0;
        }
        if (avcodec_open2(dec, codec, 0) < 0) {
            snprintf(why, sizeof why, "no decoder for it");
            goto done;
        }
    }
    while (!g_pv_stop) {
        int e = av_read_frame(in, pkt);
        if (e < 0) break;
        bool mine = pkt->stream_index == vs;
        i32 si = pkt->stream_index;
        bool audio = !mine && si < COUNT(out.audio) && in->streams[si]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        if (audio && opened) {
            if (out.audio[si] >= 0 && !pv_file_write(&out, pkt, in->streams[si]->time_base, out.audio[si])) {
                snprintf(why, sizeof why, "writing");
                goto done;
            }
        } else if (audio && early_n < COUNT(early)) {
            early[early_n++] = av_packet_clone(pkt);
        }
        e = mine ? avcodec_send_packet(dec, pkt) : 0;
        av_packet_unref(pkt);
        if (e < 0 && e != AVERROR(EAGAIN)) continue; // a damaged packet is skipped
        if (mine && !drain(false)) goto done;
    }
    if (g_pv_stop) {
        snprintf(why, sizeof why, "the app is closing");
        goto done;
    }
    avcodec_send_packet(dec, 0);
    if (!drain(true)) goto done;
    if (!opened) {
        snprintf(why, sizeof why, "no frames");
        goto done;
    }
    avcodec_send_frame(enc.enc, 0);
    for (;;) {
        int e = avcodec_receive_packet(enc.enc, pkt);
        if (e < 0) break;
        if (!pv_file_write(&out, pkt, enc.enc->time_base)) goto done;
        av_packet_unref(pkt);
    }
    ok = true;
done:
    for (i32 i = 0; i < early_n; i++) av_packet_free(&early[i]);
    ok = pv_file_close(&out, ok) && ok;
    pv_enc_free(&enc);
    avcodec_free_context(&dec);
    av_buffer_unref(&dev);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    av_frame_free(&fr);
    av_frame_free(&mem);
    f64 secs = (qpc_100ns() - t0) / 1e7;
    if (ok) log_line("preview: built for %s, %lld frames in %.1f s", u8, frames, secs);
    else log_line("preview: couldn't build one for %s: %s", u8, why[0] ? why : "it failed");
    return ok;
}

// Event.a for EV_PREVIEW
enum { PREVIEW_BUILT = 1, PREVIEW_FAILED };

static struct {
    SRWLOCK lock;
    Path    src[32], dst[32];
    i32     count;
    bool    running;
} g_pv_queue;

// Whether previews are waiting to be built, or one is being built
static bool preview_queue_busy()
{
    AcquireSRWLockShared(&g_pv_queue.lock);
    bool busy = g_pv_queue.running;
    ReleaseSRWLockShared(&g_pv_queue.lock);
    return busy;
}

static DWORD WINAPI pv_queue_thread(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    media_init();
    for (;;) {
        AcquireSRWLockExclusive(&g_pv_queue.lock);
        if (!g_pv_queue.count || g_pv_stop) {
            g_pv_queue.running = false;
            ReleaseSRWLockExclusive(&g_pv_queue.lock);
            return 0;
        }
        Path src = g_pv_queue.src[0], dst = g_pv_queue.dst[0];
        ReleaseSRWLockExclusive(&g_pv_queue.lock);
        bool ok = pv_build_file(src, dst);
        AcquireSRWLockExclusive(&g_pv_queue.lock);
        g_pv_queue.count--;
        memmove(g_pv_queue.src, g_pv_queue.src + 1, g_pv_queue.count * sizeof(Path));
        memmove(g_pv_queue.dst, g_pv_queue.dst + 1, g_pv_queue.count * sizeof(Path));
        ReleaseSRWLockExclusive(&g_pv_queue.lock);
        Event e = {};
        e.kind = EV_PREVIEW;
        e.a = ok ? PREVIEW_BUILT : PREVIEW_FAILED;
        wide_to_utf8(src.s, e.text, sizeof e.text);
        event_post(e);
    }
}

static u64 lib_file_key(const char *path); // library.cpp

// Where the preview of `media` goes (lib_file_key's key: a file changed gets a new one). False if it can't be read.
static bool preview_clip_path(const Path &media, Path *out)
{
    char u8[MAX_PATH * 3];
    wide_to_utf8(media.s, u8, sizeof u8);
    u64 key = lib_file_key(u8);
    if (!key) return false;
    wchar_t name[64];
    swprintf(name, COUNT(name), L"c-%016llx.preview.mp4", key);
    *out = path_join(path_join(g_app.paths.local_dir, L"thumbs"), name);
    return true;
}

// The preview of the video file `media`: true with its path in *out when it's there. With `build` and none there,
// one is queued to be built (once), and EV_PREVIEW (text: the media's path, UTF-8) says when it's done. The main
// thread only.
static bool preview_clip(const Path &media, bool build, Path *out)
{
    Path p;
    if (!preview_clip_path(media, &p)) return false;
    if (GetFileAttributesW(p.s) != INVALID_FILE_ATTRIBUTES) {
        *out = p;
        return true;
    }
    if (!build) return false;
    static Path tried[64]; // failed or queued this session: asked again, nothing more is done
    static i32 tried_n;
    for (i32 i = 0; i < tried_n; i++)
        if (!wcscmp(tried[i].s, p.s)) return false;
    tried[tried_n++ % COUNT(tried)] = p;
    if (tried_n > COUNT(tried)) tried_n = COUNT(tried);
    CreateDirectoryW(path_join(g_app.paths.local_dir, L"thumbs").s, 0);
    AcquireSRWLockExclusive(&g_pv_queue.lock);
    bool start = false;
    if (g_pv_queue.count < COUNT(g_pv_queue.src)) {
        g_pv_queue.src[g_pv_queue.count] = media;
        g_pv_queue.dst[g_pv_queue.count++] = p;
        start = !g_pv_queue.running;
        g_pv_queue.running = g_pv_queue.running || start;
    }
    ReleaseSRWLockExclusive(&g_pv_queue.lock);
    if (start) {
        HANDLE th = thread_start(pv_queue_thread, 0);
        if (th) CloseHandle(th);
        else {
            AcquireSRWLockExclusive(&g_pv_queue.lock);
            g_pv_queue.running = false;
            ReleaseSRWLockExclusive(&g_pv_queue.lock);
        }
    }
    return false;
}

// A clip or session (`path`, UTF-8) was saved: its preview is built.
static void preview_after_save(const char *path)
{
    Path media = {}, out;
    utf8_to_wide(path, media.s, MAX_PATH);
    preview_clip(media, true, &out);
}

static void editor_preview_built(const char *media); // editor.cpp

static void preview_on_event(const Event &e)
{
    if (e.a != PREVIEW_BUILT) return;
    editor_preview_built(e.text);
    ui_wake(3);
}
