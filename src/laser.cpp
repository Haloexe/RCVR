// RCVR - the laser pointer for menus (the RCVR menu, and the game's own on the virtual screen).
//
// A beam from the controller (the hand that last pulled its trigger at a menu; the gun hand to start with) and a dot
// where it meets the menu. Both are SteamVR overlays of RCVR's own: the beam is held by the controller itself (SteamVR
// moves it with the controller's newest pose, so it never lags the hand), the dot sits on the menu, facing you.
//   - On the RCVR menu: pointing at a row picks it, the trigger works it (toggles, runs, or steps a value with the < >
//     arrows - hold to keep stepping), and "more above / below" scrolls.
//   - On the game's menus: the laser is the game's mouse, and the trigger is its left button. Once the dot moves (or
//     the trigger clicks), the menu's own arrow is drawn at the dot and the button under it lights up, as a moved
//     mouse makes them do (ue2.cpp: the menus' cursor variables, and the game's own mouse-move code). The Windows
//     cursor is put on the same spot of the game's window. Moving the stick through a menu hands it back to the keys
//     until the dot moves again.
// The sticks, A and B work as before.
#include "common.h"
#include <d3d11.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "openvr.h"

vr::IVROverlay*                VR_OverlayIface();
ID3D11Device*                  VR_D3D11Device();
ID3D11DeviceContext*           VR_D3D11Context();
const vr::TrackedDevicePose_t* VR_Poses();
bool VR_ScreenForLaser(vr::VROverlayHandle_t* h, unsigned* texW, unsigned* texH, bool* menuUp);
vr::VROverlayHandle_t Menu_LaserTarget(int* texW, int* texH);
int  UE2_SetMenuMouse(float bx, float by, float cx, float cy, unsigned bw, unsigned bh);
void UE2_TileLogArm(int frames);
void UE2_TileLogFlush(float tx, float ty);
void Motion_LaserTick(int hand, unsigned short us);
static double Secs()
{
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return f.QuadPart ? (double)c.QuadPart / (double)f.QuadPart : GetTickCount() / 1000.0;
}

namespace {
struct V { float x, y, z; };
inline V  v3(float x, float y, float z) { V r = { x, y, z }; return r; }
inline V  operator+(V a, V b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
inline V  operator-(V a, V b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline V  operator*(V a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
inline float dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V  cross(V a, V b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
inline float len(V a) { return sqrtf(dot(a, a)); }
inline V  nrm(V a) { float l = len(a); return l > 1e-9f ? a * (1.0f / l) : v3(0, 0, 0); }
inline V  col(const float m[3][4], int c) { return v3(m[0][c], m[1][c], m[2][c]); }
inline V  col(const vr::HmdMatrix34_t& m, int c) { return v3(m.m[0][c], m.m[1][c], m.m[2][c]); }
inline vr::HmdMatrix34_t Mat(V X, V Y, V Z, V T)
{
    vr::HmdMatrix34_t m = {{ { X.x, Y.x, Z.x, T.x }, { X.y, Y.y, Z.y, T.y }, { X.z, Y.z, Z.z, T.z } }};
    return m;
}
}

// ------------------------------------------------------------------ the beam and the dot
static const int   kBeamW = 1024, kBeamH = 4;       // the beam's picture: along it x across
static const float kBeamThick = 0.004f;             // metres
static const float kBeamStart = 0.015f;             // it starts this far in front of the controller's tip
static const float kMissLen = 0.5f;                 // pointing at nothing: a short beam that fades out
static const int   kDotN = 64;
static vr::VROverlayHandle_t g_beam = vr::k_ulOverlayHandleInvalid, g_dot = vr::k_ulOverlayHandleInvalid;
static ID3D11Texture2D* g_beamTex[2] = { nullptr, nullptr };    // 0 reaching a menu, 1 pointing at nothing (fades out)
static ID3D11Texture2D* g_dotTex = nullptr;
static bool g_tried = false, g_ready = false;
static bool g_beamOn = false, g_dotOn = false;
static int  g_beamKind = -1;

static ID3D11Texture2D* MakeTex(int w, int h, const uint32_t* px)
{
    ID3D11Device* d = VR_D3D11Device();
    if (!d) return nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { px, (UINT)(w * 4), 0 };
    ID3D11Texture2D* t = nullptr;
    return SUCCEEDED(d->CreateTexture2D(&td, &init, &t)) ? t : nullptr;
}
static uint32_t Px(float r, float g, float b, float a)
{
    auto c = [](float f) { int i = (int)(f * 255.0f + 0.5f); return (uint32_t)(i < 0 ? 0 : i > 255 ? 255 : i); };
    return (c(a) << 24) | (c(r) << 16) | (c(g) << 8) | c(b);      // B8G8R8A8: blue in the low byte
}
static float Smooth(float e0, float e1, float x) { float t = (x - e0) / (e1 - e0); t = t < 0 ? 0 : t > 1 ? 1 : t; return t * t * (3 - 2 * t); }

static bool Init()
{
    if (g_tried) return g_ready;
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (!ovl || !VR_D3D11Device()) return false;              // (SteamVR not up yet: try again later)
    g_tried = true;
    // the beam: a bright core with soft edges across it; it comes on over its first few centimetres
    static uint32_t beam[2][kBeamW * kBeamH];
    static const float across[kBeamH] = { 0.30f, 1.0f, 1.0f, 0.30f };
    for (int k = 0; k < 2; ++k)
        for (int x = 0; x < kBeamW; ++x) {
            float t = (x + 0.5f) / kBeamW;
            float a = Smooth(0.0f, 0.04f, t);
            if (k == 1) a *= 1.0f - Smooth(0.25f, 1.0f, t);
            for (int y = 0; y < kBeamH; ++y) {
                bool core = y == 1 || y == 2;
                beam[k][y * kBeamW + x] = core ? Px(0.92f, 0.98f, 1.0f, a * across[y]) : Px(0.35f, 0.75f, 1.0f, a * across[y]);
            }
        }
    // the dot: a white centre in a blue ring
    static uint32_t dot[kDotN * kDotN];
    for (int y = 0; y < kDotN; ++y)
        for (int x = 0; x < kDotN; ++x) {
            float dx = x + 0.5f - kDotN * 0.5f, dy = y + 0.5f - kDotN * 0.5f, r = sqrtf(dx * dx + dy * dy) / (kDotN * 0.5f);
            float core = 1.0f - Smooth(0.20f, 0.27f, r);
            float ring = Smooth(0.62f, 0.68f, r) * (1.0f - Smooth(0.86f, 0.94f, r));
            float a = core > ring * 0.85f ? core : ring * 0.85f;
            dot[y * kDotN + x] = core >= ring ? Px(1.0f, 1.0f, 1.0f, a) : Px(0.35f, 0.75f, 1.0f, a);
        }
    g_beamTex[0] = MakeTex(kBeamW, kBeamH, beam[0]);
    g_beamTex[1] = MakeTex(kBeamW, kBeamH, beam[1]);
    g_dotTex = MakeTex(kDotN, kDotN, dot);
    if (ID3D11DeviceContext* ctx = VR_D3D11Context()) ctx->Flush();   // (their pictures on the card before SteamVR takes them)
    if (!g_beamTex[0] || !g_beamTex[1] || !g_dotTex ||
        ovl->CreateOverlay("rcvr.laser", "RCVR laser pointer", &g_beam) != vr::VROverlayError_None ||
        ovl->CreateOverlay("rcvr.laserdot", "RCVR laser dot", &g_dot) != vr::VROverlayError_None) {
        Log("Laser pointer: SteamVR overlays not available - menus by the sticks and buttons only");
        return false;
    }
    ovl->SetOverlaySortOrder(g_beam, 120);                  // over the menus (the RCVR menu is 100, the virtual screen 0)
    ovl->SetOverlaySortOrder(g_dot, 121);
    ovl->SetOverlayWidthInMeters(g_dot, 0.02f);
    vr::Texture_t t = { g_dotTex, vr::TextureType_DirectX, vr::ColorSpace_Gamma };
    ovl->SetOverlayTexture(g_dot, &t);
    g_ready = true;
    Log("Laser pointer ready: point a controller at a menu and pull its trigger");
    return true;
}

static void ShowBeam(bool on)
{
    if (on == g_beamOn || !g_ready) return;
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (!ovl) return;
    if (on) ovl->ShowOverlay(g_beam); else ovl->HideOverlay(g_beam);
    g_beamOn = on;
}
static void ShowDot(bool on)
{
    if (on == g_dotOn || !g_ready) return;
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (!ovl) return;
    if (on) ovl->ShowOverlay(g_dot); else ovl->HideOverlay(g_dot);
    g_dotOn = on;
}

// The beam, held by the controller: from just in front of its tip, `L` metres along it, turned about its own length to
// face your eyes.
static void PlaceBeam(const LaserHand& h, float L, bool reaching)
{
    vr::IVROverlay* ovl = VR_OverlayIface();
    const vr::TrackedDevicePose_t* P = VR_Poses();
    if (!ovl || !P || h.dev >= vr::k_unMaxTrackedDeviceCount) return;
    if (L < 0.02f) L = 0.02f;
    V O = col(h.local, 3), X = nrm(col(h.local, 2) * -1.0f);
    const vr::HmdMatrix34_t& D = P[h.dev].mDeviceToAbsoluteTracking;
    const vr::HmdMatrix34_t& Hm = P[vr::k_unTrackedDeviceIndex_Hmd].mDeviceToAbsoluteTracking;
    V ht = col(Hm, 3) - col(D, 3);
    V eye = v3(dot(ht, col(D, 0)), dot(ht, col(D, 1)), dot(ht, col(D, 2)));       // the headset, in the controller's space
    V C = O + X * (kBeamStart + L * 0.5f);
    V to = eye - C;
    V Z = to - X * dot(to, X);
    if (len(Z) < 1e-4f) { Z = cross(X, v3(0, 1, 0)); if (len(Z) < 1e-4f) Z = cross(X, v3(1, 0, 0)); }
    Z = nrm(Z);
    V Y = cross(Z, X);
    vr::HmdMatrix34_t M = Mat(X, Y, Z, C);
    ovl->SetOverlayTransformTrackedDeviceRelative(g_beam, h.dev, &M);
    ovl->SetOverlayWidthInMeters(g_beam, L);                                       // (its length: the overlay's width)
    ovl->SetOverlayTexelAspect(g_beam, L * kBeamH / (kBeamW * kBeamThick));        // ...and always as thick
    int kind = reaching ? 0 : 1;
    if (kind != g_beamKind) {
        vr::Texture_t t = { g_beamTex[kind], vr::TextureType_DirectX, vr::ColorSpace_Gamma };
        ovl->SetOverlayTexture(g_beam, &t);
        g_beamKind = kind;
    }
}

// The dot where the beam meets the menu, just off its face, facing you; a little bigger further away.
static void PlaceDot(V Pt, V N, float dist)
{
    vr::IVROverlay* ovl = VR_OverlayIface();
    const vr::TrackedDevicePose_t* P = VR_Poses();
    if (!ovl || !P) return;
    V eye = col(P[vr::k_unTrackedDeviceIndex_Hmd].mDeviceToAbsoluteTracking, 3);
    V Z = nrm(eye - Pt);
    if (len(Z) < 0.5f) Z = N;
    V X = cross(v3(0, 1, 0), Z);
    if (len(X) < 1e-3f) X = v3(1, 0, 0);
    X = nrm(X);
    V Y = cross(Z, X);
    vr::HmdMatrix34_t M = Mat(X, Y, Z, Pt + N * 0.004f);
    ovl->SetOverlayTransformAbsolute(g_dot, vr::TrackingUniverseSeated, &M);
    ovl->SetOverlayWidthInMeters(g_dot, 0.012f + 0.008f * dist);
}

// ------------------------------------------------------------------ where the beam meets a menu
struct Panel { vr::VROverlayHandle_t h; vr::HmdMatrix34_t M; float w, hgt, curv; int texW, texH; int which; };   // (which: LASER_...)
struct Hit { bool ok; float u, v, dist; V P, N; };

static bool GetPanel(int target, Panel& p)
{
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (!ovl) return false;
    p.which = target;
    if (target == LASER_MENU) {
        p.h = Menu_LaserTarget(&p.texW, &p.texH);
    } else {
        unsigned tw = 0, th = 0; bool menuUp = false;
        if (!VR_ScreenForLaser(&p.h, &tw, &th, &menuUp) || !menuUp) return false;   // (no menu of the game's: the screen
        p.texW = (int)tw; p.texH = (int)th;                                          //  forced on with F10 - no laser)
    }
    if (p.h == vr::k_ulOverlayHandleInvalid || p.texW < 2 || p.texH < 2) return false;
    vr::ETrackingUniverseOrigin org;
    if (ovl->GetOverlayTransformAbsolute(p.h, &org, &p.M) != vr::VROverlayError_None) return false;
    if (ovl->GetOverlayWidthInMeters(p.h, &p.w) != vr::VROverlayError_None || p.w <= 0.01f) return false;
    if (ovl->GetOverlayCurvature(p.h, &p.curv) != vr::VROverlayError_None) p.curv = 0.0f;
    p.hgt = p.w * (float)p.texH / (float)p.texW;
    return true;
}

// RCVR's own geometry: the overlay's quad (its width, its height from its picture), bent round its up axis by its
// curvature (the fraction of a whole cylinder its width makes; the cylinder's axis on the side it faces).
static bool OwnHit(const Panel& p, V o, V d, Hit& out)
{
    V X = col(p.M, 0), Y = col(p.M, 1), Z = col(p.M, 2), T = col(p.M, 3);
    V ol = v3(dot(o - T, X), dot(o - T, Y), dot(o - T, Z)), dl = v3(dot(d, X), dot(d, Y), dot(d, Z));
    float best = 1e9f, bu = 0, bv = 0; V Pl = v3(0, 0, 0), Nl = v3(0, 0, 1);
    if (p.curv < 0.001f) {
        if (dl.z > -1e-4f) return false;                                   // pointing away from its face
        float t = -ol.z / dl.z;
        if (t <= 0.0f) return false;
        V q = ol + dl * t;
        float u = 0.5f + q.x / p.w, vv = 0.5f - q.y / p.hgt;
        if (u < 0 || u > 1 || vv < 0 || vv > 1) return false;
        best = t; bu = u; bv = vv; Pl = q;
    } else {
        float r = p.w / (6.2831853f * p.curv);
        float a = dl.x * dl.x + dl.z * dl.z;
        if (a < 1e-8f) return false;
        float oz = ol.z - r;
        float b = 2.0f * (ol.x * dl.x + oz * dl.z), c = ol.x * ol.x + oz * oz - r * r;
        float disc = b * b - 4.0f * a * c;
        if (disc < 0.0f) return false;
        float sq = sqrtf(disc);
        float ts[2] = { (-b - sq) / (2.0f * a), (-b + sq) / (2.0f * a) };
        for (float t : ts) {
            if (t <= 0.0f || t >= best) continue;
            V q = ol + dl * t;
            V n = nrm(v3(-q.x, 0.0f, r - q.z));                             // (its face looks toward the axis)
            if (dot(dl, n) >= 0.0f) continue;
            float u = 0.5f + atan2f(q.x, r - q.z) * r / p.w, vv = 0.5f - q.y / p.hgt;
            if (u < 0 || u > 1 || vv < 0 || vv > 1) continue;
            best = t; bu = u; bv = vv; Pl = q; Nl = n;
        }
        if (best >= 1e9f) return false;
    }
    out.ok = true; out.u = bu; out.v = bv; out.dist = best;
    out.P = T + X * Pl.x + Y * Pl.y + Z * Pl.z;
    out.N = nrm(X * Nl.x + Y * Nl.y + Z * Nl.z);
    return true;
}

// SteamVR's own hit test where it gives one (it knows exactly how it bends the screen); RCVR's otherwise.
static int g_hitHow[3] = { 0, 0, 0 };        // per panel: 0 not yet known, 1 SteamVR's, 2 RCVR's own
static bool HitPanel(const Panel& p, const LaserHand& h, Hit& out)
{
    out.ok = false;
    if (!h.ok) return false;
    V o = col(h.world, 3), d = nrm(col(h.world, 2) * -1.0f);
    Hit own = {};
    bool ownOk = OwnHit(p, o, d, own);
    vr::IVROverlay* ovl = VR_OverlayIface();
    Hit sv = {};
    bool svOk = false;
    if (ovl && g_hitHow[p.which] != 2) {
        vr::VROverlayIntersectionParams_t ip;
        ip.vSource.v[0] = o.x; ip.vSource.v[1] = o.y; ip.vSource.v[2] = o.z;
        ip.vDirection.v[0] = d.x; ip.vDirection.v[1] = d.y; ip.vDirection.v[2] = d.z;
        ip.eOrigin = vr::TrackingUniverseSeated;
        vr::VROverlayIntersectionResults_t r = {};
        if (ovl->ComputeOverlayIntersection(p.h, &ip, &r)) {
            V P = v3(r.vPoint.v[0], r.vPoint.v[1], r.vPoint.v[2]);
            V X = col(p.M, 0), Y = col(p.M, 1), T = col(p.M, 3);
            float xl = dot(P - T, X), yl = dot(P - T, Y);
            float u = r.vUVs.v[0];
            if ((u - 0.5f) * xl < 0.0f && fabsf(xl) > 0.05f * p.w) u = 1.0f - u;   // (whichever way it counts across)
            float vv = 0.5f - yl / p.hgt;                                             // (and down: from the point itself)
            if (u >= 0 && u <= 1 && vv >= 0 && vv <= 1 && r.fDistance > 0.0f) {
                svOk = true;
                sv.ok = true; sv.u = u; sv.v = vv; sv.dist = r.fDistance; sv.P = P;
                V N = v3(r.vNormal.v[0], r.vNormal.v[1], r.vNormal.v[2]);
                sv.N = len(N) > 0.5f ? nrm(N) : col(p.M, 2);
                if (dot(sv.N, d) > 0.0f) sv.N = sv.N * -1.0f;
            }
        }
        static int cmp[3] = { 0, 0, 0 };
        if ((svOk || ownOk) && cmp[p.which] < 3) {
            ++cmp[p.which];
            if (svOk && ownOk)
                Log("Laser: on the %s - SteamVR's hit %.3f, %.3f, RCVR's own %.3f, %.3f (%.2f m away)",
                    p.which == LASER_MENU ? "RCVR menu" : "virtual screen", sv.u, sv.v, own.u, own.v, sv.dist);
            else Log("Laser: on the %s - %s hit only (%.3f, %.3f)", p.which == LASER_MENU ? "RCVR menu" : "virtual screen",
                     svOk ? "SteamVR's" : "RCVR's own", svOk ? sv.u : own.u, svOk ? sv.v : own.v);
        }
        if (g_hitHow[p.which] == 0 && (svOk || ownOk)) {
            static int miss[3] = { 0, 0, 0 };
            if (svOk) g_hitHow[p.which] = 1;
            else if (++miss[p.which] >= 30) {                                // SteamVR never finds it: RCVR's own from now on
                g_hitHow[p.which] = 2;
                Log("Laser: SteamVR gives no hit test on the %s - RCVR's own geometry from now on",
                    p.which == LASER_MENU ? "RCVR menu" : "virtual screen");
            }
        }
    }
    if (svOk) { out = sv; return true; }
    if (ownOk) { out = own; return true; }
    return false;
}

// ------------------------------------------------------------------ the game's menus: its mouse
static bool OursForeground()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
// The point of the game's window under the dot, in screen coordinates (false: no window to put it on).
static bool ClientPoint(float bx, float by, unsigned bw, unsigned bh, POINT& scr, float& cx, float& cy)
{
    HWND w = RCVR_GameWindow();
    if (!w || !IsWindow(w) || IsIconic(w)) return false;
    RECT rc;
    if (!GetClientRect(w, &rc) || rc.right < 2 || rc.bottom < 2) return false;
    cx = bx * rc.right / (float)bw; cy = by * rc.bottom / (float)bh;
    LONG x = (LONG)cx, y = (LONG)cy;
    if (x < 0) x = 0; if (x > rc.right - 1) x = rc.right - 1;
    if (y < 0) y = 0; if (y > rc.bottom - 1) y = rc.bottom - 1;
    scr.x = x; scr.y = y;
    return ClientToScreen(w, &scr) != 0;
}
// Once, the first time the laser takes the game's mouse: the game's window against its picture and the screen. The
// game moves its menus' arrow with the Windows cursor RCVR puts on that window - where the window isn't the size of the
// picture, or part of it is off the screen (the cursor can't go there), the two disagree.
static void LogGameWindow(unsigned bw, unsigned bh)
{
    static bool done = false;
    if (done) return;
    done = true;
    HWND w = RCVR_GameWindow();
    RECT rc;
    if (!w || !GetClientRect(w, &rc)) { Log("Laser: the game's window not found"); return; }
    POINT tl = { 0, 0 };
    ClientToScreen(w, &tl);
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const bool inside = tl.x >= vx && tl.y >= vy && tl.x + rc.right <= vx + vw && tl.y + rc.bottom <= vy + vh;
    Log("Laser: the game's window is %ldx%ld at %ld, %ld (its picture %ux%u; the screen%s %dx%d at %d, %d)%s%s", rc.right, rc.bottom,
        tl.x, tl.y, bw, bh, GetSystemMetrics(SM_CMONITORS) > 1 ? "s" : "", vw, vh, vx, vy,
        ((unsigned)rc.right != bw || (unsigned)rc.bottom != bh) ? " - not the picture's size" : "",
        inside ? "" : " - part of it off the screen, where the Windows cursor can't go");
}
static bool   g_btnDown = false;           // the game's left button, held for the laser's trigger
static double g_screenSince = -1.0;        // when the laser came onto the game's menu (the diagnostics' clock)
static int    g_diag = 0;
static void ScreenButton(bool down)
{
    if (down == g_btnDown) return;
    if (down) {
        // never a click into another window: the Windows cursor is on the game's window, and nothing is over it there
        POINT cur; GetCursorPos(&cur);
        HWND under = WindowFromPoint(cur);
        DWORD pid = 0;
        if (under) GetWindowThreadProcessId(under, &pid);
        if (!OursForeground() || pid != GetCurrentProcessId()) {
            static int logs = 0;
            if (logs++ < 5) Log("Laser: click not sent - %s", !OursForeground() ? "the game's window isn't in front"
                                                                               : "another window is over the game's at that spot");
            return;
        }
    }
    Motion_MenuClick(down);
    g_btnDown = down;
}
// ---- the laser as the game's mouse. It takes the mouse when the dot moves on purpose - faster than a resting hand
// drifts - or the trigger clicks: then the menu's arrow is drawn at the dot and the button under it lights up, as with a
// mouse (ue2.cpp, UE2_MenuMouseOwn). Moving the stick through a menu hands the menus back to the keys until the dot moves
// again: else a hand resting with the laser on the screen would keep pulling the highlight back under the dot.
static const float  kTakeFrac = 0.025f;    // of the picture's width: the dot this far from where it lingers takes the mouse
static const double kLinger = 0.4;         // seconds: how quickly where the dot lingers catches up with it (a drift of
                                           // under ~4 degrees a second never gets that far ahead)
static bool     g_owns = false;            // the laser has the game's mouse
static unsigned g_keysSeen = 0;
static bool     g_anc = false;             // where the dot lingers
static float    g_ancX = 0, g_ancY = 0;
static double   g_ancT = 0;
static int      g_ownLogs = 0;
static void LetGo(const char* why)
{
    if (!g_owns) return;
    g_owns = false;
    UE2_MenuMouseRelease();
    if (g_ownLogs < 16) { ++g_ownLogs; Log("Laser: %s - the game's menus go by the keys again until the dot moves", why); }
}
static void ScreenLaser(bool on, const Hit& hit, const Panel& p, const LaserHand& h, double now)
{
    unsigned keys = Motion_MenuKeysSent();
    if (keys != g_keysSeen) { g_keysSeen = keys; LetGo("the stick moved through the menu"); g_anc = false; }
    if (!on) {
        if (g_btnDown) ScreenButton(false);
        g_screenSince = -1.0;
        g_anc = false;
        return;
    }
    float bx = hit.u * p.texW, by = hit.v * p.texH;
    UE2_TileLogFlush(bx, by);                                             // (diagnostics: what the game drew last frame)
    double t = Secs();
    if (!g_anc) { g_anc = true; g_ancX = bx; g_ancY = by; g_ancT = t; }
    else {
        float k = 1.0f - (float)exp(-(t - g_ancT) / kLinger);
        g_ancT = t;
        g_ancX += (bx - g_ancX) * k; g_ancY += (by - g_ancY) * k;
    }
    if (!g_owns) {
        float dx = bx - g_ancX, dy = by - g_ancY, thr = kTakeFrac * p.texW;
        const char* why = h.pressed ? "the trigger" : dx * dx + dy * dy > thr * thr ? "the dot moved" : nullptr;
        if (why) {
            g_owns = true;
            if (g_ownLogs < 16) { ++g_ownLogs; Log("Laser: the game's mouse follows the laser (%s)", why); }
            LogGameWindow((unsigned)p.texW, (unsigned)p.texH);
        }
    }
    POINT scr; float cx = 0, cy = 0;
    bool win = OursForeground() && ClientPoint(bx, by, (unsigned)p.texW, (unsigned)p.texH, scr, cx, cy);
    if (win) {
        POINT cur; GetCursorPos(&cur);
        if (cur.x != scr.x || cur.y != scr.y) SetCursorPos(scr.x, scr.y);
    }
    int vars = 0, mm = 0;
    if (g_owns) {
        vars = UE2_SetMenuMouse(bx, by, cx, cy, (unsigned)p.texW, (unsigned)p.texH);
        mm = UE2_MenuMouseOwn(bx, by);
    }
    if (g_screenSince < 0.0) g_screenSince = now;
    // (diagnostics, a few times a session: the last tiles the game draws - its cursor among them - against the laser)
    if ((g_diag == 0 && now - g_screenSince > 0.3) || (g_diag == 1 && now - g_screenSince > 2.0) || (g_diag == 2 && now - g_screenSince > 6.0)) {
        ++g_diag;
        Log("Laser: on the game's menu at %.0f, %.0f of %dx%d - the Windows cursor %s; the game's mouse %s%s%s%s (%d of its cursor variables written)",
            bx, by, p.texW, p.texH, win ? "put there" : "not moved (the game's window isn't in front)",
            !g_owns ? "still with the keys (until the dot moves, or the trigger clicks)" : !(mm & MM_MENU) ? "follows the laser, but no menu has the focus just now" :
            (mm & MM_BUSY) ? "follows the laser - the menu takes no input just now" : "follows the laser",
            (mm & MM_HOVER) ? ", the button under it looked for" : "",
            (mm & MM_NOARROW) ? ", the menu has no arrow" : (mm & MM_SHOWN) ? ", its arrow shown" : "",
            (mm & MM_SOURCE) ? ", told the mouse is in use" : "", vars);
        UE2_TileLogArm(2);
    }
    if (h.pressed) { ScreenButton(true); if (g_btnDown) Motion_LaserTick(h.hand, 1600); }
    if (!h.down && g_btnDown) ScreenButton(false);
}

// ------------------------------------------------------------------ once a frame
static int g_active = -1;                  // the hand the laser is in
static void Off()
{
    if (g_btnDown) ScreenButton(false);
    LetGo("the laser is off");
    ShowBeam(false); ShowDot(false);
    g_screenSince = -1.0;
    g_anc = false;
}
bool Laser_Working() { return g_ready; }
int Laser_Frame(int target, const LaserHand hands[2], int dominant)
{
    if (target != LASER_SCREEN && g_btnDown) ScreenButton(false);
    if (!g_cfg.laserPointer || target == LASER_OFF) { Off(); if (target == LASER_MENU) Menu_Laser(false, 0, 0, false, false); return 0; }
    if (!Init()) return 0;
    Panel p;
    if (!GetPanel(target, p)) { Off(); return 0; }
    if (g_active < 0 || !hands[g_active].ok) g_active = hands[dominant].ok ? dominant : hands[1 - dominant].ok ? 1 - dominant : -1;
    if (g_active < 0) { Off(); if (target == LASER_MENU) Menu_Laser(false, 0, 0, false, false); return 0; }
    // the other hand's trigger, pointing at the menu: the laser goes to that hand
    int other = 1 - g_active;
    Hit hit = {};
    if (hands[other].ok && hands[other].pressed && HitPanel(p, hands[other], hit)) {
        if (g_btnDown) ScreenButton(false);
        g_active = other;
    }
    const LaserHand& h = hands[g_active];
    bool on = HitPanel(p, h, hit);
    PlaceBeam(h, on ? hit.dist - kBeamStart : kMissLen, on);
    ShowBeam(true);
    if (on) { PlaceDot(hit.P, hit.N, hit.dist); ShowDot(true); } else ShowDot(false);
    double now = GetTickCount() / 1000.0;
    if (target == LASER_MENU) {
        int r = Menu_Laser(on, hit.u * p.texW, hit.v * p.texH, on && h.pressed, h.down);
        if (r & 1) Motion_LaserTick(h.hand, 500);                             // (a light tick onto another row)
        if (r & 2) Motion_LaserTick(h.hand, 1500);                            // (a click)
    } else ScreenLaser(on, hit, p, h, now);
    return on && h.pressed ? 1 << g_active : 0;
}
