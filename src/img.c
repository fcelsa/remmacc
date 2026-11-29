/* Image conversions with WIC (see img.h). */
#define COBJMACROS
#include "img.h"
#include <objbase.h>
#include <wincodec.h>

#define RELEASE(p, T) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)

static IWICImagingFactory *factory(void)
{
    static IWICImagingFactory *f;
    if (!f && FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                      (void **)&f)))
        f = NULL;
    return f;
}

bool img_decode(const u8 *data, size_t len, u32 **px, int *w, int *h)
{
    IWICImagingFactory *f = factory();
    IWICStream *st = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *fr = NULL;
    IWICFormatConverter *cv = NULL;
    UINT W = 0, H = 0;
    bool ok = false;
    *px = NULL;
    if (!f || !data || len == 0 || len > 0x7FFFFFFF) return false;
    if (FAILED(IWICImagingFactory_CreateStream(f, &st)) ||
        FAILED(IWICStream_InitializeFromMemory(st, (BYTE *)data, (DWORD)len)) ||
        FAILED(IWICImagingFactory_CreateDecoderFromStream(f, (IStream *)st, NULL, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &fr)) ||
        FAILED(IWICBitmapFrameDecode_GetSize(fr, &W, &H)))
        goto done;
    if (W == 0 || H == 0 || W > 32768 || H > 32768 || (u64)W * H > IMG_MAX_PIXELS) {
        LOG("img: %ux%u refused (over %u pixels)", W, H, IMG_MAX_PIXELS);
        goto done;
    }
    if (FAILED(IWICImagingFactory_CreateFormatConverter(f, &cv)) ||
        FAILED(IWICFormatConverter_Initialize(cv, (IWICBitmapSource *)fr, &GUID_WICPixelFormat32bppBGRA,
                                              WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom)))
        goto done;
    if (!(*px = malloc((size_t)W * H * 4))) goto done;
    if (FAILED(IWICFormatConverter_CopyPixels(cv, NULL, W * 4, W * H * 4, (BYTE *)*px))) {
        free(*px);
        *px = NULL;
        goto done;
    }
    *w = (int)W;
    *h = (int)H;
    ok = true;
done:
    RELEASE(cv, IWICFormatConverter);
    RELEASE(fr, IWICBitmapFrameDecode);
    RELEASE(dec, IWICBitmapDecoder);
    RELEASE(st, IWICStream);
    return ok;
}

u8 *img_encode_png(const u32 *px, int w, int h, size_t *outlen)
{
    IWICImagingFactory *f = factory();
    IStream *ms = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fe = NULL;
    IPropertyBag2 *bag = NULL;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    STATSTG stat;
    HGLOBAL hg = NULL;
    u8 *out = NULL;
    if (!f || !px || w <= 0 || h <= 0 || (u64)w * h > IMG_MAX_PIXELS) return NULL;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &ms)) ||
        FAILED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc)) ||
        FAILED(IWICBitmapEncoder_Initialize(enc, ms, WICBitmapEncoderNoCache)) ||
        FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &fe, &bag)) ||
        FAILED(IWICBitmapFrameEncode_Initialize(fe, bag)) ||
        FAILED(IWICBitmapFrameEncode_SetSize(fe, (UINT)w, (UINT)h)) ||
        FAILED(IWICBitmapFrameEncode_SetPixelFormat(fe, &pf)) ||
        !IsEqualGUID(&pf, &GUID_WICPixelFormat32bppBGRA) ||
        FAILED(IWICBitmapFrameEncode_WritePixels(fe, (UINT)h, (UINT)w * 4, (UINT)w * h * 4, (BYTE *)px)) ||
        FAILED(IWICBitmapFrameEncode_Commit(fe)) ||
        FAILED(IWICBitmapEncoder_Commit(enc)) ||
        FAILED(IStream_Stat(ms, &stat, STATFLAG_NONAME)) ||
        FAILED(GetHGlobalFromStream(ms, &hg)))
        goto done;
    if (stat.cbSize.QuadPart == 0 || stat.cbSize.QuadPart > 0x7FFFFFFF) goto done;
    {
        const u8 *src = GlobalLock(hg);
        if (src && (out = malloc((size_t)stat.cbSize.QuadPart)) != NULL) {
            memcpy(out, src, (size_t)stat.cbSize.QuadPart);
            *outlen = (size_t)stat.cbSize.QuadPart;
        }
        if (src) GlobalUnlock(hg);
    }
done:
    RELEASE(bag, IPropertyBag2);
    RELEASE(fe, IWICBitmapFrameEncode);
    RELEASE(enc, IWICBitmapEncoder);
    RELEASE(ms, IStream);
    return out;
}

u8 *img_dib_to_png(const u8 *dib, size_t len, size_t *outlen)
{
    /* Wrap the DIB in a BMP file header and let WIC's BMP decoder handle every variant. */
    const BITMAPINFOHEADER *bi = (const BITMAPINFOHEADER *)dib;
    size_t colors = 0, off;
    u8 *bmp, *png = NULL;
    u32 *px = NULL;
    int w = 0, h = 0;
    BITMAPFILEHEADER fh;
    if (!dib || len < sizeof *bi || bi->biSize < sizeof *bi || bi->biSize > len || len > 0x7FFFFFF0) return NULL;
    if (bi->biBitCount <= 8) colors = bi->biClrUsed ? bi->biClrUsed : (1u << bi->biBitCount);
    else colors = bi->biClrUsed;
    off = bi->biSize + colors * 4;
    if (bi->biSize == sizeof *bi && bi->biCompression == BI_BITFIELDS) off += 12;
    if (colors > 256 || off > len) return NULL;
    if (!(bmp = malloc(sizeof fh + len))) return NULL;
    memset(&fh, 0, sizeof fh);
    fh.bfType = 0x4D42;
    fh.bfSize = (DWORD)(sizeof fh + len);
    fh.bfOffBits = (DWORD)(sizeof fh + off);
    memcpy(bmp, &fh, sizeof fh);
    memcpy(bmp + sizeof fh, dib, len);
    if (img_decode(bmp, sizeof fh + len, &px, &w, &h)) png = img_encode_png(px, w, h, outlen);
    free(px);
    free(bmp);
    return png;
}

HGLOBAL img_to_dib(const u32 *px, int w, int h)
{
    size_t row = (size_t)w * 4, size = sizeof(BITMAPINFOHEADER) + row * (size_t)h;
    HGLOBAL g;
    u8 *p;
    BITMAPINFOHEADER bi;
    if (!px || w <= 0 || h <= 0 || (u64)w * h > IMG_MAX_PIXELS || !(g = GlobalAlloc(GMEM_MOVEABLE, size))) return NULL;
    if (!(p = GlobalLock(g))) { GlobalFree(g); return NULL; }
    memset(&bi, 0, sizeof bi);
    bi.biSize = sizeof bi;
    bi.biWidth = w;
    bi.biHeight = h;                 /* bottom-up, the most widely understood layout */
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    bi.biSizeImage = (DWORD)(row * (size_t)h);
    memcpy(p, &bi, sizeof bi);
    for (int y = 0; y < h; y++) memcpy(p + sizeof bi + (size_t)(h - 1 - y) * row, px + (size_t)y * w, row);
    GlobalUnlock(g);
    return g;
}
