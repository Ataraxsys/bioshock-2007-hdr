// BioShock (2007) native HDR: dxgi.dll proxy for the game's Direct3D 10 renderer.
//
// The engine lights the scene in linear floating point, then its "ToneMapPixelShader" does
// saturate() + pow(1/2.2) into 8 bit buffers. This proxy:
//  1. removes that saturate() from the shader bytecode,
//  2. makes the 8 bit screen sized render targets (and the back buffer) FP16,
//  3. presents through an scRGB swapchain, with a roll-off at the display peak.
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <dxgi1_6.h>
#include <d3d10_1.h>
#include "shaders.h"

#define HDR_FMT DXGI_FORMAT_R16G16B16A16_FLOAT

// ---------------------------------------------------------------- config / log
static struct { int enabled, log, key; float paper, peak, shoulder; } cfg;
static char dir[MAX_PATH];
static void logf_(const char *f, ...)
{
    static FILE *file;
    if (!cfg.log) return;
    if (!file) { char p[MAX_PATH + 32]; sprintf(p, "%sBioshockHDR.log", dir); file = fopen(p, "w"); if (!file) { cfg.log = 0; return; } }
    va_list a; va_start(a, f); vfprintf(file, f, a); va_end(a); fflush(file);
}
static float iniFloat(const char *ini, const char *k, const char *def)
{
    char b[64]; GetPrivateProfileStringA("HDR", k, def, b, sizeof b, ini); return (float)atof(b);
}
static void loadConfig(void)
{
    char ini[MAX_PATH + 32]; sprintf(ini, "%sBioshockHDR.ini", dir);
    cfg.enabled = GetPrivateProfileIntA("HDR", "Enabled", 1, ini);
    cfg.log = GetPrivateProfileIntA("HDR", "Log", 1, ini);
    cfg.key = GetPrivateProfileIntA("HDR", "ToggleKey", VK_INSERT, ini);
    cfg.paper = iniFloat(ini, "PaperWhiteNits", "203");
    cfg.peak = iniFloat(ini, "PeakNits", "0");
    cfg.shoulder = iniFloat(ini, "Shoulder", "0.5");
    if (!(cfg.paper >= 40 && cfg.paper <= 1000)) cfg.paper = 203;
    if (!(cfg.shoulder >= 0.1f && cfg.shoulder <= 0.95f)) cfg.shoulder = 0.5f;
}

// ---------------------------------------------------------------- vtable hooks
static void hookSlot(void **slot, void *fn, void **orig)
{
    DWORD p;
    if (*slot == fn) return;
    *orig = *slot;
    VirtualProtect(slot, sizeof *slot, PAGE_EXECUTE_READWRITE, &p);
    *slot = fn;
    VirtualProtect(slot, sizeof *slot, p, &p);
}
#define HOOK(obj, name) hookSlot((void **)&(obj)->lpVtbl->name, h_##name, (void **)&o_##name)
#define DECL(ret, name, ...) static ret(STDMETHODCALLTYPE *o_##name)(__VA_ARGS__); static ret STDMETHODCALLTYPE h_##name(__VA_ARGS__)

// ---------------------------------------------------------------- state (one swapchain, render thread only)
static IDXGISwapChain *g_sc;
static ID3D10Device *g_dev;
static ID3D10Texture2D *g_back;         // what the game believes is the back buffer (FP16)
static ID3D10ShaderResourceView *g_backSRV;
static UINT g_w, g_h;
static int g_off;                       // toggled off by the player: highlights clipped at SDR white
static int g_hdr = 1;                    // 0: no HDR output available, present as SDR
static DXGI_FORMAT g_gameFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
static ID3D10VertexShader *g_vs; static ID3D10PixelShader *g_ps; static ID3D10Buffer *g_cb;
static ID3D10RasterizerState *g_rs; static ID3D10DepthStencilState *g_ds; static ID3D10BlendState *g_bs; static ID3D10SamplerState *g_ss;
static ID3D10Texture1D *g_ramp; static ID3D10ShaderResourceView *g_rampSRV;
static float g_rampData[256][4]; static int g_rampDirty, g_rampOn;

static int is8bit(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_UNORM
        || f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM;
}
static int texDesc(ID3D10Resource *r, D3D10_TEXTURE2D_DESC *d)
{
    ID3D10Texture2D *t;
    if (!r || FAILED(ID3D10Resource_QueryInterface(r, &IID_ID3D10Texture2D, (void **)&t))) return 0;
    ID3D10Texture2D_GetDesc(t, d); ID3D10Texture2D_Release(t); return 1;
}
// The game may name its own 8 bit format on a texture we upgraded.
static int upgraded(ID3D10Resource *r, DXGI_FORMAT f)
{
    D3D10_TEXTURE2D_DESC d;
    return is8bit(f) && texDesc(r, &d) && d.Format == HDR_FMT;
}

// ---------------------------------------------------------------- shader patch
// DXBC container checksum: MD5 with a non standard final block. Runtimes reject the shader without it.
static void md5Block(DWORD st[4], const DWORD *m)
{
    static const BYTE r[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    static DWORD K[64]; DWORD a = st[0], b = st[1], c = st[2], d = st[3]; int i;
    if (!K[63]) for (i = 0; i < 64; i++) K[i] = (DWORD)(long long)floor(fabs(sin(i + 1.0)) * 4294967296.0);
    for (i = 0; i < 64; i++) {
        DWORD f, t; int g, s = r[(i / 16) * 4 + i % 4];
        if (i < 16) f = (b & c) | (~b & d), g = i;
        else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
        else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
        else f = c ^ (b | ~d), g = (7 * i) % 16;
        t = a + f + K[i] + m[g]; a = d; d = c; c = b; b += t << s | t >> (32 - s);
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
static void dxbcHash(const BYTE *code, DWORD bytes, DWORD st[4])
{
    const BYTE *p = code + 20; DWORD n = bytes - 20, left = n % 64, blk[16], i;
    st[0] = 0x67452301; st[1] = 0xefcdab89; st[2] = 0x98badcfe; st[3] = 0x10325476;
    for (i = 0; i + 64 <= n; i += 64) { memcpy(blk, p + i, 64); md5Block(st, blk); }
    memset(blk, 0, 64);
    if (left >= 56) { memcpy(blk, p + i, left); ((BYTE *)blk)[left] = 0x80; md5Block(st, blk); memset(blk, 0, 64); }
    else { memcpy(blk + 1, p + i, left); ((BYTE *)blk)[4 + left] = 0x80; }
    blk[0] = n * 8; blk[15] = n * 2 | 1;
    md5Block(st, blk);
}

// Finds "op_sat rA, ..." feeding "log rA" (possibly through a mov) in a shader holding the 1/2.2 constant, and clears the saturate bit.
// Structural on purpose: the game compiles its shaders at run time, so hashes are not stable.
// ToneMap_PSMain (color grading) is left alone: its result indexes a 1D LUT, which has no data above 1.
static int patchTonemap(DWORD *code, SIZE_T bytes)
{
    DWORD *base = code, *sh = 0; UINT chunks, i, n; int gamma = 0; DWORD *sat = 0; DWORD regs = 0; int patched = 0;
    if (bytes < 32 || code[0] != 0x43425844) return 0;
    chunks = code[7];
    for (i = 0; i < chunks && 32 + i * 4 < bytes; i++) {
        DWORD off = code[8 + i];
        if (off + 16 < bytes && *(DWORD *)((BYTE *)base + off) == 0x52444853 /*SHDR*/) sh = (DWORD *)((BYTE *)base + off + 8);
    }
    if (!sh) return 0;
    n = sh[1];
    if ((BYTE *)(sh + n) > (BYTE *)base + bytes) return 0;
    for (i = 2; i < n; i++) if ((sh[i] & ~0x3Fu) == 0x3EE8BA00) gamma = 1; // 0.4545 (rounding differs between compilers)
    if (!gamma) return 0;
    for (i = 2; i < n;) {
        DWORD t = sh[i], op = t & 0x7FF, len = (t >> 24) & 0x7F;
        if (op == 53) { len = sh[i + 1]; if (len < 2) return 0; i += len; continue; } // customdata
        if (!len || i + len > n) return 0;
        if (op == 88 && ((t >> 11) & 0x1F) == 2) return 0;              // dcl_resource texture1d: a LUT
        if ((t & 0x2000) && op < 88 && (sh[i + 1] & 0x800FF000) == 0) { sat = &sh[i]; regs = sh[i + 2] < 32 ? 1u << sh[i + 2] : 0; } // dest = temp register
        else if (op == 47 && sat) {                                    // log dst, src
            DWORD *src = &sh[i + 3];
            if ((src[0] & 0x800FF000) == 0 && src[1] < 32 && (regs >> src[1] & 1)) { *sat &= ~0x2000u; patched++; sat = 0; }
        }
        else if (op == 54 && sat && len == 5 && ((sh[i + 1] | sh[i + 3]) & 0x800FF000) == 0 && sh[i + 2] < 32 && sh[i + 4] < 32 && (regs >> sh[i + 4] & 1))
            regs |= 1u << sh[i + 2];                                   // mov: follow the copy
        i += len;
    }
    return patched;
}

DECL(HRESULT, CreatePixelShader, ID3D10Device *d, const void *code, SIZE_T n, ID3D10PixelShader **out)
{
    void *copy = malloc(n);
    if (copy) {
        memcpy(copy, code, n);
        if (patchTonemap(copy, n)) {
            HRESULT h;
            dxbcHash(copy, n, (DWORD *)copy + 1);
            h = o_CreatePixelShader(d, copy, n, out);
            logf_("tonemap shader unclamped (%u bytes) hr=%08lx\n", (unsigned)n, h);
            free(copy);
            if (SUCCEEDED(h)) return h;
        } else free(copy);
    }
    return o_CreatePixelShader(d, code, n, out);
}

// ---------------------------------------------------------------- resources
DECL(HRESULT, CreateTexture2D, ID3D10Device *d, const D3D10_TEXTURE2D_DESC *c, const D3D10_SUBRESOURCE_DATA *s, ID3D10Texture2D **out)
{
    if (c && !s && (c->BindFlags & D3D10_BIND_RENDER_TARGET) && is8bit(c->Format) && c->Width == g_w && c->Height == g_h) {
        D3D10_TEXTURE2D_DESC e = *c; e.Format = HDR_FMT;
        HRESULT h = o_CreateTexture2D(d, &e, s, out);
        logf_("render target %ux%u fmt %d ms %u -> FP16 hr=%08lx\n", c->Width, c->Height, c->Format, c->SampleDesc.Count, h);
        if (SUCCEEDED(h)) return h;
    }
    return o_CreateTexture2D(d, c, s, out);
}
DECL(HRESULT, CreateRenderTargetView, ID3D10Device *d, ID3D10Resource *r, const D3D10_RENDER_TARGET_VIEW_DESC *c, ID3D10RenderTargetView **out)
{
    if (c && upgraded(r, c->Format)) { D3D10_RENDER_TARGET_VIEW_DESC e = *c; e.Format = HDR_FMT; return o_CreateRenderTargetView(d, r, &e, out); }
    return o_CreateRenderTargetView(d, r, c, out);
}
DECL(HRESULT, CreateShaderResourceView, ID3D10Device *d, ID3D10Resource *r, const D3D10_SHADER_RESOURCE_VIEW_DESC *c, ID3D10ShaderResourceView **out)
{
    if (c && upgraded(r, c->Format)) { D3D10_SHADER_RESOURCE_VIEW_DESC e = *c; e.Format = HDR_FMT; return o_CreateShaderResourceView(d, r, &e, out); }
    return o_CreateShaderResourceView(d, r, c, out);
}

static float half2f(WORD h)
{
    int e = (h >> 10) & 31, m = h & 1023; float v;
    if (h & 0x8000) return 0;
    if (e == 31) return m ? 0.f : 65504.f;
    v = e ? (1.f + m / 1024.f) : m / 1024.f; e = e ? e - 15 : -14;
    while (e > 0) { v *= 2; e--; } while (e < 0) { v *= .5f; e++; }
    return v;
}
// FP16 -> 8 bit staging copies (screenshots, save thumbnails): convert on the CPU, clipping to SDR like the original.
static int copyDown(ID3D10Device *d, ID3D10Resource *dst, UINT ds, UINT x, UINT y, ID3D10Resource *src, UINT ss, const D3D10_BOX *b)
{
    D3D10_TEXTURE2D_DESC a, s, t; ID3D10Texture2D *tmp; D3D10_MAPPED_TEXTURE2D ms; UINT px, py; DWORD *buf; D3D10_BOX full, to;
    if (!texDesc(dst, &a) || !texDesc(src, &s) || s.Format != HDR_FMT || a.Format == HDR_FMT) return 0;
    if (!is8bit(a.Format) && a.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return 0;
    if (s.SampleDesc.Count != 1) { logf_("unhandled MSAA copy\n"); return 1; }
    full = (D3D10_BOX){0, 0, 0, s.Width, s.Height, 1}; if (!b) b = &full;
    t = s; t.Usage = D3D10_USAGE_STAGING; t.BindFlags = 0; t.CPUAccessFlags = D3D10_CPU_ACCESS_READ; t.MiscFlags = 0; t.MipLevels = t.ArraySize = 1;
    if (FAILED(o_CreateTexture2D(d, &t, 0, &tmp))) return 1;
    { extern void rawCopy(ID3D10Device *, ID3D10Resource *, ID3D10Resource *, UINT); rawCopy(d, (ID3D10Resource *)tmp, src, ss); }
    if (SUCCEEDED(ID3D10Texture2D_Map(tmp, 0, D3D10_MAP_READ, 0, &ms))) {
        UINT w = b->right - b->left, h = b->bottom - b->top;
        if ((buf = malloc(w * h * 4))) {
            for (py = 0; py < h; py++) for (px = 0; px < w; px++) {
                WORD *p = (WORD *)((BYTE *)ms.pData + (py + b->top) * ms.RowPitch) + 4 * (px + b->left);
                float c[4]; DWORD v[4]; int k, ten = a.Format == DXGI_FORMAT_R10G10B10A2_UNORM, bgr = a.Format == DXGI_FORMAT_B8G8R8A8_UNORM || a.Format == DXGI_FORMAT_B8G8R8X8_UNORM;
                for (k = 0; k < 4; k++) { c[k] = half2f(p[k]); if (c[k] > 1) c[k] = 1; v[k] = (DWORD)(c[k] * (ten ? (k == 3 ? 3 : 1023) : 255) + .5f); }
                buf[py * w + px] = ten ? v[0] | v[1] << 10 | v[2] << 20 | v[3] << 30 : bgr ? v[2] | v[1] << 8 | v[0] << 16 | v[3] << 24 : v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24;
            }
            to = (D3D10_BOX){x, y, 0, x + w, y + h, 1};
            if (a.Usage == D3D10_USAGE_DEFAULT) ID3D10Device_UpdateSubresource(d, dst, ds, &to, buf, w * 4, 0);
            else { // staging: write through a default texture
                D3D10_TEXTURE2D_DESC u = a; D3D10_SUBRESOURCE_DATA sd = {buf, w * 4, 0}; ID3D10Texture2D *up;
                extern void rawCopySub(ID3D10Device *, ID3D10Resource *, UINT, UINT, UINT, ID3D10Resource *);
                u.Width = w; u.Height = h; u.MipLevels = u.ArraySize = 1; u.Usage = D3D10_USAGE_DEFAULT; u.BindFlags = D3D10_BIND_SHADER_RESOURCE; u.CPUAccessFlags = u.MiscFlags = 0;
                if (SUCCEEDED(o_CreateTexture2D(d, &u, &sd, &up))) { rawCopySub(d, dst, ds, x, y, (ID3D10Resource *)up); ID3D10Texture2D_Release(up); }
            }
            free(buf);
        }
        ID3D10Texture2D_Unmap(tmp, 0);
    }
    ID3D10Texture2D_Release(tmp);
    return 1;
}
DECL(void, CopyResource, ID3D10Device *d, ID3D10Resource *dst, ID3D10Resource *src)
{
    if (!copyDown(d, dst, 0, 0, 0, src, 0, 0)) o_CopyResource(d, dst, src);
}
DECL(void, CopySubresourceRegion, ID3D10Device *d, ID3D10Resource *dst, UINT ds, UINT x, UINT y, UINT z, ID3D10Resource *src, UINT ss, const D3D10_BOX *b)
{
    if (!copyDown(d, dst, ds, x, y, src, ss, b)) o_CopySubresourceRegion(d, dst, ds, x, y, z, src, ss, b);
}
void rawCopy(ID3D10Device *d, ID3D10Resource *a, ID3D10Resource *b, UINT ss) { o_CopySubresourceRegion(d, a, 0, 0, 0, 0, b, ss, 0); }
void rawCopySub(ID3D10Device *d, ID3D10Resource *a, UINT ds, UINT x, UINT y, ID3D10Resource *b) { o_CopySubresourceRegion(d, a, ds, x, y, 0, b, 0, 0); }
DECL(void, ResolveSubresource, ID3D10Device *d, ID3D10Resource *dst, UINT ds, ID3D10Resource *src, UINT ss, DXGI_FORMAT f)
{
    o_ResolveSubresource(d, dst, ds, src, ss, upgraded(src, f) ? HDR_FMT : f);
}

// ---------------------------------------------------------------- is HDR really available?
// DXVK's CheckColorSpaceSupport says yes even when the window system is SDR only (X11); it then converts scRGB to SDR and
// clips everything above 80 nits. So ask Vulkan which color spaces this window actually supports.
typedef struct { DWORD type; const void *next; DWORD flags; const void *app; DWORD nl; const char *const *l; DWORD ne; const char *const *e; } VkInstInfo;
typedef struct { DWORD type; const void *next; DWORD flags; HINSTANCE inst; HWND wnd; } VkSurfInfo;
typedef struct { DWORD format, space; } VkSurfFmt;
typedef void *(WINAPI *VkGetProc)(void *, const char *);
static int windowSupportsScRGB(HWND wnd)
{
    static const char *const ext[] = {"VK_KHR_surface", "VK_KHR_win32_surface", "VK_EXT_swapchain_colorspace"};
    VkInstInfo ii = {1, 0, 0, 0, 0, 0, 3, ext}; VkSurfInfo si = {1000009000, 0, 0, GetModuleHandleA(0), wnd};
    void *inst = 0, *dev[16]; unsigned long long surf = 0; DWORD n = 16, i, k; int found = 0;
    HMODULE m = LoadLibraryA("vulkan-1.dll"); VkGetProc gpa = m ? (VkGetProc)GetProcAddress(m, "vkGetInstanceProcAddr") : 0;
    int(WINAPI *create)(const void *, const void *, void **) = gpa ? gpa(0, "vkCreateInstance") : 0;
    if (!create || create(&ii, 0, &inst)) { logf_("Vulkan color space query unavailable\n"); return 0; }
    void(WINAPI *destroy)(void *, const void *) = gpa(inst, "vkDestroyInstance");
    int(WINAPI *mkSurf)(void *, const void *, const void *, unsigned long long *) = gpa(inst, "vkCreateWin32SurfaceKHR");
    void(WINAPI *rmSurf)(void *, unsigned long long, const void *) = gpa(inst, "vkDestroySurfaceKHR");
    int(WINAPI *devs)(void *, DWORD *, void **) = gpa(inst, "vkEnumeratePhysicalDevices");
    int(WINAPI *fmts)(void *, unsigned long long, DWORD *, VkSurfFmt *) = gpa(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (mkSurf && rmSurf && devs && fmts && !mkSurf(inst, &si, 0, &surf)) {
        if (devs(inst, &n, dev) >= 0) for (i = 0; i < n && !found; i++) {
            VkSurfFmt f[256]; DWORD c = 256;
            if (fmts(dev[i], surf, &c, f) >= 0) for (k = 0; k < c; k++) if (f[k].format == 97 /*RGBA16F*/ && f[k].space == 1000104002 /*EXTENDED_SRGB_LINEAR*/) found = 1;
        }
        rmSurf(inst, surf, 0);
    }
    if (destroy) destroy(inst, 0);
    return found;
}

// ---------------------------------------------------------------- swapchain
static HRESULT(STDMETHODCALLTYPE *o_GetBuffer)(IDXGISwapChain *, UINT, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *o_ResizeBuffers)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static void dropBack(void)
{
    if (g_backSRV) { ID3D10ShaderResourceView_Release(g_backSRV); g_backSRV = 0; }
    if (g_back) { ID3D10Texture2D_Release(g_back); g_back = 0; }
}
static HRESULT makeBack(void)
{
    D3D10_TEXTURE2D_DESC t = {0}; HRESULT h;
    if (g_back) return S_OK;
    t.Width = g_w; t.Height = g_h; t.MipLevels = t.ArraySize = 1; t.Format = HDR_FMT; t.SampleDesc.Count = 1;
    t.BindFlags = D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE;
    h = o_CreateTexture2D(g_dev, &t, 0, &g_back);
    if (SUCCEEDED(h)) h = o_CreateShaderResourceView(g_dev, (ID3D10Resource *)g_back, 0, &g_backSRV);
    if (FAILED(h)) { logf_("back buffer creation failed %08lx\n", h); dropBack(); }
    return h;
}
static void initSwapchain(void)
{
    DXGI_SWAP_CHAIN_DESC d; IDXGISwapChain3 *s3; IDXGIOutput *o; IDXGIOutput6 *o6; HRESULT h = E_NOINTERFACE; UINT sup = 0;
    IDXGISwapChain_GetDesc(g_sc, &d); g_w = d.BufferDesc.Width; g_h = d.BufferDesc.Height;
    if (!g_hdr) { logf_("swapchain %ux%u SDR\n", g_w, g_h); return; }
    if (SUCCEEDED(IDXGISwapChain_QueryInterface(g_sc, &IID_IDXGISwapChain3, (void **)&s3))) {
        IDXGISwapChain3_CheckColorSpaceSupport(s3, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &sup);
        h = IDXGISwapChain3_SetColorSpace1(s3, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        IDXGISwapChain3_Release(s3);
    }
    logf_("swapchain %ux%u, scRGB support=%u set=%08lx\n", g_w, g_h, sup, h);
    if (g_hdr && (FAILED(h) || !(sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))) {
        g_hdr = 0;
        h = o_ResizeBuffers(g_sc, 0, g_w, g_h, DXGI_FORMAT_R8G8B8A8_UNORM, d.Flags);
        logf_("*** scRGB refused: SDR output, hr=%08lx\n", h);
    }
    if (!g_hdr) return;
    if (SUCCEEDED(IDXGISwapChain_GetContainingOutput(g_sc, &o))) {
        if (SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput6, (void **)&o6))) {
            DXGI_OUTPUT_DESC1 e;
            if (SUCCEEDED(IDXGIOutput6_GetDesc1(o6, &e))) {
                logf_("display: colorspace %d, peak %.0f nits, full frame %.0f nits\n", e.ColorSpace, e.MaxLuminance, e.MaxFullFrameLuminance);
                if (cfg.peak <= 0 && e.MaxLuminance > cfg.paper) cfg.peak = e.MaxLuminance;
            }
            IDXGIOutput6_Release(o6);
        }
        IDXGIOutput_Release(o);
    }
    if (cfg.peak <= 0) cfg.peak = 1000;
    if (cfg.peak < cfg.paper) cfg.peak = cfg.paper;
    logf_("paper white %.0f nits, peak %.0f nits\n", cfg.paper, cfg.peak);
}
static HRESULT initPass(void)
{
    ID3D10Device *d = g_dev; HRESULT h = S_OK;
    D3D10_BUFFER_DESC b = {16, D3D10_USAGE_DEFAULT, D3D10_BIND_CONSTANT_BUFFER, 0, 0};
    D3D10_RASTERIZER_DESC r = {D3D10_FILL_SOLID, D3D10_CULL_NONE}; D3D10_DEPTH_STENCIL_DESC z = {0}; D3D10_BLEND_DESC bl = {0};
    D3D10_SAMPLER_DESC s = {D3D10_FILTER_MIN_MAG_MIP_LINEAR, D3D10_TEXTURE_ADDRESS_CLAMP, D3D10_TEXTURE_ADDRESS_CLAMP, D3D10_TEXTURE_ADDRESS_CLAMP, 0, 1, D3D10_COMPARISON_NEVER};
    D3D10_TEXTURE1D_DESC t = {256, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D10_USAGE_DEFAULT, D3D10_BIND_SHADER_RESOURCE};
    if (g_vs) return S_OK;
    r.DepthClipEnable = TRUE; z.DepthFunc = D3D10_COMPARISON_ALWAYS;
    z.FrontFace.StencilFailOp = z.FrontFace.StencilDepthFailOp = z.FrontFace.StencilPassOp = D3D10_STENCIL_OP_KEEP; z.FrontFace.StencilFunc = D3D10_COMPARISON_ALWAYS; z.BackFace = z.FrontFace;
    bl.SrcBlend = bl.SrcBlendAlpha = D3D10_BLEND_ONE; bl.DestBlend = bl.DestBlendAlpha = D3D10_BLEND_ZERO; bl.BlendOp = bl.BlendOpAlpha = D3D10_BLEND_OP_ADD; memset(bl.RenderTargetWriteMask, 15, 8);
#define T(x) if (FAILED(h = (x))) { logf_("init failed %s %08lx\n", #x, h); return h; }
    T(ID3D10Device_CreateBuffer(d, &b, 0, &g_cb)) T(ID3D10Device_CreateRasterizerState(d, &r, &g_rs)) T(ID3D10Device_CreateDepthStencilState(d, &z, &g_ds))
    T(ID3D10Device_CreateBlendState(d, &bl, &g_bs)) T(ID3D10Device_CreateSamplerState(d, &s, &g_ss)) T(ID3D10Device_CreateTexture1D(d, &t, 0, &g_ramp))
    T(o_CreateShaderResourceView(d, (ID3D10Resource *)g_ramp, 0, &g_rampSRV)) T(o_CreatePixelShader(d, ps_out, sizeof ps_out, &g_ps))
    T(ID3D10Device_CreateVertexShader(d, vs_out, sizeof vs_out, &g_vs))
    return h;
}
static void output(void)
{
    ID3D10Device *d = g_dev; ID3D10Texture2D *bb; ID3D10RenderTargetView *rtv = 0;
    ID3D10RenderTargetView *ort[8]; ID3D10DepthStencilView *ods; ID3D10VertexShader *ovs; ID3D10PixelShader *ops; ID3D10GeometryShader *ogs;
    ID3D10Buffer *ocb; ID3D10ShaderResourceView *osr[2], *nsr[2]; ID3D10SamplerState *oss; ID3D10RasterizerState *ors; ID3D10DepthStencilState *odss; UINT oref; ID3D10BlendState *obs; FLOAT obf[4]; UINT om;
    ID3D10InputLayout *oil; D3D10_PRIMITIVE_TOPOLOGY otp; D3D10_VIEWPORT ovp[16], vp = {0, 0, g_w, g_h, 0, 1}; UINT nvp = 16; int i; ID3D10Predicate *opr; BOOL oprv;
    float c[4] = {cfg.paper, g_hdr ? cfg.peak : 0, g_off ? 0 : cfg.shoulder, (float)g_rampOn};
    if (!g_back || FAILED(initPass())) return;
    if (FAILED(o_GetBuffer(g_sc, 0, &IID_ID3D10Texture2D, (void **)&bb))) return;
    o_CreateRenderTargetView(d, (ID3D10Resource *)bb, 0, &rtv); ID3D10Texture2D_Release(bb);
    if (!rtv) return;
    if (g_rampDirty) {
        ID3D10Device_UpdateSubresource(d, (ID3D10Resource *)g_ramp, 0, 0, g_rampData, sizeof g_rampData, 0); g_rampDirty = 0;
    }
    ID3D10Device_UpdateSubresource(d, (ID3D10Resource *)g_cb, 0, 0, c, 0, 0);
    // save
    ID3D10Device_OMGetRenderTargets(d, 8, ort, &ods); ID3D10Device_VSGetShader(d, &ovs); ID3D10Device_PSGetShader(d, &ops); ID3D10Device_GSGetShader(d, &ogs);
    ID3D10Device_PSGetConstantBuffers(d, 0, 1, &ocb); ID3D10Device_PSGetShaderResources(d, 0, 2, osr); ID3D10Device_PSGetSamplers(d, 0, 1, &oss);
    ID3D10Device_RSGetState(d, &ors); ID3D10Device_OMGetDepthStencilState(d, &odss, &oref); ID3D10Device_OMGetBlendState(d, &obs, obf, &om);
    ID3D10Device_IAGetInputLayout(d, &oil); ID3D10Device_IAGetPrimitiveTopology(d, &otp); ID3D10Device_RSGetViewports(d, &nvp, ovp); ID3D10Device_GetPredication(d, &opr, &oprv);
    // draw
    nsr[0] = g_backSRV; nsr[1] = g_rampSRV;
    ID3D10Device_SetPredication(d, 0, 0); ID3D10Device_OMSetRenderTargets(d, 1, &rtv, 0); ID3D10Device_VSSetShader(d, g_vs); ID3D10Device_PSSetShader(d, g_ps); ID3D10Device_GSSetShader(d, 0);
    ID3D10Device_PSSetConstantBuffers(d, 0, 1, &g_cb); ID3D10Device_PSSetShaderResources(d, 0, 2, nsr); ID3D10Device_PSSetSamplers(d, 0, 1, &g_ss);
    ID3D10Device_RSSetState(d, g_rs); ID3D10Device_OMSetDepthStencilState(d, g_ds, 0); ID3D10Device_OMSetBlendState(d, g_bs, obf, ~0u);
    ID3D10Device_IASetInputLayout(d, 0); ID3D10Device_IASetPrimitiveTopology(d, D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ID3D10Device_RSSetViewports(d, 1, &vp);
    ID3D10Device_Draw(d, 3, 0);
    // restore: SRVs first, the back buffer copy is both an input here and the game's target
    ID3D10Device_PSSetShaderResources(d, 0, 2, osr); ID3D10Device_OMSetRenderTargets(d, 8, ort, ods);
    ID3D10Device_VSSetShader(d, ovs); ID3D10Device_PSSetShader(d, ops); ID3D10Device_GSSetShader(d, ogs); ID3D10Device_PSSetConstantBuffers(d, 0, 1, &ocb); ID3D10Device_PSSetSamplers(d, 0, 1, &oss);
    ID3D10Device_RSSetState(d, ors); ID3D10Device_OMSetDepthStencilState(d, odss, oref); ID3D10Device_OMSetBlendState(d, obs, obf, om);
    ID3D10Device_IASetInputLayout(d, oil); ID3D10Device_IASetPrimitiveTopology(d, otp); ID3D10Device_RSSetViewports(d, nvp, ovp); ID3D10Device_SetPredication(d, opr, oprv);
#define R(x) if (x) IUnknown_Release((IUnknown *)(x))
    for (i = 0; i < 8; i++) R(ort[i]);
    R(ods); R(ovs); R(ops); R(ogs); R(ocb); R(osr[0]); R(osr[1]); R(oss); R(ors); R(odss); R(obs); R(oil); R(opr); R(rtv);
}

DECL(HRESULT, GetBuffer, IDXGISwapChain *s, UINT i, REFIID iid, void **out)
{
    if (s != g_sc || i) return o_GetBuffer(s, i, iid, out);
    HRESULT h = makeBack();
    return FAILED(h) ? h : ID3D10Texture2D_QueryInterface(g_back, iid, out);
}
#ifdef DEVTEST
#include "devtest.h"
#endif
static void toggle(void)
{
    static int down; int k; DWORD pid = 0;
    if (!cfg.key) return;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    k = pid == GetCurrentProcessId() && (GetAsyncKeyState(cfg.key) & 0x8000);
    if (k && !down) { g_off = !g_off; logf_("toggle: %s\n", g_off ? "original clipping" : "HDR"); }
    down = k;
}
DECL(HRESULT, Present, IDXGISwapChain *s, UINT sync, UINT flags)
{
    if (s == g_sc && !(flags & DXGI_PRESENT_TEST)) {
        toggle();
        output();
#ifdef DEVTEST
        devtest();
#endif
    }
    return o_Present(s, sync, flags);
}
DECL(HRESULT, ResizeBuffers, IDXGISwapChain *s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags)
{
    HRESULT r;
    if (s != g_sc) return o_ResizeBuffers(s, n, w, h, f, flags);
    dropBack();
    if (f != DXGI_FORMAT_UNKNOWN) g_gameFmt = f;
    r = o_ResizeBuffers(s, 0, w, h, g_hdr ? HDR_FMT : DXGI_FORMAT_R8G8B8A8_UNORM, flags);
    logf_("resize %ux%u hr=%08lx\n", w, h, r);
    if (SUCCEEDED(r)) initSwapchain();
    return r;
}
DECL(HRESULT, GetDesc, IDXGISwapChain *s, DXGI_SWAP_CHAIN_DESC *d)
{
    HRESULT h = o_GetDesc(s, d);
    if (s == g_sc && SUCCEEDED(h)) { d->BufferDesc.Format = g_gameFmt; d->BufferCount = 1; d->SwapEffect = DXGI_SWAP_EFFECT_DISCARD; }
    return h;
}
DECL(HRESULT, ResizeTarget, IDXGISwapChain *s, const DXGI_MODE_DESC *m)
{
    DXGI_MODE_DESC e = *m;
    logf_("resize target %ux%u\n", m->Width, m->Height);
    if (s == g_sc) e.Format = g_hdr ? HDR_FMT : DXGI_FORMAT_R8G8B8A8_UNORM;
    return o_ResizeTarget(s, &e);
}
// The brightness slider goes through a GDI hardware gamma ramp, which is wrong or ignored in HDR: do it in the final pass.
static BOOL WINAPI h_SetDeviceGammaRamp(HDC dc, LPVOID p)
{
    const WORD *w = p; int i, k, on = 0;
    if (!w) return FALSE;
    for (i = 0; i < 256; i++) {
        for (k = 0; k < 3; k++) { int e = w[k * 256 + i] - i * 257; if (e > 257 || e < -257) on = 1; g_rampData[i][k] = w[k * 256 + i] / 65535.f; }
        g_rampData[i][3] = 1;
    }
    if (on != g_rampOn) logf_("gamma ramp: %s, middle %.3f white %.3f\n", on ? "custom" : "identity", (g_rampData[127][1] + g_rampData[128][1]) / 2, g_rampData[255][1]);
    g_rampOn = on; g_rampDirty = 1;
    return TRUE;
}
static void hookGamma(void)
{
    BYTE *m = (BYTE *)GetModuleHandleA(0); void *target = GetProcAddress(GetModuleHandleA("gdi32.dll"), "SetDeviceGammaRamp"), *unused;
    IMAGE_NT_HEADERS *nt = (void *)(m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
    IMAGE_IMPORT_DESCRIPTOR *d = (void *)(m + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; target && d->Name; d++) {
        void **t;
        if (lstrcmpiA((char *)m + d->Name, "gdi32.dll")) continue;
        for (t = (void **)(m + d->FirstThunk); *t; t++) if (*t == target) { hookSlot(t, h_SetDeviceGammaRamp, &unused); logf_("gamma ramp intercepted\n"); }
    }
}

DECL(HRESULT, CreateSwapChain, IDXGIFactory *f, IUnknown *u, DXGI_SWAP_CHAIN_DESC *c, IDXGISwapChain **out)
{
    ID3D10Device *d; DXGI_SWAP_CHAIN_DESC e; HRESULT h;
    if (!cfg.enabled || !c || !u || g_sc || FAILED(IUnknown_QueryInterface(u, &IID_ID3D10Device, (void **)&d))) return o_CreateSwapChain(f, u, c, out);
    e = *c; g_gameFmt = c->BufferDesc.Format;
    g_hdr = windowSupportsScRGB(c->OutputWindow);
    logf_(g_hdr ? "HDR output: yes\n" : "*** HDR output: NO. This window is SDR only (X11?): enable Wine-Wayland in the launcher. Showing the original SDR image.\n");
    e.BufferDesc.Format = g_hdr ? HDR_FMT : DXGI_FORMAT_R8G8B8A8_UNORM; e.BufferCount = 2; e.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; e.SampleDesc.Count = 1; e.SampleDesc.Quality = 0;
    e.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    h = o_CreateSwapChain(f, u, &e, out);
    logf_("CreateSwapChain %ux%u fmt %d ms %u windowed %d -> FP16 hr=%08lx\n", c->BufferDesc.Width, c->BufferDesc.Height, c->BufferDesc.Format, c->SampleDesc.Count, c->Windowed, h);
    if (FAILED(h)) { ID3D10Device_Release(d); return o_CreateSwapChain(f, u, c, out); }
    g_sc = *out; g_dev = d; ID3D10Device_Release(d); // both outlive every use here (Present)
    HOOK(g_sc, GetDesc); HOOK(g_sc, GetBuffer); HOOK(g_sc, Present); HOOK(g_sc, ResizeBuffers); HOOK(g_sc, ResizeTarget);
    HOOK(d, CreatePixelShader); HOOK(d, CreateTexture2D); HOOK(d, CreateRenderTargetView); HOOK(d, CreateShaderResourceView);
    HOOK(d, CopyResource); HOOK(d, CopySubresourceRegion); HOOK(d, ResolveSubresource);
    hookGamma();
    initSwapchain();
    return h;
}

// ---------------------------------------------------------------- exports
static FARPROC real(const char *n)
{
    static HMODULE m;
    if (!m) { char p[MAX_PATH + 16]; GetSystemDirectoryA(p, MAX_PATH); strcat(p, "\\dxgi.dll"); m = LoadLibraryA(p); }
    return m ? GetProcAddress(m, n) : 0;
}
static HRESULT hookFactory(HRESULT h, void **f)
{
    if (SUCCEEDED(h) && f && *f) { IDXGIFactory *x = *f; HOOK(x, CreateSwapChain); }
    return h;
}
#define CALL(name, sig, args) sig fn = (sig)real(name); return fn ? args : E_NOTIMPL
typedef HRESULT(WINAPI *F2)(REFIID, void **); typedef HRESULT(WINAPI *F3)(UINT, REFIID, void **); typedef HRESULT(WINAPI *F0)(void);
HRESULT WINAPI p_Factory(REFIID i, void **f) { CALL("CreateDXGIFactory", F2, hookFactory(fn(i, f), f)); }
HRESULT WINAPI p_Factory1(REFIID i, void **f) { CALL("CreateDXGIFactory1", F2, hookFactory(fn(i, f), f)); }
HRESULT WINAPI p_Factory2(UINT g, REFIID i, void **f) { CALL("CreateDXGIFactory2", F3, hookFactory(fn(g, i, f), f)); }
HRESULT WINAPI p_Debug1(UINT g, REFIID i, void **f) { CALL("DXGIGetDebugInterface1", F3, fn(g, i, f)); }
HRESULT WINAPI p_Removal(void) { CALL("DXGIDeclareAdapterRemovalSupport", F0, fn()); }

BOOL WINAPI DllMain(HINSTANCE m, DWORD why, LPVOID r)
{
    if (why == DLL_PROCESS_ATTACH) {
        char *s; GetModuleFileNameA(m, dir, MAX_PATH); s = strrchr(dir, '\\'); if (s) s[1] = 0;
        loadConfig();
        // DXVK_HDR is left to Proton: forcing it makes DXVK claim HDR on SDR outputs, then clip everything above 80 nits.
        DisableThreadLibraryCalls(m);
    }
    return TRUE;
}
