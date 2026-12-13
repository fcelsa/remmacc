#define COBJMACROS
#include "render.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <d3d11_4.h>
#include <stdio.h>

struct renderer {
    HWND hwnd;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain1 *sc;
    ID3D11RenderTargetView *rtv;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps, *ps_bicubic;
    ID3D11SamplerState *smp_linear, *smp_point;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    int tw, th;          /* texture size */
    /* UI layers (bar, connection screen, menus): premultiplied BGRA, blended at 1:1, in index order */
    ID3D11PixelShader *ps_overlay;
    /* video source (remmacc server): NV12 texture sampled as R8 (Y) and R8G8 (CbCr) */
    ID3D11PixelShader *ps_nv12, *ps_nv12_full;
    ID3D11RasterizerState *rs_scissor;
    ID3D11Texture2D *vtex;
    ID3D11ShaderResourceView *vsrv[2];
    int vw, vh, vtw, vth;
    bool vfull, video;
    ID3D11BlendState *blend;
    struct layer {
        ID3D11Texture2D *tex;
        ID3D11ShaderResourceView *srv;
        int w, h, x, y;
        int dw, dh;          /* drawn size; 0 = 1:1 */
        bool show;
    } layer[RENDER_LAYERS];
    float clear[4];
    int bw, bh;          /* back buffer size */
    int filter;          /* 0 bicubic, 1 bilinear, 2 nearest */
    /* recording (render_capture): one render target, two staging textures read back a call late */
    ID3D11Texture2D *cap_rt, *cap_st[2];
    ID3D11RenderTargetView *cap_rtv;
    int cap_w, cap_h, cap_i;
    bool cap_full[2];
    rect_t cap_pic[2];
};

/*
 * ps_bicubic ("Nitido"), used when enlarging, e.g. a picture the Mac sent reduced on a slow link:
 *  - Catmull-Rom in 9 bilinear taps (the classic optimisation of the 16-tap filter);
 *  - sharpening: the difference between Catmull-Rom and plain bilinear (what bilinear would
 *    blur away) is added again, SHARP times;
 *  - anti-ringing: the result stays within the 4 source texels around the point. Overshoot from
 *    the cubic and the sharpening would otherwise draw light and dark halos around glyphs; here
 *    an edge can only get steeper, never brighter or darker than its own pixels.
 */
static const char k_shader[] =
    "#define SHARP 0.6\n"
    "Texture2D tex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "  VSOut o; float2 uv = float2((id << 1) & 2, id & 2);\n"
    "  o.uv = uv; o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float4 ps_main(VSOut i) : SV_Target { return float4(tex.Sample(smp, i.uv).rgb, 1); }\n"
    "float4 ps_overlay(VSOut i) : SV_Target { return tex.Sample(smp, i.uv); }\n"
    /* NV12, BT.709: tex = Y plane (t0, sampler s0), tuv = CbCr plane (t1, always bilinear, s1) */
    "Texture2D tuv : register(t1);\n"
    "SamplerState smp_lin : register(s1);\n"
    "float4 rgb709(float y, float2 c) {\n"
    "  return float4(saturate(float3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x)), 1); }\n"
    "float4 ps_nv12(VSOut i) : SV_Target {\n"
    "  float y = (tex.Sample(smp, i.uv).r - 16.0 / 255.0) * (255.0 / 219.0);\n"
    "  float2 c = (tuv.Sample(smp_lin, i.uv).rg - 128.0 / 255.0) * (255.0 / 224.0);\n"
    "  return rgb709(y, c); }\n"
    "float4 ps_nv12_full(VSOut i) : SV_Target {\n"
    "  return rgb709(tex.Sample(smp, i.uv).r, tuv.Sample(smp_lin, i.uv).rg - 128.0 / 255.0); }\n"
    "float4 ps_bicubic(VSOut i) : SV_Target {\n"
    "  float2 size; tex.GetDimensions(size.x, size.y);\n"
    "  float2 p = i.uv * size; float2 t1 = floor(p - 0.5) + 0.5; float2 f = p - t1;\n"
    "  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "  float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "  float2 w12 = w1 + w2; float2 t12 = (t1 + w2 / w12) / size;\n"
    "  float2 t0 = (t1 - 1.0) / size; float2 t3 = (t1 + 2.0) / size;\n"
    "  float3 c = 0;\n"
    "  c += tex.Sample(smp, float2(t0.x, t0.y)).rgb * w0.x * w0.y;\n"
    "  c += tex.Sample(smp, float2(t12.x, t0.y)).rgb * w12.x * w0.y;\n"
    "  c += tex.Sample(smp, float2(t3.x, t0.y)).rgb * w3.x * w0.y;\n"
    "  c += tex.Sample(smp, float2(t0.x, t12.y)).rgb * w0.x * w12.y;\n"
    "  c += tex.Sample(smp, float2(t12.x, t12.y)).rgb * w12.x * w12.y;\n"
    "  c += tex.Sample(smp, float2(t3.x, t12.y)).rgb * w3.x * w12.y;\n"
    "  c += tex.Sample(smp, float2(t0.x, t3.y)).rgb * w0.x * w3.y;\n"
    "  c += tex.Sample(smp, float2(t12.x, t3.y)).rgb * w12.x * w3.y;\n"
    "  c += tex.Sample(smp, float2(t3.x, t3.y)).rgb * w3.x * w3.y;\n"
    "  c += SHARP * (c - tex.Sample(smp, i.uv).rgb);\n"
    "  int2 hi = int2(size) - 1, b0 = clamp(int2(t1 - 0.5), 0, hi), b1 = clamp(b0 + 1, 0, hi);\n"
    "  float3 a = tex.Load(int3(b0, 0)).rgb, b = tex.Load(int3(b1.x, b0.y, 0)).rgb;\n"
    "  float3 d = tex.Load(int3(b0.x, b1.y, 0)).rgb, e = tex.Load(int3(b1, 0)).rgb;\n"
    "  return float4(clamp(c, min(min(a, b), min(d, e)), max(max(a, b), max(d, e))), 1); }\n";

#define SAFE_RELEASE(p, T) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)

static bool compile(pD3DCompile fn, const char *entry, const char *target, ID3DBlob **out, char *err, size_t n)
{
    ID3DBlob *errs = NULL;
    HRESULT hr = fn(k_shader, sizeof k_shader - 1, "remmacc", NULL, NULL, entry, target,
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errs);
    if (FAILED(hr)) {
        snprintf(err, n, "Compilazione shader fallita: %s",
                 errs ? (const char *)ID3D10Blob_GetBufferPointer(errs) : "?");
        if (errs) ID3D10Blob_Release(errs);
        return false;
    }
    if (errs) ID3D10Blob_Release(errs);
    return true;
}

static bool create_rtv(renderer *r)
{
    ID3D11Texture2D *bb = NULL;
    HRESULT hr = IDXGISwapChain1_GetBuffer(r->sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
    if (FAILED(hr)) return false;
    hr = ID3D11Device_CreateRenderTargetView(r->dev, (ID3D11Resource *)bb, NULL, &r->rtv);
    ID3D11Texture2D_Release(bb);
    return SUCCEEDED(hr);
}

renderer *render_create(HWND hwnd, char *err, size_t errlen)
{
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    renderer *r = calloc(1, sizeof *r);
    IDXGIDevice1 *dxdev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    ID3DBlob *vsb = NULL, *psb = NULL;
    HMODULE dcomp;
    pD3DCompile compile_fn;
    RECT rc;
    HRESULT hr;
    /*
     * Video support for the server stream's DXVA decoder (vdec_mf.c), which also uses this device
     * from the session thread: the device is multithread-protected, not single-threaded.
     */
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    if (!r) { snprintf(err, errlen, "Memoria insufficiente"); return NULL; }
    r->hwnd = hwnd;
    r->filter = 0;
    r->clear[3] = 1.0f;     /* black */

    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, levels, ARRAY_LEN(levels),
                           D3D11_SDK_VERSION, &r->dev, NULL, &r->ctx);
    if (FAILED(hr))     /* no video support (old driver): the RGB path still works */
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags & ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
                               ARRAY_LEN(levels), D3D11_SDK_VERSION, &r->dev, NULL, &r->ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, flags & ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
                               ARRAY_LEN(levels), D3D11_SDK_VERSION, &r->dev, NULL, &r->ctx);
    if (FAILED(hr)) { snprintf(err, errlen, "D3D11CreateDevice fallito (0x%08lx)", (unsigned long)hr); goto fail; }
    {
        ID3D11Multithread *mt = NULL;
        /* IID_ID3D11Multithread (d3d11_4.h); MinGW declares it but its uuid library lacks it */
        static const GUID iid_mt = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
        if (SUCCEEDED(ID3D11Device_QueryInterface(r->dev, &iid_mt, (void **)&mt))) {
            ID3D11Multithread_SetMultithreadProtected(mt, TRUE);
            ID3D11Multithread_Release(mt);
        }
    }

    if (FAILED(ID3D11Device_QueryInterface(r->dev, &IID_IDXGIDevice1, (void **)&dxdev)) ||
        FAILED(IDXGIDevice1_GetAdapter(dxdev, &adapter)) ||
        FAILED(IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void **)&factory))) {
        snprintf(err, errlen, "DXGI 1.2 non disponibile");
        goto fail;
    }
    IDXGIDevice1_SetMaximumFrameLatency(dxdev, 1);   /* lowest input-to-photon latency */

    GetClientRect(hwnd, &rc);
    r->bw = MAX(1, (int)(rc.right - rc.left));
    r->bh = MAX(1, (int)(rc.bottom - rc.top));
    {
        DXGI_SWAP_CHAIN_DESC1 sd;
        memset(&sd, 0, sizeof sd);
        sd.Width = (UINT)r->bw;
        sd.Height = (UINT)r->bh;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)r->dev, hwnd, &sd, NULL, NULL, &r->sc);
        if (FAILED(hr)) {
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)r->dev, hwnd, &sd, NULL, NULL, &r->sc);
        }
        if (FAILED(hr)) { snprintf(err, errlen, "Creazione swap chain fallita (0x%08lx)", (unsigned long)hr); goto fail; }
        IDXGIFactory2_MakeWindowAssociation(factory, hwnd, DXGI_MWA_NO_ALT_ENTER);
    }
    if (!create_rtv(r)) { snprintf(err, errlen, "Render target non disponibile"); goto fail; }

    /* Shaders are tiny and compiled once at start-up. */
    dcomp = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    compile_fn = dcomp ? (pD3DCompile)(void *)GetProcAddress(dcomp, "D3DCompile") : NULL;
    if (!compile_fn) { snprintf(err, errlen, "d3dcompiler_47.dll non disponibile"); goto fail; }
    if (!compile(compile_fn, "vs_main", "vs_4_0", &vsb, err, errlen) ||
        !compile(compile_fn, "ps_main", "ps_4_0", &psb, err, errlen))
        goto fail;
    if (FAILED(ID3D11Device_CreateVertexShader(r->dev, ID3D10Blob_GetBufferPointer(vsb),
                                               ID3D10Blob_GetBufferSize(vsb), NULL, &r->vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(r->dev, ID3D10Blob_GetBufferPointer(psb),
                                              ID3D10Blob_GetBufferSize(psb), NULL, &r->ps))) {
        snprintf(err, errlen, "Creazione shader fallita");
        goto fail;
    }
    {   /* optional: if the bicubic shader fails, bilinear is used */
        ID3DBlob *bb = NULL;
        char e2[256];
        if (compile(compile_fn, "ps_bicubic", "ps_4_0", &bb, e2, sizeof e2)) {
            ID3D11Device_CreatePixelShader(r->dev, ID3D10Blob_GetBufferPointer(bb), ID3D10Blob_GetBufferSize(bb),
                                           NULL, &r->ps_bicubic);
            ID3D10Blob_Release(bb);
        }
        LOG("render: bicubic shader %s%s", r->ps_bicubic ? "ready" : "unavailable: ", r->ps_bicubic ? "" : e2);
        /* optional: the server's video (NV12) */
        if (compile(compile_fn, "ps_nv12", "ps_4_0", &bb, e2, sizeof e2)) {
            ID3D11Device_CreatePixelShader(r->dev, ID3D10Blob_GetBufferPointer(bb), ID3D10Blob_GetBufferSize(bb), NULL, &r->ps_nv12);
            ID3D10Blob_Release(bb);
        }
        if (compile(compile_fn, "ps_nv12_full", "ps_4_0", &bb, e2, sizeof e2)) {
            ID3D11Device_CreatePixelShader(r->dev, ID3D10Blob_GetBufferPointer(bb), ID3D10Blob_GetBufferSize(bb), NULL,
                                           &r->ps_nv12_full);
            ID3D10Blob_Release(bb);
        }
        {
            D3D11_RASTERIZER_DESC rd;
            memset(&rd, 0, sizeof rd);
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = TRUE;
            rd.ScissorEnable = TRUE;
            ID3D11Device_CreateRasterizerState(r->dev, &rd, &r->rs_scissor);
        }
        /* optional too: without it the full-screen toolbar is simply not drawn */
        if (compile(compile_fn, "ps_overlay", "ps_4_0", &bb, e2, sizeof e2)) {
            D3D11_BLEND_DESC bd;
            ID3D11Device_CreatePixelShader(r->dev, ID3D10Blob_GetBufferPointer(bb), ID3D10Blob_GetBufferSize(bb),
                                           NULL, &r->ps_overlay);
            ID3D10Blob_Release(bb);
            memset(&bd, 0, sizeof bd);
            bd.RenderTarget[0].BlendEnable = TRUE;
            bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;             /* premultiplied alpha */
            bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            ID3D11Device_CreateBlendState(r->dev, &bd, &r->blend);
        }
    }
    {
        D3D11_SAMPLER_DESC s;
        memset(&s, 0, sizeof s);
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        s.ComparisonFunc = D3D11_COMPARISON_NEVER;
        ID3D11Device_CreateSamplerState(r->dev, &s, &r->smp_linear);
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        ID3D11Device_CreateSamplerState(r->dev, &s, &r->smp_point);
        if (!r->smp_linear || !r->smp_point) { snprintf(err, errlen, "Creazione sampler fallita"); goto fail; }
    }
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    IDXGIFactory2_Release(factory);
    IDXGIAdapter_Release(adapter);
    IDXGIDevice1_Release(dxdev);
    return r;

fail:
    if (vsb) ID3D10Blob_Release(vsb);
    if (psb) ID3D10Blob_Release(psb);
    if (factory) IDXGIFactory2_Release(factory);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxdev) IDXGIDevice1_Release(dxdev);
    render_destroy(r);
    return NULL;
}

void render_destroy(renderer *r)
{
    if (!r) return;
    if (r->ctx) ID3D11DeviceContext_ClearState(r->ctx);
    render_capture_end(r);
    SAFE_RELEASE(r->srv, ID3D11ShaderResourceView);
    SAFE_RELEASE(r->tex, ID3D11Texture2D);
    for (int i = 0; i < RENDER_LAYERS; i++) {
        SAFE_RELEASE(r->layer[i].srv, ID3D11ShaderResourceView);
        SAFE_RELEASE(r->layer[i].tex, ID3D11Texture2D);
    }
    SAFE_RELEASE(r->blend, ID3D11BlendState);
    SAFE_RELEASE(r->ps_overlay, ID3D11PixelShader);
    SAFE_RELEASE(r->smp_linear, ID3D11SamplerState);
    SAFE_RELEASE(r->smp_point, ID3D11SamplerState);
    SAFE_RELEASE(r->ps, ID3D11PixelShader);
    SAFE_RELEASE(r->ps_bicubic, ID3D11PixelShader);
    SAFE_RELEASE(r->vsrv[0], ID3D11ShaderResourceView);
    SAFE_RELEASE(r->vsrv[1], ID3D11ShaderResourceView);
    SAFE_RELEASE(r->vtex, ID3D11Texture2D);
    SAFE_RELEASE(r->ps_nv12, ID3D11PixelShader);
    SAFE_RELEASE(r->ps_nv12_full, ID3D11PixelShader);
    SAFE_RELEASE(r->rs_scissor, ID3D11RasterizerState);
    SAFE_RELEASE(r->vs, ID3D11VertexShader);
    SAFE_RELEASE(r->rtv, ID3D11RenderTargetView);
    SAFE_RELEASE(r->sc, IDXGISwapChain1);
    SAFE_RELEASE(r->ctx, ID3D11DeviceContext);
    SAFE_RELEASE(r->dev, ID3D11Device);
    free(r);
}

bool render_resize_target(renderer *r, int w, int h)
{
    w = MAX(1, w);
    h = MAX(1, h);
    if (w == r->bw && h == r->bh) return true;
    ID3D11DeviceContext_OMSetRenderTargets(r->ctx, 0, NULL, NULL);
    SAFE_RELEASE(r->rtv, ID3D11RenderTargetView);
    if (FAILED(IDXGISwapChain1_ResizeBuffers(r->sc, 0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0))) return false;
    r->bw = w;
    r->bh = h;
    return create_rtv(r);
}

bool render_set_source(renderer *r, int w, int h)
{
    D3D11_TEXTURE2D_DESC td;
    if (r->tex && r->tw == w && r->th == h) return true;
    SAFE_RELEASE(r->srv, ID3D11ShaderResourceView);
    SAFE_RELEASE(r->tex, ID3D11Texture2D);
    r->tw = r->th = 0;
    if (w <= 0 || h <= 0) return true;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(r->dev, &td, NULL, &r->tex))) return false;
    if (FAILED(ID3D11Device_CreateShaderResourceView(r->dev, (ID3D11Resource *)r->tex, NULL, &r->srv))) {
        SAFE_RELEASE(r->tex, ID3D11Texture2D);
        return false;
    }
    r->tw = w;
    r->th = h;
    return true;
}


ID3D11Device *render_device(renderer *r) { return r->dev; }

bool render_set_video(renderer *r, ID3D11Texture2D *tex, int w, int h, int tex_w, int tex_h, bool full_range)
{
    if (!tex) {
        r->video = false;
        return true;
    }
    if (!r->ps_nv12 || !r->ps_nv12_full || !r->rs_scissor) return false;
    if (tex != r->vtex) {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        ID3D11ShaderResourceView *y = NULL, *c = NULL;
        memset(&vd, 0, sizeof vd);
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        vd.Format = DXGI_FORMAT_R8_UNORM;
        if (FAILED(ID3D11Device_CreateShaderResourceView(r->dev, (ID3D11Resource *)tex, &vd, &y))) return false;
        vd.Format = DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(ID3D11Device_CreateShaderResourceView(r->dev, (ID3D11Resource *)tex, &vd, &c))) {
            ID3D11ShaderResourceView_Release(y);
            return false;
        }
        SAFE_RELEASE(r->vsrv[0], ID3D11ShaderResourceView);
        SAFE_RELEASE(r->vsrv[1], ID3D11ShaderResourceView);
        SAFE_RELEASE(r->vtex, ID3D11Texture2D);
        r->vsrv[0] = y;
        r->vsrv[1] = c;
        r->vtex = tex;
        ID3D11Texture2D_AddRef(tex);
    }
    r->vw = w;
    r->vh = h;
    r->vtw = tex_w;
    r->vth = tex_h;
    r->vfull = full_range;
    r->video = true;
    return true;
}

void render_upload(renderer *r, const u32 *px, int stride_px, const rect_t *rects, int n)
{
    if (!r->tex) return;
    for (int i = 0; i < n; i++) {
        const rect_t *q = &rects[i];
        D3D11_BOX box;
        int x2 = MIN(q->x + q->w, r->tw), y2 = MIN(q->y + q->h, r->th);
        if (q->x < 0 || q->y < 0 || x2 <= q->x || y2 <= q->y) continue;
        box.left = (UINT)q->x; box.top = (UINT)q->y; box.front = 0;
        box.right = (UINT)x2; box.bottom = (UINT)y2; box.back = 1;
        ID3D11DeviceContext_UpdateSubresource(r->ctx, (ID3D11Resource *)r->tex, 0, &box,
                                              px + (size_t)q->y * stride_px + q->x,
                                              (UINT)stride_px * 4, 0);
    }
}

void render_set_filter(renderer *r, int filter) { r->filter = filter; }

void render_set_clear(renderer *r, u32 rgb)
{
    r->clear[0] = (float)((rgb >> 16) & 255) / 255.0f;
    r->clear[1] = (float)((rgb >> 8) & 255) / 255.0f;
    r->clear[2] = (float)(rgb & 255) / 255.0f;
    r->clear[3] = 1.0f;
}

bool render_set_layer(renderer *r, int i, const u32 *px, int w, int h)
{
    struct layer *L;
    if (i < 0 || i >= RENDER_LAYERS || !r->ps_overlay || !r->blend) return false;
    L = &r->layer[i];
    if (!px || w <= 0 || h <= 0) {
        SAFE_RELEASE(L->srv, ID3D11ShaderResourceView);
        SAFE_RELEASE(L->tex, ID3D11Texture2D);
        L->w = L->h = 0;
        return true;
    }
    if (!L->tex || L->w != w || L->h != h) {
        D3D11_TEXTURE2D_DESC td;
        SAFE_RELEASE(L->srv, ID3D11ShaderResourceView);
        SAFE_RELEASE(L->tex, ID3D11Texture2D);
        L->w = L->h = 0;
        memset(&td, 0, sizeof td);
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(r->dev, &td, NULL, &L->tex))) return false;
        if (FAILED(ID3D11Device_CreateShaderResourceView(r->dev, (ID3D11Resource *)L->tex, NULL, &L->srv))) {
            SAFE_RELEASE(L->tex, ID3D11Texture2D);
            return false;
        }
        L->w = w;
        L->h = h;
    }
    ID3D11DeviceContext_UpdateSubresource(r->ctx, (ID3D11Resource *)L->tex, 0, NULL, px, (UINT)w * 4, 0);
    return true;
}

void render_place_layer(renderer *r, int i, bool show, int x, int y)
{
    if (i < 0 || i >= RENDER_LAYERS) return;
    r->layer[i].show = show;
    r->layer[i].x = x;
    r->layer[i].y = y;
    r->layer[i].dw = r->layer[i].dh = 0;
}

/* The picture (the server's video, else the Screen Sharing texture) into dst of the bound target. */
static void draw_source(renderer *r, const rect_t *dst)
{
    ID3D11DeviceContext_IASetPrimitiveTopology(r->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetInputLayout(r->ctx, NULL);
    ID3D11DeviceContext_VSSetShader(r->ctx, r->vs, NULL, 0);
    if (r->video && r->vtex && dst && dst->w > 0 && dst->h > 0 && r->vw > 0 && r->vh > 0) {
        /*
         * The decoder's texture is padded (to 16): the viewport is stretched so that the picture's
         * w x h lands exactly on dst, and the scissor cuts the padding off.
         */
        D3D11_VIEWPORT vp = { (float)dst->x, (float)dst->y, (float)dst->w * r->vtw / r->vw, (float)dst->h * r->vth / r->vh,
                              0.0f, 1.0f };
        D3D11_RECT sc = { dst->x, dst->y, dst->x + dst->w, dst->y + dst->h };
        bool exact = dst->w == r->vw && dst->h == r->vh;
        ID3D11SamplerState *s[2] = { exact || r->filter == 2 ? r->smp_point : r->smp_linear, r->smp_linear };
        ID3D11DeviceContext_RSSetState(r->ctx, r->rs_scissor);
        ID3D11DeviceContext_RSSetScissorRects(r->ctx, 1, &sc);
        ID3D11DeviceContext_RSSetViewports(r->ctx, 1, &vp);
        ID3D11DeviceContext_PSSetShader(r->ctx, r->vfull ? r->ps_nv12_full : r->ps_nv12, NULL, 0);
        ID3D11DeviceContext_PSSetShaderResources(r->ctx, 0, 2, r->vsrv);
        ID3D11DeviceContext_PSSetSamplers(r->ctx, 0, 2, s);
        ID3D11DeviceContext_Draw(r->ctx, 3, 0);
        ID3D11DeviceContext_RSSetState(r->ctx, NULL);
    } else if (r->srv && dst && dst->w > 0 && dst->h > 0) {
        D3D11_VIEWPORT vp = { (float)dst->x, (float)dst->y, (float)dst->w, (float)dst->h, 0.0f, 1.0f };
        /* 1:1 or integer-free scaling: point sampling when the size matches exactly */
        bool exact = dst->w == r->tw && dst->h == r->th;
        bool enlarge = dst->w > r->tw || dst->h > r->th;
        ID3D11SamplerState *s = (r->filter == 2 || exact) ? r->smp_point : r->smp_linear;
        ID3D11PixelShader *ps = (r->filter == 0 && enlarge && !exact && r->ps_bicubic) ? r->ps_bicubic : r->ps;
        ID3D11DeviceContext_RSSetViewports(r->ctx, 1, &vp);
        ID3D11DeviceContext_PSSetShader(r->ctx, ps, NULL, 0);
        ID3D11DeviceContext_PSSetShaderResources(r->ctx, 0, 1, &r->srv);
        ID3D11DeviceContext_PSSetSamplers(r->ctx, 0, 1, &s);
        ID3D11DeviceContext_Draw(r->ctx, 3, 0);
    }
}

bool render_present(renderer *r, const rect_t *dst)
{
    HRESULT hr;
    bool blending = false;
    if (!r->rtv) return true;
    ID3D11DeviceContext_OMSetRenderTargets(r->ctx, 1, &r->rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(r->ctx, r->rtv, r->clear);
    draw_source(r, dst);
    for (int i = 0; i < RENDER_LAYERS; i++) {
        const struct layer *L = &r->layer[i];
        D3D11_VIEWPORT vp;
        if (!L->show || !L->srv || L->y + L->h <= 0) continue;
        /* The viewport may start above the window while a bar slides in. */
        vp = (D3D11_VIEWPORT){ (float)L->x, (float)L->y, (float)(L->dw ? L->dw : L->w), (float)(L->dh ? L->dh : L->h),
                               0.0f, 1.0f };
        if (!blending) {
            ID3D11DeviceContext_PSSetShader(r->ctx, r->ps_overlay, NULL, 0);
            ID3D11DeviceContext_PSSetSamplers(r->ctx, 0, 1, &r->smp_point);
            ID3D11DeviceContext_OMSetBlendState(r->ctx, r->blend, NULL, 0xFFFFFFFFu);
            blending = true;
        }
        ID3D11DeviceContext_RSSetViewports(r->ctx, 1, &vp);
        ID3D11DeviceContext_PSSetShaderResources(r->ctx, 0, 1, &L->srv);
        ID3D11DeviceContext_Draw(r->ctx, 3, 0);
    }
    if (blending) ID3D11DeviceContext_OMSetBlendState(r->ctx, NULL, NULL, 0xFFFFFFFFu);
    hr = IDXGISwapChain1_Present(r->sc, 1, 0);
    return !(hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET);
}

u32 *render_snapshot(renderer *r, int *w, int *h)
{
    static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    bool video = r->video && r->vtex && r->vw > 0 && r->vh > 0;
    int sw = video ? r->vw : r->srv ? r->tw : 0, sh = video ? r->vh : r->srv ? r->th : 0;
    ID3D11Texture2D *rt = NULL, *st = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    rect_t dst = { 0, 0, sw, sh };
    u32 *px = NULL;
    if (sw <= 0 || sh <= 0 || sw > 16384 || sh > 16384) return NULL;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)sw;
    td.Height = (UINT)sh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(r->dev, &td, NULL, &rt)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(r->dev, (ID3D11Resource *)rt, NULL, &rtv)))
        goto done;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(r->dev, &td, NULL, &st))) goto done;
    /* At 1:1 both paths sample by point: the pixels as they are, never filtered. */
    ID3D11DeviceContext_OMSetRenderTargets(r->ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(r->ctx, rtv, black);
    draw_source(r, &dst);
    ID3D11DeviceContext_OMSetRenderTargets(r->ctx, 0, NULL, NULL);
    ID3D11DeviceContext_CopyResource(r->ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt);
    if (FAILED(ID3D11DeviceContext_Map(r->ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) goto done;
    if ((px = malloc((size_t)sw * sh * 4)) != NULL) {
        for (int y = 0; y < sh; y++) {
            const u32 *src = (const u32 *)((const u8 *)m.pData + (size_t)y * m.RowPitch);
            u32 *d = px + (size_t)y * sw;
            for (int x = 0; x < sw; x++) d[x] = src[x] | 0xFF000000u;
        }
        *w = sw;
        *h = sh;
    }
    ID3D11DeviceContext_Unmap(r->ctx, (ID3D11Resource *)st, 0);
done:
    SAFE_RELEASE(st, ID3D11Texture2D);
    SAFE_RELEASE(rtv, ID3D11RenderTargetView);
    SAFE_RELEASE(rt, ID3D11Texture2D);
    return px;
}

bool render_source_size(renderer *r, int *w, int *h)
{
    bool video = r->video && r->vtex && r->vw > 0 && r->vh > 0;
    *w = video ? r->vw : r->srv ? r->tw : 0;
    *h = video ? r->vh : r->srv ? r->th : 0;
    return *w > 0 && *h > 0;
}

void render_capture_end(renderer *r)
{
    if (!r) return;
    SAFE_RELEASE(r->cap_rtv, ID3D11RenderTargetView);
    SAFE_RELEASE(r->cap_rt, ID3D11Texture2D);
    SAFE_RELEASE(r->cap_st[0], ID3D11Texture2D);
    SAFE_RELEASE(r->cap_st[1], ID3D11Texture2D);
    r->cap_w = r->cap_h = 0;
    r->cap_full[0] = r->cap_full[1] = false;
}

bool render_capture(renderer *r, int ow, int oh, u32 *out, rect_t *pic)
{
    static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    D3D11_MAPPED_SUBRESOURCE m;
    rect_t dst = { 0, 0, 0, 0 };
    int sw, sh, prev;
    bool got = false;
    if (ow <= 0 || oh <= 0 || ow > 8192 || oh > 8192) return false;
    if (ow != r->cap_w || oh != r->cap_h || !r->cap_rt) {
        D3D11_TEXTURE2D_DESC td;
        render_capture_end(r);
        memset(&td, 0, sizeof td);
        td.Width = (UINT)ow;
        td.Height = (UINT)oh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(r->dev, &td, NULL, &r->cap_rt)) ||
            FAILED(ID3D11Device_CreateRenderTargetView(r->dev, (ID3D11Resource *)r->cap_rt, NULL, &r->cap_rtv))) {
            render_capture_end(r);
            return false;
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 2; i++)
            if (FAILED(ID3D11Device_CreateTexture2D(r->dev, &td, NULL, &r->cap_st[i]))) {
                render_capture_end(r);
                return false;
            }
        r->cap_w = ow;
        r->cap_h = oh;
        r->cap_i = 0;
    }
    /* This call's frame: the picture fitted into ow x oh, centred. */
    if (render_source_size(r, &sw, &sh)) {
        double s = MIN((double)ow / sw, (double)oh / sh);
        dst.w = MAX(1, MIN(ow, (int)(sw * s + 0.5)));
        dst.h = MAX(1, MIN(oh, (int)(sh * s + 0.5)));
        dst.x = (ow - dst.w) / 2;
        dst.y = (oh - dst.h) / 2;
    }
    ID3D11DeviceContext_OMSetRenderTargets(r->ctx, 1, &r->cap_rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(r->ctx, r->cap_rtv, black);
    if (dst.w > 0) draw_source(r, &dst);
    ID3D11DeviceContext_OMSetRenderTargets(r->ctx, 0, NULL, NULL);
    ID3D11DeviceContext_CopyResource(r->ctx, (ID3D11Resource *)r->cap_st[r->cap_i], (ID3D11Resource *)r->cap_rt);
    r->cap_full[r->cap_i] = true;
    r->cap_pic[r->cap_i] = dst;
    /* The previous call's frame: its copy has had a frame's time to finish. */
    prev = r->cap_i ^ 1;
    if (r->cap_full[prev] &&
        SUCCEEDED(ID3D11DeviceContext_Map(r->ctx, (ID3D11Resource *)r->cap_st[prev], 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < oh; y++) {
            const u32 *src = (const u32 *)((const u8 *)m.pData + (size_t)y * m.RowPitch);
            u32 *d = out + (size_t)y * ow;
            for (int x = 0; x < ow; x++) d[x] = src[x] | 0xFF000000u;
        }
        ID3D11DeviceContext_Unmap(r->ctx, (ID3D11Resource *)r->cap_st[prev], 0);
        *pic = r->cap_pic[prev];
        got = true;
    }
    r->cap_i = prev;
    return got;
}

/* Like render_place_layer, but the image is stretched to w x h (a 1x1 layer becomes a tint). */
void render_place_layer_sized(renderer *r, int i, bool show, int x, int y, int w, int h)
{
    render_place_layer(r, i, show, x, y);
    if (i >= 0 && i < RENDER_LAYERS) { r->layer[i].dw = w; r->layer[i].dh = h; }
}
