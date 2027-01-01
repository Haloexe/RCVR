// RCVR - OpenVR side: head pose -> Unreal camera, and game frames -> SteamVR.
//
// Stereo is done with alternate-frame rendering (AFR): even frames are rendered
// from the left eye, odd frames from the right eye. That needs no changes to the
// engine's renderer, which makes it the right first step; the cost is that each
// eye updates at half the game's frame rate.
//
// SteamVR cannot take Direct3D 9 textures. With GPU frame sharing (a Direct3D 9Ex device), each eye is copied on the
// graphics card into a texture shared with RCVR's Direct3D 11 device; otherwise the backbuffer is read back to system
// memory and uploaded to the Direct3D 11 texture that is submitted.
#include "common.h"
#include "rcvr_ex.h"
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi.h>
#include <math.h>
#include "openvr.h"

static const float kPi = 3.14159265358979f;
static const float kRotToRad = 2.0f * kPi / 65536.0f;

// ------------------------------------------------------------------ state
static bool                 g_active   = false;
static bool                 g_tracking = true;     // F9 toggles
static vr::IVRSystem*       g_hmd      = nullptr;
static vr::IVRCompositor*   g_comp     = nullptr;

static ID3D11Device*        g_d11      = nullptr;
static ID3D11DeviceContext* g_ctx      = nullptr;
static ID3D11Texture2D*     g_eyeTex[2] = {};
static UINT                 g_texW = 0, g_texH = 0;
static UINT                 g_recW = 0, g_recH = 0;   // SteamVR's size for an eye (its own resolution setting included)

static IDirect3DSurface9*   g_rt  = nullptr;   // resolved copy of the backbuffer (GPU)
static IDirect3DSurface9*   g_sys = nullptr;   // system-memory copy we can lock
static IDirect3DSurface9*   g_sysE[2] = {};    // multi-threaded output: one per eye (locked while the VR thread reads it)
static bool                 g_sysLocked[2] = {};

static int      g_eye = 0;                     // eye being rendered this frame
static IDirect3DDevice9* g_dev = nullptr;
static uint64_t g_frame = 0;
static uint64_t g_poseFrame = ~0ull;
static bool     g_poseValid = false;           // a head pose was applied to this frame's camera
static vr::HmdMatrix34_t g_framePose;          // raw pose used for this frame
static float    g_ipd = 0.064f;

static bool     g_recenterPending = true;
static unsigned g_recenterCount = 0;
unsigned VR_RecenterCount() { return g_recenterCount; }
static float    g_yaw0 = 0.0f;
static float    g_pos0[3] = {};
static float    g_headRelZ = 0.0f;
float VR_HeadRelZ() { return g_headRelZ; }
static float    g_headRelP[3] = { 0, 0, 0 };            // the head from where you recentred (metres, recentred frame, before the body yaw)
static bool     g_headRelOK = false;
bool VR_HeadLocal(float out[3]) { out[0] = g_headRelP[0]; out[1] = g_headRelP[1]; out[2] = g_headRelP[2]; return g_headRelOK; }
static float    g_headAbsY = 0.0f;             // your head's height above your room's floor (0 = unknown)
float VR_HeadAbsHeight() { return g_headAbsY; }

static int g_vsReal = 0, g_vsFvf = 0;
static float    g_tan[2][4];                   // per eye: left, right, top, bottom tangents

// Head-centre camera of the latest frame (no eye offset), for the helmet HUD.
// Final camera of each eye this frame (for projecting the crosshair).
struct EyeCam { bool valid; float C[3], F[3], R[3], U[3]; };
static EyeCam g_eyeCam[2];
// Crosshair requested by motion.cpp
static bool     g_retShow = false, g_ret2Show = false;    // 2 = the left pistol's (dual wielding)
static FVector  g_retPos, g_ret2Pos;
static uint32_t g_retColor = 0, g_ret2Color = 0;
static float    g_retRing = 0.0f;                         // the rocket launcher's lock-on ring round the gun's crosshair
static uint32_t g_retRingColor = 0;                       //  (its radius, times the crosshair's; 0 = none) and colour

static FVector  g_headLoc;
static FRotator g_headRot;
static uint64_t g_headFrame = ~0ull;

// Virtual screen (menus, loading screens).
static vr::IVROverlay*      g_ovl = nullptr;
static vr::VROverlayHandle_t g_ovlHandle = vr::k_ulOverlayHandleInvalid;
static ID3D11Texture2D*     g_blackTex = nullptr;
static DWORD    g_lastMenuTick = 0, g_lastViewTick = 0;
static int      g_screenOverride = 0;          // 0 auto, 1 always screen, 2 always VR
static bool     g_screenShown = false;
static int      g_dualFramesInWindow = 0;
static bool     g_placeScreen = true;
static bool     g_ovlNoAlpha = false;          // SteamVR ignores the screen texture's alpha: it can be copied on the GPU as it is
static bool     g_screenGpu = false;           // the last screen frame was copied on the GPU (GPU frame sharing)
static vr::VRTextureBounds_t g_bounds[2];

// True sniper scope: one more pass of the engine's Draw before the eyes, from the scope, with a narrow FOVAngle.
// During it nothing per-eye happens: no remap, no camera/projection bookkeeping, no Present, no capture.
static bool  g_scopePass = false, g_scopeSavedRemap = false, g_scopeCamSet = false, g_scopeProjSeen = false;
static float g_scopeT = 0.0f, g_scopeTv = 0.0f, g_scopeTanR = 0.0f;   // its projection's tangents, the part kept
static float g_scopeM11 = 0.0f, g_scopeM22 = 0.0f;                    // the projection the engine really drew it with
static float g_scopeF[3], g_scopeR[3], g_scopeU[3];                   // its camera's axes
bool VR_ScopePass() { return g_scopePass; }
uint64_t VR_FrameIndex() { return g_frame; }

static const char* StereoName()
{
    return g_cfg.stereoMode == 2 ? "stereo, both eyes every frame"
         : g_cfg.stereoMode == 1 ? "stereo, alternating eyes" : "mono";
}

static bool  g_viewSeen[2];
static int   g_viewN[2];
static float g_viewCam[2][16][3];
static bool  g_viewIdentity = false;
static float g_sepSum = 0; static int g_sepN = 0;
static int   g_sepOdd = 0; static float g_sepOddFar = 0;   // frames with a camera in one eye's pass only (see VR_DualEnd)

static vr::TrackedDevicePose_t g_allPoses[vr::k_unMaxTrackedDeviceCount];   // render poses from WaitGetPoses

// ------------------------------------------------------------------ math helpers
struct V3 { float x, y, z; };
static V3    v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static V3    add(V3 a, V3 b)     { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static V3    mul(V3 a, float s)  { return v3(a.x * s, a.y * s, a.z * s); }
static float dot(V3 a, V3 b)     { return a.x * b.x + a.y * b.y + a.z * b.z; }

// OpenVR (right-handed, +X right, +Y up, -Z forward) -> Unreal (left-handed, +X forward, +Y right, +Z up)
static V3 ToUE(float x, float y, float z) { return v3(-z, x, y); }

// Rotate about Unreal +Z (yaw). Positive yaw turns forward (+X) towards right (+Y).
static V3 RotYaw(V3 v, float a)
{
    float c = cosf(a), s = sinf(a);
    return v3(v.x * c - v.y * s, v.x * s + v.y * c, v.z);
}
// Rotate about Unreal +Y (pitch). Positive pitch tips forward (+X) up (+Z).
static V3 RotPitch(V3 v, float a)
{
    float c = cosf(a), s = sinf(a);
    return v3(v.x * c - v.z * s, v.y, v.x * s + v.z * c);
}

static int32_t ToRot(float rad) { return (int32_t)lrintf(rad / kRotToRad); }

// ------------------------------------------------------------------ helpers
template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static void MT_Quiesce();                      // multi-threaded output: wait for the VR thread, unlock its surfaces
static void BeatStop();                        // the virtual screen's own pace: its thread lets go of SteamVR
static bool g_mtPending = false;               // multi-threaded output: work handed to the VR thread since the last sync
static void MT_Sync(DWORD timeoutMs = 2000);
static void ReleaseShared();                   // GPU frame sharing: the shared eye textures (made again when next needed)
static bool g_shOn = false, g_shTried = false; // ...made and working on this device / tried already
// frame pacing (see "frame pacing" below) - what the stats need
static volatile LONG g_hzPeriodUs = 0;         // microseconds per headset refresh (Prop_DisplayFrequency_Float)
static float    g_hz = 0.0f;
static bool     g_paceOff = false;             // SteamVR gives no vsync times: not paced (logged)
static double   g_paceMs = 0;                  // ms spent pacing in this stats window (game thread)
static vr::Compositor_CumulativeStats g_cumGame = {};   // SteamVR's frame counts, last sample (game thread's copy)
static bool     g_cumGameHave = false;
static double   g_cumGameMs = 0;                        // ...when it was taken
static void ReleaseD3D9Surfaces() { MT_Quiesce(); ReleaseShared(); SafeRelease(g_rt); SafeRelease(g_sys); SafeRelease(g_sysE[0]); SafeRelease(g_sysE[1]); }

// Game frustum tangents (half-width / half-height at distance 1). Detected from the
// first perspective projection the game sets each frame (the world view; the HUD
// is orthographic and the first-person weapon comes later with its own FOV).
static float g_gameT = 0.0f, g_gameTv = 0.0f;
static bool  g_projSeenThisFrame = false;

// Exact per-eye view and the game's frame effects (v157). With its frame effects at work (Bloom, the vision modes) the
// game draws its view into a texture and puts it on the screen through several passes of its own - each a picture drawn
// over a whole target by a vertex shader. Exact per-eye view remaps every vertex shader's output for the eye, so each
// of those passes zoomed the picture and pushed it aside again: three times over by the time it reached the screen
// (a player who got ExactProjection=1 with a settings file not his own: "that weird broken vision thing"). While the
// frame effects are seen at work it's set aside, and the standard view (the eye's part cut out of the game's wider
// picture) is used; it comes back by itself when they stop (Bloom and Blur off in the game's video options).
static bool g_exactBlocked = false;
static bool ExactOn() { return g_cfg.exactProjection && !g_exactBlocked; }
static float Trim() { return ExactOn() && g_cfg.stereoMode != 0 ? 1.0f : g_cfg.viewTrim; }

// ---- automatic FOV
static float g_reqT = 0.0f, g_reqTv = 0.0f;   // headset needs (max over both eyes)
static float g_baseFov = 0.0f;                 // the game's normal (unzoomed) FOV, first seen
static float g_curFov  = 0.0f;                 // latest detected horizontal FOV
static float g_appliedFov = 0.0f;              // last FOV RCVR set on the game

static float TargetFov()
{
    if (g_cfg.forceFov > 1.0f) return g_cfg.forceFov;
    if (g_cfg.forceFov == 0.0f || g_reqT <= 0.0f) return 0.0f;
    // Cover the headset both horizontally and vertically at the current window aspect. (Between a device reset and the
    // eye textures made again there's no size: the last one, not 4:3 - that asked the game for a 134 degree view for a
    // moment as a new Headset resolution came in.)
    static float lastAspect = 0.0f;
    float aspect = (g_texW && g_texH) ? (float)g_texW / (float)g_texH : lastAspect > 0.0f ? lastAspect : 4.0f / 3.0f;
    if (g_texW && g_texH) lastAspect = aspect;
    float T = fmaxf(g_reqT, g_reqTv * aspect) * 1.02f / Trim();
    float fov = 2.0f * atanf(T) * 180.0f / kPi;
    return fminf(fov, 150.0f);
}

// The tangent of the game's normal (unzoomed) view: the FOV RCVR gives it, else the game's own default. 0: not known.
static float NormalT()
{
    float f = TargetFov();
    if (f <= 1.0f) f = g_baseFov;
    return f > 1.0f ? tanf(f * 0.5f * kPi / 180.0f) : 0.0f;
}
static bool g_zoomShown = false;               // the game's view is zoomed in: shown magnified (logged when it starts)

static void ComputeBounds(bool verbose = true)
{
    // The game renders a symmetric frustum. Each headset eye wants an asymmetric
    // frustum; texture bounds select the part of the game image that matches it.
    float T, Tv;
    if (g_cfg.gameFov > 1.0f) {
        T  = tanf(g_cfg.gameFov * 0.5f * kPi / 180.0f);
        Tv = T * (g_texW ? (float)g_texH / (float)g_texW : 0.75f);
    } else if (g_gameT > 0.0f) {
        T = g_gameT; Tv = g_gameTv;
        // Zoomed in (the DC-17m's zoom, a scripted close-up): narrower than the game's normal view. Shown at its true
        // size it would only fill the middle of each eye, the rest being whatever the headset's software makes of the
        // picture's outside - its edges smeared, or (through Virtual Desktop) the picture repeated around it. So it's
        // shown magnified, filling the eye as the normal view does - as the game itself shows a zoom.
        const float nT = NormalT();
        const bool zoomed = nT > 0.0f && T < nT * 0.97f;
        if (zoomed) { const float k = nT / T; T *= k; Tv *= k; }
        if (zoomed != g_zoomShown) {
            g_zoomShown = zoomed;
            if (zoomed) Log("Zoomed in: the game's %.0f degree view shown magnified, filling the view", 2.0f * atanf(g_gameT) * 180.0f / kPi);
        }
    } else {
        T = tanf(45.0f * kPi / 180.0f);   // until a projection is seen: assume 90 degrees
        Tv = T * (g_texW ? (float)g_texH / (float)g_texW : 0.75f);
    }
    // ViewTrim > 1 shows the game image larger (zoom in), < 1 smaller (zoom out).
    T *= Trim(); Tv *= Trim();
    for (int e = 0; e < 2; ++e) {
        g_bounds[e].uMin = 0.5f + 0.5f * g_tan[e][0] / T;
        g_bounds[e].uMax = 0.5f + 0.5f * g_tan[e][1] / T;
        // OpenVR's raw "top"/"bottom" are in a y-down sense: the image's TOP edge is at the up-tangent
        // given as "bottom" (0.966 on Quest 3) and its bottom edge at -"top" (1.428 down). Using them the
        // other way round shifted the whole view ~25 degrees vertically - the stretching when looking up/down.
        g_bounds[e].vMin = 0.5f - 0.5f * g_tan[e][3] / Tv;
        g_bounds[e].vMax = 0.5f - 0.5f * g_tan[e][2] / Tv;
        if (verbose)
            Log("Eye %d bounds u[%.3f..%.3f] v[%.3f..%.3f]", e,
                g_bounds[e].uMin, g_bounds[e].uMax, g_bounds[e].vMin, g_bounds[e].vMax);
    }
    bool clipped = false;
    for (int e = 0; e < 2; ++e)
        if (g_bounds[e].uMin < 0 || g_bounds[e].uMax > 1 || g_bounds[e].vMin < 0 || g_bounds[e].vMax > 1) clipped = true;
    if (clipped && verbose)
        Log("WARNING: the game's view (%.0f x %.0f degrees) is narrower than the headset's - edges will smear. "
            "Raise the in-game FOV and/or use a taller window; see the RECOMMENDED line.",
            2.0f * atanf(T) * 180.0f / kPi, 2.0f * atanf(Tv) * 180.0f / kPi);
}

// ---- automatic FOV (more below)
static int   g_fovTries = 0;
static float g_fovTriesAt = -1.0f;

float VR_GameFov() { return g_curFov; }
float VR_TargetFov() { return g_active ? TargetFov() : 0.0f; }
// The field of view of the game's normal (unzoomed) view as the headset shows it, in degrees (0: not known). The game's
// 3D helmet visor is drawn at it (ue2.cpp hkActorScene), so it shows at its own size, as the world does.
float VR_NormalFov() { float t = g_active ? NormalT() : 0.0f; return t > 0.0f ? 2.0f * atanf(t) * 180.0f / kPi : 0.0f; }

float VR_FovToApply()
{
    float target = TargetFov();
    if (fabsf(g_curFov - g_fovTriesAt) > 0.5f) { g_fovTries = 0; g_fovTriesAt = g_curFov; }
    if (g_fovTries >= 3) {                 // game is ignoring us (cutscene / scripted camera): retry quietly every 5 s
        static DWORD lastRetry = 0;
        if (GetTickCount() - lastRetry < 5000) return 0.0f;
        lastRetry = GetTickCount();
        bool atDefault = fabsf(g_curFov - g_baseFov) < 1.5f;
        return (atDefault && fabsf(g_curFov - target) > 1.0f) ? target : 0.0f;
    }
    if (target <= 0.0f || g_baseFov <= 0.0f || g_curFov <= 0.0f) return 0.0f;
    // Only correct the game's normal view. Zoomed views (narrower) are left alone, and
    // when the game drops back to its default after zooming we widen it again.
    bool atDefault = fabsf(g_curFov - g_baseFov) < 1.5f;
    bool atOurs    = g_appliedFov > 0.0f && fabsf(g_curFov - g_appliedFov) < 1.5f;
    if ((atDefault || atOurs) && fabsf(g_curFov - target) > 1.0f) {
        g_appliedFov = target;
        if (++g_fovTries == 3) Log("Game is not accepting the FOV change here (cutscene?) - pausing until the view changes");
        return target;
    }
    return 0.0f;
}

static bool g_reapplying = false;
static D3DMATRIX g_worldProj;
static bool      g_haveWorldProj = false;

void VR_OnProjectionFull(const D3DMATRIX* m)
{
    if (g_reapplying || g_scopePass) return;
    if (!g_active || g_projSeenThisFrame) return;
    if (m->_34 < 0.5f || m->_11 <= 0.0f || m->_22 <= 0.0f) return;
    g_worldProj = *m; g_haveWorldProj = true;
}

// ---- exact per-eye projection
// The game renders a symmetric frustum; each headset eye needs an asymmetric one. Instead of
// cutting the eye's part out of a wide image (wasting most of the pixels), every projection
// the game sets is composed with a 2D remap so that exactly the eye's frustum fills the whole
// image. Same angles, but the full resolution goes into what you see.
static bool  g_remapOn = false;            // this frame's draws are being remapped
static bool  g_remapped[2];                // eye image was rendered with the exact frustum
static void  RemapCoeffs(int eye, float& kx, float& ox, float& ky, float& oy)
{
    const vr::VRTextureBounds_t& b = g_bounds[eye & 1];
    float du = b.uMax - b.uMin, dv = b.vMax - b.vMin;
    kx = 1.0f / du; ox = -(2.0f * b.uMin - 1.0f) / du - 1.0f;
    ky = 1.0f / dv; oy = 1.0f - (1.0f - 2.0f * b.vMin) / dv;
}
static void ApplyRemap(D3DMATRIX& m, int eye)
{
    float kx, ox, ky, oy; RemapCoeffs(eye, kx, ox, ky, oy);
    float* r[4] = { &m._11, &m._21, &m._31, &m._41 };
    for (int i = 0; i < 4; ++i) {
        float* row = r[i];                       // row[0..3] = _i1.._i4
        row[0] = kx * row[0] + ox * row[3];
        row[1] = ky * row[1] + oy * row[3];
    }
}
static D3DMATRIX g_lastOrigProj, g_lastOut[2];
static bool      g_haveLastOrig = false;
bool VR_RemapProjection(D3DMATRIX& m)
{
    if (g_scopePass) return false;                          // the scope's own narrow view: as the game sets it
    if (memcmp(&m, &g_lastOut[0], sizeof(m)) != 0 && memcmp(&m, &g_lastOut[1], sizeof(m)) != 0) {
        g_lastOrigProj = m; g_haveLastOrig = true;          // the game's own matrix (what its state cache believes is set)
    }
    if (!g_remapOn || g_gameT <= 0.0f) return false;
    if (memcmp(&m, &g_lastOut[g_eye & 1], sizeof(m)) == 0) { g_remapped[g_eye & 1] = true; return false; }   // already ours (read back and re-set)
    ApplyRemap(m, g_eye);
    g_lastOut[g_eye & 1] = m;
    g_remapped[g_eye & 1] = true;
    return true;
}
// The engine caches render state: when the second eye uses the same projection as the first it
// never sets it again, and the device would keep the OTHER eye's remapped frustum (double
// vision). So whenever the eye changes, put the right matrix on the device ourselves.
static void ReapplyProjection()
{
    if (!g_dev || !g_haveLastOrig) return;
    D3DMATRIX m = g_lastOrigProj;
    g_reapplying = true;
    g_dev->SetTransform(D3DTS_PROJECTION, &m);          // goes through our hook: remapped for g_eye if active
    g_reapplying = false;
}
void RCVR_SetC95(const float v[4]);
static void UpdateC95()
{
    float c[4] = { 1, 1, 0, 0 };
    if (g_remapOn) RemapCoeffs(g_eye, c[0], c[2], c[1], c[3]);   // (kx, ky, ox, oy)
    RCVR_SetC95(c);
}
static void ExactGuard()                                // (as a frame's eyes begin)
{
    const bool block = g_cfg.exactProjection && g_cfg.stereoMode != 0 && NightVision_FrameFxWork();
    if (block == g_exactBlocked) return;
    g_exactBlocked = block;
    static int logs = 0;
    if (logs < 6) {
        ++logs;
        if (block) Log("Exact per-eye view: set aside - the game's frame effects (Bloom, Blur) are drawing its view off-screen, and "
                       "each of their passes would be remapped for the eye again (a zoomed, displaced picture). The standard view "
                       "is used while they're on; ExactProjection stays as you set it");
        else Log("Exact per-eye view: in use again - the game's frame effects no longer draw its view off-screen");
    }
    if (g_texW) ComputeBounds(false);                   // (the zoom, ViewTrim, counts again - or no longer)
}
static void RemapBegin()
{
    ExactGuard();
    g_remapOn = g_active && ExactOn() && g_cfg.stereoMode != 0 && g_gameT > 0.0f && !VR_InScreenMode();
    ReapplyProjection();
    UpdateC95();
}
static void RemapEnd()
{
    bool was = g_remapOn;
    g_remapOn = false;
    if (was) { ReapplyProjection(); UpdateC95(); }      // leave the game's own matrix on the device
}

void VR_NoteVertexShader(bool real) { if (g_remapOn) { if (real) ++g_vsReal; else ++g_vsFvf; } }

bool g_rcvrOwnDraw = false;
// Pretransformed (screen-pixel) vertices bypass the projection: the remap for them, in NDC.
bool VR_RHWRemap(float c[4])
{
    if (g_rcvrOwnDraw || g_scopePass || !g_active || VR_InScreenMode() || g_gameT <= 0.0f) return false;
    // The flat HUD was laid out for the game's normal ~85 degree view; on the wide VR view it gets
    // spread out to the edges and stretched. Shrink it back into a comfortable central area.
    float s = 1.0f;
    if (g_cfg.hudFov > 1.0f) {
        s = tanf(g_cfg.hudFov * 0.5f * kPi / 180.0f) / g_gameT;
        if (s > 1.0f) s = 1.0f;
    }
    // The game lays its HUD out for a 4:3 screen and stretches it to fill the window, so on a square
    // window everything is a third too tall. Squash it back to its designed shape.
    float sy = s;
    if (g_cfg.hudFov > 1.0f && g_texW && g_texH) sy = s * ((float)g_texW / (float)g_texH) * 0.75f;
    float up = (g_cfg.hudFov > 1.0f && g_gameTv > 0.0f) ? tanf(g_cfg.hudUp * kPi / 180.0f) / g_gameTv : 0.0f;   // NDC
    if (g_remapOn) {
        RemapCoeffs(g_eye, c[0], c[2], c[1], c[3]);    // kx, ky, ox, oy
        c[3] += c[1] * up;
        c[0] *= s; c[1] *= sy;
        return true;
    }
    if (s >= 0.999f && fabsf(sy - 1.0f) < 0.001f && up == 0.0f) return false;
    c[0] = s; c[1] = sy; c[2] = 0.0f; c[3] = up;
    return true;
}

// Helmet HUD canvas (see ue2.cpp HudMoveVerts): pixel (x, y) -> (cx + (x-cx)*sx, cy + (y-cy)*sy + dy).
// The HUD's full width spans HudFov degrees, it keeps the 4:3 shape it was designed for, and
// HudUp raises (+) or lowers (-) it in degrees.
bool VR_HudCanvasMap(float W, float H, float& sx, float& sy, float& dy)
{
    if (g_rcvrOwnDraw || g_scopePass || !g_active || VR_InScreenMode() || g_gameT <= 0.0f || g_gameTv <= 0.0f) return false;
    if (g_cfg.hudFov <= 1.0f || W < 64.0f || H < 64.0f) return false;
    float s = tanf(g_cfg.hudFov * 0.5f * kPi / 180.0f) / g_gameT;
    if (s > 1.0f) s = 1.0f;
    sx = s;
    sy = s * (W / H) * 0.75f;
    if (sy > 1.0f) sy = 1.0f;
    dy = -tanf(g_cfg.hudUp * kPi / 180.0f) / g_gameTv * 0.5f * H;
    return true;
}

// "3D HUD" (v166, off to start; by dan4astr on GitHub, issue #6): each eye's own view of the HUD. The eye's place beside
// the head's, over the HUD's distance (the tangent the HUD is seen shifted by, the other way). False: both eyes alike, as
// if it were infinitely far off.
static bool HudEyeTan(float o[3], float dist)
{
    o[0] = o[1] = o[2] = 0.0f;
    const EyeCam& ec = g_eyeCam[g_eye & 1];
    if (!g_cfg.hud3D || !g_active || VR_InScreenMode() || g_scopePass || g_cfg.stereoMode == 0 || !ec.valid) return false;
    if (!(dist >= 0.01f) || g_cfg.worldScale < 1.0f || g_cfg.worldSize < 1.0f) return false;
    const float unit = g_cfg.worldScale * (100.0f / g_cfg.worldSize);   // a real metre in the game's units
    const float D = (dist < 0.03f ? 0.03f : dist) * unit;
    const float d[3] = { ec.C[0] - g_headLoc.X, ec.C[1] - g_headLoc.Y, ec.C[2] - g_headLoc.Z };
    const float l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(l > 0.0f && l < 0.15f * unit)) return false;                 // (the two not of the same moment: over 15 cm apart)
    const float k = l / D > 0.4f ? 0.4f / l : 1.0f / D;                // (very near: 22 degrees at most)
    for (int i = 0; i < 3; ++i) o[i] = d[i] * k;
    return true;
}
// How far to the side the flat HUD goes in this eye's picture (the game's NDC, before the eye's remap).
float VR_HudEyeShift()
{
    float o[3];
    if (g_gameT <= 0.0f || !HudEyeTan(o, g_cfg.hudDistance)) return 0.0f;
    const EyeCam& ec = g_eyeCam[g_eye & 1];
    return -(o[0] * ec.R[0] + o[1] * ec.R[1] + o[2] * ec.R[2]) / g_gameT;
}
// How far to move the camera that draws something `depth` units in front of it, drawn `size` times its size.
bool VR_HudCameraShift(float depth, float size, float dist, FVector& d)
{
    d.X = d.Y = d.Z = 0.0f;
    float o[3];
    if (size < 0.05f || !HudEyeTan(o, dist)) return false;
    const float k = depth / size;
    d.X = o[0] * k; d.Y = o[1] * k; d.Z = o[2] * k;
    return true;
}

// The helmet HUD's canvas in this eye's picture, as HudMoveVerts (VR_HudCanvasMap) and the eye's remap place it: canvas
// NDC (x, y) -> eye NDC (c0 x + c2, c1 y + c3). For things laid out on the HUD's canvas (the night vision's visor window).
// With the HUD on the game's 3D visor, the visor's size instead (Visor size, v160: ue2.cpp hkActorScene), so the window
// matches the visor's glass.
void VR_HudEyeMap(float c[4], bool atDistance)
{
    float s = 1.0f, sy = 1.0f, up = 0.0f;
    float fov = UE2_VisorHudFov();
    const bool onVisor = fov > 1.0f;                     // (the visor can be bigger than the view: its window too)
    if (!onVisor) fov = g_cfg.hudFov;
    if (g_active && !VR_InScreenMode() && fov > 1.0f && g_gameT > 0.0f && g_gameTv > 0.0f && g_texW && g_texH) {
        s = tanf(fov * 0.5f * kPi / 180.0f) / g_gameT;
        if (s > 1.0f && !onVisor) s = 1.0f;
        sy = s * ((float)g_texW / (float)g_texH) * 0.75f;
        if (onVisor) sy *= g_cfg.visorHeight;
        if (sy > 1.0f && !onVisor) sy = 1.0f;
        up = tanf(g_cfg.hudUp * kPi / 180.0f) / g_gameTv;
    }
    const float dx = atDistance ? VR_HudEyeShift() : 0.0f;   // ("3D HUD": this eye's own view of it)
    c[0] = s; c[1] = sy; c[2] = dx; c[3] = up;
    if (g_remapOn) {
        float kx, ox, ky, oy; RemapCoeffs(g_eye, kx, ox, ky, oy);
        c[0] = kx * s; c[1] = ky * sy; c[2] = ox + kx * dx; c[3] = oy + ky * up;
    }
}

bool VR_WorldProjection(D3DMATRIX& out)
{
    if (!g_haveWorldProj) return false;
    out = g_worldProj;
    // While remapping, anything set with SetTransform is remapped by our hook - return the game's own matrix.
    if (!g_remapOn && g_remapped[g_eye & 1]) ApplyRemap(out, g_eye);
    return true;
}

void VR_OnProjection(float m11, float m22, float m34)
{
    if (g_reapplying) return;
    if (g_scopePass) {                                  // the scope's view: note the frustum it really has
        if (!g_scopeProjSeen && m34 >= 0.5f && m11 > 0.0f && m22 > 0.0f) { g_scopeProjSeen = true; g_scopeM11 = m11; g_scopeM22 = m22; }
        return;
    }
    if (!g_active || g_projSeenThisFrame) return;
    if (m34 < 0.5f || m11 <= 0.0f || m22 <= 0.0f) return;   // not a perspective projection
    g_projSeenThisFrame = true;
    float T = 1.0f / m11, Tv = 1.0f / m22;
    g_curFov = 2.0f * atanf(T) * 180.0f / kPi;
    if (g_baseFov <= 0.0f && g_curFov > 60.0f) {
        g_baseFov = g_curFov;
        Log("Game's default FOV is %.1f; RCVR will widen it to %.1f for the headset (ForceFOV in rcvr.ini)", g_baseFov, TargetFov());
    }
    static int stable = 0;
    if (fabsf(T - g_gameT) > 0.002f || fabsf(Tv - g_gameTv) > 0.002f) {
        g_gameT = T; g_gameTv = Tv;
        stable = 0;
        if (g_cfg.gameFov <= 1.0f && g_texW) ComputeBounds(false);
    } else if (++stable == 30) {
        Log("Game view: %.1f x %.1f degrees", 2.0f * atanf(T) * 180.0f / kPi, 2.0f * atanf(Tv) * 180.0f / kPi);
        if (g_cfg.gameFov <= 1.0f && g_texW) ComputeBounds(true);
    }
}

static bool g_d11MtSafe = false;
static bool CreateD3D11()
{
    int32_t adapterIndex = -1;
    g_hmd->GetDXGIOutputInfo(&adapterIndex);

    IDXGIFactory1* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) {
        factory->EnumAdapters1(adapterIndex >= 0 ? (UINT)adapterIndex : 0, &adapter);
        factory->Release();
    }
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                   nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_d11, &fl, &g_ctx);
    SafeRelease(adapter);
    Log("D3D11 device for SteamVR (adapter %d) -> 0x%08lX", adapterIndex, hr);
    if (SUCCEEDED(hr)) {      // its immediate context may be used from two threads (multi-threaded output + the menu)
        ID3D10Multithread* mt = nullptr;
        if (SUCCEEDED(g_d11->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt)) && mt) { mt->SetMultithreadProtected(TRUE); mt->Release(); }
        else Log("D3D11: multithread protection not available - multi-threaded output stays off");
        g_d11MtSafe = mt != nullptr;
    }
    return SUCCEEDED(hr);
}

void RCVR_RenderTooBig(const char* why, float maxScale = 0.0f);   // main.cpp: Headset resolution down a step
static bool EnsureResources(IDirect3DDevice9* dev, UINT w, UINT h)
{
    if (g_rt && g_texW == w && g_texH == h) return true;

    ReleaseD3D9Surfaces();
    SafeRelease(g_eyeTex[0]);
    SafeRelease(g_eyeTex[1]);

    static int errs = 0;
    if (FAILED(dev->CreateRenderTarget(w, h, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_rt, nullptr))) {
        g_rt = nullptr;
        if (errs++ < 6) Log("ERROR: could not create D3D9 copy surfaces %ux%u", w, h);
        ReleaseD3D9Surfaces();
        RCVR_RenderTooBig("the copy each eye is taken from couldn't be made");
        return false;
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;     // same byte order as D3DFMT_X8R8G8B8
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (int e = 0; e < 2; ++e)
        if (FAILED(g_d11->CreateTexture2D(&td, nullptr, &g_eyeTex[e]))) {
            g_eyeTex[e] = nullptr;
            if (errs++ < 6) Log("ERROR: could not create D3D11 eye texture %ux%u", w, h);
            ReleaseD3D9Surfaces();                       // (tried again next frame, at the smaller size asked for here)
            RCVR_RenderTooBig("an eye's texture couldn't be made");
            return false;
        }

    g_texW = w; g_texH = h;
    Log("Eye textures %ux%u", w, h);
    ComputeBounds();
    {
        // how much of the picture an eye sees (the game's frame is wider than an eye's view, and is cut to it unless
        // Exact per-eye view is on), against what SteamVR asks for - and where to get more
        float du = fminf(g_bounds[0].uMax, 1.0f) - fmaxf(g_bounds[0].uMin, 0.0f), dv = fminf(g_bounds[0].vMax, 1.0f) - fmaxf(g_bounds[0].vMin, 0.0f);
        if (ExactOn() && g_cfg.stereoMode != 0) du = dv = 1.0f;
        UINT uw = (UINT)(fmaxf(du, 0.0f) * w + 0.5f), uh = (UINT)(fmaxf(dv, 0.0f) * h + 0.5f);
        bool low = g_recW && uw < g_recW * 8 / 10 && g_cfg.renderScale < 4.99f;
        Log("Each eye sees about %ux%u of the %ux%u picture (SteamVR's size for this headset: %ux%u)%s", uw, uh, w, h, g_recW, g_recH,
            low ? " - \"Headset resolution\" in the RCVR menu (VIEW) draws it bigger" : "");
    }
    return true;
}

// ------------------------------------------------------------------ public
bool VR_IsActive() { return g_active && g_tracking; }

// ---- accessors for motion.cpp
vr::IVRSystem*                 VR_System()   { return g_active ? g_hmd : nullptr; }
const vr::TrackedDevicePose_t* VR_Poses()    { return g_allPoses; }
void  VR_RecenterBasis(float& yaw0, float pos0[3]) { yaw0 = g_yaw0; pos0[0] = g_pos0[0]; pos0[1] = g_pos0[1]; pos0[2] = g_pos0[2]; }
bool  VR_RecenterValid() { return !g_recenterPending; }
float VR_HeadsetHz() { return g_hz; }
bool VR_Ready()    { return g_active; }
// (v158) The headset on someone's head, as far as SteamVR can tell: false only when it says the headset is idle or in
// standby (its proximity sensor, or no movement for 10 s). What it can't tell counts as in use. `level` gets its word.
bool VR_HeadsetInUse(const char** level)
{
    const char* l = "not running";
    bool use = false;
    if (g_active && g_hmd) {
        switch (g_hmd->GetTrackedDeviceActivityLevel(vr::k_unTrackedDeviceIndex_Hmd)) {
        case vr::k_EDeviceActivityLevel_Idle:         l = "idle"; break;
        case vr::k_EDeviceActivityLevel_Idle_Timeout: l = "idle"; break;
        case vr::k_EDeviceActivityLevel_Standby:      l = "in standby"; break;
        case vr::k_EDeviceActivityLevel_UserInteraction:
        case vr::k_EDeviceActivityLevel_UserInteraction_Timeout: l = "in use"; use = true; break;
        default:                                      l = "unknown"; use = true; break;
        }
    }
    if (level) *level = l;
    return use;
}
// (v158) The controllers are the game's: false while SteamVR gives them to something else (its dashboard).
bool VR_InputAvailable() { return g_active && g_hmd && g_hmd->IsInputAvailable(); }

bool VR_Init()
{
    static bool tried = false;
    if (tried) return g_active;
    tried = true;
    if (!g_cfg.enabled) return false;

    vr::EVRInitError err = vr::VRInitError_None;
    g_hmd = vr::VR_Init(&err, vr::VRApplication_Scene);
    if (err != vr::VRInitError_None) {
        Log("VR_Init failed: %s - running as a normal flat game", vr::VR_GetVRInitErrorAsEnglishDescription(err));
        g_hmd = nullptr;
        return false;
    }
    g_comp = vr::VRCompositor();
    if (!g_comp) { Log("No SteamVR compositor"); vr::VR_Shutdown(); return false; }
    g_comp->SetTrackingSpace(vr::TrackingUniverseSeated);

    if (!CreateD3D11()) { vr::VR_Shutdown(); return false; }

    g_ipd = g_hmd->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_UserIpdMeters_Float);
    if (g_ipd < 0.04f || g_ipd > 0.09f) g_ipd = 0.064f;

    float reqT = 0, reqTv = 0;
    for (int e = 0; e < 2; ++e) {
        float* t = g_tan[e];
        g_hmd->GetProjectionRaw((vr::EVREye)e, &t[0], &t[1], &t[2], &t[3]);
        reqT  = fmaxf(reqT,  fmaxf(fabsf(t[0]), fabsf(t[1])));
        reqTv = fmaxf(reqTv, fmaxf(fabsf(t[2]), fabsf(t[3])));
        Log("Eye %d tangents L%.3f R%.3f T%.3f B%.3f", e, t[0], t[1], t[2], t[3]);
    }
    uint32_t rw = 0, rh = 0;
    g_hmd->GetRecommendedRenderTargetSize(&rw, &rh);
    g_recW = rw; g_recH = rh;
    g_reqT = reqT; g_reqTv = reqTv;
    float aspect = reqT / reqTv;
    Log("Headset IPD %.1f mm, SteamVR per-eye size %ux%u", g_ipd * 1000.0f, rw, rh);
    {
        float hz = g_hmd->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_DisplayFrequency_Float);
        if (hz > 20.0f && hz < 500.0f) { g_hz = hz; InterlockedExchange(&g_hzPeriodUs, (LONG)(1000000.0f / hz + 0.5f)); }
        float sv = 0.0f; uint64_t cnt = 0;
        bool vs = g_hmd->GetTimeSinceLastVsync(&sv, &cnt);
        Log("Headset refresh: %.1f Hz (SteamVR); vsync times %s", hz, vs && cnt ? "available" : "NOT available");
        // a 1 ms timer for the frame pacing's waits (the game may have set it already)
        typedef UINT (WINAPI* TBP)(UINT);
        HMODULE wm = LoadLibraryA("winmm.dll");
        TBP tbp = wm ? (TBP)GetProcAddress(wm, "timeBeginPeriod") : nullptr;
        if (tbp) tbp(1);
    }
    unsigned recH = ((unsigned)(rw / aspect) + 4u) & ~7u;     // a multiple of 8: video decoders (the menu movies) want even sizes
    Log("RECOMMENDED: in-game FOV %.0f and a window about %ux%u (aspect %.2f) so nothing is cropped",
        2.0f * atanf(reqT) * 180.0f / kPi, (rw + 4u) & ~7u, recH, aspect);

    g_ovl = vr::VROverlay();
    if (g_ovl && g_ovl->CreateOverlay("rcvr.screen", "Republic Commando", &g_ovlHandle) == vr::VROverlayError_None) {
        g_ovl->SetOverlayWidthInMeters(g_ovlHandle, g_cfg.screenWidth);
        // Flat: the laser's dot, the beam's length and the game's mouse all come from where the beam meets the screen;
        // on a flat screen RCVR's own geometry and SteamVR's agree with what you see (bent, the two disagreed).
        g_ovl->SetOverlayCurvature(g_ovlHandle, 0.0f);
        // The game's picture has no alpha (its fourth byte is junk). With SteamVR ignoring the alpha, each frame can be
        // copied on the GPU as it is (GPU frame sharing) instead of read back to fix that byte.
        if (g_ovl->SetOverlayFlag(g_ovlHandle, vr::VROverlayFlags_IgnoreTextureAlpha, true) == vr::VROverlayError_None) {
            bool on = false;
            g_ovlNoAlpha = g_ovl->GetOverlayFlag(g_ovlHandle, vr::VROverlayFlags_IgnoreTextureAlpha, &on) == vr::VROverlayError_None && on;
        }
        Log("Virtual screen ready (%.1f m wide at %.1f m) - key 0x%02X cycles auto/screen/VR%s",
            g_cfg.screenWidth, g_cfg.screenDistance, g_cfg.screenKey,
            g_ovlNoAlpha ? "" : " (SteamVR can't ignore its alpha: its frames go through system memory)");
    } else {
        Log("Could not create the virtual screen overlay - menus will show in full VR");
        g_ovlHandle = vr::k_ulOverlayHandleInvalid;
    }
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = 16; td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        static uint32_t px[16 * 16];
        for (auto& p : px) p = 0xFF080808;          // near-black void behind the screen
        D3D11_SUBRESOURCE_DATA init = { px, 16 * 4, 0 };
        g_d11->CreateTexture2D(&td, &init, &g_blackTex);
    }

    g_comp->WaitGetPoses(nullptr, 0, nullptr, 0);   // claim scene focus
    g_active = true;
    Log("SteamVR ready - %s mode. Keys: F6 recenter, ScrollLock tracking, F10 screen, F11 stereo, num+/- scale, num*// zoom",
        StereoName());
    return true;
}

void VR_Shutdown()
{
    if (!g_active) return;
    BeatStop();
    g_active = false;
    ReleaseD3D9Surfaces();
    SafeRelease(g_eyeTex[0]); SafeRelease(g_eyeTex[1]);
    SafeRelease(g_ctx); SafeRelease(g_d11);
    vr::VR_Shutdown();
}

// Pose SteamVR predicted for the *next* displayed frame, returned by WaitGetPoses.
static vr::TrackedDevicePose_t g_renderPose;
static bool   g_renderPoseFresh = false;
static double g_renderPoseMs = 0;
static int    g_posesFromVR = 0, g_posesOwn = 0;
static double NowMs();

static void FetchPose()
{
    if (g_poseFrame == g_frame) return;   // once per rendered frame
    if (g_mtPending) MT_Sync();           // multi-threaded output: the pose its wait for SteamVR brought
    g_poseFrame = g_frame;

    // Preferred: the render pose from WaitGetPoses - SteamVR's own prediction for when this
    // frame will reach your eyes (corrects position as well as rotation).
    if (g_renderPoseFresh && g_renderPose.bPoseIsValid && NowMs() - g_renderPoseMs < 60.0) {
        g_renderPoseFresh = false;
        g_poseValid = true;
        g_framePose = g_renderPose.mDeviceToAbsoluteTracking;
        ++g_posesFromVR;
        return;
    }
    ++g_posesOwn;

    float sinceVsync = 0.0f;
    g_hmd->GetTimeSinceLastVsync(&sinceVsync, nullptr);
    float hz = g_hmd->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_DisplayFrequency_Float);
    float v2p = g_hmd->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_SecondsFromVsyncToPhotons_Float);
    float frame = hz > 1.0f ? 1.0f / hz : 1.0f / 90.0f;
    float predict = frame - sinceVsync + v2p;

    vr::TrackedDevicePose_t pose;
    g_hmd->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseSeated, predict, &pose, 1);
    g_poseValid = pose.bPoseIsValid;
    if (g_poseValid) g_framePose = pose.mDeviceToAbsoluteTracking;
}

// Your head's height above your room's floor (SteamVR's standing space - the floor your headset knows): the render
// pose's height in the seated space plus how far the seated origin is above the floor. That difference is read from the
// headset's pose in both spaces at the same moment, a few times a second (a system recentre moves it). (Not through
// IVRSystem::GetSeatedZeroPoseToStandingAbsoluteTrackingPose: OpenVR is built with MSVC, and a virtual call that
// returns a struct by value doesn't match this compiler's convention - its result landed on the IVRSystem object.)
static void UpdateHeadAbs()
{
    static float originY = 0.0f; static bool haveOrigin = false; static double next = 0.0;
    double now = NowMs();
    if (now >= next) {
        next = now + 250.0;
        vr::TrackedDevicePose_t seated = {}, standing = {};
        g_hmd->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseSeated, 0.0f, &seated, 1);
        g_hmd->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.0f, &standing, 1);
        if (seated.bPoseIsValid && standing.bPoseIsValid) {
            originY = standing.mDeviceToAbsoluteTracking.m[1][3] - seated.mDeviceToAbsoluteTracking.m[1][3];
            haveOrigin = true;
        }
    }
    if (!haveOrigin || !g_poseValid) { g_headAbsY = 0.0f; return; }
    float y = g_framePose.m[1][3] + originY;
    g_headAbsY = (y > 0.2f && y < 3.0f) ? y : 0.0f;
}

void VR_ApplyToCamera(FVector& loc, FRotator& rot)
{
    if (g_scopePass) {                                  // the scope's view: its own camera, nothing else changes
        float F[3], R[3], U[3];
        if (Motion_ScopeCamera(loc, rot, F, R, U)) {
            g_scopeCamSet = true;
            memcpy(g_scopeF, F, sizeof(F)); memcpy(g_scopeR, R, sizeof(R)); memcpy(g_scopeU, U, sizeof(U));
        }
        return;
    }
    FetchPose();
    if (!g_poseValid) return;
    UpdateHeadAbs();

    const float (*m)[4] = g_framePose.m;
    V3 F = ToUE(-m[0][2], -m[1][2], -m[2][2]);
    V3 R = ToUE( m[0][0],  m[1][0],  m[2][0]);
    V3 U = ToUE( m[0][1],  m[1][1],  m[2][1]);
    V3 P = ToUE( m[0][3],  m[1][3],  m[2][3]);

    if (g_recenterPending) {
        g_yaw0 = atan2f(F.y, F.x);
        g_pos0[0] = P.x; g_pos0[1] = P.y; g_pos0[2] = P.z;
        g_recenterPending = false;
        ++g_recenterCount;
        Log("Recentered");
    }

    // Head pose relative to the recentred origin.
    F = RotYaw(F, -g_yaw0);
    R = RotYaw(R, -g_yaw0);
    U = RotYaw(U, -g_yaw0);
    P = RotYaw(v3(P.x - g_pos0[0], P.y - g_pos0[1], P.z - g_pos0[2]), -g_yaw0);
    g_headRelZ = P.z;                                  // (crouching for real: how far below where you recentred)
    g_headRelP[0] = P.x; g_headRelP[1] = P.y; g_headRelP[2] = P.z; g_headRelOK = true;   // (a turret's seat is fitted to it)

    // Body orientation: from the motion-controller body yaw when hands are active, else the game (mouse / stick).
    float gameYaw   = Motion_Active() ? Motion_BodyYaw() : (float)(int16_t)(rot.Yaw & 0xFFFF) * kRotToRad;
    float gamePitch = (g_cfg.useGamePitch && !Motion_OnTurret()) ? (float)(int16_t)(rot.Pitch & 0xFFFF) * kRotToRad : 0.0f;   // (not a
                                                                                         // turret's: the view would tilt with its gun)
    F = RotYaw(RotPitch(F, gamePitch), gameYaw);
    R = RotYaw(RotPitch(R, gamePitch), gameYaw);
    U = RotYaw(RotPitch(U, gamePitch), gameYaw);
    P = RotYaw(RotPitch(P, gamePitch), gameYaw);

    // Crouching for real holds the game's crouch: its lower eye height is taken back out, so the view stays at your
    // own height (motion.cpp)
    loc.Z += Motion_CameraLift(loc);
    // Head offset in metres, then the eye offset for this frame.
    V3 off = g_cfg.positionalTracking ? (g_cfg.invertPosition ? mul(P, -1.0f) : P) : v3(0, 0, 0);
    off.z += VR_HeightOffsetM();                       // World size: eyes nearer / further from the floor
    g_headLoc.X = loc.X + off.x * g_cfg.worldScale;
    g_headLoc.Y = loc.Y + off.y * g_cfg.worldScale;
    g_headLoc.Z = loc.Z + off.z * g_cfg.worldScale;
    if (g_cfg.stereoMode != 0) {
        float half = 0.5f * g_ipd * g_cfg.ipdScale * (100.0f / g_cfg.worldSize);   // smaller eyes = bigger world
        bool leftEye = (g_eye == 0) != g_cfg.swapEyes;
        off = add(off, mul(R, leftEye ? -half : half));
    }
    loc.X += off.x * g_cfg.worldScale;
    loc.Y += off.y * g_cfg.worldScale;
    loc.Z += off.z * g_cfg.worldScale;

    // Back to an Unreal rotator.
    float yaw   = atan2f(F.y, F.x);
    float pitch = atan2f(F.z, sqrtf(F.x * F.x + F.y * F.y));
    V3 R0 = v3(-sinf(yaw), cosf(yaw), 0.0f);
    V3 U0 = v3(-sinf(pitch) * cosf(yaw), -sinf(pitch) * sinf(yaw), cosf(pitch));
    float roll  = atan2f(dot(U, R0), dot(U, U0));
    if (g_cfg.invertRoll) roll = -roll;

    rot.Yaw   = ToRot(yaw);
    rot.Pitch = ToRot(pitch);
    rot.Roll  = ToRot(roll);
    g_headRot = rot;
    {
        EyeCam& ec = g_eyeCam[g_eye & 1];
        ec.valid = true;
        ec.C[0] = loc.X; ec.C[1] = loc.Y; ec.C[2] = loc.Z;
        ec.F[0] = F.x; ec.F[1] = F.y; ec.F[2] = F.z;
        ec.R[0] = R.x; ec.R[1] = R.y; ec.R[2] = R.z;
        ec.U[0] = U.x; ec.U[1] = U.y; ec.U[2] = U.z;
    }
    g_headFrame = g_frame;
}

bool VR_GetHeadView(FVector& loc, FRotator& rot)
{
    if (g_headFrame == ~0ull || g_frame - g_headFrame > 2) return false;   // stale
    loc = g_headLoc; rot = g_headRot;
    return true;
}
// The camera of the eye being drawn now (each eye its own, a little either side of the head's): the game's 3D helmet
// visor is put on it, so each eye sees the visor and the HUD on it just where the other does - not doubled.
bool VR_GetEyeView(FVector& loc, FRotator& rot)
{
    if (!VR_GetHeadView(loc, rot)) return false;
    const EyeCam& ec = g_eyeCam[g_eye & 1];
    if (ec.valid && g_cfg.stereoMode != 0) { loc.X = ec.C[0]; loc.Y = ec.C[1]; loc.Z = ec.C[2]; }
    return true;
}

void VR_NoteGameView() { g_lastViewTick = GetTickCount(); }
void VR_NoteMenu()     { g_lastMenuTick = GetTickCount(); }

// The virtual screen for the laser pointer (laser.cpp): its overlay while it shows, and its picture's size. menuUp: one of
// the game's menus has the focus, or nothing of the game is in view (loading screens, films) - not merely the screen
// forced on (F10) while you play, where a click would fire.
bool VR_ScreenForLaser(vr::VROverlayHandle_t* h, unsigned* texW, unsigned* texH, bool* menuUp)
{
    if (!g_active || !g_screenShown || g_ovlHandle == vr::k_ulOverlayHandleInvalid || !g_texW || !g_texH) return false;
    *h = g_ovlHandle; *texW = g_texW; *texH = g_texH;
    if (g_rcvrVbb.bb) { *texW = g_rcvrVbb.gw; *texH = g_rcvrVbb.gh; }   // (Headset resolution: the game's own pixels, its menus' mouse)
    DWORD now = GetTickCount();
    *menuUp = (g_lastMenuTick && now - g_lastMenuTick < 250) || now - g_lastViewTick > 400;
    return true;
}

bool VR_InScreenMode()
{
    if (!g_active) return false;
    if (g_screenOverride == 1) return true;
    if (g_screenOverride == 2) return false;
    DWORD now = GetTickCount();
    bool menu   = g_lastMenuTick && now - g_lastMenuTick < 250;
    bool noView = now - g_lastViewTick > 400;          // loading screens, movies, no camera
    return menu || noView;
}

static bool KeyPressed(int vk)
{
    static bool down[256];
    if (vk <= 0 || vk > 255) return false;
    bool now = (GetAsyncKeyState(vk) & 0x8000) != 0;
    bool edge = now && !down[vk];
    down[vk] = now;
    return edge;
}

// GPU frame sharing off, or not possible here: each eye goes through the game's own 2 GB of memory (v164: 300% at most).
static void SysPathLimit()
{
    if (!g_devEx || !g_cfg.gpuShare || (g_shTried && !g_shOn))
        RCVR_RenderTooBig("without GPU frame sharing every eye goes through the game's own memory", 3.0f);
}
static bool CopyBackbufferTo(IDirect3DDevice9* dev, int eye, bool opaqueAlpha)
{
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);

    // (v164: the copy in system memory only once a frame has to go through it. It's the whole picture, in the game's own
    // 2 GB - some 180 MB at the biggest Headset resolutions - and was always made, though GPU frame sharing never uses it.)
    bool ok = false, res = EnsureResources(dev, d.Width, d.Height);
    SysPathLimit();
    if (res && !g_sys && FAILED(dev->CreateOffscreenPlainSurface(g_texW, g_texH, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &g_sys, nullptr))) {
        g_sys = nullptr; res = false;
        static int errs = 0;
        if (errs++ < 6) Log("ERROR: no memory for the system-memory copy of the picture (%ux%u)", g_texW, g_texH);
        RCVR_RenderTooBig("there's no memory for its copy");
    }
    if (res &&
        SUCCEEDED(dev->StretchRect(bb, nullptr, g_rt, nullptr, D3DTEXF_NONE)) &&   // resolves MSAA / converts format
        SUCCEEDED(dev->GetRenderTargetData(g_rt, g_sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_sys->LockRect(&lr, nullptr, opaqueAlpha ? 0 : D3DLOCK_READONLY))) {
            if (opaqueAlpha)   // X8R8G8B8's unused byte is undefined; overlays need it to be 255
                for (UINT y = 0; y < g_texH; ++y) {
                    uint32_t* row = (uint32_t*)((uint8_t*)lr.pBits + y * lr.Pitch);
                    for (UINT x = 0; x < g_texW; ++x) row[x] |= 0xFF000000u;
                }
            g_ctx->UpdateSubresource(g_eyeTex[eye], 0, nullptr, lr.pBits, lr.Pitch, 0);
            g_sys->UnlockRect();
            ok = true;
        }
    }
    bb->Release();
    return ok;
}

static void SubmitEyeWith(int eye, ID3D11Texture2D* tex, bool withPose, const vr::HmdMatrix34_t& pose, bool remapped,
                          const vr::VRTextureBounds_t& bounds)
{
    vr::VRTextureWithPose_t t = {};
    t.handle      = tex;
    t.eType       = vr::TextureType_DirectX;
    t.eColorSpace = vr::ColorSpace_Gamma;
    t.mDeviceToAbsoluteTracking = pose;
    static const vr::VRTextureBounds_t full = { 0, 0, 1, 1 };
    vr::EVRCompositorError e = g_comp->Submit((vr::EVREye)eye, &t, remapped ? &full : &bounds,
                                              withPose ? vr::Submit_TextureWithPose : vr::Submit_Default);
    static volatile LONG errors = 0;
    if (e != vr::VRCompositorError_None && errors < 10) { Log("Submit eye %d error %d", eye, (int)e); InterlockedIncrement(&errors); }
}
static void SubmitEye(int eye, ID3D11Texture2D* tex, bool withPose, const vr::HmdMatrix34_t& pose)
{
    SubmitEyeWith(eye, tex, withPose, pose, g_remapped[eye & 1], g_bounds[eye]);
}

// Where RCVR put its overlays (the virtual screen, the RCVR menu), in the seated space the controllers' poses come in:
// the laser meets them there. (SteamVR's GetOverlayTransformAbsolute may give an overlay back in another space.)
static struct { vr::VROverlayHandle_t h; vr::HmdMatrix34_t M; DWORD at; } g_placed[4];
static void RememberPlacement(vr::VROverlayHandle_t h, const vr::HmdMatrix34_t& M)
{
    int free = -1;
    for (int i = 0; i < 4; ++i) {
        if (g_placed[i].h == h) { g_placed[i].M = M; g_placed[i].at = GetTickCount(); return; }
        if (free < 0 && g_placed[i].h == vr::k_ulOverlayHandleInvalid) free = i;
    }
    if (free >= 0) { g_placed[free].h = h; g_placed[free].M = M; g_placed[free].at = GetTickCount(); }
}
bool VR_OverlayPlacement(vr::VROverlayHandle_t h, vr::HmdMatrix34_t* M, unsigned* agoMs)
{
    if (h == vr::k_ulOverlayHandleInvalid) return false;
    for (int i = 0; i < 4; ++i)
        if (g_placed[i].h == h) { *M = g_placed[i].M; if (agoMs) *agoMs = GetTickCount() - g_placed[i].at; return true; }
    return false;
}

static void PlaceScreen()
{
    // Put the screen straight ahead of where you are looking (heading only), at eye height,
    // facing you. Overlay space: +Z is the panel's front, so its Z axis points back at you.
    vr::TrackedDevicePose_t pose;
    g_hmd->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseSeated, 0.0f, &pose, 1);
    float fx = 0.0f, fz = -1.0f, px = 0.0f, py = 0.0f, pz = 0.0f;
    if (pose.bPoseIsValid) {
        const auto& m = pose.mDeviceToAbsoluteTracking.m;
        float x = -m[0][2], z = -m[2][2];            // HMD forward (-Z), flattened
        float len = sqrtf(x * x + z * z);
        if (len > 0.1f) { fx = x / len; fz = z / len; }
        px = m[0][3]; py = m[1][3]; pz = m[2][3];
    }
    float d = g_cfg.screenDistance;
    float Zx = -fx, Zz = -fz;                        // panel normal towards the viewer
    float Xx = Zz,  Xz = -Zx;                        // X = Y x Z
    vr::HmdMatrix34_t t = {{
        { Xx,   0.0f, Zx,   px + fx * d },
        { 0.0f, 1.0f, 0.0f, py },
        { Xz,   0.0f, Zz,   pz + fz * d },
    }};
    g_ovl->SetOverlayTransformAbsolute(g_ovlHandle, vr::TrackingUniverseSeated, &t);
    RememberPlacement(g_ovlHandle, t);
}

// ---- for the settings menu (menu.cpp)
ID3D11Device*        VR_D3D11Device()  { return g_d11; }
ID3D11DeviceContext* VR_D3D11Context() { return g_ctx; }
vr::IVROverlay*      VR_OverlayIface() { return g_active ? g_ovl : nullptr; }
bool* VR_TrackingFlag() { return &g_tracking; }
void  VR_Recenter() { g_recenterPending = true; g_placeScreen = true; }
void  VR_PlaceOverlay(vr::VROverlayHandle_t h, float dist, float drop, float sideDeg)   // sideDeg: to your right (-: left)
{
    vr::TrackedDevicePose_t pose;
    g_hmd->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseSeated, 0.0f, &pose, 1);
    float fx = 0.0f, fz = -1.0f, px = 0.0f, py = 0.0f, pz = 0.0f;
    if (pose.bPoseIsValid) {
        const auto& m = pose.mDeviceToAbsoluteTracking.m;
        float x = -m[0][2], z = -m[2][2];
        float len = sqrtf(x * x + z * z);
        if (len > 0.1f) { fx = x / len; fz = z / len; }
        px = m[0][3]; py = m[1][3]; pz = m[2][3];
    }
    if (sideDeg != 0.0f) {                               // (y up, -z forward: forward (fx, fz)'s right is (-fz, fx))
        const float c = cosf(sideDeg * kPi / 180.0f), s = sinf(sideDeg * kPi / 180.0f), x = fx * c - fz * s, z = fz * c + fx * s;
        fx = x; fz = z;
    }
    float Zx = -fx, Zz = -fz, Xx = Zz, Xz = -Zx;
    vr::HmdMatrix34_t t = {{
        { Xx,   0.0f, Zx,   px + fx * dist },
        { 0.0f, 1.0f, 0.0f, py - drop },
        { Xz,   0.0f, Zz,   pz + fz * dist },
    }};
    g_ovl->SetOverlayTransformAbsolute(h, vr::TrackingUniverseSeated, &t);
    RememberPlacement(h, t);
}

static void SubmitBlack()
{
    static const vr::VRTextureBounds_t full = { 0, 0, 1, 1 };
    vr::Texture_t t = { g_blackTex, vr::TextureType_DirectX, vr::ColorSpace_Gamma };
    g_comp->Submit(vr::Eye_Left, &t, &full);
    g_comp->Submit(vr::Eye_Right, &t, &full);
}

static void SaveFloat(const char* key, float val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", val);
    WritePrivateProfileStringA("VR", key, buf, g_iniPath);
}

static void SaveWorldScale()
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%.2f", g_cfg.worldScale);
    WritePrivateProfileStringA("VR", "WorldScale", buf, g_iniPath);
    Log("WorldScale %.2f (saved)", g_cfg.worldScale);
}

static double NowMs()
{
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

// Every 5 s: game frame rate, per-eye update rate, and where the time goes.
static double g_mtUploadMs = 0, g_mtSyncMs = 0; static int g_mtFrames = 0;   // multi-threaded output stats (game thread)
static double g_statStart = 0, g_copyMs = 0, g_waitMs = 0;
static int    g_statFrames = 0, g_statSubmits = 0;
static double g_statLastMs = 0, g_statLongMs = 0;   // the time from one frame to the next: the longest in this window...
static int    g_statLate = 0;                        // ...and how many took longer than 2.5 headset refreshes (a visible hitch)
static double g_beatPaceMs = 0;                      // the virtual screen at its own pace: time waited for the slots...
static int    g_beatFrames = 0;                      // ...and the menu frames paced (this 5 s window)

// ---- the hitch log: where a long frame's time went, on the game's thread. The hooks around the engine's parts add
// their time to this frame's parts (VR_FrameTime); VR_FrameMark, at the start of each frame's drawing, closes the frame
// before: from one mark to the next is one whole frame - the game's tick (its scripts, sound, movies, Windows' messages),
// then its drawing (with RCVR's copies and SteamVR's hand-over inside, and the real Present).
static double g_ft[FT_N];
static double g_ftInVr = 0;          // the parts measured inside VR_OnPresent (they are in FT_VR as well)
static bool   g_inVrPresent = false;
static double g_ftMark = 0;
static LONG   g_ftUploads0 = 0;
static LONGLONG g_ftUpTicks0 = 0, g_ftLockTicks0 = 0;
static int    g_hitchLogs = 0;       // hitches written out one by one (the first 40)
static int    g_hitchWhere[16];      // this 5 s window: hitches, by the part that took most of their time
void VR_FrameTime(int part, double ms)
{
    if ((unsigned)part >= FT_N || !(ms > 0.0)) return;
    g_ft[part] += ms;
    if (g_inVrPresent && part != FT_VR && part != FT_PRESENT && part != FT_DRAW && part != FT_PUMP && part != FT_TICK &&
        part != FT_PADS && part != FT_HAPTIC) g_ftInVr += ms;
}
double VR_NowMs() { return NowMs(); }
static double TicksMs(LONGLONG t)
{
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return (double)t * 1000.0 / (double)f.QuadPart;
}
static const char* const kHitchPart[] = { "the game's own tick", "the game's drawing", "Present", "RCVR's frame copy",
    "the virtual screen hand-over", "SteamVR's frame hand-over", "the wait for SteamVR", "RCVR's own pace",
    "the wait for the VR thread", "RCVR's controller input", "RCVR's motion code", "other RCVR work", "texture uploads" };
void VR_FrameMark()
{
    double now = NowMs();
    if (g_ftMark > 0) {
        double dt = now - g_ftMark;
        double T = g_hzPeriodUs > 0 ? g_hzPeriodUs / 1000.0 : 1000.0 / 90.0;
        if (dt > 2.5 * T && dt < 1000.0) {         // (a level load or a paused game isn't a hitch)
            double up = TicksMs(g_rcvrEx.upTicks - g_ftUpTicks0) + TicksMs(g_rcvrEx.lockTicks - g_ftLockTicks0);
            long ups = (long)(g_rcvrEx.uploads - g_ftUploads0);
            double outVr = g_ft[FT_COPY] + g_ft[FT_OVERLAY] + g_ft[FT_SUBMIT] + g_ft[FT_WAIT] + g_ft[FT_PACE] - g_ftInVr;
            if (outVr < 0) outVr = 0;
            double otherVr = g_ft[FT_VR] - g_ftInVr; if (otherVr < 0) otherVr = 0;
            double draw = g_ft[FT_DRAW] - g_ft[FT_VR] - g_ft[FT_PRESENT] - outVr - up; if (draw < 0) draw = 0;
            double tick = dt - g_ft[FT_PUMP] - g_ft[FT_DRAW] - g_ft[FT_SYNC] - g_ft[FT_TICK]; if (tick < 0) tick = 0;
            double parts[13] = { tick, draw, g_ft[FT_PRESENT], g_ft[FT_COPY], g_ft[FT_OVERLAY], g_ft[FT_SUBMIT], g_ft[FT_WAIT],
                                 g_ft[FT_PACE], g_ft[FT_SYNC], g_ft[FT_PUMP], g_ft[FT_TICK], otherVr, up };
            int big = 0;
            for (int i = 1; i < 13; ++i) if (parts[i] > parts[big]) big = i;
            ++g_hitchWhere[big];
            if (g_hitchLogs < 40) {
                ++g_hitchLogs;
                Log("Hitch: %.0f ms from one frame to the next - the game's own tick %.1f (RCVR's motion code in it %.1f), its drawing %.1f, "
                    "Present %.1f; RCVR: frame copy %.1f, virtual screen %.1f, SteamVR hand-over %.1f / wait %.1f, own pace %.1f, "
                    "VR thread %.1f, controller input %.1f (SteamVR's controller reads %.1f, vibration %.1f), other %.1f; "
                    "%ld texture uploads %.1f ms%s",
                    dt, tick, g_ft[FT_TICK], draw, g_ft[FT_PRESENT], g_ft[FT_COPY], g_ft[FT_OVERLAY], g_ft[FT_SUBMIT], g_ft[FT_WAIT],
                    g_ft[FT_PACE], g_ft[FT_SYNC], g_ft[FT_PUMP], g_ft[FT_PADS], g_ft[FT_HAPTIC], otherVr, ups, up,
                    g_hitchLogs == 40 ? " (the last one written out; every 5 s a count follows)" : "");
            }
        }
    }
    g_ftMark = now;
    for (int i = 0; i < FT_N; ++i) g_ft[i] = 0;
    g_ftInVr = 0;
    g_ftUploads0 = g_rcvrEx.uploads; g_ftUpTicks0 = g_rcvrEx.upTicks; g_ftLockTicks0 = g_rcvrEx.lockTicks;
}
static void HitchSummary()
{
    int n = 0;
    for (int i = 0; i < 13; ++i) n += g_hitchWhere[i];
    if (n && g_hitchLogs >= 40) {
        char buf[512]; int k = 0;
        for (int i = 0; i < 13 && k < (int)sizeof(buf) - 80; ++i)
            if (g_hitchWhere[i]) k += snprintf(buf + k, sizeof(buf) - k, "%s%s %d", k ? ", " : "", kHitchPart[i], g_hitchWhere[i]);
        Log("Perf: %d hitches - most of each one's time in: %s", n, buf);
    }
    for (int i = 0; i < 16; ++i) g_hitchWhere[i] = 0;
}

static void Stats(bool screen)
{
    double now = NowMs();
    if (g_statStart == 0) g_statStart = now;
    ++g_statFrames;
    {
        double T = g_hzPeriodUs > 0 ? g_hzPeriodUs / 1000.0 : 1000.0 / 90.0;
        double dt = g_statLastMs > 0 ? now - g_statLastMs : 0.0;
        if (dt < 1000.0) {                                 // (a level load or a paused game isn't a hitch)
            if (dt > g_statLongMs) g_statLongMs = dt;
            if (dt > 2.5 * T) ++g_statLate;
        }
        g_statLastMs = now;
    }
    if (now - g_statStart >= 5000.0) {
        double secs = (now - g_statStart) / 1000.0;
        double fps = g_statFrames / secs;
        double T = g_hzPeriodUs > 0 ? g_hzPeriodUs / 1000.0 : 1000.0 / 90.0;
        bool paced = screen && g_beatFrames > 0;     // (the virtual screen at RCVR's own pace)
        Log("Perf: game %.0f fps, each eye updated %.0f times/s (%s), frame copy %.1f ms%s, %s %.1f ms, longest frame %.0f ms "
            "(%d over %.0f ms) [dual frames %d, menu screen %s]",
            fps, g_statSubmits / secs, screen ? (paced ? "virtual screen, at its own pace" : "virtual screen") : StereoName(),
            g_copyMs / g_statFrames, g_shOn && (!screen || g_screenGpu) ? " (on the GPU)" : "",
            paced ? "waiting for its slot" : "SteamVR wait", paced ? g_beatPaceMs / g_beatFrames : g_waitMs / g_statFrames,
            g_statLongMs, g_statLate, 2.5 * T, g_dualFramesInWindow, g_screenShown ? "SHOWN" : "hidden");
        g_statLongMs = 0; g_statLate = 0;
        g_dualFramesInWindow = 0;
        g_beatPaceMs = 0; g_beatFrames = 0;
        HitchSummary();
        Motion_InputStats();
        if (g_mtFrames) {
            Log("Perf: multi-threaded output - VR thread uploads %.1f ms a frame beside the game; the game waited %.1f ms a frame for it",
                g_mtUploadMs / g_mtFrames, g_mtSyncMs / g_statFrames);
        }
        g_mtFrames = 0; g_mtUploadMs = 0; g_mtSyncMs = 0;
        {   // the headset side: its refresh, and what SteamVR actually showed (its own counts, between two samples)
            static vr::Compositor_CumulativeStats prev = {}; static double prevMs = 0; static bool havePrev = false;
            float hz = g_hmd ? g_hmd->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_DisplayFrequency_Float) : 0.0f;
            if (hz > 20.0f && hz < 500.0f && fabsf(hz - g_hz) > 0.5f) {
                Log("Headset refresh now %.1f Hz", hz);
                g_hz = hz; InterlockedExchange(&g_hzPeriodUs, (LONG)(1000000.0f / hz + 0.5f));
            }
            if (g_cumGameHave && havePrev && g_cumGame.m_nPid == prev.m_nPid && g_cumGameMs - prevMs > 1000.0 &&
                g_cumGame.m_nNumFramePresents >= prev.m_nNumFramePresents) {
                double s = (g_cumGameMs - prevMs) / 1000.0;
                uint32_t pres = g_cumGame.m_nNumFramePresents - prev.m_nNumFramePresents;
                uint32_t drop = g_cumGame.m_nNumDroppedFrames - prev.m_nNumDroppedFrames;
                uint32_t repr = g_cumGame.m_nNumReprojectedFrames - prev.m_nNumReprojectedFrames;
                uint32_t fresh = pres > drop + repr ? pres - drop - repr : 0;
                Log("Perf: headset %.0f Hz - SteamVR showed %.0f frames/s: %.0f new, %.1f/s repeated, %.1f/s reprojected; %s",
                    g_hz, pres / s, fresh / s, drop / s, repr / s,
                    paced ? "the virtual screen at RCVR's own pace, SteamVR's frames from its own thread" :
                    !g_cfg.lockToRefresh ? "paced by SteamVR" :
                    g_paceOff ? "can't lock frames to the refresh (no vsync times)" : "frames locked to the refresh");
                if (g_cfg.lockToRefresh && !g_paceOff && g_statFrames)
                    Log("Perf: waiting for the next refresh %.1f ms a frame (time the game had to spare)", g_paceMs / g_statFrames);
            }
            if (g_cumGameHave) { prev = g_cumGame; prevMs = g_cumGameMs; havePrev = true; }
            g_paceMs = 0;
        }
        if (g_hmd) {                  // (v163) the headset's eye distance, turned on its wheel or set late: followed
            float ipd = g_hmd->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_UserIpdMeters_Float);
            if (ipd >= 0.04f && ipd <= 0.09f && fabsf(ipd - g_ipd) > 0.0002f) {
                Log("Headset IPD now %.1f mm (was %.1f)", ipd * 1000.0f, g_ipd * 1000.0f);
                g_ipd = ipd;
            }
        }
        if (g_devEx) {                // what stands in for the game's managed resources (rcvr_ex.h) - logged when it changes
            static LONG last = -1; static int logs = 0;
            LONG now = g_rcvrEx.textures + g_rcvrEx.cubes + g_rcvrEx.volumes + g_rcvrEx.vbuffers + g_rcvrEx.ibuffers + g_rcvrEx.fallbacks + g_rcvrEx.failedUploads;
            if (now != last && logs < 40) {
                ++logs; last = now;
                Log("GPU frame sharing: the game's managed resources on the GPU with a copy in memory - %ld textures, %ld cube maps, %ld volumes, %ld vertex / %ld index buffers; %ld uploads%s",
                    g_rcvrEx.textures, g_rcvrEx.cubes, g_rcvrEx.volumes, g_rcvrEx.vbuffers, g_rcvrEx.ibuffers, g_rcvrEx.uploads,
                    g_rcvrEx.fallbacks || g_rcvrEx.failedUploads ? " - SOME FAILED (see the next numbers)" : "");
                if (g_rcvrEx.fallbacks || g_rcvrEx.failedUploads)
                    Log("GPU frame sharing: %ld made without a copy (lockable directly instead), %ld uploads failed", g_rcvrEx.fallbacks, g_rcvrEx.failedUploads);
            }
        }
        int poses = g_posesFromVR + g_posesOwn;
        if (g_sepN || poses) {
            char odd[160] = "";
            if (g_sepOdd) snprintf(odd, sizeof(odd), " (%d frame%s drew a picture in one eye's pass only, up to %.0f units from the other eye's "
                                   "cameras - a texture the game renders now and then, not counted)", g_sepOdd, g_sepOdd == 1 ? "" : "s", g_sepOddFar);
            Log("Check: eye separation as rendered %.2f units (wanted %.2f)%s%s; head poses from SteamVR prediction %d%%",
                g_sepN ? g_sepSum / g_sepN : 0.0f, g_ipd * g_cfg.ipdScale * g_cfg.worldScale,
                g_viewIdentity ? " [view matrix is identity - check not possible]" : (g_sepN ? "" : " [no data]"), odd,
                poses ? 100 * g_posesFromVR / poses : 0);
        }
        { extern void RCVR_RHWStats(int&, int&); int up, vb; RCVR_RHWStats(up, vb);
          static int logged = 0;
          if ((up || vb) && logged < 2) { ++logged; Log("Screen-space (HUD) draws remapped per eye: %d, could not be remapped: %d", up, vb); } }
        static bool vsLogged = false;
        if (!vsLogged && g_vsReal + g_vsFvf > 0) {
            vsLogged = true;
            Log("Exact per-eye view %s: %d shader / %d fixed-function draws set up in 5 s%s",
                ExactOn() ? "ON" : g_exactBlocked ? "set aside (the game's frame effects are on)" : "off", g_vsReal, g_vsFvf,
                g_vsReal ? " - the game uses vertex shaders; if some objects look misplaced, set ExactProjection=0" : "");
        }
        g_vsReal = g_vsFvf = 0;
        g_sepSum = 0; g_sepN = 0; g_sepOdd = 0; g_sepOddFar = 0; g_posesFromVR = g_posesOwn = 0;
        g_statStart = now; g_statFrames = g_statSubmits = 0; g_copyMs = g_waitMs = 0;
    }
}

// ---- stereo check: camera position actually used for rendering, per eye (from D3DTS_VIEW)

void VR_OnViewMatrix(const D3DMATRIX* m)
{
    extern bool g_dualActiveExt;
    if (g_scopePass || !g_dualActiveExt || g_eye < 0 || g_eye > 1 || g_viewN[g_eye] >= 16) return;
    g_viewSeen[g_eye] = true;
    int n = g_viewN[g_eye]++;
    bool ident = fabsf(m->_41) + fabsf(m->_42) + fabsf(m->_43) < 1e-4f && fabsf(m->_11 - 1) + fabsf(m->_22 - 1) + fabsf(m->_33 - 1) < 1e-4f;
    g_viewIdentity = ident;
    float t[3] = { m->_41, m->_42, m->_43 };
    const float R[3][3] = { { m->_11, m->_12, m->_13 }, { m->_21, m->_22, m->_23 }, { m->_31, m->_32, m->_33 } };
    for (int i = 0; i < 3; ++i)
        g_viewCam[g_eye][n][i] = -(t[0] * R[i][0] + t[1] * R[i][1] + t[2] * R[i][2]);
}

IDirect3DDevice9* VR_Device() { return g_dev; }
int  VR_CurrentEye() { return g_eye & 1; }
bool VR_EyeCamera(int eye, float C[3], float F[3], float R[3], float U[3])
{
    const EyeCam& ec = g_eyeCam[eye & 1];
    if (!ec.valid) return false;
    for (int i = 0; i < 3; ++i) { C[i] = ec.C[i]; F[i] = ec.F[i]; R[i] = ec.R[i]; U[i] = ec.U[i]; }
    return true;
}

// ringOnly: the crosshair itself is off (Crosshair=0) - only the rocket launcher's lock-on ring is drawn, round where the
// gun points.
static bool g_retRingOnly = false;
void VR_SetReticle(bool show, const FVector& pos, uint32_t argb, bool ringOnly)
{
    g_retShow = show; g_retPos = pos; g_retColor = argb; g_retRingOnly = ringOnly;
}
void VR_SetReticle2(bool show, const FVector& pos, uint32_t argb) { g_ret2Show = show; g_ret2Pos = pos; g_ret2Color = argb; }
void VR_SetReticleLock(float ring, uint32_t argb) { g_retRing = ring > 0.0f && ring < 10.0f ? ring : 0.0f; g_retRingColor = argb; }

// Draw the gun crosshair into the back buffer for `eye`, at the projection of the aim point.
// Each eye gets its own position, so the crosshair sits at the target's real depth.
struct RetVtx { float x, y, z, rhw; DWORD c; };
// Ring + centre dot for one crosshair, in the eye image's pixels (and a thinner ring round it, lockRing times its size:
// the rocket launcher's lock-on). false if it's behind you.
static const int kLockSeg = 48;
static bool BuildReticle(int eye, const FVector& pos, DWORD c, float W, float H, RetVtx* ring, RetVtx* sring, int& n, RetVtx* dot,
                         float lockRing = 0.0f, DWORD lc = 0, RetVtx* lring = nullptr, RetVtx* slring = nullptr, int* nl = nullptr)
{
    if (nl) *nl = 0;
    const EyeCam& ec = g_eyeCam[eye & 1];
    if (!ec.valid) return false;
    float d[3] = { pos.X - ec.C[0], pos.Y - ec.C[1], pos.Z - ec.C[2] };
    float z = d[0] * ec.F[0] + d[1] * ec.F[1] + d[2] * ec.F[2];
    if (z < 5.0f) return false;
    float x = d[0] * ec.R[0] + d[1] * ec.R[1] + d[2] * ec.R[2];
    float y = d[0] * ec.U[0] + d[1] * ec.U[1] + d[2] * ec.U[2];
    float nx = x / (z * g_gameT), ny = y / (z * g_gameTv);       // game NDC
    float rs = 1.0f;
    if (g_remapped[eye & 1]) { float kx, ox, ky, oy; RemapCoeffs(eye, kx, ox, ky, oy); nx = kx * nx + ox; ny = ky * ny + oy; rs = kx; }
    float px = (nx * 0.5f + 0.5f) * W;
    float py = (0.5f - ny * 0.5f) * H;
    float r  = tanf(1.8f * kPi / 180.0f) / g_gameT * W * 0.5f * g_cfg.crosshairSize * rs;   // ~1.8 degree ring
    if (r < 6) r = 6;
    float th = r * 0.14f; if (th < 2.0f) th = 2.0f;
    DWORD shadow = 0x90000000;
    n = 0;
    for (int i = 0; i <= 32; ++i) {
        float a = i * 2.0f * kPi / 32.0f, cs = cosf(a), sn = sinf(a);
        ring[n++] = { px + cs * (r + th), py + sn * (r + th), 0, 1, c };
        ring[n++] = { px + cs * r,        py + sn * r,        0, 1, c };
    }
    float ds = th * 0.9f;
    dot[0] = { px - ds, py - ds, 0, 1, c }; dot[1] = { px + ds, py - ds, 0, 1, c };
    dot[2] = { px - ds, py + ds, 0, 1, c }; dot[3] = { px + ds, py + ds, 0, 1, c };
    for (int i = 0; i < n; ++i) { sring[i] = ring[i]; sring[i].x += 1.5f; sring[i].y += 1.5f; sring[i].c = shadow; }
    if (lockRing > 0.0f && lring && slring && nl) {
        float R = r * lockRing, t2 = th * 0.7f; if (t2 < 1.5f) t2 = 1.5f;
        DWORD ls = (((lc >> 24) * 0x90u / 0xFFu) << 24);         // (its shadow as strong as the ring)
        int m = 0;
        for (int i = 0; i <= kLockSeg; ++i) {
            float a = i * 2.0f * kPi / kLockSeg, cs = cosf(a), sn = sinf(a);
            lring[m++] = { px + cs * (R + t2), py + sn * (R + t2), 0, 1, lc };
            lring[m++] = { px + cs * R,        py + sn * R,        0, 1, lc };
        }
        for (int i = 0; i < m; ++i) { slring[i] = lring[i]; slring[i].x += 1.5f; slring[i].y += 1.5f; slring[i].c = ls; }
        *nl = m;
    }
    return true;
}
static void DrawReticle(IDirect3DDevice9* dev, int eye)
{
    if ((!g_retShow && !g_ret2Show) || g_gameT <= 0 || g_gameTv <= 0) return;
    if (!g_eyeCam[eye & 1].valid) return;

    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    D3DSURFACE_DESC bd; bb->GetDesc(&bd);
    float W = (float)bd.Width, H = (float)bd.Height;
    RetVtx ring[2][2 * 33 + 2], sring[2][2 * 33 + 2], dot[2][4];
    RetVtx lring[2 * (kLockSeg + 1)], slring[2 * (kLockSeg + 1)];
    int n[2] = { 0, 0 }, nl = 0;
    bool have[2] = { g_retShow && BuildReticle(eye, g_retPos, g_retColor, W, H, ring[0], sring[0], n[0], dot[0],
                                               g_retRing, g_retRingColor, lring, slring, &nl),
                     g_ret2Show && BuildReticle(eye, g_ret2Pos, g_ret2Color, W, H, ring[1], sring[1], n[1], dot[1]) };
    if (!have[0] && !have[1]) { bb->Release(); return; }

    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) { bb->Release(); return; }
    sb->Capture();
    g_rcvrOwnDraw = true;                          // already in the eye's own pixel space
    IDirect3DSurface9* oldRT = nullptr;
    dev->GetRenderTarget(0, &oldRT);
    dev->SetRenderTarget(0, bb);
    D3DVIEWPORT9 vp = { 0, 0, bd.Width, bd.Height, 0.0f, 1.0f };
    dev->SetViewport(&vp);
    if (SUCCEEDED(dev->BeginScene())) {
        dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr);
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        dev->SetTexture(0, nullptr);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        for (int k = 0; k < 2; ++k) {
            if (!have[k]) continue;
            if (k == 0 && nl > 2) {                              // (the lock-on ring under the crosshair)
                dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, nl - 2, slring, sizeof(RetVtx));
                dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, nl - 2, lring, sizeof(RetVtx));
            }
            if (k == 0 && g_retRingOnly) continue;               // (the crosshair off: its lock-on ring alone)
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, n[k] - 2, sring[k], sizeof(RetVtx));
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, n[k] - 2, ring[k], sizeof(RetVtx));
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, dot[k], sizeof(RetVtx));
        }
        dev->EndScene();
    }
    dev->SetRenderTarget(0, oldRT ? oldRT : bb);
    if (oldRT) oldRT->Release();
    g_rcvrOwnDraw = false;
    sb->Apply();
    sb->Release();
    bb->Release();
}

void VR_OnDeviceCreated(IDirect3DDevice9* dev)
{
    if (g_dev && dev != g_dev) {            // a second device: the copy surfaces belong to the old one
        ReleaseD3D9Surfaces(); g_texW = g_texH = 0;
        Scope_OnDeviceReset();
        Log("VR: new Direct3D device - copy surfaces made again");
    }
    g_dev = dev;
}

// World size: a bigger world is the same as a smaller you - eyes lower (a clone's eyes are ~1.65 m
// up) and closer together. The hands stay attached to you (motion.cpp applies the same height).
float VR_HeightOffsetM()
{
    float k = 100.0f / (g_cfg.worldSize > 1.0f ? g_cfg.worldSize : 100.0f);
    float base = 1.65f * (k - 1.0f);
    // Body calibrated (T-pose), in your own view: your eyes at your own height above the game's floor - your head's
    // height above your room's floor, whatever height you recentred at - instead of the game's eye height. World size
    // scales your standing height only (your head's movement stays 1:1, as across the room). Going in or out of it (the
    // first second of play, a cutscene, the setting) the view glides over half a second.
    static float blend = 0.0f; static uint64_t frame = ~0ull;
    bool on = VR_RealHeightOn();
    if (g_frame != frame) {
        static double lastT = 0.0; double t = NowMs();
        float dt = lastT > 0.0 ? (float)((t - lastT) * 0.001) : 0.0f; lastT = t;
        if (dt > 0.1f) dt = 0.1f;
        frame = g_frame;
        blend += ((on ? 1.0f : 0.0f) - blend) * fminf(1.0f, dt * 6.0f);
        if (fabsf(blend - (on ? 1.0f : 0.0f)) < 0.002f) blend = on ? 1.0f : 0.0f;
    }
    if (blend <= 0.0f || g_headAbsY <= 0.0f || Motion_StandEyeHeight() <= 10.0f) return base;
    float real = (g_headAbsY - g_headRelZ) + g_cfg.bodyCalEye * (k - 1.0f) - Motion_StandEyeHeight() / g_cfg.worldScale;
    return base + (real - base) * blend;
}
bool VR_RealHeightOn()
{
    return g_cfg.realHeight && g_cfg.bodyCalEye > 0.9f && g_headAbsY > 0.0f && Motion_StandEyeHeight() > 10.0f && g_cfg.worldScale > 1.0f &&
           Motion_OwnView();
}
float VR_HeadCrouchZ()
{
    if (VR_RealHeightOn()) return g_headAbsY - g_cfg.bodyCalEye;      // (below your own standing height)
    return g_headRelZ;                                                  // (below where you recentred)
}

static void ComputeBounds(bool verbose);
void VR_SettingsChanged()
{
    if (g_texW) ComputeBounds(false);
    if (g_cfg.stereoMode != 2) g_eye &= 1;
}

// Keyboard navigation for the open menu: numpad 8/2 choose, 4/6 change (auto-repeat), 5 or Enter toggles.
static void MenuKeys()
{
    static const int keys[4] = { VK_NUMPAD8, VK_NUMPAD2, VK_NUMPAD4, VK_NUMPAD6 };
    static int held = -1, reps = 0; static DWORD next = 0;
    int now = -1;
    for (int k = 0; k < 4; ++k) if (GetAsyncKeyState(keys[k]) & 0x8000) { now = k; break; }
    DWORD t = GetTickCount();
    if (now >= 0 && (now != held || t >= next)) {
        reps = now != held ? 0 : reps + 1;
        Menu_Nav(now == 0 ? -1 : now == 1 ? 1 : 0, now == 2 ? -1 : now == 3 ? 1 : 0, false, false, reps);
        next = t + (now != held ? 380 : (reps > 12 ? 40 : 110));
    }
    held = now;
    if (KeyPressed(VK_NUMPAD5)) Menu_Nav(0, 0, true, false, 0);
}

// The game window has the keyboard (the - key is an ordinary character: typing it elsewhere must not open anything).
static bool GameHasFocus()
{
    HWND fg = GetForegroundWindow(); DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
// A key that changes a setting and saves it: only with the game's window in front (v163). Windows gives RCVR the
// keyboard's state whichever window has it, so numbers typed on the number pad in another program turned your head's
// tracking off or flipped it, or changed the zoom, for good - and F11 in a browser put the game in mono.
static bool KeySetting(int vk)
{
    if (!KeyPressed(vk)) return false;
    if (GameHasFocus()) return true;
    static int logs = 0;
    if (logs++ < 3) Log("Key 0x%02X left alone: the game's window isn't in front", vk);
    return false;
}
static void HandleKeys()
{
    if (KeyPressed(g_cfg.menuKey)) Menu_Toggle();
    if (g_cfg.weaponMenuKey != g_cfg.menuKey && KeyPressed(g_cfg.weaponMenuKey) && GameHasFocus()) Menu_ToggleWeapons();
    if (Menu_IsOpen()) { MenuKeys(); Menu_Update(); return; }
    if (KeyPressed(g_cfg.recenterKey)) { g_recenterPending = true; g_placeScreen = true; }
    if (KeyPressed(g_cfg.toggleKey))   { g_tracking = !g_tracking; Log("Head tracking %s", g_tracking ? "on" : "off"); }
    if (KeyPressed(g_cfg.screenKey))   {
        g_screenOverride = (g_screenOverride + 1) % 3;
        static const char* names[] = { "auto", "always virtual screen", "always VR" };
        Log("Screen mode: %s", names[g_screenOverride]);
    }
    if (g_cfg.scaleUpKey != g_cfg.menuKey && KeySetting(g_cfg.scaleUpKey))   { g_cfg.worldScale *= 1.05f; SaveWorldScale(); }
    if (KeySetting(g_cfg.scaleDownKey)) { g_cfg.worldScale /= 1.05f; SaveWorldScale(); }
    if (KeySetting(g_cfg.stereoKey)) {
        g_cfg.stereoMode = g_cfg.stereoMode == 2 ? 0 : g_cfg.stereoMode == 0 ? 1 : 2;   // both -> mono -> alternate -> both
        g_eye = 0;
        char buf[8]; snprintf(buf, sizeof(buf), "%d", g_cfg.stereoMode);
        WritePrivateProfileStringA("VR", "Stereo", buf, g_iniPath);
        Log("Stereo mode %d: %s (saved)", g_cfg.stereoMode, StereoName());
    }
    if (KeySetting(g_cfg.posKey)) {
        g_cfg.positionalTracking = !g_cfg.positionalTracking;
        WritePrivateProfileStringA("VR", "PositionalTracking", g_cfg.positionalTracking ? "1" : "0", g_iniPath);
        Log("Head position tracking %s (saved)", g_cfg.positionalTracking ? "ON" : "OFF - rotation only");
    }
    if (KeySetting(g_cfg.invPosKey)) {
        g_cfg.invertPosition = !g_cfg.invertPosition;
        WritePrivateProfileStringA("VR", "InvertPosition", g_cfg.invertPosition ? "1" : "0", g_iniPath);
        Log("Head position direction %s (saved)", g_cfg.invertPosition ? "FLIPPED" : "normal");
    }
    if (KeySetting(g_cfg.invRollKey)) {
        g_cfg.invertRoll = !g_cfg.invertRoll;
        WritePrivateProfileStringA("VR", "InvertRoll", g_cfg.invertRoll ? "1" : "0", g_iniPath);
        Log("Head tilt (roll) direction %s (saved)", g_cfg.invertRoll ? "FLIPPED" : "normal");
    }
    if (KeySetting(g_cfg.abKey)) {
        static float saved = 0.0f;
        if (g_cfg.viewTrim != 1.0f) { saved = g_cfg.viewTrim; g_cfg.viewTrim = 1.0f; }
        else if (saved > 0.0f)      { g_cfg.viewTrim = saved; }
        SaveFloat("ViewTrim", g_cfg.viewTrim);
        Log("ViewTrim A/B: now %.3f%s - game FOV target %.1f", g_cfg.viewTrim,
            g_cfg.viewTrim == 1.0f ? " (true-to-life angles)" : " (your zoom)", TargetFov());
        if (g_texW) ComputeBounds(false);
    }
    int trimDir = KeySetting(g_cfg.zoomInKey) ? 1 : KeySetting(g_cfg.zoomOutKey) ? -1 : 0;
    if (trimDir) {
        g_cfg.viewTrim *= trimDir > 0 ? 1.03f : 1.0f / 1.03f;
        if (g_cfg.viewTrim < 0.5f) g_cfg.viewTrim = 0.5f;
        if (g_cfg.viewTrim > 1.5f) g_cfg.viewTrim = 1.5f;
        if (fabsf(g_cfg.viewTrim - 1.0f) < 0.01f) g_cfg.viewTrim = 1.0f;
        SaveFloat("ViewTrim", g_cfg.viewTrim);
        Log("ViewTrim %.3f (saved) - game FOV target now %.1f", g_cfg.viewTrim, TargetFov());
        if (g_texW) ComputeBounds(false);
    }
}

// ---------------- frame pacing (LockToRefresh=1 - experimental, off by default)
// A frame starts at most once per headset vsync, 3 ms before it (SteamVR's "running start"), timed from the headset's
// vsyncs. Over Link this backfires: SteamVR's compositor runs on its own clock (about 140 frames a second for a 120 Hz
// Quest 3) and WaitGetPoses holds the game to that clock, so waiting for the headset's vsync first made most frames
// miss SteamVR's next one - 70 new frames a second, the rest reprojected. Left in for headsets where the two clocks
// are the same. SteamVR's own pacing is what's used by default.
static uint64_t g_paceSlot = 0;            // the refresh slot the last frame started in (VR thread / game thread, never both)
static bool     g_paceHave = false;
static uint64_t g_paceExpect = 0;          // after waiting for a slot: the frame starts in it at least (rounding at the boundary)
static bool     g_paceWaited = false;
static int      g_paceMisses = 0;
static uint64_t g_paceCount = 0; static double g_paceCountMs = 0;
static double   g_paceAcc = 0;             // ms spent pacing - by whoever waits (the VR thread hands it over in MT_Sync)

static void SleepPreciseMs(double ms)
{
    double end = NowMs() + ms;
    for (;;) {
        double left = end - NowMs();
        if (left <= 0.0) break;
        if (left > 2.0) Sleep((DWORD)(left - 1.5));      // (1 ms timer resolution: set in VR_Init)
        else if (left > 0.25) SwitchToThread();
        else YieldProcessor();
    }
}
// The refresh "slot" now: slot n runs from 3 ms before vsync n to 3 ms before vsync n+1. toNextMs: until the next one.
static bool VsyncSlot(double T, uint64_t& slot, double& toNextMs)
{
    float since = 0.0f; uint64_t count = 0;
    if (!g_hmd || !g_hmd->GetTimeSinceLastVsync(&since, &count) || count == 0) return false;
    double now = NowMs();
    if (count != g_paceCount) { g_paceCount = count; g_paceCountMs = now; }
    else if (now - g_paceCountMs > 500.0) return false;          // the vsync count stopped moving: no live vsync times
    double rs = T * 0.36 < 3.0 ? T * 0.36 : 3.0;                 // running start
    double s = (double)since * 1000.0;
    if (s < 0.0) s = 0.0;
    uint64_t k = (uint64_t)floor((s + rs) / T);
    slot = count + k;
    toNextMs = (double)(k + 1) * T - rs - s;
    return true;
}
// Just before WaitGetPoses: if a frame already started in this refresh slot, wait for the next one.
static void PaceBefore()
{
    LONG us = g_hzPeriodUs;
    if (!g_cfg.lockToRefresh || us <= 0) { g_paceHave = false; return; }
    double T = us / 1000.0, toNext = 0.0;
    uint64_t slot = 0;
    if (!VsyncSlot(T, slot, toNext)) {             // (no vsync times now - the headset asleep, SteamVR restarting...)
        if (++g_paceMisses == 30 && !g_paceOff) { g_paceOff = true; Log("Lock to headset refresh: SteamVR gives no vsync times - frames aren't paced until it does"); }
        g_paceHave = false;
        return;
    }
    g_paceMisses = 0;
    if (g_paceOff) { g_paceOff = false; Log("Lock to headset refresh: vsync times back - frames paced again"); }
    g_paceWaited = false;
    if (g_paceHave && slot == g_paceSlot && toNext > 0.0 && toNext <= T + 0.5) {
        double t0 = NowMs();
        SleepPreciseMs(toNext + 0.05);              // (just past the boundary)
        g_paceAcc += NowMs() - t0;
        g_paceWaited = true; g_paceExpect = slot + 1;
    }
}
// WaitGetPoses returned: the new frame starts in this slot.
static void PaceAfter()
{
    LONG us = g_hzPeriodUs;
    if (!g_cfg.lockToRefresh || us <= 0) { g_paceHave = false; return; }
    double toNext = 0.0; uint64_t slot = 0;
    g_paceHave = VsyncSlot(us / 1000.0, slot, toNext);
    if (g_paceHave && g_paceWaited && slot < g_paceExpect) slot = g_paceExpect;   // (read just at the boundary)
    if (g_paceHave) g_paceSlot = slot;
    g_paceWaited = false;
}
// What SteamVR actually showed (sampled now and then by whoever waits; the game thread reads its own copy).
static vr::Compositor_CumulativeStats g_cumSample = {};
static bool   g_cumSampleNew = false;
static double g_cumSampleMs = 0;
static int    g_cumEvery = 0;
static void SampleCompositorStats(bool sameThreadAsStats)
{
    if (++g_cumEvery < 30) return;
    g_cumEvery = 0;
    vr::Compositor_CumulativeStats cs = {};
    g_comp->GetCumulativeStats(&cs, sizeof(cs));
    if (sameThreadAsStats) { g_cumGame = cs; g_cumGameHave = true; g_cumGameMs = NowMs(); }
    else { g_cumSample = cs; g_cumSampleMs = NowMs(); g_cumSampleNew = true; }
}
static void WaitPoses()
{
    PaceBefore();
    double w0 = NowMs();
    g_comp->WaitGetPoses(g_allPoses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
    g_renderPose = g_allPoses[vr::k_unTrackedDeviceIndex_Hmd];
    g_renderPoseMs = NowMs();
    g_renderPoseFresh = true;
    PaceAfter();
    SampleCompositorStats(true);
    g_waitMs += g_renderPoseMs - w0;
    VR_FrameTime(FT_WAIT, g_renderPoseMs - w0);
    VR_FrameTime(FT_PACE, g_paceAcc);
    g_paceMs += g_paceAcc; g_paceAcc = 0;
    ++g_statSubmits;
}

static bool CaptureTimed(IDirect3DDevice9* dev, int eye, bool opaque)
{
    double c0 = NowMs();
    bool ok = CopyBackbufferTo(dev, eye, opaque);
    { double ms = NowMs() - c0; g_copyMs += ms; VR_FrameTime(FT_COPY, ms); }
    return ok;
}

// ---------------- multi-threaded VR output (MultiThreaded=1, "Multi-threaded VR output" in the menu)
// The game's engine does everything on one thread, and RCVR used to do its VR work on that same thread, after the
// game: put each eye's picture into the Direct3D 11 texture SteamVR takes, hand both eyes to SteamVR, then wait for
// SteamVR to say when to start the next frame (and where your head will be then). With this on, a second thread
// does that work beside the game: the left eye's upload runs while the game draws the right eye, and the hand-over
// and the wait run while the game works out its next tick. The game only waits at the start of its next drawing,
// for the head pose its camera needs. The pictures and poses are exactly the same as without it. Reading each eye
// back from the game's GPU stays on the game thread (Direct3D 9 isn't made for two threads).
struct MtItem { int kind; int eye; const void* bits; UINT pitch; bool havePose; vr::HmdMatrix34_t pose;
                bool remapped[2]; vr::VRTextureBounds_t bounds[2]; ID3D11Texture2D* src; int par; };
enum { MT_UPLOAD = 1, MT_SUBMIT = 2, MT_BLACK = 3, MT_COPY = 4 };   // (MT_COPY: GPU frame sharing - a GPU copy, no upload)
static void ShCopiesDone(int par);             // GPU frame sharing: a copy out of shared texture set `par` was issued
static HANDLE g_mtThread = nullptr, g_mtWake = nullptr, g_mtIdle = nullptr;
static CRITICAL_SECTION g_mtCs;
static MtItem g_mtQ[8]; static int g_mtHead = 0, g_mtTail = 0;     // (at most 3 a frame, and every frame is synced)
static bool   g_mtFailed = false;              // the VR thread couldn't be started: single-threaded from then on
static bool   g_mtFrame = false;               // this both-eyes frame goes through the VR thread
static vr::TrackedDevicePose_t g_mtPoses[vr::k_unMaxTrackedDeviceCount];
static bool   g_mtPosesNew = false;
static double g_mtPoseMs = 0, g_mtAccUpload = 0, g_mtAccWait = 0;   // written by the VR thread, read once it's idle
static int    g_mtAccSubmits = 0;

static DWORD WINAPI MtMain(void*)
{
    for (;;) {
        WaitForSingleObject(g_mtWake, INFINITE);
        for (;;) {
            MtItem it; bool have;
            EnterCriticalSection(&g_mtCs);
            have = g_mtHead != g_mtTail;
            if (have) { it = g_mtQ[g_mtTail]; g_mtTail = (g_mtTail + 1) & 7; }
            else SetEvent(g_mtIdle);                   // (only once the last item is done: it was taken off before)
            LeaveCriticalSection(&g_mtCs);
            if (!have) break;
            if (it.kind == MT_UPLOAD) {
                double t0 = NowMs();
                if (g_eyeTex[it.eye]) g_ctx->UpdateSubresource(g_eyeTex[it.eye], 0, nullptr, it.bits, it.pitch, 0);
                g_mtAccUpload += NowMs() - t0;
                continue;
            }
            if (it.kind == MT_COPY) {                  // GPU frame sharing: the eye is already on the GPU, copied there
                double t0 = NowMs();
                if (g_eyeTex[it.eye] && it.src) g_ctx->CopyResource(g_eyeTex[it.eye], it.src);
                ShCopiesDone(it.par);
                g_mtAccUpload += NowMs() - t0;
                continue;
            }
            if (it.kind == MT_SUBMIT && g_eyeTex[0] && g_eyeTex[1]) {
                g_ctx->Flush();
                SubmitEyeWith(0, g_eyeTex[0], it.havePose, it.pose, it.remapped[0], it.bounds[0]);
                SubmitEyeWith(1, g_eyeTex[1], it.havePose, it.pose, it.remapped[1], it.bounds[1]);
            } else SubmitBlack();
            PaceBefore();
            double w0 = NowMs();
            g_comp->WaitGetPoses(g_mtPoses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
            g_mtPoseMs = NowMs();
            PaceAfter();
            SampleCompositorStats(false);
            g_mtAccWait += g_mtPoseMs - w0; ++g_mtAccSubmits;
            g_mtPosesNew = true;
        }
    }
}
static bool MT_Start()
{
    if (g_mtThread) return true;
    if (g_mtFailed) return false;
    if (!g_d11MtSafe) { g_mtFailed = true; Log("Multi-threaded VR output: not possible (Direct3D 11 can't be shared between threads here) - single-threaded"); return false; }
    InitializeCriticalSection(&g_mtCs);
    g_mtWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);     // auto-reset: work posted
    g_mtIdle = CreateEventA(nullptr, TRUE, TRUE, nullptr);       // manual-reset: everything posted is done
    if (g_mtWake && g_mtIdle) g_mtThread = CreateThread(nullptr, 0, MtMain, nullptr, 0, nullptr);
    if (!g_mtThread) { g_mtFailed = true; Log("Multi-threaded VR output: the VR thread couldn't be started - single-threaded"); return false; }
    SetThreadPriority(g_mtThread, THREAD_PRIORITY_ABOVE_NORMAL);
    Log("Multi-threaded VR output on: eye uploads, the hand-over to SteamVR and the wait for the next frame run on their own thread");
    return true;
}
static void MT_Post(const MtItem& it)
{
    EnterCriticalSection(&g_mtCs);
    ResetEvent(g_mtIdle);
    g_mtQ[g_mtHead] = it; g_mtHead = (g_mtHead + 1) & 7;
    LeaveCriticalSection(&g_mtCs);
    g_mtPending = true;
    SetEvent(g_mtWake);
}
// Game thread: wait until the VR thread has done everything handed to it, then take back the surfaces it was
// reading and the poses its wait brought.
static void MT_Sync(DWORD timeoutMs)
{
    if (!g_mtPending) return;
    double t0 = NowMs();
    DWORD r = WaitForSingleObject(g_mtIdle, timeoutMs);
    if (r != WAIT_OBJECT_0) {
        // SteamVR is holding it (a compositor restart, the headset asleep...). Nothing may go on without it - it
        // still has the eye copies and the compositor - so wait, as the single-threaded way would have waited too.
        static int logs = 0;
        if (logs++ < 5) Log("Multi-threaded VR output: SteamVR has kept the VR thread waiting over %u ms - waiting for it", (unsigned)timeoutMs);
        WaitForSingleObject(g_mtIdle, INFINITE);
    }
    g_mtSyncMs += NowMs() - t0;
    g_mtPending = false;
    for (int e = 0; e < 2; ++e) if (g_sysLocked[e]) { if (g_sysE[e]) g_sysE[e]->UnlockRect(); g_sysLocked[e] = false; }
    g_waitMs += g_mtAccWait; g_statSubmits += g_mtAccSubmits; g_mtUploadMs += g_mtAccUpload;
    g_mtAccWait = g_mtAccUpload = 0; g_mtAccSubmits = 0;
    g_paceMs += g_paceAcc; g_paceAcc = 0;
    if (g_cumSampleNew) { g_cumGame = g_cumSample; g_cumGameMs = g_cumSampleMs; g_cumGameHave = true; g_cumSampleNew = false; }
    if (g_mtPosesNew) {
        g_mtPosesNew = false;
        memcpy(g_allPoses, g_mtPoses, sizeof(g_allPoses));
        g_renderPose = g_allPoses[vr::k_unTrackedDeviceIndex_Hmd];
        g_renderPoseMs = g_mtPoseMs;
        g_renderPoseFresh = true;
    }
}
// Before anything the VR thread uses is released or recreated (resize, device reset, a new device).
static void MT_Quiesce()
{
    if (!g_mtThread) return;
    MT_Sync();
    for (int e = 0; e < 2; ++e) if (g_sysLocked[e]) { if (g_sysE[e]) g_sysE[e]->UnlockRect(); g_sysLocked[e] = false; }
}
// Start of the game's drawing (each frame): the head pose from the last hand-over, and the controllers' poses.
void VR_FrameSync() { if (g_mtPending) MT_Sync(); }

// Sleep until `target` (a NowMs time): a high-resolution waitable timer where Windows has one - exact whatever the
// timer resolution (Windows 11 drops a hidden or minimised window's 1 ms resolution, and the game's window is behind
// the headset) - then a short spin.
static void SleepUntilMs(double target)
{
    static HANDLE timer = nullptr; static bool tried = false;
    if (!tried) {
        tried = true;
        typedef HANDLE (WINAPI* CreateWaitableTimerExW_t)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
        HMODULE k = GetModuleHandleA("kernel32.dll");
        CreateWaitableTimerExW_t f = k ? (CreateWaitableTimerExW_t)GetProcAddress(k, "CreateWaitableTimerExW") : nullptr;
        if (f) timer = f(nullptr, nullptr, 0x00000002 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, 0x1F0003 /*TIMER_ALL_ACCESS*/);
    }
    for (;;) {
        double left = target - NowMs();
        if (left <= 0.0) return;
        if (left > 1.2 && timer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - 0.5) * 10000.0);    // (100 ns units, relative)
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(timer, 200); continue; }
        }
        if (left > 2.5 && !timer) { Sleep((DWORD)(left - 2.0)); continue; }
        YieldProcessor();
    }
}

// ---------------- the virtual screen at RCVR's own pace (ScreenPace=1)
// In menus the game's picture is on the virtual screen, an overlay SteamVR draws itself, at its own rate; from the
// game SteamVR only needs a (black) frame for each of its own. That hand-over and the wait for SteamVR's next frame
// run on their own thread here (the "beat"), and the game's menu frames are paced by RCVR's clock at the headset's
// refresh: each one reaches the screen at the same steady rate - not at SteamVR's own clock, which over Link runs at
// 140-190 frames a second for a 120 Hz Quest and made the game's frames come unevenly - and nothing SteamVR does can
// hold the game up. (Never at the same time as the VR thread: the beat stops before any VR frame is handed over.)
static HANDLE g_beatThread = nullptr, g_beatWake = nullptr, g_beatIdle = nullptr;
static HANDLE g_beatTick = nullptr;              // auto-reset: a menu frame just went onto the screen - SteamVR's turn
static volatile LONG g_beatWant = 0;             // 1: the beat thread hands SteamVR its frames
static bool   g_beatFailed = false;
static double g_beatNextMs = 0;                  // game thread: when the next menu frame is due
static DWORD WINAPI BeatMain(void*)
{
    static vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    for (;;) {
        SetEvent(g_beatIdle);
        while (!g_beatWant) WaitForSingleObject(g_beatWake, INFINITE);
        ResetEvent(g_beatIdle);
        while (g_beatWant) {                     // (checked again after the reset: a stop in between is seen here)
            // one SteamVR frame for each menu frame (over Link SteamVR makes a frame for each one it's handed, as fast
            // as they come - left alone it ran at 350 a second, the graphics card busy for nothing); at least 60 a second
            // while the game is held up
            LONG us = g_hzPeriodUs;
            DWORD wait = (DWORD)(us > 0 ? 2 * us / 1000 : 22);
            WaitForSingleObject(g_beatTick, wait < 10 ? 10 : wait);
            if (!g_beatWant) break;
            SubmitBlack();
            double w0 = NowMs();
            vr::EVRCompositorError e = g_comp->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
            if (e != vr::VRCompositorError_None || NowMs() - w0 < 0.2)
                SleepUntilMs(w0 + 2.0);          // (SteamVR not waiting - not ready, or another app in front: don't spin)
        }
    }
}
static bool BeatStart()
{
    if (g_beatFailed || !g_comp) return false;
    if (!g_beatThread) {
        g_beatWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);   // auto-reset: start beating
        g_beatIdle = CreateEventA(nullptr, TRUE, TRUE, nullptr);     // manual-reset: not touching SteamVR
        g_beatTick = CreateEventA(nullptr, FALSE, FALSE, nullptr);   // auto-reset: a menu frame is on the screen
        if (g_beatWake && g_beatIdle && g_beatTick) g_beatThread = CreateThread(nullptr, 0, BeatMain, nullptr, 0, nullptr);
        if (!g_beatThread) { g_beatFailed = true; Log("Virtual screen: its own pace isn't possible (no thread) - SteamVR paces it"); return false; }
        SetThreadPriority(g_beatThread, THREAD_PRIORITY_ABOVE_NORMAL);
        Log("Virtual screen: its own pace - menu frames at the headset's %.0f Hz, SteamVR's frame hand-over on its own thread", g_hz);
    }
    if (!g_beatWant) {
        if (g_mtPending) MT_Sync();              // (the VR thread is done with SteamVR)
        g_beatNextMs = 0;
        InterlockedExchange(&g_beatWant, 1);
        SetEvent(g_beatWake);
    }
    return true;
}
// Before anything else hands SteamVR a frame (the VR thread, or the game thread itself): the beat lets go of it.
static void BeatStop()
{
    if (!g_beatThread || !g_beatWant) return;
    InterlockedExchange(&g_beatWant, 0);
    SetEvent(g_beatTick);                        // (not waiting for a menu frame that won't come)
    if (WaitForSingleObject(g_beatIdle, 500) != WAIT_OBJECT_0) {
        static int logs = 0;
        if (logs++ < 5) Log("Virtual screen: SteamVR has kept its frame hand-over waiting over 500 ms - waiting for it");
        WaitForSingleObject(g_beatIdle, INFINITE);
    }
}
// The game thread, just before a menu frame goes onto the screen: wait for its slot (one every headset refresh).
static void PaceScreen()
{
    double T = g_hzPeriodUs > 0 ? g_hzPeriodUs / 1000.0 : 1000.0 / 90.0;
    double now = NowMs();
    if (g_beatNextMs <= 0.0 || now > g_beatNextMs + T) g_beatNextMs = now;   // the first frame, or a whole slot late:
    else if (now < g_beatNextMs) SleepUntilMs(g_beatNextMs);               // the slots start again from now
    g_beatNextMs += T;
}

// ---------------- GPU frame sharing (GpuFrameSharing=1, "GPU frame sharing" in the menu; rcvr_ex.h)
// The game's device is a Direct3D 9Ex one, so it can make textures that RCVR's Direct3D 11 device opens too. Each
// eye is copied on the graphics card from the back buffer into its shared texture; Direct3D 11 copies that into
// the eye texture SteamVR takes - no read back to system memory, no upload. An event query tells when the game's
// GPU work for the eye is done (Direct3D 9Ex has no other way to hand a texture to another device safely); the
// left eye's is checked only after the right eye is drawn, so it costs nothing. Two sets of shared textures,
// alternate frames: the game draws into one while the other may still be being copied.
static IDirect3DTexture9* g_shTex9[2][2] = {};          // [frame parity][eye]: made by the game's device, shared
static IDirect3DSurface9* g_shSurf9[2][2] = {};
static ID3D11Texture2D*   g_shTex11[2][2] = {};         // the same textures, opened by Direct3D 11
static IDirect3DQuery9*   g_shQuery[2][2] = {};         // the game's GPU has done this eye's copy
static ID3D11Query*       g_shDone11[2] = {};           // Direct3D 11 has done the copies out of set `parity`
static bool               g_shDoneIssued[2] = {};
static int                g_shPendEye = -1, g_shPendPar = 0;   // an eye copied but not handed over yet (the left one)
static bool               g_shPendThread = false;

static void ReleaseShared()
{
    for (int p = 0; p < 2; ++p) {
        for (int e = 0; e < 2; ++e) { SafeRelease(g_shQuery[p][e]); SafeRelease(g_shSurf9[p][e]); SafeRelease(g_shTex9[p][e]); SafeRelease(g_shTex11[p][e]); }
        SafeRelease(g_shDone11[p]); g_shDoneIssued[p] = false;
    }
    g_shOn = false; g_shTried = false; g_shPendEye = -1;
}
// The graphics adapter RCVR's Direct3D 11 device (SteamVR's) is on.
bool VR_AdapterLuid(LUID& out)
{
    if (!g_d11) return false;
    IDXGIDevice* dx = nullptr; IDXGIAdapter* ad = nullptr; DXGI_ADAPTER_DESC ds = {};
    bool ok = SUCCEEDED(g_d11->QueryInterface(__uuidof(IDXGIDevice), (void**)&dx)) && dx && SUCCEEDED(dx->GetAdapter(&ad)) && ad && SUCCEEDED(ad->GetDesc(&ds));
    SafeRelease(ad); SafeRelease(dx);
    if (ok) out = ds.AdapterLuid;
    return ok;
}
// The game's device and RCVR's Direct3D 11 device are on the same graphics card (sharing only works there).
static bool SameAdapter(IDirect3DDevice9* dev, LUID& l9, LUID& l11)
{
    IDirect3D9* d3d = nullptr; IDirect3D9Ex* ex = nullptr; D3DDEVICE_CREATION_PARAMETERS cp = {};
    bool ok = SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d && SUCCEEDED(d3d->QueryInterface(__uuidof(IDirect3D9Ex), (void**)&ex)) && ex &&
              SUCCEEDED(dev->GetCreationParameters(&cp)) && SUCCEEDED(ex->GetAdapterLUID(cp.AdapterOrdinal, &l9));
    SafeRelease(ex); SafeRelease(d3d);
    if (!ok) return false;
    IDXGIDevice* dx = nullptr; IDXGIAdapter* ad = nullptr; DXGI_ADAPTER_DESC ds = {};
    ok = SUCCEEDED(g_d11->QueryInterface(__uuidof(IDXGIDevice), (void**)&dx)) && dx && SUCCEEDED(dx->GetAdapter(&ad)) && ad && SUCCEEDED(ad->GetDesc(&ds));
    SafeRelease(ad); SafeRelease(dx);
    l11 = ds.AdapterLuid;
    return ok && l9.LowPart == l11.LowPart && l9.HighPart == l11.HighPart;
}
// Make the shared textures (once per device / size). False: not possible here - the eyes go the readback way.
static bool EnsureShared(IDirect3DDevice9* dev, D3DFORMAT bbFmt)
{
    if (g_shOn) return true;
    if (g_shTried || !g_devEx || !g_cfg.gpuShare || !g_d11 || !g_ctx || !g_texW || !g_eyeTex[0] || !g_eyeTex[1]) return false;
    g_shTried = true;
    static int logs = 0;
    LUID l9 = {}, l11 = {};
    if (!SameAdapter(dev, l9, l11)) {
        if (logs++ < 4) Log("GPU frame sharing: the game and SteamVR are on different graphics adapters (%08lX:%08lX vs %08lX:%08lX) - eyes go through system memory",
                            l9.HighPart, l9.LowPart, l11.HighPart, l11.LowPart);
        return false;
    }
    if (bbFmt != D3DFMT_A8R8G8B8) {        // the back buffer's format -> the shared textures' (the copy converts)
        IDirect3D9* d3d = nullptr; D3DDEVICE_CREATION_PARAMETERS cp = {};
        bool conv = SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d && SUCCEEDED(dev->GetCreationParameters(&cp)) &&
                    SUCCEEDED(d3d->CheckDeviceFormatConversion(cp.AdapterOrdinal, cp.DeviceType, bbFmt, D3DFMT_A8R8G8B8));
        SafeRelease(d3d);
        if (!conv) { if (logs++ < 4) Log("GPU frame sharing: the graphics card can't convert the game's picture format %d on the GPU - eyes go through system memory", (int)bbFmt); return false; }
    }
    const char* fail = nullptr;
    for (int p = 0; p < 2 && !fail; ++p) {
        for (int e = 0; e < 2 && !fail; ++e) {
            HANDLE h = nullptr;
            if (FAILED(dev->CreateTexture(g_texW, g_texH, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_shTex9[p][e], &h)) || !h)
                fail = "the game's device couldn't make a shared texture";
            else if (FAILED(g_shTex9[p][e]->GetSurfaceLevel(0, &g_shSurf9[p][e])))
                fail = "no surface in the shared texture";
            else if (FAILED(g_d11->OpenSharedResource(h, __uuidof(ID3D11Texture2D), (void**)&g_shTex11[p][e])) || !g_shTex11[p][e])
                fail = "Direct3D 11 couldn't open the shared texture";
            else if (FAILED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_shQuery[p][e])) || !g_shQuery[p][e])
                fail = "no event query on the game's device";
            else {
                D3D11_TEXTURE2D_DESC a = {}, b = {};
                g_shTex11[p][e]->GetDesc(&a); g_eyeTex[e]->GetDesc(&b);
                bool bgra = a.Format == DXGI_FORMAT_B8G8R8A8_UNORM || a.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS || a.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                if (a.Width != b.Width || a.Height != b.Height || !bgra || b.Format != DXGI_FORMAT_B8G8R8A8_UNORM || a.SampleDesc.Count != 1) {
                    static char why[128];
                    snprintf(why, sizeof(why), "the shared texture (%ux%u, format %d) doesn't match the eye texture (%ux%u)", a.Width, a.Height, (int)a.Format, b.Width, b.Height);
                    fail = why;
                }
            }
        }
        D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
        if (!fail && (FAILED(g_d11->CreateQuery(&qd, &g_shDone11[p])) || !g_shDone11[p])) fail = "no event query on Direct3D 11";
    }
    if (fail) {
        if (logs++ < 4) Log("GPU frame sharing: %s - eyes go through system memory", fail);
        ReleaseShared(); g_shTried = true;
        return false;
    }
    g_shOn = true;
    Log("GPU frame sharing on: each eye (%ux%u) goes from the game's GPU memory to SteamVR's without a copy through system memory", g_texW, g_texH);
    return true;
}
// Wait (spinning) for the game's GPU to have done an eye's copy.
static void ShWait(IDirect3DQuery9* q)
{
    if (!q) return;
    double t0 = NowMs();
    for (int i = 0; q->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE; ++i) {
        if (NowMs() - t0 > 250.0) { static int n = 0; if (n++ < 3) Log("GPU frame sharing: an eye's copy took over 250 ms - going on"); break; }
        if (i < 64) YieldProcessor(); else SwitchToThread();
    }
}
// Direct3D 11: the copies out of shared set `par` were issued (VR thread, or the game thread without it) ...
static void ShCopiesDone(int par)
{
    if (par < 0 || par > 1 || !g_shDone11[par]) return;
    g_ctx->End(g_shDone11[par]);
    g_shDoneIssued[par] = true;
}
// ... and has finished, before the game copies into that set again (two frames on: it always has by then). The
// game thread calls this at its first copy of a frame, while the VR thread has nothing of this frame yet. (The flag
// only ever goes on: a query that has finished keeps saying so.)
static void ShWaitCopies(int par)
{
    if (par < 0 || par > 1 || !g_shDoneIssued[par] || !g_shDone11[par]) return;
    double t0 = NowMs();
    for (int i = 0; g_ctx->GetData(g_shDone11[par], nullptr, 0, 0) == S_FALSE; ++i) {
        if (NowMs() - t0 > 250.0) break;
        if (i < 64) YieldProcessor(); else SwitchToThread();
    }
}
// The eye's shared texture -> SteamVR's eye texture (on the GPU), by the VR thread or right here.
static void ShHandOver(int par, int eye, bool viaThread)
{
    if (viaThread) {
        MtItem it = {}; it.kind = MT_COPY; it.eye = eye; it.src = g_shTex11[par][eye]; it.par = par;
        MT_Post(it);
    } else if (g_eyeTex[eye] && g_shTex11[par][eye]) {
        g_ctx->CopyResource(g_eyeTex[eye], g_shTex11[par][eye]);
        ShCopiesDone(par);
    }
}
static void ShFlushPending()
{
    if (g_shPendEye < 0) return;
    int p = g_shPendPar, e = g_shPendEye;
    g_shPendEye = -1;
    if (!g_shOn) return;
    ShWait(g_shQuery[p][e]);
    ShHandOver(p, e, g_shPendThread);
}
// This eye's picture (the back buffer) into its shared texture, on the GPU. True: done (it reaches SteamVR's texture
// with no system-memory copy); false: not possible - use the readback. `defer`: the left eye of a both-eyes frame -
// handed over once the right eye is drawn.
static bool CaptureGPU(IDirect3DDevice9* dev, int eye, bool viaThread, bool defer)
{
    if (!g_devEx || !g_cfg.gpuShare || (g_shTried && !g_shOn)) return false;
    double c0 = NowMs();
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return false;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    bool ok = false;
    if (EnsureResources(dev, d.Width, d.Height) && EnsureShared(dev, d.Format)) {
        int p = (int)(g_frame & 1);
        static int fails = 0;
        static uint64_t waited = ~0ull;
        if (waited != g_frame) { ShWaitCopies(p); waited = g_frame; }   // (Direct3D 11 is done reading this set: once a frame)
        if (SUCCEEDED(dev->StretchRect(bb, nullptr, g_shSurf9[p][eye], nullptr, D3DTEXF_NONE))) {
            fails = 0;
            g_shQuery[p][eye]->Issue(D3DISSUE_END);
            g_shQuery[p][eye]->GetData(nullptr, 0, D3DGETDATA_FLUSH);       // (sends the work to the GPU now)
            ShFlushPending();                                                 // the left eye: its copy ran while this one was drawn
            if (defer && !g_cfg.gpuShareWait) { g_shPendEye = eye; g_shPendPar = p; g_shPendThread = viaThread; }
            else { ShWait(g_shQuery[p][eye]); ShHandOver(p, eye, viaThread); }
            ok = true;
        } else if (++fails >= 3) {          // (the GPU copy itself is refused: give it up on this device)
            fails = 0;
            Log("GPU frame sharing: the graphics card refused the copy of an eye - going back to copying through system memory");
            ShFlushPending();                // (a left eye already copied still goes over)
            MT_Quiesce(); ReleaseShared(); g_shTried = true;
        }
    }
    bb->Release();
    { double ms = NowMs() - c0; g_copyMs += ms; VR_FrameTime(FT_COPY, ms); }
    return ok;
}

// Read one eye back from the game's GPU into that eye's own system-memory copy and hand it to the VR thread.
// (The per-eye copies are made the first time they are needed; if one can't be made, that eye goes the
// single-threaded way.)
static bool CaptureTimed(IDirect3DDevice9* dev, int eye, bool opaque);
static bool CaptureEyeMT(IDirect3DDevice9* dev, int eye)
{
    SysPathLimit();
    if (g_sysLocked[eye]) MT_Sync();                 // (still being read: normally done at the start of the frame)
    if (g_rt && !g_sysE[eye] &&
        FAILED(dev->CreateOffscreenPlainSurface(g_texW, g_texH, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &g_sysE[eye], nullptr))) {
        g_sysE[eye] = nullptr;
        static int logs = 0;
        if (logs++ < 3) Log("Multi-threaded VR output: no memory for eye %d's copy - that eye goes the single-threaded way", eye);
    }
    if (g_rt && !g_sysE[eye]) return CaptureTimed(dev, eye, false);
    double c0 = NowMs();
    bool ok = false;
    IDirect3DSurface9* bb = nullptr;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
        D3DSURFACE_DESC d;
        bb->GetDesc(&d);
        if (EnsureResources(dev, d.Width, d.Height) && !g_sysE[eye])          // (first frame, or just resized)
            dev->CreateOffscreenPlainSurface(g_texW, g_texH, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &g_sysE[eye], nullptr);
        if (g_rt && g_sysE[eye] &&
            SUCCEEDED(dev->StretchRect(bb, nullptr, g_rt, nullptr, D3DTEXF_NONE)) &&
            SUCCEEDED(dev->GetRenderTargetData(g_rt, g_sysE[eye]))) {
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(g_sysE[eye]->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                g_sysLocked[eye] = true;
                MtItem it = {}; it.kind = MT_UPLOAD; it.eye = eye; it.bits = lr.pBits; it.pitch = (UINT)lr.Pitch;
                MT_Post(it);
                ok = true;
            }
        }
        bb->Release();
    }
    { double ms = NowMs() - c0; g_copyMs += ms; VR_FrameTime(FT_COPY, ms); }
    return ok;
}
static bool CaptureDual(IDirect3DDevice9* dev, int eye)
{
    if (CaptureGPU(dev, eye, g_mtFrame, eye == 0)) return true;
    return g_mtFrame ? CaptureEyeMT(dev, eye) : CaptureTimed(dev, eye, false);
}

// ---------------- both eyes every frame ("dual"): the engine draws the frame twice
static bool g_dualActive = false;
bool g_dualActiveExt = false;
static bool g_dualCaptured[2];
static bool g_dualJustSubmitted = false;

bool VR_WantDual()
{
    return g_active && g_cfg.stereoMode == 2 && g_tracking && !VR_InScreenMode() && g_dev;
}
static void HideScreen()
{
    BeatStop();                      // (its own pace: the beat lets go of SteamVR before anything else hands it a frame)
    if (!g_screenShown) return;
    g_ovl->HideOverlay(g_ovlHandle);
    g_screenShown = false;
    g_placeScreen = true;
    Log("Virtual screen off");
}

void VR_DualBegin()
{
    HideScreen();   // leaving a menu / loading screen straight into both-eyes rendering
    if (g_mtPending) MT_Sync();
    g_mtFrame = g_cfg.multiThread && !g_mtFailed && MT_Start();
    g_shPendEye = -1;                // (GPU frame sharing: nothing left over from an unfinished frame)
    g_dualActive = g_dualActiveExt = true; g_dualCaptured[0] = g_dualCaptured[1] = false; g_eye = 0;
    g_viewSeen[0] = g_viewSeen[1] = false; g_viewN[0] = g_viewN[1] = 0;
    g_remapped[0] = g_remapped[1] = false;
    RemapBegin();
}
void VR_DualSetEye(int e) { g_eye = e; Hands_ResetEye(e); if (g_remapOn) { ReapplyProjection(); UpdateC95(); } }
void VR_DualAfterDraw(int e)
{
    // If the engine did not Present inside Draw, the frame is still in the back buffer: grab it now.
    if (!g_dualCaptured[e] && g_dev) { Hands_Draw(g_dev, e, false); NightVision_AtCapture(g_dev); DrawReticle(g_dev, e); g_dualCaptured[e] = CaptureDual(g_dev, e); }
}
void VR_DualEnd()
{
    g_dualActive = g_dualActiveExt = false;
    if (g_viewSeen[0] && g_viewSeen[1] && !g_viewIdentity) {
        // Each camera paired with the nearest camera of the other eye (the eyes can set a different number of
        // views - extra overlay draws), then the largest of those: the skybox camera never moves, the world one does.
        // A camera with none of the other eye's within a metre or so is a picture drawn in one eye's pass only (a texture
        // the game renders now and then - a shadow, a monitor): counted apart, not as the eyes' separation.
        float best = 0, odd = 0;
        for (int k = 0; k < g_viewN[0]; ++k) {
            float nearest = 1e30f;
            for (int j = 0; j < g_viewN[1]; ++j) {
                float dx = g_viewCam[1][j][0] - g_viewCam[0][k][0], dy = g_viewCam[1][j][1] - g_viewCam[0][k][1], dz = g_viewCam[1][j][2] - g_viewCam[0][k][2];
                float sep = sqrtf(dx * dx + dy * dy + dz * dz);
                if (sep < nearest) nearest = sep;
            }
            if (nearest >= 1e29f) continue;
            if (nearest > 100.0f) { if (nearest > odd) odd = nearest; }
            else if (nearest > best) best = nearest;
        }
        g_sepSum += best; ++g_sepN;
        if (odd > 0.0f) { ++g_sepOdd; if (odd > g_sepOddFar) g_sepOddFar = odd; }
    }
    ++g_dualFramesInWindow;
    HideScreen();
    ShFlushPending();                // GPU frame sharing: a left eye still waiting (the right one wasn't captured)
    bool havePose = g_tracking && g_poseValid && g_poseFrame == g_frame;
    if (g_mtFrame) {                // the VR thread hands both eyes over and waits for SteamVR; the game goes on
        MtItem it = {};
        it.kind = g_dualCaptured[0] && g_dualCaptured[1] ? MT_SUBMIT : MT_BLACK;
        it.par = (int)(g_frame & 1);
        it.havePose = havePose; it.pose = g_framePose;
        for (int e = 0; e < 2; ++e) { it.remapped[e] = g_remapped[e]; it.bounds[e] = g_bounds[e]; }
        MT_Post(it);
        ++g_mtFrames;
    } else if (g_dualCaptured[0] && g_dualCaptured[1]) {
        g_ctx->Flush();
        SubmitEye(0, g_eyeTex[0], havePose, g_framePose);
        SubmitEye(1, g_eyeTex[1], havePose, g_framePose);
        WaitPoses();
    } else {
        SubmitBlack();          // nothing to show (window minimised / device lost): keep SteamVR paced
        WaitPoses();
    }
    g_dualJustSubmitted = true;
    RemapEnd();
    g_eye = 0;
    ++g_frame;
    g_projSeenThisFrame = false;
    Stats(false);
}

// ---------------- true sniper scope: the engine draws the frame once more, from the scope, before the eyes
// The FOVAngle for it: wide enough that the shorter side of the image covers +-tanR (the square the scope keeps).
float VR_ScopeBegin(float tanR)
{
    if (!g_dualActive || !g_dev || g_gameT <= 0.0f || g_gameTv <= 0.0f || !(tanR > 0.0005f && tanR < 0.8f)) return 0.0f;
    float a = g_gameTv / g_gameT;                       // the game's vertical : horizontal
    float T = a >= 1.0f ? tanR : tanR / a;
    g_scopeT = T; g_scopeTv = T * a; g_scopeTanR = tanR;
    g_scopePass = true; g_scopeCamSet = false; g_scopeProjSeen = false;
    g_scopeSavedRemap = g_remapOn;
    g_remapOn = false;
    ReapplyProjection();                                // the device back to the game's own matrix (what its cache holds)
    UpdateC95();                                        // shaders: the plain projection
    return 2.0f * atanf(T) * 180.0f / kPi;
}
void VR_ScopeEnd(bool drawn)
{
    g_scopePass = false;
    g_remapOn = g_scopeSavedRemap;                      // (VR_DualSetEye puts eye 0's matrices back next)
    static int logs = 0;
    if (!drawn || !g_scopeCamSet || !g_scopeProjSeen || !g_dev) {
        if (logs < 4) { ++logs; Log("Scope: view not drawn this frame (%s)", !drawn ? "no view FOV" : !g_scopeCamSet ? "no scope camera" :
                                    !g_scopeProjSeen ? "no projection seen" : "no device"); }
        return;
    }
    // the frustum the engine really used (if it adjusted the FOV, the cut-out still covers +-tanR exactly)
    float T = 1.0f / g_scopeM11, Tv = 1.0f / g_scopeM22;
    {
        static int warned = 0;
        if (fabsf(T - g_scopeT) > 0.03f * g_scopeT && warned < 3) {
            ++warned;
            Log("Scope: the engine drew the scope's view %.2f deg wide, not the %.2f asked for", 2.0f * atanf(T) * 180.0f / kPi, 2.0f * atanf(g_scopeT) * 180.0f / kPi);
        }
    }
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    D3DSURFACE_DESC d; bb->GetDesc(&d);
    // resolve the whole frame (multisampling) first, then cut the scope's square out of it
    if (EnsureResources(g_dev, d.Width, d.Height) && SUCCEEDED(g_dev->StretchRect(bb, nullptr, g_rt, nullptr, D3DTEXF_NONE))) {
        float cw = (float)d.Width * (g_scopeTanR / T), ch = (float)d.Height * (g_scopeTanR / Tv);
        RECT r;
        r.left = (LONG)floorf(((float)d.Width - cw) * 0.5f + 0.5f);  r.right  = (LONG)d.Width - r.left;
        r.top  = (LONG)floorf(((float)d.Height - ch) * 0.5f + 0.5f); r.bottom = (LONG)d.Height - r.top;
        if (r.left < 0) r.left = 0; if (r.top < 0) r.top = 0;
        if (r.right > (LONG)d.Width) r.right = d.Width; if (r.bottom > (LONG)d.Height) r.bottom = d.Height;
        if (r.right - r.left >= 16 && r.bottom - r.top >= 16) {
            bool ok = Scope_Compose(g_dev, g_rt, r, g_scopeF, g_scopeR, g_scopeU);
            if (logs < 4 && ok) { ++logs; Log("Scope: view drawn (%.2f deg across, %ldx%ld of the %ux%u frame)",
                                               2.0f * atanf(g_scopeTanR) * 180.0f / kPi, r.right - r.left, r.bottom - r.top, d.Width, d.Height); }
        }
    }
    bb->Release();
}

// Once, for the log: the alpha the GPU copy left in the screen's texture (a pixel from the middle). SteamVR is told
// to ignore it; this only shows what the graphics card's copy did with the game's unused byte. -1: not checked.
static int ScreenAlphaProbe()
{
    if (!g_d11 || !g_ctx || !g_eyeTex[0] || g_texW < 2 || g_texH < 2) return -1;
    D3D11_TEXTURE2D_DESC sd = {};
    g_eyeTex[0]->GetDesc(&sd);
    sd.Width = sd.Height = 1; sd.MipLevels = sd.ArraySize = 1; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_d11->CreateTexture2D(&sd, nullptr, &st)) || !st) return -1;
    D3D11_BOX b = { g_texW / 2, g_texH / 2, 0, g_texW / 2 + 1, g_texH / 2 + 1, 1 };
    g_ctx->CopySubresourceRegion(st, 0, 0, 0, 0, g_eyeTex[0], 0, &b);
    int a = -1;
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m)) && m.pData) { a = ((const uint8_t*)m.pData)[3]; g_ctx->Unmap(st, 0); }
    st->Release();
    return a;
}

// Returns true if the real Present should run.
static bool OnPresent(IDirect3DDevice9* dev);
bool VR_OnPresent(IDirect3DDevice9* dev)
{
    double t0 = NowMs();
    g_inVrPresent = true;
    bool r = OnPresent(dev);
    g_inVrPresent = false;
    VR_FrameTime(FT_VR, NowMs() - t0);           // (the hitch log)
    return r;
}
static bool OnPresent(IDirect3DDevice9* dev)
{
    if (!g_active) return true;
    if (g_scopePass) return false;                     // drawing the scope's view: nothing to show or capture yet
    HandleKeys();

    if (g_dualActive) {
        // Present inside Draw. If this eye has already been rendered (its camera was set), the back
        // buffer holds this eye: capture it now. If nothing was rendered yet, the engine presents at
        // the START of its draw - the back buffer still holds the OTHER eye's image from the previous
        // pass. Capturing that as this eye swapped the eyes (inside-out depth, doubled hands); in that
        // case the eye is captured after its draw instead (VR_DualAfterDraw).
        static int logged = 0;
        if (g_viewN[g_eye] == 0) {
            if (logged < 1) { ++logged; Log("Engine presents before drawing each eye - capturing after the draw instead"); }
            g_projSeenThisFrame = false;
            return g_eye == 1;
        }
        Hands_Draw(dev, g_eye, false);
        NightVision_AtCapture(dev);
        DrawReticle(dev, g_eye);
        g_dualCaptured[g_eye] = CaptureDual(dev, g_eye);
        g_projSeenThisFrame = false;
        return g_eye == 1;
    }
    if (g_dualJustSubmitted) {            // Present after Draw for a frame we already sent
        g_dualJustSubmitted = false;
        return true;
    }
    if (g_shPendEye >= 0) ShFlushPending();   // (GPU frame sharing: a left eye of an unfinished both-eyes frame - handed
                                              // over now, so the VR thread is done with it before the copies below)
    if (g_mtPending) MT_Sync();           // the single-threaded ways below use SteamVR and the copies themselves

    bool screen = VR_InScreenMode() && g_ovlHandle != vr::k_ulOverlayHandleInvalid;

    if (screen) {
        // ---- flat virtual screen: whole game image on a floating panel
        if (!g_screenShown || g_placeScreen) { PlaceScreen(); g_placeScreen = false; }
        if (!g_screenShown) { g_ovl->ShowOverlay(g_ovlHandle); g_screenShown = true; Log("Virtual screen on"); }
        // The frame onto the screen: on the GPU when it can be (GPU frame sharing) - read back through system memory it
        // took 3-7 ms a frame.
        bool gpu = g_ovlNoAlpha && CaptureGPU(dev, 0, false, false);
        {
            static int logged = 0;               // (once each way, and when it changes)
            static int last = -1;
            if ((int)gpu != last && logged < 6) {
                ++logged; last = (int)gpu;
                if (gpu) {
                    int a = ScreenAlphaProbe();
                    if (a < 0) Log("Virtual screen: each frame copied on the GPU (GPU frame sharing)");
                    else Log("Virtual screen: each frame copied on the GPU (GPU frame sharing; the copy's alpha is %d%s)", a,
                             a == 255 ? "" : " - SteamVR ignores it");
                } else Log("Virtual screen: each frame copied through system memory%s", !g_ovlNoAlpha ? " (SteamVR can't ignore its alpha)" :
                           !g_devEx || !g_cfg.gpuShare ? " (GPU frame sharing off)" : " (GPU frame sharing not possible here)");
            }
        }
        g_screenGpu = gpu;
        bool got = gpu || CaptureTimed(dev, 0, !g_ovlNoAlpha);         // (the alpha byte is only fixed when SteamVR uses it)
        // RCVR's own pace (ScreenPace=1): SteamVR gets its frames from the beat thread, and this one waits for its slot
        // and goes onto the screen right at it - one every headset refresh, evenly.
        bool paced = g_cfg.screenPace && BeatStart();
        if (!paced) BeatStop();                  // (switched off in the menu: SteamVR paces the screen, as before)
        double t0 = NowMs();
        if (paced) PaceScreen();
        double t1 = NowMs();
        if (paced) { VR_FrameTime(FT_PACE, t1 - t0); g_beatPaceMs += t1 - t0; ++g_beatFrames; }
        if (got) {
            g_ctx->Flush();
            vr::Texture_t t = { g_eyeTex[0], vr::TextureType_DirectX, vr::ColorSpace_Gamma };
            g_ovl->SetOverlayTexture(g_ovlHandle, &t);
        }
        if (paced) SetEvent(g_beatTick);         // (SteamVR's frame for this one)
        double t2 = NowMs();
        VR_FrameTime(FT_OVERLAY, t2 - t1);
        if (paced) {                             // the head and controllers as of SteamVR's last frame (the beat's wait)
            g_comp->GetLastPoses(g_allPoses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
            g_renderPose = g_allPoses[vr::k_unTrackedDeviceIndex_Hmd];
            g_renderPoseMs = NowMs();
            g_renderPoseFresh = true;
            SampleCompositorStats(true);
            ++g_statSubmits;
            VR_FrameTime(FT_SUBMIT, NowMs() - t2);
        } else {
            SubmitBlack();
            VR_FrameTime(FT_SUBMIT, NowMs() - t2);
            WaitPoses();
        }
        Stats(true);
        RemapEnd(); g_remapped[0] = g_remapped[1] = false;
        g_eye = 0;
        ++g_frame;
        g_projSeenThisFrame = false;
        return true;
    }
    HideScreen();

    // ---- mono, or alternating eyes (also the fallback if dual rendering is unavailable)
    // (gloves for this frame were possibly drawn already by the weapon hook)
    bool alternate = g_cfg.stereoMode != 0;
    bool havePose = g_tracking && g_poseValid && g_poseFrame == g_frame;
    static vr::HmdMatrix34_t eyePose[2];
    static bool eyeHasPose[2];

    int eye = alternate ? g_eye : 0;
    Hands_Draw(dev, eye, false);
    NightVision_AtCapture(dev);          // (night vision and the game's screen colour, if the helmet didn't draw them)
    DrawReticle(dev, eye);
    if (CaptureGPU(dev, eye, false, false) || CaptureTimed(dev, eye, false)) {
        eyePose[eye] = g_framePose;
        eyeHasPose[eye] = havePose;
    }

    if (g_eyeTex[0] && g_eyeTex[1]) {
        if (!alternate) {
            g_ctx->Flush();
            SubmitEye(0, g_eyeTex[0], havePose, g_framePose);
            SubmitEye(1, g_eyeTex[0], havePose, g_framePose);
            WaitPoses();
        } else if (g_eye == 1) {
            g_ctx->Flush();
            SubmitEye(0, g_eyeTex[0], eyeHasPose[0], eyePose[0]);
            SubmitEye(1, g_eyeTex[1], eyeHasPose[1], eyePose[1]);
            WaitPoses();
        }
    }

    if (alternate) { g_eye ^= 1; g_remapped[g_eye] = false; RemapBegin(); }
    else { RemapEnd(); g_remapped[0] = g_remapped[1] = false; }
    ++g_frame;
    g_projSeenThisFrame = false;
    Hands_ResetEye(0); Hands_ResetEye(1);
    Stats(false);
    return true;
}

void VR_OnDeviceReset()
{
    Scope_OnDeviceReset();
    NightVision_OnDeviceReset();
    ReleaseD3D9Surfaces();
    g_texW = g_texH = 0;   // force recreation (and new bounds) at the new size
}
