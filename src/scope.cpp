// RCVR - the DC-17m sniper's true scope.
//
// When your eye is at the scope (motion.cpp), the engine draws the frame once more from the scope with a narrow
// field of view (vr.cpp, ue2.cpp). The middle of that image is cut into a square render target and dressed like
// the game's own sniper zoom: its overlay (FrameFX.FBFX.SniperOverlay - the blue tint, tick ring and side bands,
// with the view darkened outside the clear circle as the game's VisionShaderSniper does), its reticle
// (HUD_WeaponSniperPC, redrawn sharper), the shot-recharge arc in the HUD's light blue (HUDTextures.Icons.
// SniperRecharge) and the zoom level. That image is drawn on the scope's eyepiece as an image at infinity: each
// eye sees through the lens the part of it in the direction it looks, as through a real scope - the reticle stays
// on the target when your head moves, and the view darkens at the edge when your eye is off the scope's axis.
#include "common.h"
#include <math.h>
#include <string.h>
#include "art.h"            // the game's overlay (FrameFX.FBFX.SniperOverlay), read from the player's copy of the game

extern bool g_rcvrOwnDraw;
static const float kPi = 3.14159265358979f;
static const float kDeg = kPi / 180.0f;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static IDirect3DDevice9*  g_dev = nullptr;
static IDirect3DTexture9* g_rt = nullptr;        // the scope's image (render target)
static IDirect3DSurface9* g_rtSurf = nullptr;
static int  g_rtSize = 0;
static bool g_rtMips = false, g_rtFailed = false, g_artFailed = false, g_ovFailed = false;
static IDirect3DTexture9* g_ovTex = nullptr;     // the game's overlay
static IDirect3DTexture9* g_retTex = nullptr;    // the reticle
static float    g_capF[3], g_capR[3], g_capU[3]; // the camera the image was drawn with (world axes)
static uint64_t g_capFrame = 0;
static bool     g_capValid = false;

static D3DTEXTUREFILTERTYPE g_copyFilter = D3DTEXF_LINEAR;

void Scope_OnDeviceReset() { SafeRelease(g_rtSurf); SafeRelease(g_rt); g_rtSize = 0; g_capValid = false; g_rtFailed = false; }
bool Scope_HaveImage() { return g_capValid && g_rt && VR_FrameIndex() - g_capFrame <= 2; }

static int WantSize() { int s = g_cfg.scopeRes; return s <= 640 ? 512 : s <= 1400 ? 1024 : 2048; }

static bool EnsureRT(IDirect3DDevice9* dev)
{
    if (dev != g_dev) {
        SafeRelease(g_rtSurf); SafeRelease(g_rt); SafeRelease(g_ovTex); SafeRelease(g_retTex);
        g_dev = dev; g_rtFailed = g_artFailed = g_ovFailed = false; g_rtSize = 0; g_capValid = false;
    }
    int want = WantSize();
    if (g_rt && g_rtSize == want) return true;
    SafeRelease(g_rtSurf); SafeRelease(g_rt);
    if (g_rtFailed) return false;
    HRESULT hr = dev->CreateTexture(want, want, 0, D3DUSAGE_RENDERTARGET | D3DUSAGE_AUTOGENMIPMAP, D3DFMT_X8R8G8B8,
                                    D3DPOOL_DEFAULT, &g_rt, nullptr);
    g_rtMips = hr == D3D_OK;                      // (D3DOK_NOAUTOGEN: made, but its mips won't be generated)
    if (FAILED(hr)) {
        g_rt = nullptr;
        hr = dev->CreateTexture(want, want, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_rt, nullptr);
        g_rtMips = false;
    }
    if (FAILED(hr) || !g_rt) {
        g_rt = nullptr; g_rtFailed = true;
        Log("Scope: could not create its %dx%d image (0x%08lX) - the scope shows nothing", want, want, hr);
        return false;
    }
    if (FAILED(g_rt->GetSurfaceLevel(0, &g_rtSurf))) { SafeRelease(g_rt); g_rtFailed = true; return false; }
    if (g_rtMips) g_rt->SetAutoGenFilterType(D3DTEXF_LINEAR);
    g_rtSize = want;
    Log("Scope: %dx%d image%s", want, want, g_rtMips ? " (mipmapped)" : "");
    return true;
}

// A managed texture with a box-filtered mip chain.
static IDirect3DTexture9* MakeTexture(IDirect3DDevice9* dev, const unsigned int* px, int W, int H, const char* what)
{
    int levels = 1; for (int s = W > H ? W : H; s > 1; s >>= 1) ++levels;
    IDirect3DTexture9* t = nullptr;
    if (FAILED(RCVR_MakeTexture(dev, W, H, levels, D3DFMT_A8R8G8B8, &t)) || !t) {
        Log("Scope: could not create the %s texture", what);
        return nullptr;
    }
    unsigned int* cur = new unsigned int[W * H];
    memcpy(cur, px, sizeof(unsigned int) * W * H);
    int w = W, h = H;
    for (int lv = 0; lv < levels; ++lv) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(t->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < h; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, cur + y * w, w * 4);
            t->UnlockRect(lv);
        }
        if (lv + 1 == levels) break;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        unsigned int* nxt = new unsigned int[nw * nh];
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) {
            unsigned int acc[4] = {};
            for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                int sx = x * 2 + dx < w ? x * 2 + dx : w - 1, sy = y * 2 + dy < h ? y * 2 + dy : h - 1;
                unsigned int p = cur[sy * w + sx];
                for (int c = 0; c < 4; ++c) acc[c] += (p >> (c * 8)) & 0xFF;
            }
            unsigned int o = 0; for (int c = 0; c < 4; ++c) o |= ((acc[c] + 2) / 4 & 0xFF) << (c * 8);
            nxt[y * nw + x] = o;
        }
        delete[] cur; cur = nxt; w = nw; h = nh;
    }
    delete[] cur;
    RCVR_TextureFilled(dev, &t);
    return t;
}

// The game's sniper reticle (HUD_WeaponSniperPC, 64 pixels across), redrawn at 256: a thin outer ring, four thick
// arcs with gaps at the cross, a faint cross and a bright centre - white, the shape in the alpha.
static void MakeReticle(unsigned int* px, int N)
{
    const int ss = 4;
    for (int y = 0; y < N; ++y) for (int x = 0; x < N; ++x) {
        float acc = 0.0f;
        for (int j = 0; j < ss; ++j) for (int i = 0; i < ss; ++i) {
            float ax = ((x + (i + 0.5f) / ss) / N - 0.5f) * 64.0f, ay = ((y + (j + 0.5f) / ss) / N - 0.5f) * 64.0f;
            float r = sqrtf(ax * ax + ay * ay);
            float ang = atan2f(fabsf(ay), fabsf(ax)) / kDeg, off = ang < 45.0f ? ang : 90.0f - ang;
            float a = 0.0f;
            if (r >= 20.0f && r <= 22.0f) a = 0.42f;
            if (r >= 14.5f && r <= 18.5f && off >= 14.0f) a = 1.0f;
            if ((fabsf(ax) <= 1.0f || fabsf(ay) <= 1.0f) && r <= 22.0f && a < 0.26f) a = 0.26f;
            if (fabsf(ax) <= 1.15f && fabsf(ay) <= 1.15f) a = 1.0f;
            acc += a;
        }
        unsigned int A = (unsigned int)(acc / (ss * ss) * 255.0f + 0.5f);
        px[y * N + x] = (A << 24) | 0x00FFFBFFu;
    }
}

static bool EnsureArt(IDirect3DDevice9* dev)
{
    if (g_artFailed) return false;
    if (!g_ovTex && !g_ovFailed && (Art_Ready() & ART_SCOPE)) {     // (once it's been read: until then, the reticle alone)
        g_ovTex = MakeTexture(dev, g_art.scopeOv, kScopeOvW, kScopeOvH, "sniper overlay");
        if (!g_ovTex) g_ovFailed = true;
    }
    if (!g_retTex) {
        const int N = 256;
        unsigned int* px = new unsigned int[N * N];
        MakeReticle(px, N);
        g_retTex = MakeTexture(dev, px, N, N, "sniper reticle");
        delete[] px;
    }
    if (!g_retTex) { g_artFailed = true; return false; }
    return true;
}

// ---- composing the scope's image (pixels of the square render target; s = 1 is the clear circle's edge)
struct RV { float x, y, z, rhw; DWORD c; float u, v; };
static const DWORD kFvfRV = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
static float PX(float s, int S) { return (s / kScopeSMax * 0.5f + 0.5f) * S - 0.5f; }
static float PY(float s, int S) { return (0.5f - s / kScopeSMax * 0.5f) * S - 0.5f; }
static RV MkRV(float x, float y, DWORD c, float u, float v) { RV r = { x, y, 0.0f, 1.0f, c, u, v }; return r; }

// A ring segment with soft edges; angles in degrees (0 = right, 90 = up). Triangles into out[]; returns the count.
static int Band(RV* out, int n, int max, int S, float r0, float r1, float a0, float a1, DWORD rgb, float alpha, float feather)
{
    int steps = (int)(fabsf(a1 - a0) / 3.0f) + 1;
    float rr[4] = { r0 - feather, r0, r1, r1 + feather }, aa[4] = { 0.0f, alpha, alpha, 0.0f };
    for (int k = 0; k < 3; ++k)
        for (int i = 0; i < steps; ++i) {
            if (n + 6 > max) return n;
            float t0 = (a0 + (a1 - a0) * i / steps) * kDeg, t1 = (a0 + (a1 - a0) * (i + 1) / steps) * kDeg;
            DWORD c0 = ((DWORD)(aa[k] * 255.0f + 0.5f) << 24) | rgb, c1 = ((DWORD)(aa[k + 1] * 255.0f + 0.5f) << 24) | rgb;
            RV p0 = MkRV(PX(rr[k] * cosf(t0), S), PY(rr[k] * sinf(t0), S), c0, 0, 0);
            RV p1 = MkRV(PX(rr[k + 1] * cosf(t0), S), PY(rr[k + 1] * sinf(t0), S), c1, 0, 0);
            RV p2 = MkRV(PX(rr[k + 1] * cosf(t1), S), PY(rr[k + 1] * sinf(t1), S), c1, 0, 0);
            RV p3 = MkRV(PX(rr[k] * cosf(t1), S), PY(rr[k] * sinf(t1), S), c0, 0, 0);
            out[n++] = p0; out[n++] = p1; out[n++] = p2; out[n++] = p0; out[n++] = p2; out[n++] = p3;
        }
    return n;
}

static void ComposeStates(IDirect3DDevice9* dev)
{
    dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr);
    dev->SetFVF(kFvfRV);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    dev->SetTexture(1, nullptr);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    dev->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
    dev->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
}
static void UseTexture(IDirect3DDevice9* dev, IDirect3DTexture9* t, bool modulate)
{
    dev->SetTexture(0, t);
    if (t) {
        dev->SetTextureStageState(0, D3DTSS_COLOROP, modulate ? D3DTOP_MODULATE : D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, modulate ? D3DTOP_MODULATE : D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    } else {
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    }
}

bool Scope_Compose(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT& crop, const float F[3], const float R[3], const float U[3])
{
    if (!dev || !src || !EnsureRT(dev)) return false;
    g_capValid = false;                                      // (level 0 is about to change)
    HRESULT hr = dev->StretchRect(src, &crop, g_rtSurf, nullptr, g_copyFilter);
    if (FAILED(hr) && g_copyFilter != D3DTEXF_NONE) {        // no filtered copies on this card: plain ones
        g_copyFilter = D3DTEXF_NONE;
        Log("Scope: filtered copy not supported - using a plain one");
        hr = dev->StretchRect(src, &crop, g_rtSurf, nullptr, g_copyFilter);
    }
    if (FAILED(hr)) {
        static int warned = 0;
        if (warned++ < 3) Log("Scope: could not copy the scope's view (StretchRect 0x%08lX)", hr);
        return false;
    }
    bool art = EnsureArt(dev);
    ScopeHud hud = { 1.0f, 0, 1 };
    Motion_ScopeHud(hud);
    const int S = g_rtSize;

    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb)) || !sb) return false;
    sb->Capture();
    IDirect3DSurface9* oldRT = nullptr; IDirect3DSurface9* oldDS = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &oldRT)) || !oldRT) {
        oldRT = nullptr;
        if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &oldRT))) oldRT = nullptr;
    }
    if (!oldRT) { sb->Release(); return false; }             // nowhere to go back to: don't touch the target
    dev->GetDepthStencilSurface(&oldDS);
    dev->SetRenderTarget(0, g_rtSurf);
    dev->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp = { 0, 0, (DWORD)S, (DWORD)S, 0.0f, 1.0f };
    dev->SetViewport(&vp);
    g_rcvrOwnDraw = true;                                    // our own pixels: no HUD remap
    bool dressed = false;
    if (SUCCEEDED(dev->BeginScene())) {
        dressed = true;
        ComposeStates(dev);
        const DWORD white = 0xFFFFFFFFu;
        if (art && g_ovTex) {
            // the game's overlay: the view darkened outside the clear circle (alpha), its blue added (rgb)
            float u0 = 0.5f - kScopeSMax * kScopeOvSemiU, u1 = 0.5f + kScopeSMax * kScopeOvSemiU;
            float v0 = 0.5f - kScopeSMax * kScopeOvSemiV, v1 = 0.5f + kScopeSMax * kScopeOvSemiV;
            RV q[4] = { MkRV(-0.5f, -0.5f, white, u0, v0), MkRV(S - 0.5f, -0.5f, white, u1, v0),
                        MkRV(-0.5f, S - 0.5f, white, u0, v1), MkRV(S - 0.5f, S - 0.5f, white, u1, v1) };
            UseTexture(dev, g_ovTex, false);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(RV));
        }
        if (art) {
            // the reticle
            float Q = 0.25f * g_cfg.scopeReticle;
            RV r[4] = { MkRV(PX(-Q, S), PY(Q, S), white, 0, 0), MkRV(PX(Q, S), PY(Q, S), white, 1, 0),
                        MkRV(PX(-Q, S), PY(-Q, S), white, 0, 1), MkRV(PX(Q, S), PY(-Q, S), white, 1, 1) };
            UseTexture(dev, g_retTex, true);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, r, sizeof(RV));
        }
        // the shot recharging (left, fills from the bottom) and the zoom level (right), in the HUD's light blue
        static RV tri[4096];
        const DWORD blue = 0x00C6EBFFu;
        int n = 0;
        float f = hud.recharge < 0.0f ? 0.0f : hud.recharge > 1.0f ? 1.0f : hud.recharge;
        float split = 208.0f - 56.0f * f;
        if (f < 0.999f) n = Band(tri, n, 4096, S, 0.865f, 0.915f, 152.0f, split, blue, 0.22f, 0.012f);
        if (f > 0.001f) n = Band(tri, n, 4096, S, 0.865f, 0.915f, split, 208.0f, blue, f >= 0.999f ? 0.75f : 0.9f, 0.012f);
        for (int i = 0; i < hud.nZoom && i < 4; ++i) {
            float c = (i - (hud.nZoom - 1) * 0.5f) * 9.0f;
            n = Band(tri, n, 4096, S, 0.865f, 0.915f, c - 3.2f, c + 3.2f, blue, i <= hud.zoom ? 0.85f : 0.22f, 0.012f);
        }
        // the inside of the tube beyond the overlay: black
        n = Band(tri, n, 4096, S, 1.66f, 2.60f, 0.0f, 360.0f, 0x00000000u, 1.0f, 0.10f);
        UseTexture(dev, nullptr, false);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        if (n >= 3) dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, tri, sizeof(RV));
        dev->EndScene();
    }
    g_rcvrOwnDraw = false;
    dev->SetRenderTarget(0, oldRT);
    dev->SetDepthStencilSurface(oldDS);
    SafeRelease(oldRT); SafeRelease(oldDS);
    sb->Apply();
    sb->Release();
    if (!dressed) {
        static int warned = 0;
        if (warned++ < 3) Log("Scope: could not draw the scope's markings (BeginScene failed)");
        return false;
    }
    if (g_rtMips) g_rt->GenerateMipSubLevels();
    for (int i = 0; i < 3; ++i) { g_capF[i] = F[i]; g_capR[i] = R[i]; g_capU[i] = U[i]; }
    g_capFrame = VR_FrameIndex();
    g_capValid = true;
    return true;
}

// ---- the lens: a disc on the eyepiece showing the image at infinity, with a dark rim
void Scope_DrawLens(IDirect3DDevice9* dev, const float eye[3])
{
    ScopeLens L;
    if (!dev || dev != g_dev || !Scope_HaveImage() || !Motion_ScopeLens(L) || L.alpha <= 0.01f || !(L.radius > 0.0f)) return;
    float tanA = Motion_ScopeFieldTan();
    if (!(tanA > 0.01f)) return;
    const float k = 0.5f / (tanA * kScopeSMax);
    const int N = 48;
    struct LV { float x, y, z; DWORD c; float u, v; };
    static LV disc[N * 3], rim[N * 6];
    DWORD a = (DWORD)(L.alpha * 255.0f + 0.5f);
    DWORD white = (a << 24) | 0x00FFFFFFu;
    DWORD rimOut = ((DWORD)(L.alpha * 0.85f * 255.0f + 0.5f) << 24), rimIn = 0;
    auto mk = [&](float cs, float sn, float rf, DWORD col) -> LV {
        LV o;
        float P[3];
        for (int i = 0; i < 3; ++i) P[i] = L.C[i] + (L.R[i] * cs + L.U[i] * sn) * L.radius * rf;
        o.x = P[0]; o.y = P[1]; o.z = P[2]; o.c = col;
        float d[3] = { P[0] - eye[0], P[1] - eye[1], P[2] - eye[2] };
        float D = d[0] * g_capF[0] + d[1] * g_capF[1] + d[2] * g_capF[2];
        if (D < 1e-3f) D = 1e-3f;
        o.u = 0.5f + k * (d[0] * g_capR[0] + d[1] * g_capR[1] + d[2] * g_capR[2]) / D;
        o.v = 0.5f - k * (d[0] * g_capU[0] + d[1] * g_capU[1] + d[2] * g_capU[2]) / D;
        return o;
    };
    LV ctr = mk(0.0f, 0.0f, 0.0f, white);
    for (int i = 0; i < N; ++i) {
        float t0 = i * 2.0f * kPi / N, t1 = (i + 1) * 2.0f * kPi / N;
        float c0 = cosf(t0), s0 = sinf(t0), c1 = cosf(t1), s1 = sinf(t1);
        disc[i * 3] = ctr; disc[i * 3 + 1] = mk(c0, s0, 1.0f, white); disc[i * 3 + 2] = mk(c1, s1, 1.0f, white);
        LV a0 = mk(c0, s0, 0.86f, rimIn), a1 = mk(c1, s1, 0.86f, rimIn), b0 = mk(c0, s0, 1.0f, rimOut), b1 = mk(c1, s1, 1.0f, rimOut);
        LV* q = rim + i * 6; q[0] = a0; q[1] = b0; q[2] = b1; q[3] = a0; q[4] = b1; q[5] = a1;
    }
    dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetTexture(0, g_rt);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, g_rtMips ? D3DTEXF_LINEAR : D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    dev->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
    dev->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
    bool fading = L.alpha < 0.99f;
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, fading ? TRUE : FALSE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, N, disc, sizeof(LV));
    // the eyepiece's dark rim
    dev->SetTexture(0, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, N * 2, rim, sizeof(LV));
    static bool logged = false;
    if (!logged) { logged = true; Log("Scope: lens drawn on the eyepiece (radius %.2f units)", L.radius); }
}
