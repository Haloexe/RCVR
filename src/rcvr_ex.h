// RCVR - Direct3D 9Ex support shared by the built-in d3d8to9 layer and RCVR itself.
//
// With "GPU frame sharing" on, the game's Direct3D 9 device is made a 9Ex device, so each eye's picture can be
// handed to SteamVR's Direct3D 11 device on the graphics card (a shared texture) instead of being read back to
// system memory and uploaded again. A 9Ex device has no D3DPOOL_MANAGED: a resource the game asks for in that
// pool is made in D3DPOOL_DEFAULT (on the GPU) and given a CPU-side copy - a system-memory twin texture, surface
// or volume, or a block of memory for a vertex / index buffer. Locks go to the copy; unlocking uploads what was
// written. The copy hangs off the resource as private data, so Direct3D frees it with the resource.
#pragma once
#include <windows.h>
#include <d3d9.h>
#include <stdlib.h>
#include <string.h>
#include <new>

// Two private-data entries: the holder (D3DSPD_IUNKNOWN - Direct3D keeps a reference and releases it with the
// resource) and a plain copy of its address (read back without any reference counting).
static const GUID RCVR_GUID_Hold    = { 0x7c1e2b3a, 0x4d5f, 0x4a6b, { 0x9e, 0x8d, 0x21, 0x43, 0x65, 0x87, 0xa9, 0xc1 } };
static const GUID RCVR_GUID_HoldPtr = { 0x7c1e2b3a, 0x4d5f, 0x4a6b, { 0x9e, 0x8d, 0x21, 0x43, 0x65, 0x87, 0xa9, 0xc2 } };

class RcvrHold : public IUnknown
{
public:
    IUnknown* twin = nullptr;      // system-memory twin: texture / cube texture / volume texture / surface / volume
    BYTE*     mem  = nullptr;      // a vertex / index buffer's copy
    UINT      size = 0;

    static RcvrHold* ForTwin(IUnknown* t) { RcvrHold* h = new (std::nothrow) RcvrHold(); if (h && t) { h->twin = t; t->AddRef(); } return h; }
    static RcvrHold* ForMemory(UINT n)
    {
        RcvrHold* h = new (std::nothrow) RcvrHold();
        if (!h) return nullptr;
        h->mem = (BYTE*)calloc(n ? n : 1, 1);
        if (!h->mem) { h->Release(); return nullptr; }
        h->size = n;
        return h;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown)) { *ppv = static_cast<IUnknown*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&refs);
        if (r == 0) { if (twin) twin->Release(); free(mem); delete this; }
        return (ULONG)r;
    }
private:
    RcvrHold() {}
    virtual ~RcvrHold() {}
    LONG refs = 1;
};

// Hang a holder off a resource (anything with Set/GetPrivateData: resources, surfaces, volumes). The resource
// takes its own reference; the caller still releases the one it has.
template <class R> inline bool RcvrAttach(R* res, RcvrHold* h)
{
    if (!res || !h) return false;
    IUnknown* u = static_cast<IUnknown*>(h);
    // (with D3DSPD_IUNKNOWN the data pointer IS the interface; Direct3D AddRefs it, and releases it with the resource)
    if (FAILED(res->SetPrivateData(RCVR_GUID_Hold, u, sizeof(IUnknown*), D3DSPD_IUNKNOWN))) return false;
    if (FAILED(res->SetPrivateData(RCVR_GUID_HoldPtr, &h, sizeof(h), 0))) { res->FreePrivateData(RCVR_GUID_Hold); return false; }
    return true;
}
// The holder of a resource standing in for a managed one, or null. (No reference is taken: it lives as long as the resource.)
template <class R> inline RcvrHold* RcvrHoldOf(R* res)
{
    if (!res) return nullptr;
    RcvrHold* h = nullptr;
    DWORD n = sizeof(h);
    if (FAILED(res->GetPrivateData(RCVR_GUID_HoldPtr, &h, &n)) || n != sizeof(h)) return nullptr;
    return h;
}

// A rect safe for UpdateSurface: block-compressed formats need whole 4x4 blocks (else the whole surface is copied).
inline const RECT* RcvrUploadRect(IDirect3DSurface9* s, const RECT* r)
{
    if (!r || !s) return nullptr;
    D3DSURFACE_DESC d;
    if (FAILED(s->GetDesc(&d))) return nullptr;
    if (r->left < 0 || r->top < 0 || r->right > (LONG)d.Width || r->bottom > (LONG)d.Height || r->left >= r->right || r->top >= r->bottom) return nullptr;
    bool dxt = d.Format == D3DFMT_DXT1 || d.Format == D3DFMT_DXT2 || d.Format == D3DFMT_DXT3 || d.Format == D3DFMT_DXT4 || d.Format == D3DFMT_DXT5;
    if (dxt && ((r->left & 3) || (r->top & 3) || ((r->right & 3) && r->right != (LONG)d.Width) || ((r->bottom & 3) && r->bottom != (LONG)d.Height))) return nullptr;
    return r;
}
// What the stand-ins came to (logged by RCVR). upTicks / lockTicks: time (QueryPerformanceCounter ticks) the game's
// thread spent uploading stand-ins and locking textures' memory copies (the hitch log; only the game's thread adds).
struct RcvrExStats { volatile LONG textures, cubes, volumes, vbuffers, ibuffers, fallbacks, uploads, failedUploads;
                     volatile LONG presentFailed;    // (a Present failed on the 9Ex device: check its state)
                     volatile LONGLONG upTicks, lockTicks; };
extern RcvrExStats g_rcvrEx;
inline LONGLONG RcvrTicks() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

// Upload a system-memory surface (all of it, or rect r) to its GPU counterpart.
inline HRESULT RcvrUploadSurface(IDirect3DDevice9* dev, IDirect3DSurface9* src, IDirect3DSurface9* dst, const RECT* r)
{
    if (!dev || !src || !dst) return D3DERR_INVALIDCALL;
    r = RcvrUploadRect(dst, r);
    POINT pt = { r ? r->left : 0, r ? r->top : 0 };
    LONGLONG t0 = RcvrTicks();
    HRESULT hr = dev->UpdateSurface(src, r, dst, r ? &pt : nullptr);
    g_rcvrEx.upTicks += RcvrTicks() - t0;
    return hr;
}

// ---- Headset resolution (RenderScale; "Headset resolution" in the RCVR menu). Each eye's picture is the game's back
// buffer, so its size was the game's window (or fullscreen mode): capped by the monitor, and by the game's own list of
// resolutions. With it above 1, the game draws into RCVR's own picture, RenderScale times that size, instead: RCVR hands
// it out as the back buffer (IDirect3DDevice9::GetBackBuffer, main.cpp) with a depth buffer of its size as the automatic
// one, and d3d8to9 turns what the game does in its back buffer's pixels into the picture's - viewports, cleared rects,
// copies out of it, screen-pixel (pretransformed) vertices - and tells the game its back buffer's own size. When the frame
// is presented, the picture is shrunk into the real back buffer (the window on the desktop).
struct RcvrVbb {
    IDirect3DSurface9* bb = nullptr;      // the picture the game draws into, standing in for its back buffer
    IDirect3DSurface9* ds = nullptr;      // its depth buffer, standing in for the automatic one
    float sx = 1.0f, sy = 1.0f;           // its size over the game's back buffer
    UINT  gw = 0, gh = 0;                 // the game's back buffer (kept while it's off too)
    UINT  w = 0, h = 0;                   // the picture
    volatile LONG wantReset = 0;          // a new size: the game is told its device needs resetting (d3d8to9), until it
    DWORD wantResetAt = 0;                //   resets - or for 2 s at most (GetTickCount when it was first told)
    D3DVIEWPORT9 gameVp = {}, setVp = {}; // the game's last viewport on the picture, and the one set for it
    volatile LONG unscaled = 0;           // copies into it from system memory, which can't be scaled (logged)
    volatile LONG scaledRTs = 0;          // the game's own render targets made bigger too (RcvrScaledSize; logged)
    volatile LONG staleRTs = 0;           //   ...and ones made at an earlier size still drawn into (logged)
    UINT lastGw = 0, lastGh = 0, lastW = 0, lastH = 0;   // the last one: the size the game asked for, and the size made
};
extern RcvrVbb g_rcvrVbb;
inline bool RcvrVbbOn() { return g_rcvrVbb.bb != nullptr; }
// a position in the game's back buffer's pixels -> the picture's (a pixel's edges stay its edges: XYZRHW pixel centres
// are at whole numbers, so the edge at -0.5 stays at -0.5)
inline float RcvrVbbX(float x) { return (x + 0.5f) * g_rcvrVbb.sx - 0.5f; }
inline float RcvrVbbY(float y) { return (y + 0.5f) * g_rcvrVbb.sy - 0.5f; }
inline LONG  RcvrVbbScaleI(LONG v, float s, UINT mx) { LONG r = (LONG)((float)v * s + 0.5f); if (r < 0) r = 0; if (r > (LONG)mx) r = (LONG)mx; return r; }
inline D3DVIEWPORT9 RcvrVbbScaleVp(const D3DVIEWPORT9& g)
{
    D3DVIEWPORT9 v = g;
    const LONG x0 = RcvrVbbScaleI((LONG)g.X, g_rcvrVbb.sx, g_rcvrVbb.w), y0 = RcvrVbbScaleI((LONG)g.Y, g_rcvrVbb.sy, g_rcvrVbb.h);
    const LONG x1 = RcvrVbbScaleI((LONG)(g.X + g.Width), g_rcvrVbb.sx, g_rcvrVbb.w), y1 = RcvrVbbScaleI((LONG)(g.Y + g.Height), g_rcvrVbb.sy, g_rcvrVbb.h);
    v.X = (DWORD)x0; v.Y = (DWORD)y0; v.Width = (DWORD)(x1 > x0 ? x1 - x0 : 0); v.Height = (DWORD)(y1 > y0 ? y1 - y0 : 0);
    return v;
}
inline D3DVIEWPORT9 RcvrVbbUnscaleVp(const D3DVIEWPORT9& p)
{
    D3DVIEWPORT9 v = p;
    const LONG x0 = RcvrVbbScaleI((LONG)p.X, 1.0f / g_rcvrVbb.sx, g_rcvrVbb.gw), y0 = RcvrVbbScaleI((LONG)p.Y, 1.0f / g_rcvrVbb.sy, g_rcvrVbb.gh);
    const LONG x1 = RcvrVbbScaleI((LONG)(p.X + p.Width), 1.0f / g_rcvrVbb.sx, g_rcvrVbb.gw), y1 = RcvrVbbScaleI((LONG)(p.Y + p.Height), 1.0f / g_rcvrVbb.sy, g_rcvrVbb.gh);
    v.X = (DWORD)x0; v.Y = (DWORD)y0; v.Width = (DWORD)(x1 > x0 ? x1 - x0 : 0); v.Height = (DWORD)(y1 > y0 ? y1 - y0 : 0);
    return v;
}
inline RECT RcvrVbbScaleRect(const RECT& r)
{
    RECT o;
    o.left = RcvrVbbScaleI(r.left, g_rcvrVbb.sx, g_rcvrVbb.w);   o.right  = RcvrVbbScaleI(r.right, g_rcvrVbb.sx, g_rcvrVbb.w);
    o.top  = RcvrVbbScaleI(r.top, g_rcvrVbb.sy, g_rcvrVbb.h);    o.bottom = RcvrVbbScaleI(r.bottom, g_rcvrVbb.sy, g_rcvrVbb.h);
    return o;
}
// ---- The game's own render targets at its back buffer's size, and its frame effects' smaller ones (1/2 .. 1/16 of it):
// with Headset resolution on they're made bigger by as much as the picture is. With the game's frame effects on, it draws
// the world into one of them off the screen and puts that back on the screen afterwards (UFrameFX's WorkingTarget):
// made at the game's size, the world in the headset was only as sharp as the window, stretched - while the HUD, drawn
// straight onto the picture, was sharp. The game still sees the size it asked for (a mark on the surface and its texture
// holds it), and d3d8to9 scales what it does in their pixels as it does on the picture.
static const GUID kRcvrScaledGuid = { 0x7c2b9e41, 0x5d3a, 0x4c6f, { 0x8e, 0x12, 0x52, 0x43, 0x56, 0x52, 0x53, 0x54 } };
struct RcvrScaledMark { UINT gw, gh, w, h; };     // the size the game asked for, the size made
// The game's w x h one of those? Then the size to make it (sw x sh).
inline bool RcvrScaledSize(UINT w, UINT h, UINT& sw, UINT& sh)
{
    if (!g_rcvrVbb.bb || !g_rcvrVbb.gw || !g_rcvrVbb.gh) return false;
    for (int k = 0; k <= 4; ++k) {                         // (the engine's floor(size x 1/2^k))
        const UINT fw = g_rcvrVbb.gw >> k, fh = g_rcvrVbb.gh >> k;
        if (fw < 16 || fh < 16) break;
        if (w != fw || h != fh) continue;
        sw = (UINT)((float)w * g_rcvrVbb.sx + 0.5f); sh = (UINT)((float)h * g_rcvrVbb.sy + 0.5f);
        if (sw > g_rcvrVbb.w) sw = g_rcvrVbb.w;
        if (sh > g_rcvrVbb.h) sh = g_rcvrVbb.h;
        return sw > w || sh > h;
    }
    return false;
}
inline void RcvrMarkScaled(IDirect3DResource9* r, UINT gw, UINT gh, UINT w, UINT h)
{
    if (!r) return;
    RcvrScaledMark m = { gw, gh, w, h };
    r->SetPrivateData(kRcvrScaledGuid, &m, sizeof(m), 0);
}
inline bool RcvrScaledMarkOf(IDirect3DResource9* r, RcvrScaledMark& m)
{
    DWORD n = sizeof(m);
    return r && SUCCEEDED(r->GetPrivateData(kRcvrScaledGuid, &m, &n)) && n == sizeof(m);
}
// A surface the game draws into in its own pixels, bigger than it thinks: the picture, its depth buffer, or one of those
// made at the picture's scale now (one made at an earlier scale - kept through a device reset - isn't: counted, logged).
// *gw x *gh: the size the game sees.
inline bool RcvrScaledSurface(IDirect3DSurface9* s, UINT* gw = nullptr, UINT* gh = nullptr)
{
    if (!s || !g_rcvrVbb.bb) return false;
    if (s == g_rcvrVbb.bb || s == g_rcvrVbb.ds) { if (gw) *gw = g_rcvrVbb.gw; if (gh) *gh = g_rcvrVbb.gh; return true; }
    RcvrScaledMark m;
    if (!RcvrScaledMarkOf(s, m)) return false;
    UINT sw = 0, sh = 0;
    if (!RcvrScaledSize(m.gw, m.gh, sw, sh) || sw != m.w || sh != m.h) { InterlockedIncrement(&g_rcvrVbb.staleRTs); return false; }
    if (gw) *gw = m.gw;
    if (gh) *gh = m.gh;
    return true;
}
// The device's current render target is the picture, or one of those.
inline bool RcvrVbbIsTarget(IDirect3DDevice9* dev)
{
    if (!g_rcvrVbb.bb || !dev) return false;
    IDirect3DSurface9* rt = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &rt)) || !rt) return false;
    const bool on = RcvrScaledSurface(rt);
    rt->Release();
    return on;
}
// main.cpp, for d3d8to9:
// - one of the game's pretransformed (screen-pixel) draws into the picture, drawn again with its positions in the
//   picture's pixels. kind: 0 DrawPrimitive (start = first vertex), 1 DrawIndexedPrimitive (start = first index),
//   2 DrawPrimitiveUP, 3 DrawIndexedPrimitiveUP. False: not one of those, drawn as it is.
bool RcvrVbbDraw(IDirect3DDevice9* dev, int kind, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT start, UINT n,
                 const void* idx, D3DFORMAT idxFmt, const void* verts, UINT stride, HRESULT* hr);
// - the picture shrunk to the game's back buffer's size, in system memory (for the game locking its back buffer to read
//   it: screenshots). Null if that can't be done.
IDirect3DSurface9* RcvrVbbReadback(IDirect3DDevice9* dev);
