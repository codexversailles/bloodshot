#include "bc_internal.h"
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <wincodec.h>

static const GUID BC_IID_ID3D10Multithread =
    {0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};

typedef struct BcWindowItem {
    uint64_t hwnd;
    uint32_t pid;
    uint32_t width;
    uint32_t height;
    char title[192];
} BcWindowItem;

typedef struct DispEnumCtx {
    BcDisplayInfo *out;
    uint32_t max_count;
    uint32_t count;
} DispEnumCtx;

static BOOL CALLBACK enum_mon_cb(HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM data) {
    (void)hdc;
    (void)rect;
    DispEnumCtx *ctx = (DispEnumCtx *)data;
    if (ctx->count >= ctx->max_count) return FALSE;
    MONITORINFOEXW mi = {0};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, (LPMONITORINFO)&mi)) {
        BcDisplayInfo *d = &ctx->out[ctx->count];
        d->x = mi.rcMonitor.left;
        d->y = mi.rcMonitor.top;
        int32_t w = mi.rcMonitor.right - mi.rcMonitor.left;
        int32_t h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        d->width = (uint32_t)(w > 2 ? w : 2);
        d->height = (uint32_t)(h > 2 ? h : 2);
        d->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        snprintf(d->label, sizeof(d->label), "Display %u (%ux%u%s)",
            ctx->count + 1, d->width, d->height, d->primary ? ", Primary" : "");
        ctx->count++;
    }
    return TRUE;
}

uint32_t bc_cap_list_displays(BcDisplayInfo *out, uint32_t max_count) {
    DispEnumCtx ctx = { .out = out, .max_count = max_count, .count = 0 };
    EnumDisplayMonitors(NULL, NULL, enum_mon_cb, (LPARAM)&ctx);
    if (ctx.count == 0 && max_count > 0) {
        out[0].x = 0;
        out[0].y = 0;
        out[0].width = 1920;
        out[0].height = 1080;
        out[0].primary = true;
        snprintf(out[0].label, sizeof(out[0].label), "Display 1 (1920x1080, Primary)");
        return 1;
    }
    return ctx.count;
}

typedef struct WinEnumCtx {
    BcWindowItem *out;
    uint32_t max_count;
    uint32_t count;
} WinEnumCtx;

static BOOL CALLBACK enum_win_cb(HWND hwnd, LPARAM data) {
    WinEnumCtx *ctx = (WinEnumCtx *)data;
    if (ctx->count >= ctx->max_count) return FALSE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    int wlen = GetWindowTextLengthW(hwnd);
    if (wlen <= 0) return TRUE;
    wchar_t wbuf[256];
    int got = GetWindowTextW(hwnd, wbuf, 255);
    if (got <= 0) return TRUE;
    RECT rc = {0};
    if (!GetWindowRect(hwnd, &rc)) return TRUE;
    int32_t w = rc.right - rc.left;
    int32_t h = rc.bottom - rc.top;
    if (w < 64 || h < 64) return TRUE;
    BcWindowItem *it = &ctx->out[ctx->count];
    it->hwnd = (uint64_t)(uintptr_t)hwnd;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    it->pid = (uint32_t)pid;
    it->width = (uint32_t)w;
    it->height = (uint32_t)h;
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, got, it->title, (int)sizeof(it->title) - 1, NULL, NULL);
    it->title[n > 0 ? n : 0] = '\0';
    ctx->count++;
    return TRUE;
}

static uint32_t list_windows(BcWindowItem *out, uint32_t max_count) {
    WinEnumCtx ctx = { .out = out, .max_count = max_count, .count = 0 };
    EnumWindows(enum_win_cb, (LPARAM)&ctx);
    return ctx.count;
}

bool bc_cap_probe_d3d11(void) {
    ID3D11Device *dev = NULL;
    D3D_FEATURE_LEVEL levels[1] = { D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(
        NULL,
        D3D_DRIVER_TYPE_HARDWARE,
        NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        1,
        D3D11_SDK_VERSION,
        &dev,
        NULL,
        NULL
    );
    if (SUCCEEDED(hr) && dev) {
        ID3D11Device_Release(dev);
        return true;
    }
    return false;
}

int32_t bc_probe_capabilities(BcCapabilities *out) {
    if (!out) return BC_ERR_NULL;
    bool d3d11 = bc_cap_probe_d3d11();
    bool hw_h264 = bc_mf_probe_hw_h264();
    out->has_d3d11 = d3d11;
    out->has_wgc = true;
    out->has_dxgi_dup = d3d11;
    out->has_nvenc = hw_h264;
    out->has_qsv = hw_h264;
    out->has_amf = hw_h264;
    out->has_wasapi_process_loopback = bc_audio_probe_wasapi();
    out->reserved = false;
    return 0;
}

uint32_t bc_source_display_count(void) {
    BcDisplayInfo arr[16];
    return bc_cap_list_displays(arr, 16);
}

uint32_t bc_source_window_count(void) {
    BcWindowItem arr[64];
    return list_windows(arr, 64);
}

uint32_t bc_source_display_label(uint32_t index, uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    BcDisplayInfo arr[16];
    uint32_t count = bc_cap_list_displays(arr, 16);
    if (index >= count) return 0;
    size_t len = strlen(arr[index].label);
    if (len > out_cap) len = out_cap;
    memcpy(out_ptr, arr[index].label, len);
    return (uint32_t)len;
}

bool bc_source_display_size(uint32_t index, uint32_t *out_w, uint32_t *out_h) {
    if (!out_w || !out_h) return false;
    BcDisplayInfo arr[16];
    uint32_t count = bc_cap_list_displays(arr, 16);
    if (count == 0) return false;
    BcDisplayInfo d = (index < count) ? arr[index] : arr[0];
    uint32_t w = d.width & ~1u;
    uint32_t h = d.height & ~1u;
    *out_w = w >= 2 ? w : 2;
    *out_h = h >= 2 ? h : 2;
    return true;
}

uint32_t bc_source_window_title(uint32_t index, uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr || out_cap == 0) return 0;
    BcWindowItem arr[64];
    uint32_t count = list_windows(arr, 64);
    if (index >= count) return 0;
    char text[256];
    int len = snprintf(text, sizeof(text), "%s (%ux%u, 0x%llX)",
        arr[index].title, arr[index].width, arr[index].height, (unsigned long long)arr[index].hwnd);
    if (len <= 0) return 0;
    size_t n = (size_t)len < out_cap ? (size_t)len : out_cap;
    memcpy(out_ptr, text, n);
    return (uint32_t)n;
}

uint32_t bc_source_window_pid(uint32_t index) {
    BcWindowItem arr[64];
    uint32_t count = list_windows(arr, 64);
    if (index >= count) return 0;
    return arr[index].pid;
}

struct BcDxgiCap {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dupl;
    ID3D11Texture2D *gpu_copy;
    ID3D11Texture2D *staging_full;
    uint32_t src_w;
    uint32_t src_h;
    bool has_frame;

    ID3D11VideoDevice *vdev;
    ID3D11VideoContext *vctx;
    ID3D11VideoProcessorEnumerator *nv12_enum;
    ID3D11VideoProcessor *nv12_proc;
    ID3D11VideoProcessorInputView *nv12_iv;
    ID3D11Texture2D *nv12_tex[3];
    ID3D11VideoProcessorOutputView *nv12_view[3];
    ID3D11Texture2D *nv12_staging;
    uint32_t nv12_idx;
    bool nv12_valid;

    ID3D11VideoProcessorEnumerator *prev_enum;
    ID3D11VideoProcessor *prev_proc;
    ID3D11VideoProcessorInputView *prev_iv;
    ID3D11Texture2D *prev_tex;
    ID3D11VideoProcessorOutputView *prev_view;
    ID3D11Texture2D *prev_staging[2];
    uint32_t prev_stage_idx;
    bool prev_stage_primed;

    uint32_t out_w;
    uint32_t out_h;
    uint32_t prev_w;
    uint32_t prev_h;
    bool need_nv12;
    bool vp_ready;
};

static ID3D11Texture2D *make_tex(ID3D11Device *dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D11_USAGE usage, UINT bind, UINT cpu) {
    D3D11_TEXTURE2D_DESC d = {0};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = usage;
    d.BindFlags = bind;
    d.CPUAccessFlags = cpu;
    ID3D11Texture2D *t = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t))) return NULL;
    return t;
}

static void release_vp(BcDxgiCap *c) {
    if (c->nv12_iv) { ID3D11VideoProcessorInputView_Release(c->nv12_iv); c->nv12_iv = NULL; }
    if (c->prev_iv) { ID3D11VideoProcessorInputView_Release(c->prev_iv); c->prev_iv = NULL; }
    if (c->nv12_staging) { ID3D11Texture2D_Release(c->nv12_staging); c->nv12_staging = NULL; }
    for (int i = 0; i < 3; i++) {
        if (c->nv12_view[i]) { ID3D11VideoProcessorOutputView_Release(c->nv12_view[i]); c->nv12_view[i] = NULL; }
        if (c->nv12_tex[i]) { ID3D11Texture2D_Release(c->nv12_tex[i]); c->nv12_tex[i] = NULL; }
    }
    c->nv12_idx = 0;
    c->nv12_valid = false;
    if (c->nv12_proc) { ID3D11VideoProcessor_Release(c->nv12_proc); c->nv12_proc = NULL; }
    if (c->nv12_enum) { ID3D11VideoProcessorEnumerator_Release(c->nv12_enum); c->nv12_enum = NULL; }
    for (int i = 0; i < 2; i++) {
        if (c->prev_staging[i]) { ID3D11Texture2D_Release(c->prev_staging[i]); c->prev_staging[i] = NULL; }
    }
    c->prev_stage_idx = 0;
    c->prev_stage_primed = false;
    if (c->prev_view) { ID3D11VideoProcessorOutputView_Release(c->prev_view); c->prev_view = NULL; }
    if (c->prev_tex) { ID3D11Texture2D_Release(c->prev_tex); c->prev_tex = NULL; }
    if (c->prev_proc) { ID3D11VideoProcessor_Release(c->prev_proc); c->prev_proc = NULL; }
    if (c->prev_enum) { ID3D11VideoProcessorEnumerator_Release(c->prev_enum); c->prev_enum = NULL; }
    c->vp_ready = false;
}

static bool init_vp(BcDxgiCap *c, uint32_t sw, uint32_t sh) {
    release_vp(c);
    if (!c->vdev || !c->vctx) return false;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {0};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

    if (c->need_nv12) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {0};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = sw;
        cd.InputHeight = sh;
        cd.OutputWidth = c->out_w;
        cd.OutputHeight = c->out_h;
        cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(c->vdev, &cd, &c->nv12_enum))) { release_vp(c); return false; }
        if (FAILED(ID3D11VideoDevice_CreateVideoProcessor(c->vdev, c->nv12_enum, 0, &c->nv12_proc))) { release_vp(c); return false; }
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs = {0};
        out_cs.YCbCr_Matrix = 1;
        out_cs.Nominal_Range = 1;
        ID3D11VideoContext_VideoProcessorSetOutputColorSpace(c->vctx, c->nv12_proc, &out_cs);
        for (int i = 0; i < 3; i++) {
            c->nv12_tex[i] = make_tex(c->dev, c->out_w, c->out_h, DXGI_FORMAT_NV12, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
            if (!c->nv12_tex[i]) { release_vp(c); return false; }
            if (FAILED(ID3D11VideoDevice_CreateVideoProcessorOutputView(c->vdev, (ID3D11Resource *)c->nv12_tex[i], c->nv12_enum, &ovd, &c->nv12_view[i]))) {
                release_vp(c);
                return false;
            }
        }
        c->nv12_staging = make_tex(c->dev, c->out_w, c->out_h, DXGI_FORMAT_NV12, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
        if (!c->nv12_staging) { release_vp(c); return false; }
        if (c->gpu_copy) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {0};
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            (void)ID3D11VideoDevice_CreateVideoProcessorInputView(c->vdev, (ID3D11Resource *)c->gpu_copy, c->nv12_enum, &ivd, &c->nv12_iv);
        }
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC pcd = {0};
    pcd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    pcd.InputWidth = sw;
    pcd.InputHeight = sh;
    pcd.OutputWidth = c->prev_w;
    pcd.OutputHeight = c->prev_h;
    pcd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(c->vdev, &pcd, &c->prev_enum))) { release_vp(c); return false; }
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessor(c->vdev, c->prev_enum, 0, &c->prev_proc))) { release_vp(c); return false; }
    c->prev_tex = make_tex(c->dev, c->prev_w, c->prev_h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    c->prev_staging[0] = make_tex(c->dev, c->prev_w, c->prev_h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    c->prev_staging[1] = make_tex(c->dev, c->prev_w, c->prev_h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    if (!c->prev_tex || !c->prev_staging[0] || !c->prev_staging[1]) { release_vp(c); return false; }
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessorOutputView(c->vdev, (ID3D11Resource *)c->prev_tex, c->prev_enum, &ovd, &c->prev_view))) { release_vp(c); return false; }
    if (c->gpu_copy) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {0};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        (void)ID3D11VideoDevice_CreateVideoProcessorInputView(c->vdev, (ID3D11Resource *)c->gpu_copy, c->prev_enum, &ivd, &c->prev_iv);
    }

    c->vp_ready = true;
    return true;
}

BcDxgiCap *bc_dxgi_open(uint32_t display_index, uint32_t out_w, uint32_t out_h, uint32_t prev_w, uint32_t prev_h, bool need_nv12) {
    BcDxgiCap *c = (BcDxgiCap *)calloc(1, sizeof(BcDxgiCap));
    if (!c) return NULL;
    c->out_w = (out_w & ~1u) >= 2 ? (out_w & ~1u) : 2;
    c->out_h = (out_h & ~1u) >= 2 ? (out_h & ~1u) : 2;
    c->prev_w = (prev_w & ~1u) >= 2 ? (prev_w & ~1u) : 2;
    c->prev_h = (prev_h & ~1u) >= 2 ? (prev_h & ~1u) : 2;
    c->need_nv12 = need_nv12;

    D3D_FEATURE_LEVEL levels[1] = { D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 levels, 1, D3D11_SDK_VERSION, &c->dev, NULL, &c->ctx))) {
        free(c);
        return NULL;
    }

    ID3D10Multithread *mt = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(c->dev, &BC_IID_ID3D10Multithread, (void **)&mt)) && mt) {
        ID3D10Multithread_SetMultithreadProtected(mt, TRUE);
        ID3D10Multithread_Release(mt);
    }

    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIOutput *output = NULL;
    IDXGIOutput1 *output1 = NULL;
    if (FAILED(ID3D11Device_QueryInterface(c->dev, &IID_IDXGIDevice, (void **)&dxgi_dev))) goto fail;
    if (FAILED(IDXGIDevice_GetAdapter(dxgi_dev, &adapter))) goto fail;
    if (FAILED(IDXGIAdapter_EnumOutputs(adapter, display_index, &output))) {
        if (FAILED(IDXGIAdapter_EnumOutputs(adapter, 0, &output))) goto fail;
    }
    if (FAILED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void **)&output1))) goto fail;
    if (FAILED(IDXGIOutput1_DuplicateOutput(output1, (IUnknown *)c->dev, &c->dupl))) goto fail;

    IDXGIOutput1_Release(output1);
    IDXGIOutput_Release(output);
    IDXGIAdapter_Release(adapter);
    IDXGIDevice_Release(dxgi_dev);

    (void)ID3D11Device_QueryInterface(c->dev, &IID_ID3D11VideoDevice, (void **)&c->vdev);
    (void)ID3D11DeviceContext_QueryInterface(c->ctx, &IID_ID3D11VideoContext, (void **)&c->vctx);
    return c;

fail:
    if (output1) IDXGIOutput1_Release(output1);
    if (output) IDXGIOutput_Release(output);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);
    bc_dxgi_close(c);
    return NULL;
}

void bc_dxgi_close(BcDxgiCap *c) {
    if (!c) return;
    release_vp(c);
    if (c->vctx) ID3D11VideoContext_Release(c->vctx);
    if (c->vdev) ID3D11VideoDevice_Release(c->vdev);
    if (c->staging_full) ID3D11Texture2D_Release(c->staging_full);
    if (c->gpu_copy) ID3D11Texture2D_Release(c->gpu_copy);
    if (c->dupl) IDXGIOutputDuplication_Release(c->dupl);
    if (c->ctx) ID3D11DeviceContext_Release(c->ctx);
    if (c->dev) ID3D11Device_Release(c->dev);
    free(c);
}

void *bc_dxgi_device(BcDxgiCap *c) {
    return c ? (void *)c->dev : NULL;
}

static int acquire_to_gpu(BcDxgiCap *c, uint32_t timeout_ms) {
    DXGI_OUTDUPL_FRAME_INFO fi = {0};
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(c->dupl, timeout_ms, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
    if (FAILED(hr) || !res) return -1;

    ID3D11Texture2D *tex = NULL;
    hr = IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&tex);
    IDXGIResource_Release(res);
    if (FAILED(hr) || !tex) {
        IDXGIOutputDuplication_ReleaseFrame(c->dupl);
        return -1;
    }

    D3D11_TEXTURE2D_DESC desc = {0};
    ID3D11Texture2D_GetDesc(tex, &desc);
    if (!c->gpu_copy || c->src_w != desc.Width || c->src_h != desc.Height) {
        if (c->gpu_copy) { ID3D11Texture2D_Release(c->gpu_copy); c->gpu_copy = NULL; }
        if (c->staging_full) { ID3D11Texture2D_Release(c->staging_full); c->staging_full = NULL; }
        c->gpu_copy = make_tex(c->dev, desc.Width, desc.Height, desc.Format, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
        if (!c->gpu_copy) {
            c->gpu_copy = make_tex(c->dev, desc.Width, desc.Height, desc.Format, D3D11_USAGE_DEFAULT, 0, 0);
        }
        c->src_w = desc.Width;
        c->src_h = desc.Height;
        if (!c->gpu_copy) {
            ID3D11Texture2D_Release(tex);
            IDXGIOutputDuplication_ReleaseFrame(c->dupl);
            return -1;
        }
        (void)init_vp(c, desc.Width, desc.Height);
    }
    ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->gpu_copy, (ID3D11Resource *)tex);
    ID3D11Texture2D_Release(tex);
    IDXGIOutputDuplication_ReleaseFrame(c->dupl);
    c->has_frame = true;
    return 1;
}

static int vp_blt_to_bgra(BcDxgiCap *c, RECT crop, uint8_t **buf, size_t *cap_bytes) {
    if (!c->vp_ready || !c->prev_proc || !c->prev_view || !c->prev_staging[0] || !c->prev_staging[1]) return -1;
    ID3D11VideoProcessorInputView *iv = c->prev_iv;
    bool owned_iv = false;
    if (!iv) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {0};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(ID3D11VideoDevice_CreateVideoProcessorInputView(c->vdev, (ID3D11Resource *)c->gpu_copy, c->prev_enum, &ivd, &iv))) {
            return -1;
        }
        owned_iv = true;
    }
    RECT dst = { 0, 0, (LONG)c->prev_w, (LONG)c->prev_h };
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(c->vctx, c->prev_proc, 0, TRUE, &crop);
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(c->vctx, c->prev_proc, 0, TRUE, &dst);
    D3D11_VIDEO_PROCESSOR_STREAM st = {0};
    st.Enable = TRUE;
    st.pInputSurface = iv;
    HRESULT hr = ID3D11VideoContext_VideoProcessorBlt(c->vctx, c->prev_proc, c->prev_view, 0, 1, &st);
    if (owned_iv) ID3D11VideoProcessorInputView_Release(iv);
    if (FAILED(hr)) return -1;

    if (!c->prev_stage_primed) {
        ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->prev_staging[0], (ID3D11Resource *)c->prev_tex);
        c->prev_stage_idx = 0u;
        c->prev_stage_primed = true;
    }
    uint32_t rd = c->prev_stage_idx & 1u;
    uint32_t wr = rd ^ 1u;
    D3D11_MAPPED_SUBRESOURCE map = {0};
    HRESULT mhr = ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->prev_staging[rd], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
    if (FAILED(mhr)) return 0;
    size_t row_bytes = (size_t)c->prev_w * 4;
    size_t need = row_bytes * (size_t)c->prev_h;
    if (*cap_bytes < need) {
        uint8_t *nb = (uint8_t *)realloc(*buf, need);
        if (!nb) { ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->prev_staging[rd], 0); return -1; }
        *buf = nb;
        *cap_bytes = need;
    }
    const uint8_t *src = (const uint8_t *)map.pData;
    if (map.RowPitch == row_bytes) {
        memcpy(*buf, src, need);
    } else {
        for (uint32_t r = 0; r < c->prev_h; r++) {
            memcpy(*buf + (size_t)r * row_bytes, src + (size_t)r * map.RowPitch, row_bytes);
        }
    }
    ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->prev_staging[rd], 0);
    ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->prev_staging[wr], (ID3D11Resource *)c->prev_tex);
    c->prev_stage_idx = wr;
    return 1;
}

int bc_dxgi_capture_preview_bgra(BcDxgiCap *c, uint32_t timeout_ms, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h) {
    if (!c) return -1;
    int got = acquire_to_gpu(c, timeout_ms);
    if (got <= 0) return got;
    RECT full = { 0, 0, (LONG)c->src_w, (LONG)c->src_h };
    int vpr = vp_blt_to_bgra(c, full, buf, cap_bytes);
    if (vpr > 0) {
        *out_w = c->prev_w;
        *out_h = c->prev_h;
        return 1;
    }
    if (vpr == 0) {
        return 0;
    }
    if (!c->staging_full) {
        c->staging_full = make_tex(c->dev, c->src_w, c->src_h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
        if (!c->staging_full) return -1;
    }
    ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->staging_full, (ID3D11Resource *)c->gpu_copy);
    D3D11_MAPPED_SUBRESOURCE map = {0};
    if (FAILED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->staging_full, 0, D3D11_MAP_READ, 0, &map))) return -1;
    size_t need = (size_t)c->prev_w * (size_t)c->prev_h * 4;
    if (*cap_bytes < need) {
        uint8_t *nb = (uint8_t *)realloc(*buf, need);
        if (!nb) { ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->staging_full, 0); return -1; }
        *buf = nb;
        *cap_bytes = need;
    }
    bc_scale_pitched_bgra_box((const uint8_t *)map.pData, c->src_w, c->src_h, map.RowPitch, c->prev_w, c->prev_h, *buf);
    ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->staging_full, 0);
    *out_w = c->prev_w;
    *out_h = c->prev_h;
    return 1;
}

int bc_dxgi_capture_nv12_gpu(
    BcDxgiCap *c,
    uint32_t timeout_ms,
    RECT crop,
    bool want_preview,
    void **out_nv12_tex,
    uint8_t **prev_buf,
    size_t *prev_cap,
    bool *preview_updated
) {
    *preview_updated = false;
    *out_nv12_tex = NULL;
    if (!c) return -1;
    int got = acquire_to_gpu(c, timeout_ms);
    if (got < 0) return -1;
    if (!c->has_frame) return 0;
    if (!c->vp_ready || !c->nv12_proc || !c->nv12_view[0] || !c->nv12_tex[0]) return -1;
    if (got == 0 && c->nv12_valid) {
        *out_nv12_tex = (void *)c->nv12_tex[c->nv12_idx];
        return 1;
    }
    if (crop.right <= crop.left || crop.bottom <= crop.top) {
        crop.left = 0;
        crop.top = 0;
        crop.right = (LONG)c->src_w;
        crop.bottom = (LONG)c->src_h;
    }
    uint32_t next_idx = c->nv12_valid ? ((c->nv12_idx + 1u) % 3u) : 0u;
    ID3D11VideoProcessorInputView *iv = c->nv12_iv;
    bool owned_iv = false;
    if (!iv) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {0};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        HRESULT hr_iv = ID3D11VideoDevice_CreateVideoProcessorInputView(c->vdev, (ID3D11Resource *)c->gpu_copy, c->nv12_enum, &ivd, &iv);
        if (FAILED(hr_iv)) return -1;
        owned_iv = true;
    }
    RECT dst = { 0, 0, (LONG)c->out_w, (LONG)c->out_h };
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(c->vctx, c->nv12_proc, 0, TRUE, &crop);
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(c->vctx, c->nv12_proc, 0, TRUE, &dst);
    D3D11_VIDEO_PROCESSOR_STREAM st = {0};
    st.Enable = TRUE;
    st.pInputSurface = iv;
    HRESULT hr = ID3D11VideoContext_VideoProcessorBlt(c->vctx, c->nv12_proc, c->nv12_view[next_idx], 0, 1, &st);
    if (owned_iv) ID3D11VideoProcessorInputView_Release(iv);
    if (FAILED(hr)) return -1;
    c->nv12_idx = next_idx;
    c->nv12_valid = true;
    *out_nv12_tex = (void *)c->nv12_tex[next_idx];
    if (want_preview && vp_blt_to_bgra(c, crop, prev_buf, prev_cap) > 0) {
        *preview_updated = true;
    }
    return 1;
}

int bc_dxgi_capture_nv12_and_preview(
    BcDxgiCap *c,
    uint32_t timeout_ms,
    RECT crop,
    bool want_preview,
    uint8_t **nv12_buf,
    size_t *nv12_cap,
    uint8_t **prev_buf,
    size_t *prev_cap,
    bool *preview_updated
) {
    *preview_updated = false;
    if (!c) return -1;
    int got = acquire_to_gpu(c, timeout_ms);
    if (got < 0) return -1;
    if (!c->has_frame) return 0;
    if (got == 0 && *nv12_cap >= (size_t)c->out_w * (size_t)c->out_h * 3 / 2) {
        return 1;
    }
    if (crop.right <= crop.left || crop.bottom <= crop.top) {
        crop.left = 0;
        crop.top = 0;
        crop.right = (LONG)c->src_w;
        crop.bottom = (LONG)c->src_h;
    }
    if (!c->vp_ready || !c->nv12_proc || !c->nv12_view[0] || !c->nv12_staging) return -1;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {0};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ID3D11VideoProcessorInputView *iv = NULL;
    HRESULT hr_iv = ID3D11VideoDevice_CreateVideoProcessorInputView(c->vdev, (ID3D11Resource *)c->gpu_copy, c->nv12_enum, &ivd, &iv);
    if (FAILED(hr_iv)) return -1;
    RECT dst = { 0, 0, (LONG)c->out_w, (LONG)c->out_h };
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(c->vctx, c->nv12_proc, 0, TRUE, &crop);
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(c->vctx, c->nv12_proc, 0, TRUE, &dst);
    D3D11_VIDEO_PROCESSOR_STREAM st = {0};
    st.Enable = TRUE;
    st.pInputSurface = iv;
    HRESULT hr = ID3D11VideoContext_VideoProcessorBlt(c->vctx, c->nv12_proc, c->nv12_view[0], 0, 1, &st);
    ID3D11VideoProcessorInputView_Release(iv);
    if (FAILED(hr)) return -1;

    ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->nv12_staging, (ID3D11Resource *)c->nv12_tex[0]);
    D3D11_MAPPED_SUBRESOURCE map = {0};
    if (FAILED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->nv12_staging, 0, D3D11_MAP_READ, 0, &map))) return -1;
    size_t w = c->out_w;
    size_t h = c->out_h;
    size_t y_size = w * h;
    size_t need = y_size + y_size / 2;
    if (*nv12_cap < need) {
        uint8_t *nb = (uint8_t *)realloc(*nv12_buf, need);
        if (!nb) { ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->nv12_staging, 0); return -1; }
        *nv12_buf = nb;
        *nv12_cap = need;
    }
    const uint8_t *src = (const uint8_t *)map.pData;
    for (size_t r = 0; r < h; r++) {
        memcpy(*nv12_buf + r * w, src + r * map.RowPitch, w);
    }
    const uint8_t *uv_src = src + h * map.RowPitch;
    for (size_t r = 0; r < h / 2; r++) {
        memcpy(*nv12_buf + y_size + r * w, uv_src + r * map.RowPitch, w);
    }
    ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->nv12_staging, 0);

    if (want_preview && vp_blt_to_bgra(c, crop, prev_buf, prev_cap) > 0) {
        *preview_updated = true;
    }
    return 1;
}

bool bc_gdi_capture_bgra(int32_t x, int32_t y, uint32_t w, uint32_t h, uint8_t **buf, size_t *cap_bytes) {
    w = (w & ~1u) >= 2 ? (w & ~1u) : 2;
    h = (h & ~1u) >= 2 ? (h & ~1u) : 2;
    size_t need = (size_t)w * (size_t)h * 4;
    if (*cap_bytes < need) {
        uint8_t *nb = (uint8_t *)realloc(*buf, need);
        if (!nb) return false;
        *buf = nb;
        *cap_bytes = need;
    }
    HDC screen_dc = GetDC(NULL);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP bmp = CreateCompatibleBitmap(screen_dc, (int)w, (int)h);
    HGDIOBJ old = SelectObject(mem_dc, bmp);
    BOOL ok = BitBlt(mem_dc, 0, 0, (int)w, (int)h, screen_dc, x, y, SRCCOPY);
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)w;
    bmi.bmiHeader.biHeight = -(LONG)h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    int lines = ok ? GetDIBits(mem_dc, bmp, 0, h, *buf, &bmi, DIB_RGB_COLORS) : 0;
    SelectObject(mem_dc, old);
    DeleteObject(bmp);
    DeleteDC(mem_dc);
    ReleaseDC(NULL, screen_dc);
    return lines > 0;
}

void bc_scale_pitched_bgra_box(const uint8_t *src, uint32_t sw, uint32_t sh, size_t pitch, uint32_t dw, uint32_t dh, uint8_t *dst) {
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    for (uint32_t dy = 0; dy < dh; dy++) {
        uint32_t y0 = (uint32_t)(((uint64_t)dy * sh) / dh);
        uint32_t y1 = (uint32_t)((((uint64_t)(dy + 1) * sh) / dh));
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        uint8_t *drow = dst + (size_t)dy * (size_t)dw * 4;
        for (uint32_t dx = 0; dx < dw; dx++) {
            uint32_t x0 = (uint32_t)(((uint64_t)dx * sw) / dw);
            uint32_t x1 = (uint32_t)((((uint64_t)(dx + 1) * sw) / dw));
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            uint32_t bs = 0, gs = 0, rs = 0, cnt = 0;
            for (uint32_t sy = y0; sy < y1; sy++) {
                const uint8_t *srow = src + (size_t)sy * pitch;
                for (uint32_t sx = x0; sx < x1; sx++) {
                    const uint8_t *p = srow + (size_t)sx * 4;
                    bs += p[0];
                    gs += p[1];
                    rs += p[2];
                    cnt++;
                }
            }
            uint8_t *dp = drow + (size_t)dx * 4;
            dp[0] = (uint8_t)(bs / cnt);
            dp[1] = (uint8_t)(gs / cnt);
            dp[2] = (uint8_t)(rs / cnt);
            dp[3] = 255;
        }
    }
}

static SRWLOCK g_win_cache_lock = SRWLOCK_INIT;
static BcWindowItem g_win_cache[64];
static uint32_t g_win_cache_count = 0;
static ULONGLONG g_win_cache_ms = 0;

uint64_t bc_source_window_hwnd(uint32_t index) {
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_win_cache_lock);
    bool fresh = g_win_cache_ms > 0 && (now - g_win_cache_ms) < 500;
    uint64_t cached = (fresh && index < g_win_cache_count) ? g_win_cache[index].hwnd : 0;
    ReleaseSRWLockShared(&g_win_cache_lock);
    if (fresh && (cached == 0 || IsWindow((HWND)(uintptr_t)cached))) {
        return cached;
    }
    BcWindowItem arr[64];
    uint32_t count = list_windows(arr, 64);
    AcquireSRWLockExclusive(&g_win_cache_lock);
    memcpy(g_win_cache, arr, sizeof(BcWindowItem) * count);
    g_win_cache_count = count;
    g_win_cache_ms = now;
    ReleaseSRWLockExclusive(&g_win_cache_lock);
    if (index >= count) return 0;
    return arr[index].hwnd;
}

static SRWLOCK g_wcap_lock = SRWLOCK_INIT;
static HDC g_wcap_dc = NULL;
static HBITMAP g_wcap_bmp = NULL;
static void *g_wcap_bits = NULL;
static uint32_t g_wcap_w = 0;
static uint32_t g_wcap_h = 0;

bool bc_win_capture_bgra(uint64_t hwnd_u64, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h) {
    if (!hwnd_u64 || !buf || !cap_bytes || !out_w || !out_h) return false;
    HWND hwnd = (HWND)(uintptr_t)hwnd_u64;
    if (!IsWindow(hwnd) || IsIconic(hwnd)) return false;
    RECT rc = {0};
    if (!GetClientRect(hwnd, &rc)) return false;
    int32_t w = rc.right - rc.left;
    int32_t h = rc.bottom - rc.top;
    if (w < 4 || h < 4) return false;
    uint32_t uw = (uint32_t)(w & ~1);
    uint32_t uh = (uint32_t)(h & ~1);
    size_t need = (size_t)uw * (size_t)uh * 4;
    if (*cap_bytes < need) {
        uint8_t *nb = (uint8_t *)realloc(*buf, need);
        if (!nb) return false;
        *buf = nb;
        *cap_bytes = need;
    }
    HDC hdc_win = GetDC(hwnd);
    if (!hdc_win) return false;
    bool ok = false;
    AcquireSRWLockExclusive(&g_wcap_lock);
    if (!g_wcap_dc || !g_wcap_bmp || g_wcap_w != uw || g_wcap_h != uh) {
        if (g_wcap_bmp) { DeleteObject(g_wcap_bmp); g_wcap_bmp = NULL; }
        if (g_wcap_dc) { DeleteDC(g_wcap_dc); g_wcap_dc = NULL; }
        g_wcap_bits = NULL;
        g_wcap_dc = CreateCompatibleDC(hdc_win);
        if (g_wcap_dc) {
            BITMAPINFO bi = {0};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = (LONG)uw;
            bi.bmiHeader.biHeight = -(LONG)uh;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            g_wcap_bmp = CreateDIBSection(g_wcap_dc, &bi, DIB_RGB_COLORS, &g_wcap_bits, NULL, 0);
            if (g_wcap_bmp) {
                SelectObject(g_wcap_dc, g_wcap_bmp);
                g_wcap_w = uw;
                g_wcap_h = uh;
            }
        }
    }
    if (g_wcap_dc && g_wcap_bmp && g_wcap_bits) {
        if (!PrintWindow(hwnd, g_wcap_dc, 2u | 1u)) {
            (void)BitBlt(g_wcap_dc, 0, 0, (int)uw, (int)uh, hdc_win, 0, 0, SRCCOPY);
        }
        memcpy(*buf, g_wcap_bits, need);
        for (size_t i = 3; i < need; i += 4) (*buf)[i] = 255u;
        *out_w = uw;
        *out_h = uh;
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_wcap_lock);
    ReleaseDC(hwnd, hdc_win);
    return ok;
}

static const wchar_t *g_text_fonts[] = {
    L"Segoe UI",
    L"Palatino Linotype",
    L"Arial",
    L"Calibri",
    L"Cambria",
    L"Comic Sans MS",
    L"Consolas",
    L"Courier New",
    L"Georgia",
    L"Impact",
    L"Lucida Console",
    L"Tahoma",
    L"Times New Roman",
    L"Trebuchet MS",
    L"Verdana",
};
static const uint32_t g_text_font_count = 15;

typedef struct BcTxtCacheSlot {
    char utf8[512];
    uint32_t px;
    uint32_t font;
    uint32_t col;
    uint8_t *bgra;
    size_t cap;
    uint32_t w;
    uint32_t h;
    uint32_t stamp;
} BcTxtCacheSlot;

static SRWLOCK g_txt_cache_lock = SRWLOCK_INIT;
static BcTxtCacheSlot g_txt_slots[4] = {0};
static uint32_t g_txt_clock = 0;

bool bc_render_text_bgra(const char *utf8, uint32_t font_px, uint32_t font_idx, uint32_t color_rgba, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h) {
    if (!utf8 || !utf8[0] || !buf || !cap_bytes || !out_w || !out_h) return false;
    uint32_t fi = font_idx < g_text_font_count ? font_idx : 0u;
    AcquireSRWLockShared(&g_txt_cache_lock);
    for (int si = 0; si < 4; si++) {
        BcTxtCacheSlot *sl = &g_txt_slots[si];
        if (sl->bgra && sl->w > 0 && sl->h > 0 &&
            sl->px == font_px && sl->font == fi && sl->col == color_rgba &&
            strncmp(sl->utf8, utf8, sizeof(sl->utf8) - 1) == 0) {
            size_t cneed = (size_t)sl->w * (size_t)sl->h * 4;
            if (*cap_bytes < cneed) {
                uint8_t *nb = (uint8_t *)realloc(*buf, cneed);
                if (!nb) { ReleaseSRWLockShared(&g_txt_cache_lock); return false; }
                *buf = nb;
                *cap_bytes = cneed;
            }
            memcpy(*buf, sl->bgra, cneed);
            *out_w = sl->w;
            *out_h = sl->h;
            ReleaseSRWLockShared(&g_txt_cache_lock);
            return true;
        }
    }
    ReleaseSRWLockShared(&g_txt_cache_lock);
    wchar_t wtext[512];
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wtext, 511);
    if (wn <= 1) return false;
    int px = font_px < 12 ? 12 : (font_px > 160 ? 160 : (int)font_px);
    HDC hdc = CreateCompatibleDC(NULL);
    if (!hdc) return false;
    HFONT font = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, g_text_fonts[fi]);
    HGDIOBJ old_font = font ? SelectObject(hdc, font) : NULL;
    RECT calc = {0, 0, 1920, 1080};
    DrawTextW(hdc, wtext, -1, &calc, DT_CALCRECT | DT_NOPREFIX | DT_SINGLELINE);
    uint32_t w = (uint32_t)((calc.right - calc.left) + 20);
    uint32_t h = (uint32_t)((calc.bottom - calc.top) + 12);
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    if (w > 1920) w = 1920;
    if (h > 512) h = 512;
    size_t need = (size_t)w * (size_t)h * 4;
    if (*cap_bytes < need) {
        uint8_t *nb = (uint8_t *)realloc(*buf, need);
        if (!nb) {
            if (old_font) SelectObject(hdc, old_font);
            if (font) DeleteObject(font);
            DeleteDC(hdc);
            return false;
        }
        *buf = nb;
        *cap_bytes = need;
    }
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)w;
    bi.bmiHeader.biHeight = -(LONG)h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old_bmp = SelectObject(hdc, bmp);
        memset(bits, 0, need);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(255, 255, 255));
        RECT rc = {10, 6, (LONG)w - 10, (LONG)h - 6};
        DrawTextW(hdc, wtext, -1, &rc, DT_NOPREFIX | DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        uint8_t tr = (uint8_t)((color_rgba >> 24) & 0xFFu);
        uint8_t tg = (uint8_t)((color_rgba >> 16) & 0xFFu);
        uint8_t tb = (uint8_t)((color_rgba >> 8) & 0xFFu);
        const uint8_t *src = (const uint8_t *)bits;
        uint8_t *dst = *buf;
        for (size_t i = 0; i < need; i += 4) {
            uint8_t mask = src[i + 2];
            dst[i + 0] = tb;
            dst[i + 1] = tg;
            dst[i + 2] = tr;
            dst[i + 3] = mask;
        }
        AcquireSRWLockExclusive(&g_txt_cache_lock);
        g_txt_clock++;
        int pick = 0;
        for (int si = 0; si < 4; si++) {
            if (!g_txt_slots[si].bgra) { pick = si; break; }
            if (g_txt_slots[si].stamp < g_txt_slots[pick].stamp) pick = si;
        }
        BcTxtCacheSlot *sl = &g_txt_slots[pick];
        if (sl->cap < need) {
            uint8_t *cb = (uint8_t *)realloc(sl->bgra, need);
            if (cb) { sl->bgra = cb; sl->cap = need; }
        }
        if (sl->bgra && sl->cap >= need) {
            memcpy(sl->bgra, dst, need);
            strncpy_s(sl->utf8, sizeof(sl->utf8), utf8, _TRUNCATE);
            sl->px = font_px;
            sl->font = fi;
            sl->col = color_rgba;
            sl->w = w;
            sl->h = h;
            sl->stamp = g_txt_clock;
        }
        ReleaseSRWLockExclusive(&g_txt_cache_lock);
        SelectObject(hdc, old_bmp);
        *out_w = w;
        *out_h = h;
        ok = true;
    }
    if (bmp) DeleteObject(bmp);
    if (old_font) SelectObject(hdc, old_font);
    if (font) DeleteObject(font);
    DeleteDC(hdc);
    return ok;
}

typedef struct BcImgCacheSlot {
    char path[512];
    uint8_t *bgra;
    size_t cap;
    uint32_t w;
    uint32_t h;
    uint32_t stamp;
    bool failed;
} BcImgCacheSlot;

static SRWLOCK g_img_cache_lock = SRWLOCK_INIT;
static BcImgCacheSlot g_img_slots[4] = {0};
static uint32_t g_img_clock = 0;

static void clean_img_path(const char *in, char *out, size_t out_sz) {
    if (!in || !out || out_sz == 0) return;
    const char *s = in;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == '"') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == '"')) len--;
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

bool bc_load_image_bgra(const char *utf8_path, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h) {
    if (!utf8_path || !utf8_path[0] || !buf || !cap_bytes || !out_w || !out_h) return false;
    char cpath[512];
    clean_img_path(utf8_path, cpath, sizeof(cpath));
    if (!cpath[0]) return false;

    AcquireSRWLockShared(&g_img_cache_lock);
    for (int si = 0; si < 4; si++) {
        BcImgCacheSlot *sl = &g_img_slots[si];
        if (sl->path[0] && strncmp(sl->path, cpath, sizeof(sl->path) - 1) == 0) {
            if (sl->failed) {
                ReleaseSRWLockShared(&g_img_cache_lock);
                return false;
            }
            if (sl->bgra && sl->w >= 2 && sl->h >= 2) {
                size_t need = (size_t)sl->w * (size_t)sl->h * 4;
                if (*cap_bytes < need) {
                    uint8_t *nb = (uint8_t *)realloc(*buf, need);
                    if (!nb) { ReleaseSRWLockShared(&g_img_cache_lock); return false; }
                    *buf = nb;
                    *cap_bytes = need;
                }
                memcpy(*buf, sl->bgra, need);
                *out_w = sl->w;
                *out_h = sl->h;
                ReleaseSRWLockShared(&g_img_cache_lock);
                return true;
            }
        }
    }
    ReleaseSRWLockShared(&g_img_cache_lock);

    wchar_t wpath[512];
    int wn = MultiByteToWideChar(CP_UTF8, 0, cpath, -1, wpath, 511);
    if (wn <= 1) return false;

    IWICImagingFactory *fac = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *conv = NULL;
    bool ok = false;
    UINT w = 0, h = 0;

    if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&fac)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(fac, wpath, NULL, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &frame)) &&
        SUCCEEDED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) &&
        w >= 2 && h >= 2) {
        IWICBitmapSource *src_img = (IWICBitmapSource *)frame;
        if (w > 3840 || h > 2160) {
            double sx = 3840.0 / (double)w;
            double sy = 2160.0 / (double)h;
            double sc = sx < sy ? sx : sy;
            UINT nw = (UINT)((double)w * sc);
            UINT nh = (UINT)((double)h * sc);
            if (nw < 2) nw = 2;
            if (nh < 2) nh = 2;
            if (SUCCEEDED(IWICImagingFactory_CreateBitmapScaler(fac, &scaler)) &&
                SUCCEEDED(IWICBitmapScaler_Initialize(scaler, src_img, nw, nh, WICBitmapInterpolationModeFant))) {
                src_img = (IWICBitmapSource *)scaler;
                w = nw;
                h = nh;
            }
        }
        if (SUCCEEDED(IWICImagingFactory_CreateFormatConverter(fac, &conv)) &&
            SUCCEEDED(IWICFormatConverter_Initialize(conv, src_img, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) {
            size_t need = (size_t)w * (size_t)h * 4;
            AcquireSRWLockExclusive(&g_img_cache_lock);
            g_img_clock++;
            int pick = 0;
            for (int si = 0; si < 4; si++) {
                if (!g_img_slots[si].path[0]) { pick = si; break; }
                if (g_img_slots[si].stamp < g_img_slots[pick].stamp) pick = si;
            }
            BcImgCacheSlot *sl = &g_img_slots[pick];
            if (sl->cap < need) {
                uint8_t *nb = (uint8_t *)realloc(sl->bgra, need);
                if (nb) { sl->bgra = nb; sl->cap = need; }
            }
            if (sl->bgra && sl->cap >= need &&
                SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, w * 4, (UINT)need, sl->bgra))) {
                strncpy_s(sl->path, sizeof(sl->path), cpath, _TRUNCATE);
                sl->w = w;
                sl->h = h;
                sl->failed = false;
                sl->stamp = g_img_clock;
                if (*cap_bytes < need) {
                    uint8_t *nb = (uint8_t *)realloc(*buf, need);
                    if (nb) { *buf = nb; *cap_bytes = need; }
                }
                if (*buf && *cap_bytes >= need) {
                    memcpy(*buf, sl->bgra, need);
                    *out_w = w;
                    *out_h = h;
                    ok = true;
                }
            }
            ReleaseSRWLockExclusive(&g_img_cache_lock);
        }
    }

    if (!ok) {
        AcquireSRWLockExclusive(&g_img_cache_lock);
        g_img_clock++;
        int pick = 0;
        for (int si = 0; si < 4; si++) {
            if (!g_img_slots[si].path[0]) { pick = si; break; }
            if (g_img_slots[si].stamp < g_img_slots[pick].stamp) pick = si;
        }
        BcImgCacheSlot *sl = &g_img_slots[pick];
        strncpy_s(sl->path, sizeof(sl->path), cpath, _TRUNCATE);
        sl->failed = true;
        sl->w = 0;
        sl->h = 0;
        sl->stamp = g_img_clock;
        ReleaseSRWLockExclusive(&g_img_cache_lock);
    }

    if (conv) IWICFormatConverter_Release(conv);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (fac) IWICImagingFactory_Release(fac);
    return ok;
}

void bc_bgra_to_rgba(const uint8_t *bgra, size_t byte_len, uint8_t *rgba) {
    size_t n = byte_len & ~3ULL;
    for (size_t i = 0; i < n; i += 4) {
        rgba[i] = bgra[i + 2];
        rgba[i + 1] = bgra[i + 1];
        rgba[i + 2] = bgra[i];
        rgba[i + 3] = 255;
    }
}

void bc_bgra_to_nv12(const uint8_t *bgra, uint32_t width, uint32_t height, uint8_t *nv12) {
    size_t w = width & ~1u;
    size_t h = height & ~1u;
    size_t y_size = w * h;
    for (size_t r = 0; r < h; r++) {
        const uint8_t *srow = bgra + r * w * 4;
        uint8_t *yrow = nv12 + r * w;
        for (size_t c = 0; c < w; c++) {
            int b = srow[c * 4];
            int g = srow[c * 4 + 1];
            int rv = srow[c * 4 + 2];
            int y = ((66 * rv + 129 * g + 25 * b + 128) >> 8) + 16;
            if (y < 16) y = 16; else if (y > 235) y = 235;
            yrow[c] = (uint8_t)y;
        }
    }
    uint8_t *uv_base = nv12 + y_size;
    for (size_t r = 0; r < h; r += 2) {
        uint8_t *uvrow = uv_base + (r / 2) * w;
        const uint8_t *r0 = bgra + r * w * 4;
        const uint8_t *r1 = bgra + (r + 1) * w * 4;
        for (size_t c = 0; c < w; c += 2) {
            size_t o = c * 4;
            int b = (r0[o] + r0[o + 4] + r1[o] + r1[o + 4]) >> 2;
            int g = (r0[o + 1] + r0[o + 5] + r1[o + 1] + r1[o + 5]) >> 2;
            int rv = (r0[o + 2] + r0[o + 6] + r1[o + 2] + r1[o + 6]) >> 2;
            int u = ((-38 * rv - 74 * g + 112 * b + 128) >> 8) + 128;
            int v = ((112 * rv - 94 * g - 18 * b + 128) >> 8) + 128;
            if (u < 16) u = 16; else if (u > 240) u = 240;
            if (v < 16) v = 16; else if (v > 240) v = 240;
            uvrow[c] = (uint8_t)u;
            uvrow[c + 1] = (uint8_t)v;
        }
    }
}
