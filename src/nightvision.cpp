// RCVR - the helmet's low-light vision ("night vision"), drawn the way the game draws it.
//
// Republic Commando's low-light mode (the headlamp key's other mode: the vision mode VisionNight) is one of its frame
// effects: the world is drawn into a texture and put back on the screen through a pixel shader (FrameFX.VisionShaders.
// VisionShaderNight). That shader takes the blurred picture, makes it black and white as |colour|^2 (a dp3 of the
// colour with itself - the mid-tones come up, the darks sink), multiplies it by the visor's window (the alpha of
// HUDTextures.Helmet.HUD_GlassNight: a wide window with rounded corners, its long sides bowed, and a notch pointing in
// at the middle of each side), adds the visor's faint blue (that texture's colour, 0,0,10) and film grain (FilmGrain,
// 0.12 strong), and the helmet and its HUD are drawn over it in colour.
// In VR the game's frame effects don't reach the headset - the low-light mode only changed the fog and lit the headlamp.
// So RCVR draws it: just before the game draws the helmet, each eye's picture is copied and put back through the same
// sums (ps_2_0, assembled with the D3DX that d3d8to9 already loads). Its grain and window are made here, not taken from
// the game's files. The window is laid out like the helmet HUD (HudFov - VisorFov on the game's 3D visor, v160 - and
// HudUp: vr.cpp VR_HudEyeMap), so it frames the HUD as the game's does. The game's own frame-effect passes are left out while it's on (they'd only draw over the
// picture); if the game's frame effects do turn out to work (its view drawn off-screen), they're left to it instead.
#include "common.h"
#include "d3dx9.hpp"
#include <math.h>
#include <string.h>

extern bool g_rcvrOwnDraw;
int  UE2_PropOffsetIn(const char* cls, const char* name);

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static IDirect3DDevice9*      g_dev = nullptr;
static IDirect3DTexture9*     g_copy = nullptr;          // the eye's picture, copied (render target, back buffer size)
static IDirect3DSurface9*     g_copySurf = nullptr;
static UINT                   g_copyW = 0, g_copyH = 0;
static D3DFORMAT              g_copyFmt = D3DFMT_UNKNOWN;
static IDirect3DTexture9*     g_grain = nullptr;         // film grain, 128 x 128
static IDirect3DTexture9*     g_mask = nullptr;          // the visor's window (alpha), 512 x 512
static IDirect3DPixelShader9* g_ps = nullptr;
static bool  g_psFailed = false, g_artFailed = false, g_copyFailed = false;

// what the game says (from the helmet each frame)
static void*    g_lastVM = nullptr;                      // the vision mode last looked at
static unsigned g_lastVMGen = 0;
static bool     g_vmNight = false;                       // ...is the low-light one
static double   g_noteT = -10.0;                         // when the helmet last told us
// what's drawn
static float    g_level = 0.0f;                          // 0..1: fades in and out
static double   g_levelT = 0.0;
static bool     g_eyeDone = false;                       // drawn into this eye's picture already
static bool     g_wtOff = false;                         // this eye: UFrameFX::SetWorkingTarget really went off-screen
static bool     g_ffxOff = false;                        // this eye: the game's frame effects drew the world off-screen
static bool     g_tintDone = false;                      // this eye: the game's screen colour drawn (or none to draw)
static bool     g_ffxSeenOff = false;                    // ...in some eye lately (they work: night vision is theirs)
// for the log (v155: "the guns and the body doubled slightly" in low-light vision): this eye's overlay draws (your gun,
// the body - ue2.cpp's DrawActor), how many came before the low-light pass, and whether the helmet came
static int      g_ovl = 0, g_ovlAtNV = -1, g_nvLogs = 0;
static bool     g_helmetEye = false;
static int      g_ffxOffAge = 1000;                      // eyes since that was last seen
static uint32_t g_grainSeed = 0x2545F491u;

static void StartArt();
static double Now() { static LARGE_INTEGER f = {}; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }

void NightVision_OnDeviceReset()
{
    SafeRelease(g_copySurf); SafeRelease(g_copy); g_copyW = g_copyH = 0; g_copyFailed = false;
}
static void ReleaseAll()
{
    NightVision_OnDeviceReset();
    SafeRelease(g_grain); SafeRelease(g_mask); SafeRelease(g_ps);
    g_psFailed = g_artFailed = false;
}

// ---- which vision mode the game is in: Helmet.FrameFX.VisionMode, its VisionShader (VisionShaderNight, or the
// unused VisionShaderNightBias variant)
static int PropOff(int& cache, const char* cls, const char* name)
{
    if (cache == -2) { int o = UE2_PropOffsetIn(cls, name); cache = (o >= 0x28 && o < 0x1000) ? o : -1; }
    return cache;
}
void NightVision_NoteHelmet(void* helmet)
{
    static int offFFX = -2, offVM = -2, offVS = -2;
    if (!helmet || !g_cfg.nightVision) return;
    StartArt();                                              // (in the background, ready before it's wanted)
    if (PropOff(offFFX, "Helmet", "FrameFX") < 0 || PropOff(offVM, "FrameFX", "VisionMode") < 0) return;
    void* ffx = *(void**)((uint8_t*)helmet + offFFX);
    if (!ffx || !UE2_IsLive(ffx)) { g_vmNight = false; g_lastVM = nullptr; g_noteT = Now(); return; }
    void* vm = *(void**)((uint8_t*)ffx + offVM);
    unsigned gen = UE2_ObjectsGen();
    if (vm != g_lastVM || gen != g_lastVMGen) {
        g_lastVM = vm; g_lastVMGen = gen;
        bool night = false;
        const char* vmName = vm && UE2_IsLive(vm) ? UE2_ObjName(vm) : nullptr;
        const char* vsName = nullptr;
        if (vmName) {
            if (PropOff(offVS, "VisionMode", "VisionShader") >= 0) {
                void* vs = *(void**)((uint8_t*)vm + offVS);
                if (vs && UE2_IsLive(vs)) vsName = UE2_ObjName(vs);
            }
            night = (vsName && _strnicmp(vsName, "VisionShaderNight", 17) == 0) || _strnicmp(vmName, "VisionNight", 11) == 0;
        }
        static int logs = 0;
        if (night != g_vmNight && logs++ < 20)
            Log("Night vision: %s (the game's vision mode %s%s%s)", night ? "on - drawn by RCVR" : "off", vmName ? vmName : "none",
                vsName ? ", shader " : "", vsName ? vsName : "");
        g_vmNight = night;
    }
    g_noteT = Now();
}

// ---- once per eye: the fade, and the eye's flags
void NightVision_EyeBegin()
{
    double now = Now();
    float dt = g_levelT > 0.0 ? (float)(now - g_levelT) : 0.0f;
    if (dt > 0.25f) dt = 0.25f;
    g_levelT = now;
    bool want = g_cfg.nightVision && g_vmNight && now - g_noteT < 1.0;   // (no word from the helmet for a second: off)
    if (want) { g_level += dt / 0.25f; if (g_level > 1.0f) g_level = 1.0f; }      // in over a quarter of a second
    else      { g_level -= dt / 0.20f; if (g_level < 0.0f) g_level = 0.0f; }      // out over a fifth (the game's FadeOutTime)
    g_eyeDone = false;
    g_tintDone = false;
    g_wtOff = g_ffxOff = false;
    g_ovl = 0; g_ovlAtNV = -1; g_helmetEye = false;
    static int sessions = 0;                                                      // (each time it's turned on - the first
    if (!(g_cfg.nightVision && g_vmNight) && g_nvLogs != 99) {                    //  four times - a few)
        if (g_nvLogs) ++sessions;
        g_nvLogs = sessions < 4 ? 0 : 99;
    }
    if (g_ffxOffAge < 1000) ++g_ffxOffAge;
    if (g_ffxOffAge > 240) g_ffxSeenOff = false;                                  // (not for a couple of seconds: gone)
    static uint64_t grainFrame = ~0ull;                                           // the grain moves on each frame - the same
    if (VR_FrameIndex() != grainFrame) {                                          // in both eyes, so it sits steadily in view
        grainFrame = VR_FrameIndex();
        g_grainSeed ^= g_grainSeed << 13; g_grainSeed ^= g_grainSeed >> 17; g_grainSeed ^= g_grainSeed << 5;
    }
}

// UFrameFX::SetWorkingTarget just ran - for the world (frame effects on) or, with the game's Visor option, for the HUD
// (drawn into that texture and shown on the 3D visor): did it really send the drawing into its texture?
void NightVision_WorkingTarget(bool offscreen) { g_wtOff = offscreen; }
// UFrameFX::AccumulateWorkingTarget is coming: the game's frame effects are putting the WORLD back on the screen now
// (that only follows the world's pass). If the world went into their texture, they work: night vision is theirs.
void NightVision_FrameFxWorld()
{
    static int logOn = 0, logOff = 0;
    if (g_wtOff) {
        g_ffxOff = true; g_ffxSeenOff = true; g_ffxOffAge = 0;
        if (logOn++ == 0) Log("Frame effects: the game draws its view off-screen and puts it back itself - its own vision modes are left to it");
    } else if (logOff++ == 0) Log("Frame effects: on, but the world went straight to the screen (anti-aliasing) - night vision is drawn by RCVR");
}
static bool Active() { return g_cfg.nightVision && g_level > 0.0f && VR_Ready() && !g_ffxSeenOff; }
bool NightVision_Wanted() { return g_cfg.nightVision && g_vmNight && Now() - g_noteT < 1.0; }
bool NightVision_FrameFxWork() { return g_ffxSeenOff; }   // the game's frame effects draw its view off-screen (seen lately)
// The game's own frame-effect passes (UFrameFX::AccumulateWorkingTarget, MipWorkingTarget, DrawAccumulator): left out
// while RCVR's night vision is drawn - with nothing drawn off-screen they'd only draw their empty textures over the view.
bool NightVision_SkipFrameFx()
{
    if (!Active() || g_ffxOff) return false;
    static int logs = 0;
    if (logs++ == 0) Log("Night vision: the game's own frame-effect passes left out while it's on");
    return true;
}

// ---- the art
static uint32_t Rnd(uint32_t& s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
// Film grain like the game's (FilmGrain: grey, mean 0.47, sd 0.14, neighbouring pixels alike), tiling.
static void MakeGrain(uint8_t* g, int N)
{
    float* f = new float[N * N];
    uint32_t s = 0x9E3779B9u;
    for (int i = 0; i < N * N; ++i) {                    // (four uniforms: near enough a bell curve)
        float a = 0.0f; for (int k = 0; k < 4; ++k) a += (Rnd(s) & 0xFFFF) / 65535.0f;
        f[i] = a - 2.0f;                                 // mean 0, sd 0.58
    }
    float* b = new float[N * N];
    double sum = 0.0, sum2 = 0.0;
    for (int y = 0; y < N; ++y) for (int x = 0; x < N; ++x) {   // a little softer, as the game's is
        auto at = [&](int xx, int yy) { return f[((yy + N) % N) * N + (xx + N) % N]; };
        float v = 0.5f * at(x, y) + 0.125f * (at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1));
        b[y * N + x] = v; sum += v; sum2 += v * v;
    }
    double mean = sum / (N * N), sd = sqrt(sum2 / (N * N) - mean * mean);
    for (int i = 0; i < N * N; ++i) {
        float v = 0.5f + (float)((b[i] - mean) / (sd > 1e-6 ? sd : 1.0)) * 0.14f;
        g[i] = (uint8_t)(v < 0.0f ? 0 : v > 1.0f ? 255 : (int)(v * 255.0f + 0.5f));
    }
    delete[] b; delete[] f;
}
// The visor's window (measured from HUD_GlassNight's alpha, 512 x 512, drawn over the whole screen): its sides bow out
// (x = 47 + 0.001 (y - 256)^2 from the left), its top and bottom sag in (y = 109 - 0.00029 (x - 256)^2 from the top),
// rounded corners, a crisp edge with a soft glow outside it, and a black arrow at the middle of each side pointing in
// (from just outside the edge: 35 texels long and 22 wide at the sides, 44 long and 19 wide top and bottom).
static float EdgeDist(float x, float y)                  // > 0 inside the window (texels, about), < 0 outside
{
    float dl = x - (47.0f + 0.0010f * (y - 256.0f) * (y - 256.0f));
    float dr = (465.0f - 0.0010f * (y - 256.0f) * (y - 256.0f)) - x;
    float dt = y - (109.0f - 0.00029f * (x - 256.0f) * (x - 256.0f));
    float db = (402.0f + 0.00029f * (x - 256.0f) * (x - 256.0f)) - y;
    float dx = dl < dr ? dl : dr, dy = dt < db ? dt : db;
    const float r = 22.0f;                                   // the corners' rounding
    if (dx < r && dy < r && dx > -40.0f && dy > -40.0f) { float ax = r - dx, ay = r - dy; return r - sqrtf(ax * ax + ay * ay); }
    return dx < dy ? dx : dy;
}
static bool InArrow(float x, float y)
{
    static const float kArrow[4][5] = {                      // base centre, tip, half-width at the base
        { 36.0f, 256.0f, 71.0f, 256.0f, 11.0f }, { 476.0f, 256.0f, 441.0f, 256.0f, 11.0f },
        { 256.0f, 96.0f, 256.0f, 140.0f, 9.5f }, { 256.0f, 415.0f, 256.0f, 376.0f, 9.5f } };
    for (const auto& a : kArrow) {
        float vx = a[2] - a[0], vy = a[3] - a[1], L = sqrtf(vx * vx + vy * vy), ux = vx / L, uy = vy / L;
        float px = x - a[0], py = y - a[1];
        float t = (px * ux + py * uy) / L;
        if (t < 0.0f || t > 1.0f) continue;
        if (fabsf(-px * uy + py * ux) < a[4] * (1.0f - t)) return true;
    }
    return false;
}
static void MakeWindow(uint32_t* px, int N)
{
    const int ss = 3;
    for (int y = 0; y < N; ++y) for (int x = 0; x < N; ++x) {
        float acc = 0.0f;
        for (int j = 0; j < ss; ++j) for (int i = 0; i < ss; ++i) {
            float tx = (x + (i + 0.5f) / ss) * 512.0f / N, ty = (y + (j + 0.5f) / ss) * 512.0f / N;
            if (InArrow(tx, ty)) continue;
            float d = EdgeDist(tx, ty);
            acc += d >= 0.0f ? 1.0f : 0.75f * expf(d / 7.0f);                         // (the glow just outside)
        }
        uint32_t A = (uint32_t)(acc / (ss * ss) * 255.0f + 0.5f);
        if (x == 0 || y == 0 || x == N - 1 || y == N - 1) A = 0;                       // (clamped beyond: dark)
        px[y * N + x] = (A << 24) | 0x00FFFFFFu;
    }
}
static IDirect3DTexture9* MakeTex(IDirect3DDevice9* dev, int W, int H, const uint32_t* px, const char* what)
{
    IDirect3DTexture9* t = nullptr;
    if (FAILED(RCVR_MakeTexture(dev, W, H, 1, D3DFMT_A8R8G8B8, &t)) || !t) { Log("Night vision: could not create its %s texture", what); return nullptr; }
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(t->LockRect(0, &lr, nullptr, 0))) {
        for (int y = 0; y < H; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, px + y * W, W * 4);
        t->UnlockRect(0);
    }
    RCVR_TextureFilled(dev, &t);
    return t;
}

// The pixel shader: VisionShaderNight's sums, the blur done here with four taps.
//   c0 = (brightness, -, -, fade)   c1 = grain strength (rgb)   c2 = the visor's blue (rgb)   c3 = (window on, window off)
static const char kPS[] =
    "ps_2_0\n"
    "def c7, 0.25, -0.5, 1.0, 0.0\n"
    "dcl t0.xy\n"
    "dcl t1.xy\n"
    "dcl t2.xy\n"
    "dcl t3.xy\n"
    "dcl t4.xy\n"
    "dcl t5.xy\n"
    "dcl_2d s0\n"
    "dcl_2d s1\n"
    "dcl_2d s2\n"
    "texld r0, t0, s0\n"              // the picture, four taps round each pixel (softened, as the game's comes blurred)
    "texld r1, t1, s0\n"
    "texld r2, t2, s0\n"
    "texld r3, t3, s0\n"
    "texld r4, t4, s1\n"              // grain
    "texld r5, t5, s2\n"              // the visor's window (alpha)
    "add r0, r0, r1\n"
    "add r0, r0, r2\n"
    "add r0, r0, r3\n"
    "mul r0, r0, c7.x\n"
    "dp3_sat r1.x, r0, r0\n"          // black and white: |colour|^2
    "mul r1.x, r1.x, c0.x\n"
    "mov r7, c3\n"
    "mad r5.x, r5.w, r7.x, r7.y\n"    // inside the window (or everywhere, the window off)
    "mul r1.x, r1.x, r5.x\n"
    "add r4.x, r4.x, c7.y\n"          // grain about zero
    "mad r6.xyz, r4.x, c1, r1.x\n"
    "add r6.xyz, r6, c2\n"            // the visor's blue
    "mov r6.w, c0.w\n"                // fading in / out
    "mov oC0, r6\n";

// The same shader as tokens (assembled offline), should D3DX not be there or not take the text.
static const DWORD kPSCode[] = {
    0xFFFF0200, 0x05000051, 0xA00F0007, 0x3E800000, 0xBF000000, 0x3F800000, 0x00000000, 0x0200001F, 0x80000000, 0xB0030000,
    0x0200001F, 0x80000000, 0xB0030001, 0x0200001F, 0x80000000, 0xB0030002, 0x0200001F, 0x80000000, 0xB0030003, 0x0200001F,
    0x80000000, 0xB0030004, 0x0200001F, 0x80000000, 0xB0030005, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000,
    0xA00F0801, 0x0200001F, 0x90000000, 0xA00F0802, 0x03000042, 0x800F0000, 0xB0E40000, 0xA0E40800, 0x03000042, 0x800F0001,
    0xB0E40001, 0xA0E40800, 0x03000042, 0x800F0002, 0xB0E40002, 0xA0E40800, 0x03000042, 0x800F0003, 0xB0E40003, 0xA0E40800,
    0x03000042, 0x800F0004, 0xB0E40004, 0xA0E40801, 0x03000042, 0x800F0005, 0xB0E40005, 0xA0E40802, 0x03000002, 0x800F0000,
    0x80E40000, 0x80E40001, 0x03000002, 0x800F0000, 0x80E40000, 0x80E40002, 0x03000002, 0x800F0000, 0x80E40000, 0x80E40003,
    0x03000005, 0x800F0000, 0x80E40000, 0xA0000007, 0x03000008, 0x80110001, 0x80E40000, 0x80E40000, 0x03000005, 0x80010001,
    0x80000001, 0xA0000000, 0x02000001, 0x800F0007, 0xA0E40003, 0x04000004, 0x80010005, 0x80FF0005, 0x80000007, 0x80550007,
    0x03000005, 0x80010001, 0x80000001, 0x80000005, 0x03000002, 0x80010004, 0x80000004, 0xA0550007, 0x04000004, 0x80070006,
    0x80000004, 0xA0E40001, 0x80000001, 0x03000002, 0x80070006, 0x80E40006, 0xA0E40002, 0x02000001, 0x80080006, 0xA0FF0000,
    0x02000001, 0x800F0800, 0x80E40006, 0x0000FFFF,
};
static bool EnsureShader(IDirect3DDevice9* dev)
{
    if (g_ps) return true;
    if (g_psFailed) return false;
    g_psFailed = true;
    HRESULT hr = E_FAIL;
    if (D3DXAssembleShader) {
        ID3DXBuffer* code = nullptr; ID3DXBuffer* err = nullptr;
        hr = D3DXAssembleShader(kPS, (UINT)(sizeof(kPS) - 1), nullptr, nullptr, 0, &code, &err);
        if (SUCCEEDED(hr) && code) {
            hr = dev->CreatePixelShader((const DWORD*)code->GetBufferPointer(), &g_ps);
            if (FAILED(hr)) { g_ps = nullptr; Log("Night vision: the graphics card refused its assembled shader (0x%08lX)", hr); }
        } else Log("Night vision: its shader didn't assemble (0x%08lX): %s", hr, err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        if (code) code->Release();
    }
    if (!g_ps) {                                             // (no D3DX, or it didn't take the text: the offline tokens)
        hr = dev->CreatePixelShader(kPSCode, &g_ps);
        if (FAILED(hr) || !g_ps) { g_ps = nullptr; Log("Night vision: no shader (0x%08lX) - it can't be drawn", hr); return false; }
        Log("Night vision: shader ready (built in)");
    } else Log("Night vision: shader ready");
    g_psFailed = false;
    return true;
}
// The grain and the window's pixels are worked out on a thread of their own the first time the helmet is seen (the
// window takes a while: 512 x 512, each pixel from 9 samples), so turning night vision on never stalls a frame.
static const int kGrainN = 128, kMaskN = 512;
static volatile LONG g_artState = 0;                     // 0 not started, 1 being made, 2 ready
static uint32_t*     g_grainPx = nullptr;                // (kept: the textures are made again after a device change)
static uint32_t*     g_maskPx = nullptr;
static DWORD WINAPI ArtThread(LPVOID)
{
    uint8_t* g = new uint8_t[kGrainN * kGrainN];
    uint32_t* gp = new uint32_t[kGrainN * kGrainN];
    MakeGrain(g, kGrainN);
    for (int i = 0; i < kGrainN * kGrainN; ++i) gp[i] = 0xFF000000u | ((uint32_t)g[i] << 16) | ((uint32_t)g[i] << 8) | g[i];
    delete[] g;
    uint32_t* mp = new uint32_t[kMaskN * kMaskN];
    MakeWindow(mp, kMaskN);
    g_grainPx = gp; g_maskPx = mp;
    MemoryBarrier();
    InterlockedExchange(&g_artState, 2);
    return 0;
}
static void StartArt()
{
    if (InterlockedCompareExchange(&g_artState, 1, 0) != 0) return;
    HANDLE h = CreateThread(nullptr, 0, ArtThread, nullptr, 0, nullptr);
    if (h) CloseHandle(h); else ArtThread(nullptr);       // (no thread: made here, once)
}
static bool EnsureArt(IDirect3DDevice9* dev)
{
    if (g_grain && g_mask) return true;
    if (g_artFailed) return false;
    if (g_artState != 2) { StartArt(); return false; }      // (not ready yet: a frame or two)
    MemoryBarrier();
    if (!g_grain) g_grain = MakeTex(dev, kGrainN, kGrainN, g_grainPx, "grain");
    if (!g_mask) g_mask = MakeTex(dev, kMaskN, kMaskN, g_maskPx, "visor window");
    if (!g_grain || !g_mask) { g_artFailed = true; return false; }
    return true;
}
static bool EnsureCopy(IDirect3DDevice9* dev, const D3DSURFACE_DESC& bd)
{
    if (g_copy && g_copyW == bd.Width && g_copyH == bd.Height && g_copyFmt == bd.Format) return true;
    SafeRelease(g_copySurf); SafeRelease(g_copy);
    if (g_copyFailed) return false;
    HRESULT hr = dev->CreateTexture(bd.Width, bd.Height, 1, D3DUSAGE_RENDERTARGET, bd.Format, D3DPOOL_DEFAULT, &g_copy, nullptr);
    if (FAILED(hr) || !g_copy || FAILED(g_copy->GetSurfaceLevel(0, &g_copySurf))) {
        SafeRelease(g_copy); g_copyFailed = true;
        Log("Night vision: could not make its %ux%u copy of the picture (0x%08lX)", bd.Width, bd.Height, hr);
        return false;
    }
    g_copyW = bd.Width; g_copyH = bd.Height; g_copyFmt = bd.Format;
    return true;
}

struct NV { float x, y, z, rhw; float t[6][2]; };
static const DWORD kFvfNV = D3DFVF_XYZRHW | D3DFVF_TEX6;

// Draw it into the picture on the device now (the back buffer). inScene: inside the game's BeginScene / EndScene.
static void Draw(IDirect3DDevice9* dev, bool inScene)
{
    if (!dev) return;
    if (dev != g_dev) { ReleaseAll(); g_dev = dev; }
    if (!EnsureShader(dev) || !EnsureArt(dev)) return;
    IDirect3DSurface9* bb = nullptr; IDirect3DSurface9* rt = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    if (FAILED(dev->GetRenderTarget(0, &rt)) || !rt) { bb->Release(); return; }
    bool onScreen = rt == bb;
    rt->Release();
    if (!onScreen) {                                         // (the game is drawing somewhere else right now: not here)
        static int logs = 0;
        if (logs++ < 2) Log("Night vision: the game wasn't drawing to the screen when the helmet came - drawn at the end instead");
        bb->Release();
        return;
    }
    D3DSURFACE_DESC bd; bb->GetDesc(&bd);
    bool ok = EnsureCopy(dev, bd) && SUCCEEDED(dev->StretchRect(bb, nullptr, g_copySurf, nullptr, D3DTEXF_NONE));
    bb->Release();
    if (!ok) {
        static int logs = 0;
        if (logs++ < 3) Log("Night vision: the picture couldn't be copied - not drawn");
        return;
    }
    g_eyeDone = true;
    g_ovlAtNV = g_ovl;

    // the quad: pixel-exact over the whole picture
    const float W = (float)bd.Width, H = (float)bd.Height;
    const float bx = 0.75f / W, by = 0.75f / H;                      // the four taps, three quarters of a pixel out
    const float gs = 1.0f / (1.5f * 128.0f);                         // grain: a grain texel over 1.5 pixels
    float gu = (g_grainSeed & 0xFFFF) / 65536.0f, gv = ((g_grainSeed >> 16) & 0xFFFF) / 65536.0f;
    float md[4]; VR_HudEyeMap(md, true);                             // (the visor's window: at the HUD's own distance, "3D HUD")
    if (!(fabsf(md[0]) > 1e-4f)) { md[0] = 1.0f; md[2] = 0.0f; }
    float m[4]; VR_HudEyeMap(m);                                     // canvas -> eye: x' = m0 x + m2, y' = m1 y + m3
    if (!(fabsf(m[0]) > 1e-4f) || !(fabsf(m[1]) > 1e-4f)) { m[0] = m[1] = 1.0f; m[2] = m[3] = 0.0f; }
    NV q[4];
    for (int i = 0; i < 4; ++i) {
        float sx = (i & 1) ? 1.0f : 0.0f, sy = (i & 2) ? 1.0f : 0.0f;  // 0..1 across, down
        NV& v = q[i];
        v.x = sx * W - 0.5f; v.y = sy * H - 0.5f; v.z = 0.0f; v.rhw = 1.0f;
        v.t[0][0] = sx + bx; v.t[0][1] = sy + by;
        v.t[1][0] = sx - bx; v.t[1][1] = sy + by;
        v.t[2][0] = sx + bx; v.t[2][1] = sy - by;
        v.t[3][0] = sx - bx; v.t[3][1] = sy - by;
        float X = sx * 2.0f - 1.0f, Y = 1.0f - sy * 2.0f;            // this corner, eye NDC
        float cx = (X - m[2]) / m[0], cy = (Y - m[3]) / m[1];         // ...on the HUD's canvas
        float cu = (cx + 1.0f) * 0.5f, cv = (1.0f - cy) * 0.5f;
        v.t[5][0] = ((X - md[2]) / md[0] + 1.0f) * 0.5f; v.t[5][1] = cv;
        // the grain on the HUD's canvas too, so it's at the same place for both eyes (at infinity, like the HUD) - a
        // grain texel over 1.5 of the eye's pixels
        v.t[4][0] = cu * W * m[0] * gs + gu; v.t[4][1] = cv * H * m[1] * gs + gv;
    }

    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb)) || !sb) return;
    sb->Capture();
    bool began = !inScene && SUCCEEDED(dev->BeginScene());
    if (inScene || began) {
        D3DVIEWPORT9 vp = { 0, 0, bd.Width, bd.Height, 0.0f, 1.0f };
        dev->SetViewport(&vp);
        dev->SetVertexShader(nullptr);
        dev->SetPixelShader(g_ps);
        dev->SetFVF(kFvfNV);
        dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        for (DWORD s = 0; s < 6; ++s) {                              // each texture coordinate set straight through
            dev->SetTextureStageState(s, D3DTSS_TEXCOORDINDEX, s);
            dev->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        }
        IDirect3DBaseTexture9* tex[3] = { g_copy, g_grain, g_mask };
        for (int s = 0; s < 3; ++s) {
            dev->SetTexture(s, tex[s]);
            D3DTEXTUREFILTERTYPE f = s == 1 ? D3DTEXF_POINT : D3DTEXF_LINEAR;
            dev->SetSamplerState(s, D3DSAMP_MINFILTER, f);
            dev->SetSamplerState(s, D3DSAMP_MAGFILTER, f);
            dev->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->SetSamplerState(s, D3DSAMP_ADDRESSU, s == 1 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP);
            dev->SetSamplerState(s, D3DSAMP_ADDRESSV, s == 1 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP);
            dev->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
            dev->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, 0);
            dev->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, 0);
        }
        float grain = 0.1176f * (g_cfg.nightVisionGrain < 0.0f ? 0.0f : g_cfg.nightVisionGrain);   // the game's: Noise 30 / 255
        float bright = g_cfg.nightVisionBright > 0.05f ? g_cfg.nightVisionBright : 0.05f;
        float c[4][4] = {
            { bright, bright, bright, g_level },                     // brightness, fade
            { grain, grain, grain, 0.0f },
            { 0.0f, 0.0f, 10.0f / 255.0f, 0.0f },                    // HUD_GlassNight's colour
            { g_cfg.nightVisionVisor ? 1.0f : 0.0f, g_cfg.nightVisionVisor ? 0.0f : 1.0f, 0.0f, 0.0f },
        };
        dev->SetPixelShaderConstantF(0, &c[0][0], 4);
        g_rcvrOwnDraw = true;                                        // our own pixels: no HUD remap
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(NV));
        g_rcvrOwnDraw = false;
        if (began) dev->EndScene();
    }
    sb->Apply();
    sb->Release();
    static bool said = false;
    if (!said) { said = true; Log("Night vision: drawn (%ux%u, visor window %s, grain x%.2f)", bd.Width, bd.Height,
                                  g_cfg.nightVisionVisor ? "on" : "off", g_cfg.nightVisionGrain); }
}

// ---- the game's screen colour: PlayerController.ColorAdd and ColorMultiply - its white-outs and tints (the prologue's
// scene changes behind a white glare, the growth tank's faint lavender, a black-out over the way into the battle
// simulator; an electric shock's tint; death's grey). The game mixes them into the picture in its frame effects' last pass
// (UFrameFX::DrawAccumulator: the picture times ColorMultiply, plus ColorAdd), and in VR its frame effects don't reach the
// headset - so the prologue cut straight from scene to scene, and showed what its fades were there to hide. They're put
// in here the same way: each eye's picture multiplied, then added to, just before the helmet and its HUD (which the game's
// leave alone too), or at the end of the eye if the helmet doesn't come. ScreenTint=0: not drawn.
bool UE2_ViewTint(uint8_t add[3], uint8_t mul[3]);
struct TV { float x, y, z, rhw; DWORD c; };
static const DWORD kFvfTV = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
static void DrawTint(IDirect3DDevice9* dev, bool inScene)
{
    if (g_tintDone || !dev) return;
    if (!g_cfg.screenTint || VR_ScopePass() || VR_InScreenMode() || g_ffxOff || g_ffxSeenOff) { g_tintDone = true; return; }
    uint8_t add[3], mul[3];
    if (!UE2_ViewTint(add, mul)) { g_tintDone = true; return; }
    bool doMul = mul[0] < 255 || mul[1] < 255 || mul[2] < 255, doAdd = add[0] || add[1] || add[2];
    {   // (what the game asks for, as it changes - a few times a second at most)
        static uint32_t last = 0xFFFFFFFFu; static int logs = 0; static DWORD lastMs = 0;
        uint32_t key = ((uint32_t)(doAdd ? 1 : 0) << 1) | (doMul ? 1 : 0);
        DWORD now = GetTickCount();
        if (key != last && logs < 40 && now - lastMs > 250) {
            last = key; lastMs = now; ++logs;
            Log("Screen colour: %s (the game's add %d %d %d, multiply %d %d %d)", !doAdd && !doMul ? "none" : "drawn in the headset",
                add[0], add[1], add[2], mul[0], mul[1], mul[2]);
        }
    }
    if (!doMul && !doAdd) { g_tintDone = true; return; }
    IDirect3DSurface9* bb = nullptr; IDirect3DSurface9* rt = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    if (FAILED(dev->GetRenderTarget(0, &rt)) || !rt) { bb->Release(); return; }
    bool onScreen = rt == bb;
    rt->Release();
    if (!onScreen) { bb->Release(); return; }             // (drawing somewhere else right now: at the end of the eye instead)
    D3DSURFACE_DESC bd; bb->GetDesc(&bd);
    bb->Release();
    g_tintDone = true;
    const float W = (float)bd.Width, H = (float)bd.Height;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb)) || !sb) return;
    sb->Capture();
    bool began = !inScene && SUCCEEDED(dev->BeginScene());
    if (inScene || began) {
        D3DVIEWPORT9 vp = { 0, 0, bd.Width, bd.Height, 0.0f, 1.0f };
        dev->SetViewport(&vp);
        dev->SetVertexShader(nullptr);
        dev->SetPixelShader(nullptr);
        dev->SetFVF(kFvfTV);
        dev->SetTexture(0, nullptr);
        dev->SetTexture(1, nullptr);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        auto quad = [&](DWORD c) {
            TV q[4];
            for (int i = 0; i < 4; ++i) {
                q[i].x = ((i & 1) ? W : 0.0f) - 0.5f; q[i].y = ((i & 2) ? H : 0.0f) - 0.5f; q[i].z = 0.0f; q[i].rhw = 1.0f; q[i].c = c;
            }
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(TV));
        };
        g_rcvrOwnDraw = true;                                        // our own pixels: no HUD remap
        if (doMul) {                                                 // the picture times the colour
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
            quad(D3DCOLOR_ARGB(255, mul[0], mul[1], mul[2]));
        }
        if (doAdd) {                                                 // ...plus the other
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
            quad(D3DCOLOR_ARGB(255, add[0], add[1], add[2]));
        }
        g_rcvrOwnDraw = false;
        if (began) dev->EndScene();
    }
    sb->Apply();
    sb->Release();
}

// Just before the game draws the helmet (its 3D visor, then the HUD): the eye's picture is complete.
void NightVision_NoteOverlay() { ++g_ovl; }
void NightVision_BeforeHelmet(IDirect3DDevice9* dev)
{
    if (VR_ScopePass()) return;
    g_helmetEye = true;
    if (Active() && !g_eyeDone && !g_ffxOff) Draw(dev, true);
    DrawTint(dev, true);
}
// At the end of the eye (before RCVR's crosshair), if the helmet didn't come.
void NightVision_AtCapture(IDirect3DDevice9* dev)
{
    const bool wasDone = g_eyeDone;
    if (Active() && !g_eyeDone && !g_ffxOff) Draw(dev, false);
    DrawTint(dev, false);
    // what each eye had, the first few eyes each time it's turned on (doubled guns and body were reported in it)
    if (g_cfg.nightVision && g_vmNight && !VR_ScopePass() && g_nvLogs < 4) {
        ++g_nvLogs;
        Log("Night vision: eye %d - %s; %d overlay draws (your gun, the body) %s; the helmet %s; the game's frame effects %s; Game's "
            "helmet visor %s", VR_CurrentEye(),
            g_ffxOff || g_ffxSeenOff ? "drawn by the game's own frame effects" : wasDone ? "drawn by RCVR before the helmet" :
            g_eyeDone ? "drawn by RCVR at the end of the eye" : "NOT drawn",
            g_ovl, g_ovlAtNV < 0 ? "(no low-light pass of RCVR's in this eye)" : "", g_helmetEye ? "drawn" : "not drawn",
            g_ffxOff ? "drew the world off-screen" : g_ffxSeenOff ? "work (seen lately)" : "didn't draw off-screen",
            g_cfg.gameVisor ? "on" : "off");
        if (g_ovlAtNV >= 0) Log("Night vision: eye %d - %d of those overlay draws came before RCVR's low-light pass, %d after it",
                                VR_CurrentEye(), g_ovlAtNV, g_ovl - g_ovlAtNV);
    }
}
