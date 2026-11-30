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
