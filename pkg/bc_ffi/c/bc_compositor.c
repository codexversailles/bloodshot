#include "bc_internal.h"
#include <d3d11.h>
#include <d3dcompiler.h>

typedef struct CompLayerCB {
    float dst_rect[4];
    float uv_rect[4];
    float params[4];
    float shape[4];
    float border_color[4];
} CompLayerCB;

typedef struct CompTransCB {
    float params[4];
} CompTransCB;

static const char *g_vs_quad =
    "cbuffer CB : register(b0) { float4 dst_rect; float4 uv_rect; float4 params; float4 shape; float4 border_color; };"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 local : TEXCOORD1; };"
    "VSOut main(uint id : SV_VertexID) {"
    "  float2 c = float2((id == 1 || id == 3) ? 1.0 : 0.0, (id >= 2) ? 1.0 : 0.0);"
    "  float2 p = dst_rect.xy + c * dst_rect.zw;"
    "  VSOut o;"
    "  o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);"
    "  o.uv = uv_rect.xy + c * uv_rect.zw;"
    "  o.local = c * shape.zw;"
    "  return o;"
    "}";

static const char *g_ps_layer =
    "cbuffer CB : register(b0) { float4 dst_rect; float4 uv_rect; float4 params; float4 shape; float4 border_color; };"
    "Texture2D tex0 : register(t0);"
    "SamplerState samp0 : register(s0);"
    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float2 local : TEXCOORD1) : SV_Target {"
    "  float blur = params.y;"
    "  float4 col = tex0.Sample(samp0, uv);"
    "  if (blur > 1.5) {"
    "    float2 s = params.zw;"
    "    col = tex0.Sample(samp0, uv) * 0.25"
    "      + (tex0.Sample(samp0, uv + float2(s.x, 0.0)) + tex0.Sample(samp0, uv - float2(s.x, 0.0))"
    "      +  tex0.Sample(samp0, uv + float2(0.0, s.y)) + tex0.Sample(samp0, uv - float2(0.0, s.y))) * 0.125"
    "      + (tex0.Sample(samp0, uv + s) + tex0.Sample(samp0, uv - s)"
    "      +  tex0.Sample(samp0, uv + float2(s.x, -s.y)) + tex0.Sample(samp0, uv + float2(-s.x, s.y))) * 0.0625;"
    "    col.rgb *= params.x;"
    "    col.a = 1.0;"
    "    return col;"
    "  } else if (blur > 0.001) {"
    "    float dx = blur * 0.0025;"
    "    col = col * 0.50 + tex0.Sample(samp0, uv + float2(dx, 0.0)) * 0.25 + tex0.Sample(samp0, uv - float2(dx, 0.0)) * 0.25;"
    "  }"
    "  col.a *= params.x;"
    "  if (shape.x > 0.01 || shape.y > 0.01) {"
    "    float2 half_size = shape.zw * 0.5;"
    "    float radius = min(shape.x, min(half_size.x, half_size.y));"
    "    float2 q = abs(local - half_size) - half_size + radius;"
    "    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;"
    "    if (shape.y > 0.01) {"
    "      float b = smoothstep(-shape.y - 0.5, -shape.y + 0.5, d);"
    "      col.rgb = lerp(col.rgb, border_color.rgb, b);"
    "      col.a = lerp(col.a, border_color.a * params.x, b);"
    "    }"
    "    col.a *= (1.0 - smoothstep(-0.5, 0.5, d));"
    "  }"
    "  return col;"
    "}";

static const char *g_vs_full =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };"
    "VSOut main(uint id : SV_VertexID) {"
    "  float2 uv = float2((id << 1) & 2, id & 2);"
    "  VSOut o;"
    "  o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);"
    "  o.uv = uv;"
    "  return o;"
    "}";

static const char *g_ps_trans =
    "cbuffer TB : register(b0) { float4 params; };"
    "Texture2D texA : register(t0);"
    "Texture2D texB : register(t1);"
    "SamplerState samp0 : register(s0);"
    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {"
    "  float kind = params.x;"
    "  float t = saturate(params.y);"
    "  if (kind < 0.5) return (t < 0.5) ? texA.Sample(samp0, uv) : texB.Sample(samp0, uv);"
    "  if (kind < 1.5) return lerp(texA.Sample(samp0, uv), texB.Sample(samp0, uv), t);"
    "  float u_a = uv.x + t;"
    "  float u_b = uv.x - (1.0 - t);"
    "  if (u_a <= 1.0) return texA.Sample(samp0, float2(u_a, uv.y));"
    "  return texB.Sample(samp0, float2(saturate(u_b), uv.y));"
    "}";

struct BcCompositor {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    uint32_t width;
    uint32_t height;
    ID3D11Texture2D *canvas[3];
    ID3D11RenderTargetView *rtv[3];
    ID3D11ShaderResourceView *srv[3];
    ID3D11Texture2D *blur_tex[2];
    ID3D11RenderTargetView *blur_rtv[2];
    ID3D11ShaderResourceView *blur_srv[2];
    uint32_t blur_w;
    uint32_t blur_h;
    uint32_t active_slot;
    ID3D11Texture2D *staging[2];
    uint32_t staging_idx;
    bool staging_primed;
    ID3D11Texture2D *upload_tex[8];
    ID3D11ShaderResourceView *upload_srv[8];
    uint32_t upload_w[8];
    uint32_t upload_h[8];
    uint32_t upload_stamp[8];
    uint32_t upload_clock;
    const uint8_t *last_bgra;
    uint32_t last_sw;
    uint32_t last_sh;
    int last_uslot;
    ID3D11VertexShader *vs_quad;
    ID3D11PixelShader *ps_layer;
    ID3D11VertexShader *vs_full;
    ID3D11PixelShader *ps_trans;
    ID3D11Buffer *cb_layer;
    ID3D11Buffer *cb_trans;
    ID3D11SamplerState *sampler;
    ID3D11BlendState *blend;
    bool ready;
};

static ID3DBlob *compile_hlsl(const char *src, const char *entry, const char *target) {
    ID3DBlob *code = NULL;
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr)) {
        if (code) ID3D10Blob_Release(code);
        return NULL;
    }
    return code;
}

BcCompositor *bc_comp_create(void *d3d_device, uint32_t width, uint32_t height) {
    if (!d3d_device || width < 2 || height < 2) return NULL;
    BcCompositor *c = (BcCompositor *)calloc(1, sizeof(BcCompositor));
    if (!c) return NULL;
    c->dev = (ID3D11Device *)d3d_device;
    ID3D11Device_AddRef(c->dev);
    ID3D11Device_GetImmediateContext(c->dev, &c->ctx);
    c->width = width;
    c->height = height;

    ID3DBlob *vsb = compile_hlsl(g_vs_quad, "main", "vs_4_0");
    ID3DBlob *psb = compile_hlsl(g_ps_layer, "main", "ps_4_0");
    ID3DBlob *vfb = compile_hlsl(g_vs_full, "main", "vs_4_0");
    ID3DBlob *ptb = compile_hlsl(g_ps_trans, "main", "ps_4_0");
    if (!vsb || !psb || !vfb || !ptb) {
        if (vsb) ID3D10Blob_Release(vsb);
        if (psb) ID3D10Blob_Release(psb);
        if (vfb) ID3D10Blob_Release(vfb);
        if (ptb) ID3D10Blob_Release(ptb);
        bc_comp_destroy(c);
        return NULL;
    }
    HRESULT hr = S_OK;
    hr |= ID3D11Device_CreateVertexShader(c->dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &c->vs_quad);
    hr |= ID3D11Device_CreatePixelShader(c->dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &c->ps_layer);
    hr |= ID3D11Device_CreateVertexShader(c->dev, ID3D10Blob_GetBufferPointer(vfb), ID3D10Blob_GetBufferSize(vfb), NULL, &c->vs_full);
    hr |= ID3D11Device_CreatePixelShader(c->dev, ID3D10Blob_GetBufferPointer(ptb), ID3D10Blob_GetBufferSize(ptb), NULL, &c->ps_trans);
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    ID3D10Blob_Release(vfb);
    ID3D10Blob_Release(ptb);
    if (FAILED(hr)) { bc_comp_destroy(c); return NULL; }

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 3; i++) {
        if (FAILED(ID3D11Device_CreateTexture2D(c->dev, &td, NULL, &c->canvas[i]))) { bc_comp_destroy(c); return NULL; }
        if (FAILED(ID3D11Device_CreateRenderTargetView(c->dev, (ID3D11Resource *)c->canvas[i], NULL, &c->rtv[i]))) { bc_comp_destroy(c); return NULL; }
        if (FAILED(ID3D11Device_CreateShaderResourceView(c->dev, (ID3D11Resource *)c->canvas[i], NULL, &c->srv[i]))) { bc_comp_destroy(c); return NULL; }
    }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (int i = 0; i < 2; i++) {
        if (FAILED(ID3D11Device_CreateTexture2D(c->dev, &sd, NULL, &c->staging[i]))) { bc_comp_destroy(c); return NULL; }
    }

    D3D11_BUFFER_DESC cbd = {0};
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    cbd.ByteWidth = sizeof(CompLayerCB);
    if (FAILED(ID3D11Device_CreateBuffer(c->dev, &cbd, NULL, &c->cb_layer))) { bc_comp_destroy(c); return NULL; }
    cbd.ByteWidth = sizeof(CompTransCB);
    if (FAILED(ID3D11Device_CreateBuffer(c->dev, &cbd, NULL, &c->cb_trans))) { bc_comp_destroy(c); return NULL; }

    D3D11_SAMPLER_DESC smd = {0};
    smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    smd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    smd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(c->dev, &smd, &c->sampler))) { bc_comp_destroy(c); return NULL; }

    D3D11_BLEND_DESC bd = {0};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(ID3D11Device_CreateBlendState(c->dev, &bd, &c->blend))) { bc_comp_destroy(c); return NULL; }

    c->ready = true;
    return c;
}

void bc_comp_destroy(BcCompositor *c) {
    if (!c) return;
    if (c->blend) ID3D11BlendState_Release(c->blend);
    if (c->sampler) ID3D11SamplerState_Release(c->sampler);
    if (c->cb_trans) ID3D11Buffer_Release(c->cb_trans);
    if (c->cb_layer) ID3D11Buffer_Release(c->cb_layer);
    if (c->ps_trans) ID3D11PixelShader_Release(c->ps_trans);
    if (c->vs_full) ID3D11VertexShader_Release(c->vs_full);
    if (c->ps_layer) ID3D11PixelShader_Release(c->ps_layer);
    if (c->vs_quad) ID3D11VertexShader_Release(c->vs_quad);
    for (int i = 0; i < 8; i++) {
        if (c->upload_srv[i]) ID3D11ShaderResourceView_Release(c->upload_srv[i]);
        if (c->upload_tex[i]) ID3D11Texture2D_Release(c->upload_tex[i]);
    }
    for (int i = 0; i < 2; i++) {
        if (c->staging[i]) ID3D11Texture2D_Release(c->staging[i]);
    }
    for (int i = 0; i < 2; i++) {
        if (c->blur_srv[i]) ID3D11ShaderResourceView_Release(c->blur_srv[i]);
        if (c->blur_rtv[i]) ID3D11RenderTargetView_Release(c->blur_rtv[i]);
        if (c->blur_tex[i]) ID3D11Texture2D_Release(c->blur_tex[i]);
    }
    for (int i = 0; i < 3; i++) {
        if (c->srv[i]) ID3D11ShaderResourceView_Release(c->srv[i]);
        if (c->rtv[i]) ID3D11RenderTargetView_Release(c->rtv[i]);
        if (c->canvas[i]) ID3D11Texture2D_Release(c->canvas[i]);
    }
    if (c->ctx) ID3D11DeviceContext_Release(c->ctx);
    if (c->dev) ID3D11Device_Release(c->dev);
    free(c);
}

void bc_comp_begin(BcCompositor *c, uint32_t slot) {
    if (!c || !c->ready || slot >= 3) return;
    c->active_slot = slot;
    c->last_bgra = NULL;
    c->last_uslot = -1;
    const float clear_col[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)c->width, (float)c->height, 0.0f, 1.0f };
    ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 1, &c->rtv[slot], NULL);
    ID3D11DeviceContext_ClearRenderTargetView(c->ctx, c->rtv[slot], clear_col);
    ID3D11DeviceContext_RSSetViewports(c->ctx, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(c->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_IASetInputLayout(c->ctx, NULL);
    const float bf[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ID3D11DeviceContext_OMSetBlendState(c->ctx, c->blend, bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_PSSetSamplers(c->ctx, 0, 1, &c->sampler);
}

static int ensure_upload_slot(BcCompositor *c, uint32_t w, uint32_t h) {
    c->upload_clock++;
    for (int i = 0; i < 8; i++) {
        if (c->upload_tex[i] && c->upload_w[i] == w && c->upload_h[i] == h) {
            c->upload_stamp[i] = c->upload_clock;
            return i;
        }
    }
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (!c->upload_tex[i]) { slot = i; break; }
        if (c->upload_stamp[i] < c->upload_stamp[slot]) slot = i;
    }
    if (c->upload_srv[slot]) { ID3D11ShaderResourceView_Release(c->upload_srv[slot]); c->upload_srv[slot] = NULL; }
    if (c->upload_tex[slot]) { ID3D11Texture2D_Release(c->upload_tex[slot]); c->upload_tex[slot] = NULL; }
    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateTexture2D(c->dev, &td, NULL, &c->upload_tex[slot]))) return -1;
    if (FAILED(ID3D11Device_CreateShaderResourceView(c->dev, (ID3D11Resource *)c->upload_tex[slot], NULL, &c->upload_srv[slot]))) return -1;
    c->upload_w[slot] = w;
    c->upload_h[slot] = h;
    c->upload_stamp[slot] = c->upload_clock;
    return slot;
}

static bool ensure_blur_targets(BcCompositor *c) {
    uint32_t sw = c->width / 10;
    uint32_t sh = c->height / 10;
    if (sw < 2) sw = 2;
    if (sh < 2) sh = 2;
    if (c->blur_tex[0] && c->blur_tex[1] && c->blur_w == sw && c->blur_h == sh) return true;
    for (int i = 0; i < 2; i++) {
        if (c->blur_srv[i]) { ID3D11ShaderResourceView_Release(c->blur_srv[i]); c->blur_srv[i] = NULL; }
        if (c->blur_rtv[i]) { ID3D11RenderTargetView_Release(c->blur_rtv[i]); c->blur_rtv[i] = NULL; }
        if (c->blur_tex[i]) { ID3D11Texture2D_Release(c->blur_tex[i]); c->blur_tex[i] = NULL; }
    }
    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = sw;
    td.Height = sh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; i++) {
        if (FAILED(ID3D11Device_CreateTexture2D(c->dev, &td, NULL, &c->blur_tex[i]))) return false;
        if (FAILED(ID3D11Device_CreateRenderTargetView(c->dev, (ID3D11Resource *)c->blur_tex[i], NULL, &c->blur_rtv[i]))) return false;
        if (FAILED(ID3D11Device_CreateShaderResourceView(c->dev, (ID3D11Resource *)c->blur_tex[i], NULL, &c->blur_srv[i]))) return false;
    }
    c->blur_w = sw;
    c->blur_h = sh;
    return true;
}

static void draw_blur_pass(
    BcCompositor *c,
    ID3D11RenderTargetView *rtv,
    uint32_t vp_w,
    uint32_t vp_h,
    ID3D11ShaderResourceView *srv,
    float u0, float v0, float us, float vs,
    float sx, float sy,
    float tint
) {
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)vp_w, (float)vp_h, 0.0f, 1.0f };
    ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(c->ctx, 1, &vp);
    D3D11_MAPPED_SUBRESOURCE cm = {0};
    if (SUCCEEDED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->cb_layer, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
        CompLayerCB *cb_data = (CompLayerCB *)cm.pData;
        cb_data->dst_rect[0] = 0.0f;
        cb_data->dst_rect[1] = 0.0f;
        cb_data->dst_rect[2] = 1.0f;
        cb_data->dst_rect[3] = 1.0f;
        cb_data->uv_rect[0] = u0;
        cb_data->uv_rect[1] = v0;
        cb_data->uv_rect[2] = us;
        cb_data->uv_rect[3] = vs;
        cb_data->params[0] = tint;
        cb_data->params[1] = 2.0f;
        cb_data->params[2] = sx;
        cb_data->params[3] = sy;
        ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->cb_layer, 0);
    }
    ID3D11DeviceContext_VSSetShader(c->ctx, c->vs_quad, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c->ctx, c->ps_layer, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(c->ctx, 0, 1, &c->cb_layer);
    ID3D11DeviceContext_PSSetConstantBuffers(c->ctx, 0, 1, &c->cb_layer);
    ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &srv);
    ID3D11DeviceContext_Draw(c->ctx, 4, 0);
    ID3D11ShaderResourceView *null_srv = NULL;
    ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &null_srv);
}

void bc_comp_draw_bgra(
    BcCompositor *c,
    const uint8_t *bgra,
    uint32_t sw,
    uint32_t sh,
    float x, float y, float w, float h,
    float cl, float ct, float cr, float cb,
    float opacity,
    float blur_strength,
    bool flip_h,
    float radius,
    float border_w,
    uint32_t border_rgba
) {
    if (!c || !c->ready || !bgra || sw < 2 || sh < 2 || w <= 1.0f || h <= 1.0f) return;
    int uslot = -1;
    ID3D11ShaderResourceView *usrv = NULL;
    if (c->last_uslot >= 0 && c->last_bgra == bgra && c->last_sw == sw && c->last_sh == sh && c->upload_srv[c->last_uslot]) {
        uslot = c->last_uslot;
        usrv = c->upload_srv[uslot];
    } else {
        uslot = ensure_upload_slot(c, sw, sh);
        if (uslot < 0) return;
        ID3D11Texture2D *utex = c->upload_tex[uslot];
        usrv = c->upload_srv[uslot];
        D3D11_MAPPED_SUBRESOURCE map = {0};
        if (FAILED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)utex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return;
        size_t row_bytes = (size_t)sw * 4;
        if (map.RowPitch == row_bytes) {
            memcpy(map.pData, bgra, row_bytes * (size_t)sh);
        } else {
            uint8_t *dst = (uint8_t *)map.pData;
            for (uint32_t r = 0; r < sh; r++) {
                memcpy(dst + (size_t)r * map.RowPitch, bgra + (size_t)r * row_bytes, row_bytes);
            }
        }
        ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)utex, 0);
        c->last_bgra = bgra;
        c->last_sw = sw;
        c->last_sh = sh;
        c->last_uslot = uslot;
    }

    if (blur_strength > 1.5f && ensure_blur_targets(c)) {
        float u_span = (1.0f - cl - cr) > 0.01f ? (1.0f - cl - cr) : 0.01f;
        float v_span = (1.0f - ct - cb) > 0.01f ? (1.0f - ct - cb) : 0.01f;
        float src_ar = ((float)sw * u_span) / ((float)sh * v_span);
        float dst_ar = (float)c->blur_w / (float)c->blur_h;
        float bcl = cl;
        float bct = ct;
        if (src_ar > dst_ar) {
            float nu = u_span * (dst_ar / src_ar);
            bcl += (u_span - nu) * 0.5f;
            u_span = nu;
        } else if (src_ar < dst_ar) {
            float nv = v_span * (src_ar / dst_ar);
            bct += (v_span - nv) * 0.5f;
            v_span = nv;
        }
        float u0 = flip_h ? (bcl + u_span) : bcl;
        float us = flip_h ? -u_span : u_span;
        float sx0 = u_span / (float)c->blur_w;
        float sy0 = v_span / (float)c->blur_h;
        float tx = 1.5f / (float)c->blur_w;
        float ty = 1.5f / (float)c->blur_h;
        draw_blur_pass(c, c->blur_rtv[0], c->blur_w, c->blur_h, usrv, u0, bct, us, v_span, sx0, sy0, 1.0f);
        draw_blur_pass(c, c->blur_rtv[1], c->blur_w, c->blur_h, c->blur_srv[0], 0.0f, 0.0f, 1.0f, 1.0f, tx, ty, 1.0f);
        draw_blur_pass(c, c->rtv[c->active_slot], c->width, c->height, c->blur_srv[1], 0.0f, 0.0f, 1.0f, 1.0f, tx, ty, 0.70f);
        return;
    }

    D3D11_MAPPED_SUBRESOURCE cm = {0};
    if (SUCCEEDED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->cb_layer, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
        CompLayerCB *cb_data = (CompLayerCB *)cm.pData;
        cb_data->dst_rect[0] = x / 1920.0f;
        cb_data->dst_rect[1] = y / 1080.0f;
        cb_data->dst_rect[2] = w / 1920.0f;
        cb_data->dst_rect[3] = h / 1080.0f;
        float u_span = (1.0f - cl - cr) > 0.01f ? (1.0f - cl - cr) : 0.01f;
        if (flip_h) {
            cb_data->uv_rect[0] = cl + u_span;
            cb_data->uv_rect[2] = -u_span;
        } else {
            cb_data->uv_rect[0] = cl;
            cb_data->uv_rect[2] = u_span;
        }
        cb_data->uv_rect[1] = ct;
        cb_data->uv_rect[3] = (1.0f - ct - cb) > 0.01f ? (1.0f - ct - cb) : 0.01f;
        cb_data->params[0] = opacity < 0.0f ? 0.0f : (opacity > 1.0f ? 1.0f : opacity);
        cb_data->params[1] = blur_strength;
        cb_data->params[2] = 0.0f;
        cb_data->params[3] = 0.0f;
        float px_w = (w / 1920.0f) * (float)c->width;
        float px_h = (h / 1080.0f) * (float)c->height;
        float px_scale = (float)c->width / 1920.0f;
        if ((float)c->height / 1080.0f < px_scale) px_scale = (float)c->height / 1080.0f;
        cb_data->shape[0] = (radius > 0.0f ? radius : 0.0f) * px_scale;
        cb_data->shape[1] = (border_w > 0.0f ? border_w : 0.0f) * px_scale;
        cb_data->shape[2] = px_w > 1.0f ? px_w : 1.0f;
        cb_data->shape[3] = px_h > 1.0f ? px_h : 1.0f;
        cb_data->border_color[0] = (float)((border_rgba >> 24) & 0xFFu) / 255.0f;
        cb_data->border_color[1] = (float)((border_rgba >> 16) & 0xFFu) / 255.0f;
        cb_data->border_color[2] = (float)((border_rgba >> 8) & 0xFFu) / 255.0f;
        cb_data->border_color[3] = (float)(border_rgba & 0xFFu) / 255.0f;
        ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->cb_layer, 0);
    }

    ID3D11DeviceContext_VSSetShader(c->ctx, c->vs_quad, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c->ctx, c->ps_layer, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(c->ctx, 0, 1, &c->cb_layer);
    ID3D11DeviceContext_PSSetConstantBuffers(c->ctx, 0, 1, &c->cb_layer);
    ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &usrv);
    ID3D11DeviceContext_Draw(c->ctx, 4, 0);
    ID3D11ShaderResourceView *null_srv = NULL;
    ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &null_srv);
}

bool bc_comp_transition_read_bgra(
    BcCompositor *c,
    uint32_t from_slot,
    uint32_t to_slot,
    uint32_t out_slot,
    uint32_t kind,
    float t,
    uint8_t **out_buf,
    size_t *out_cap
) {
    if (!c || !c->ready || from_slot >= 3 || to_slot >= 3 || out_slot >= 3 || !out_buf || !out_cap) return false;
    uint32_t read_slot = to_slot;
    if (from_slot != to_slot && t < 0.999f) {
        D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)c->width, (float)c->height, 0.0f, 1.0f };
        ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 1, &c->rtv[out_slot], NULL);
        ID3D11DeviceContext_OMSetBlendState(c->ctx, NULL, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_RSSetViewports(c->ctx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(c->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetInputLayout(c->ctx, NULL);

        D3D11_MAPPED_SUBRESOURCE cm = {0};
        if (SUCCEEDED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->cb_trans, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
            CompTransCB *tb = (CompTransCB *)cm.pData;
            tb->params[0] = (float)kind;
            tb->params[1] = t;
            tb->params[2] = 0.0f;
            tb->params[3] = 0.0f;
            ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->cb_trans, 0);
        }
        ID3D11ShaderResourceView *srvs[2] = { c->srv[from_slot], c->srv[to_slot] };
        ID3D11DeviceContext_VSSetShader(c->ctx, c->vs_full, NULL, 0);
        ID3D11DeviceContext_PSSetShader(c->ctx, c->ps_trans, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(c->ctx, 0, 1, &c->cb_trans);
        ID3D11DeviceContext_PSSetSamplers(c->ctx, 0, 1, &c->sampler);
        ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 2, srvs);
        ID3D11DeviceContext_Draw(c->ctx, 3, 0);
        ID3D11ShaderResourceView *nulls[2] = { NULL, NULL };
        ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 2, nulls);
        read_slot = out_slot;
    }

    if (!c->staging_primed) {
        ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->staging[0], (ID3D11Resource *)c->canvas[read_slot]);
        c->staging_idx = 0u;
        c->staging_primed = true;
    }
    uint32_t rd = c->staging_idx & 1u;
    uint32_t wr = rd ^ 1u;
    D3D11_MAPPED_SUBRESOURCE map = {0};
    HRESULT mhr = ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->staging[rd], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
    if (FAILED(mhr)) return false;
    size_t row_bytes = (size_t)c->width * 4;
    size_t need = row_bytes * (size_t)c->height;
    if (*out_cap < need) {
        uint8_t *nb = (uint8_t *)realloc(*out_buf, need);
        if (!nb) { ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->staging[rd], 0); return false; }
        *out_buf = nb;
        *out_cap = need;
    }
    const uint8_t *src = (const uint8_t *)map.pData;
    if (map.RowPitch == row_bytes) {
        memcpy(*out_buf, src, need);
    } else {
        for (uint32_t r = 0; r < c->height; r++) {
            memcpy(*out_buf + (size_t)r * row_bytes, src + (size_t)r * map.RowPitch, row_bytes);
        }
    }
    ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->staging[rd], 0);
    ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->staging[wr], (ID3D11Resource *)c->canvas[read_slot]);
    c->staging_idx = wr;
    return true;
}
