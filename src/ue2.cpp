// RCVR - Unreal Engine 2 camera hook.
//
// UE2 asks UnrealScript for the camera every frame by calling the event
// PlayerController.PlayerCalcView(out ViewActor, out CameraLocation, out CameraRotation).
// Native code invokes it through UObject::ProcessEvent, which Core.dll exports.
// We detour ProcessEvent, let the original run, and then edit the out-params
// (location/rotation) to add the headset pose before the engine renders the view.
#include "common.h"
#include "art.h"             // the body's own hands: the commando's hand bones and poses, read from the game (art.cpp)
#include "MinHook.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

typedef void* UObjectPtr;

// UObject::ProcessEvent(UFunction*, void* Parms, void* Result) - a __thiscall virtual.
// We detour it with a __fastcall function: ECX = this, EDX = unused.
typedef void (__fastcall* ProcessEvent_t)(UObjectPtr self, void* edx, UObjectPtr func, void* parms, void* result);
// const char* UObject::GetName() const - __thiscall. Republic Commando's engine is ANSI (export ?GetName@UObject@@QBEPBDXZ).
typedef const char* (__fastcall* GetName_t)(UObjectPtr self, void* edx);

// FName::FName(const char*, EFindName) - __thiscall. FName is a 4-byte name index.
typedef void* (__fastcall* FNameCtor_t)(int* self, void* edx, const char* name, int findType);
// UFunction* UObject::FindFunction(FName, int Global) - __thiscall.
typedef UObjectPtr (__fastcall* FindFunction_t)(UObjectPtr self, void* edx, int name, int global);

// const char* UObject::GetFullName(char* Str) const - __thiscall, e.g. "Function CTGame.CTHUD.PreRender".
typedef const char* (__fastcall* GetFullName_t)(UObjectPtr self, void* edx, char* buf);
// static UObject* UObject::StaticFindObject(UClass*, UObject* Outer, const char* Name, int ExactClass) - __fastcall.
typedef UObjectPtr (__fastcall* StaticFindObject_t)(UObjectPtr cls, UObjectPtr outer, const char* name, int exact);

// void UGameEngine::Draw(UViewport*, UBOOL Blit, BYTE* HitData, INT* HitSize) - __thiscall virtual.
typedef void (__fastcall* Draw_t)(void* self, void* edx, void* viewport, int blit, void* hitData, int* hitSize);
static Draw_t oDraw = nullptr;

bool UE2_ClassName(void* obj, char* out, int outLen);
static bool LooksLikeUObject(void* p);             // a live engine object (see the object table below)
static void* BodySkin();                           // the full body's armour (loaded in the game tick)
static bool LooksLikeDefaults(void* p);            // a live class's default object

static ProcessEvent_t oProcessEvent = nullptr;
static GetName_t      pGetName      = nullptr;
static GetFullName_t  pGetFullName  = nullptr;
static StaticFindObject_t pStaticFindObject = nullptr;
static int g_offLocation = -1, g_offRotation = -1;   // Actor.Location / Actor.Rotation byte offsets
static FNameCtor_t    pFNameCtor    = nullptr;
static FindFunction_t pFindFunction = nullptr;

// Calls PlayerController.SetFOV(NewFOV) on the given controller (the game's own script
// function, so culling, weapon and zoom code all stay consistent with the new FOV).
static void CallSetFOV(UObjectPtr controller, float fov)
{
    if (!pFNameCtor || !pFindFunction) return;
    static int fnName = -1;
    if (fnName < 0) pFNameCtor(&fnName, nullptr, "SetFOV", 1 /*FNAME_Add*/);
    UObjectPtr fn = pFindFunction(controller, nullptr, fnName, 0);
    if (!fn) { Log("SetFOV function not found - cannot change FOV automatically"); pFindFunction = nullptr; return; }
    struct { float NewFOV; } parms = { fov };
    oProcessEvent(controller, nullptr, fn, &parms, nullptr);
}

// Functions we care about, classified once per UFunction object and cached.
bool Motion_OnGameMeleeHit(void* pawn);
int  UE2_PropOffsetIn(const char* cls, const char* name);
int  UE2_PropOffset(const char* name);
bool Motion_HideOverlayActor(void* actor);
bool Motion_HideActionArms(void* actor, const char* cls);
enum FnKind : uint8_t { FN_UNKNOWN = 0, FN_OTHER, FN_CALCVIEW, FN_HUDPRERENDER, FN_DRAWMENU, FN_PLAYERTICK, FN_MELEEHIT, FN_POSTRENDER, FN_KEYEVENT };

struct FnCacheEntry { UObjectPtr fn; FnKind kind; };
static FnCacheEntry g_fnCache[4096];
static FnCacheEntry g_known[64];     // functions we care about, never evicted
static int          g_numKnown = 0;

static FnKind Classify(UObjectPtr fn)
{
    for (int i = 0; i < g_numKnown; ++i)
        if (g_known[i].fn == fn) return g_known[i].kind;

    size_t slot = ((uintptr_t)fn >> 3) & 4095;
    if (g_fnCache[slot].fn == fn) return g_fnCache[slot].kind;

    FnKind k = FN_OTHER;
    const char* name = pGetName(fn, nullptr);
    if (name) {
        if (strcmp(name, "PlayerCalcView") == 0) k = FN_CALCVIEW;
        else if (strcmp(name, "DrawMenu") == 0)  k = FN_DRAWMENU;
        else if (strcmp(name, "PlayerTick") == 0) k = FN_PLAYERTICK;
        else if (strcmp(name, "DoMeleeAttack") == 0) k = FN_MELEEHIT;
        else if (strcmp(name, "PostRender") == 0) k = FN_POSTRENDER;          // the HUD (not drawn into the scope's view)
        else if (strcmp(name, "KeyEvent") == 0) k = FN_KEYEVENT;              // a key or click to the console (the menus' mouse)
        else if (strcmp(name, "PreRender") == 0 && pGetFullName) {
            char buf[512] = {};
            const char* full = pGetFullName(fn, nullptr, buf);
            if (full && strstr(full, "HUD.PreRender")) k = FN_HUDPRERENDER;
        }
    }
    if (k != FN_OTHER && g_numKnown < 64) {
        g_known[g_numKnown].fn = fn; g_known[g_numKnown].kind = k; ++g_numKnown;
        char buf[512] = {};
        Log("Found %s at %p", pGetFullName ? pGetFullName(fn, nullptr, buf) : name, fn);
        return k;
    }
    g_fnCache[slot].fn = fn;
    g_fnCache[slot].kind = k;
    return k;
}

// ---- find Actor.Location / Actor.Rotation inside the HUD by matching the body camera
// CTHUD.PreRender sets its Location/Rotation to the (body) camera from PlayerCalcView,
// so after it runs the HUD object holds that vector immediately followed by that rotator.
static FVector  g_bodyLoc;
static FRotator g_bodyRot;
static bool     g_haveBody = false;
// Your full body being drawn moved (DrawBody): UCanvas::DrawActor takes its camera from PlayerCalcView, and the game's
// camera sits on the pawn - so while the pawn is moved for its draw, the camera is taken back by the same amount.
static bool     g_bodyDrawShiftOn = false;
static FVector  g_bodyDrawShift = { 0, 0, 0 };

static int WrapDiff(int a, int b) { int d = (a - b) & 0xFFFF; return d > 0x8000 ? 0x10000 - d : d; }

static void FindHudOffsets(UObjectPtr hud)
{
    static int candidate = -1, hits = 0, tries = 0;
    if (!g_haveBody || tries > 600) return;
    ++tries;
    const int kMax = 0x1000;
    auto* base = (uint8_t*)hud;
    if (IsBadReadPtr(base, kMax)) return;
    float bl = fabsf(g_bodyLoc.X) + fabsf(g_bodyLoc.Y) + fabsf(g_bodyLoc.Z);
    if (bl < 1.0f) return;                                       // ambiguous at the origin

    int found = -1;
    for (int off = 0x28; off + 24 <= kMax; off += 4) {
        const FVector&  v = *(const FVector*)(base + off);
        const FRotator& r = *(const FRotator*)(base + off + 12);
        float dx = v.X - g_bodyLoc.X, dy = v.Y - g_bodyLoc.Y, dz = v.Z - g_bodyLoc.Z;
        if (!(dx * dx + dy * dy + dz * dz < 80.0f * 80.0f)) continue;   // also rejects NaN
        if (WrapDiff(r.Yaw, g_bodyRot.Yaw) > 3000 || WrapDiff(r.Pitch, g_bodyRot.Pitch) > 3000) continue;
        found = off;
        break;
    }
    if (found < 0) { hits = 0; return; }
    if (found == candidate) ++hits; else { candidate = found; hits = 1; }
    if (hits >= 8) {
        g_offLocation = found;
        g_offRotation = found + 12;
        Log("HUD head-follow: Actor.Location at +0x%X, Rotation at +0x%X (matched %d frames)", found, found + 12, hits);
    }
}

// Actor.Location / Actor.Rotation by name, as soon as the game ticks a player (at load time the Engine package isn't there
// yet, and the HUD match above was all there was - but the prologue's briefings hide the HUD, so the motion controls, and
// the briefing arms drawn with your head, waited until the battle simulator). Checked against each other: Rotation must
// follow Location (a vector, 12 bytes).
int  UE2_PropOffsetIn(const char* cls, const char* name);
void UE2_LearnClassClass(void* anyObj);
static void ActorOffsetsByName(void* pc)
{
    static DWORD next = 0; static int tries = 0;
    if (g_offLocation >= 0 || tries >= 20 || GetTickCount() < next) return;
    next = GetTickCount() + 1000; ++tries;
    UE2_LearnClassClass(pc);
    int lo = UE2_PropOffsetIn("Actor", "Location"), ro = UE2_PropOffsetIn("Actor", "Rotation");
    if (lo >= 0x28 && lo < 0x1000 && ro == lo + 12) {
        g_offLocation = lo; g_offRotation = ro;
        Log("Actor.Location at +0x%X, Rotation at +0x%X (by name) - the motion controls don't wait for the HUD", lo, ro);
    } else if (tries >= 20) Log("Actor.Location / Rotation by name: not usable (+0x%X, +0x%X) - learnt from the HUD instead", lo, ro);
}

// ---- reflection: find a property's byte offset inside its object
static int ReadPropOffsets(const char* pathA, const char* pathB, int expectedGap, int* outB)
{
    // UProperty::Offset sits a few dwords after the UObject/UField header; its exact
    // position varies between engine builds, so find the slot where two adjacent
    // properties (e.g. Location, Rotation) differ by exactly their size.
    if (!pStaticFindObject) return -1;
    auto* pa = (uint8_t*)pStaticFindObject(nullptr, (UObjectPtr)-1, pathA, 0);
    auto* pb = (uint8_t*)pStaticFindObject(nullptr, (UObjectPtr)-1, pathB, 0);
    Log("Reflection: %s=%p %s=%p", pathA, pa, pathB, pb);
    if (!pa || !pb || IsBadReadPtr(pa, 0x80) || IsBadReadPtr(pb, 0x80)) return -1;
    for (int off = 0x28; off < 0x80; off += 4) {
        int va = *(int*)(pa + off), vb = *(int*)(pb + off);
        if (va >= 0x28 && va < 0x4000 && vb == va + expectedGap) {
            Log("Reflection: field slot 0x%X -> offsets %d / %d", off, va, vb);
            *outB = vb;
            return va;
        }
    }
    Log("Reflection: could not find property offsets");
    return -1;
}

// The controller whose view is being drawn (PlayerCalcView's), and its FOVAngle - the engine reads it for the
// camera right after PlayerCalcView. The scope's view is drawn with a narrow one (set around that one Draw).
static void* g_viewPC = nullptr;
static void* g_focusMenu = nullptr;            // the game's menu that last drew with the focus (DrawMenu) - the laser pointer
static DWORD g_focusMenuTick = 0;              // when it last drew with the focus
static void* g_visorHud = nullptr;             // the HUD actor - the game's 3D visor (CTHUD.PreRender's): hkActorScene
static float g_lzX = 0.0f, g_lzY = 0.0f;       // the laser's dot on the game's picture (its pixels), while it has the mouse...
static DWORD g_lzMs = 0;                       // ...and when it was last there
static float g_cvOrg[2] = { 0.0f, 0.0f };      // the canvas the focused menu last drew on: where it starts on the picture
static float g_cvClip[2] = { 0.0f, 0.0f };     //   and its size (a menu's MouseX / MouseY count from its start)
static void MenuMouseBeforeDraw(void* menu, void* parms);   // (below, with the laser's mouse)
static void MenuMouseBeforeKey(void* parms);
static void* g_drawViewport = nullptr;         // the viewport the game draws (UGameEngine::Draw)
static float g_cullFov = 85.0f;                 // the view angle the engine's actor cull checks use (see PatchCullDistance)
static bool  g_cullPatched = false;
static float* ViewFovPtr()
{
    static int off = -1; static DWORD nextTry = 0; static int logs = 0;
    if (off < 0 && GetTickCount() >= nextTry) {
        nextTry = GetTickCount() + 5000;
        off = UE2_PropOffsetIn("PlayerController", "FOVAngle");
        if (off < 0) off = UE2_PropOffset("FOVAngle");
        if (off < 0x28 || off > 0x4000) off = -1;
        if (logs++ < 3) Log("Scope: PlayerController.FOVAngle at %s+0x%X", off < 0 ? "(not found) " : "", off < 0 ? 0 : off);
    }
    if (off < 0 || !g_viewPC || IsBadReadPtr((uint8_t*)g_viewPC + off, 4)) return nullptr;
    float* f = (float*)((uint8_t*)g_viewPC + off);
    return (*f > 0.5f && *f < 179.0f) ? f : nullptr;
}

// The screen colour of the view being drawn: PlayerController.ColorAdd and ColorMultiply (struct Color: B, G, R, A),
// which the game's frame effects mix into the picture (nightvision.cpp). False: not known / no view.
bool UE2_ViewTint(uint8_t add[3], uint8_t mul[3])
{
    static int offA = -2, offM = -2; static DWORD next = 0; static int logs = 0;
    if ((offA < 0 || offM < 0) && GetTickCount() >= next && g_viewPC) {
        next = GetTickCount() + 5000;
        offA = UE2_PropOffsetIn("PlayerController", "ColorAdd");
        offM = UE2_PropOffsetIn("PlayerController", "ColorMultiply");
        if (offA < 0x28 || offA > 0x2000) offA = -1;
        if (offM < 0x28 || offM > 0x2000) offM = -1;
        if (logs++ < 2) Log("Screen colour: PlayerController.ColorAdd %s+0x%X, ColorMultiply %s+0x%X", offA < 0 ? "(not found) " : "", offA < 0 ? 0 : offA,
                            offM < 0 ? "(not found) " : "", offM < 0 ? 0 : offM);
    }
    if (offA < 0 || offM < 0 || !g_viewPC || !UE2_IsLive(g_viewPC) ||
        IsBadReadPtr((uint8_t*)g_viewPC + offA, 4) || IsBadReadPtr((uint8_t*)g_viewPC + offM, 4)) return false;
    const uint8_t* a = (const uint8_t*)g_viewPC + offA;
    const uint8_t* m = (const uint8_t*)g_viewPC + offM;
    add[0] = a[2]; add[1] = a[1]; add[2] = a[0];               // R, G, B
    mul[0] = m[2]; mul[1] = m[1]; mul[2] = m[0];
    return true;
}

static bool SaneV(const FVector& v) { const float L = 1.0e7f; return v.X > -L && v.X < L && v.Y > -L && v.Y < L && v.Z > -L && v.Z < L; }   // false for NaN too
static bool SaneScale(float k) { return k > 1.0e-4f && k < 1000.0f; }
static bool SaneParms(const PlayerCalcView_Parms* p)
{
    // Guard against a layout mismatch: locations must be finite and modest.
    const float lim = 1.0e7f;
    return p->CameraLocation.X == p->CameraLocation.X && p->CameraLocation.X > -lim && p->CameraLocation.X < lim &&
           p->CameraLocation.Y == p->CameraLocation.Y && p->CameraLocation.Y > -lim && p->CameraLocation.Y < lim &&
           p->CameraLocation.Z == p->CameraLocation.Z && p->CameraLocation.Z > -lim && p->CameraLocation.Z < lim;
}

// Physical grenades: the grenade the game spawns inside a ReleaseGrenade call we make is caught by its BeginPlay
// events (a new actor's first script events), so it can be moved to your hand and given your throw.
static volatile bool g_capOn = false;
static void* g_capObj = nullptr;
static int   g_capN[3] = { -1, -1, -1 };
void UE2_CaptureSpawnsBegin()
{
    if (g_capN[0] < 0 && pFNameCtor) {
        pFNameCtor(&g_capN[0], nullptr, "PreBeginPlay", 1);
        pFNameCtor(&g_capN[1], nullptr, "BeginPlay", 1);
        pFNameCtor(&g_capN[2], nullptr, "PostBeginPlay", 1);
    }
    g_capObj = nullptr; g_capOn = true;
}
void* UE2_CaptureSpawnsEnd() { g_capOn = false; return g_capObj; }

// Turrets: each projectile the gunner's turret fires (its PreBeginPlay, with your pawn as its Instigator) is counted, so
// each shot can be felt in your hands and kick the gun (motion.cpp).
static void* volatile g_tuShotPawn = nullptr;
static volatile unsigned g_tuShots = 0;
static int g_nmPreBegin = -1, g_offInstig = -2;
void UE2_TurretWatch(void* pawn)
{
    if (g_nmPreBegin < 0 && pFNameCtor) pFNameCtor(&g_nmPreBegin, nullptr, "PreBeginPlay", 1);
    if (g_offInstig == -2) { g_offInstig = UE2_PropOffsetIn("Actor", "Instigator"); if (g_offInstig < 0x30 || g_offInstig > 0x1000) g_offInstig = -1; }
    g_tuShotPawn = (g_nmPreBegin >= 0 && g_offInstig > 0) ? pawn : nullptr;
}
unsigned UE2_TurretShots() { return g_tuShots; }
// Your own shots: each projectile your pawn fires (its PreBeginPlay, with your pawn as its Instigator) - the first few are
// logged against the muzzle of the gun you see (motion.cpp Motion_ShotSpawned). Off the rest of the time.
void Motion_ShotSpawned(void* proj, const char* cls);
void Motion_EffectSpawned(void* actor);
static void* volatile g_shotPawn = nullptr;
void UE2_ShotWatch(void* pawn)
{
    if (pawn && g_nmPreBegin < 0 && pFNameCtor) pFNameCtor(&g_nmPreBegin, nullptr, "PreBeginPlay", 1);
    if (pawn && g_offInstig == -2) { g_offInstig = UE2_PropOffsetIn("Actor", "Instigator"); if (g_offInstig < 0x30 || g_offInstig > 0x1000) g_offInstig = -1; }
    g_shotPawn = (g_nmPreBegin >= 0 && g_offInstig > 0) ? pawn : nullptr;
}

// Explosions (motion.cpp Motion_Explosion: felt in your hands, by how near they are): each actor the game spawns whose
// class is an explosion's effect - the game's are Emitters named ...Explo... (Explosion_Med, Grenade_ThermDet_Explo_Ground,
// DeathExplode_BDroid...) or ...Blast... (SonicBlast; not ...Blaster...) - at its place, as its PreBeginPlay comes. Their
// trails, glows, debris and the far-off copies (..._Dist, ...Distant) aren't. Size from the name: small 1, 2, large 3.
void Motion_Explosion(const FVector& at, int size);
static bool IsEmitter(void* obj);                                  // (below: its class is Engine.Emitter's or a subclass)
static bool IsShotProjectile(void* obj);                           // (below: an Engine.Projectile, not an explosive one)
static void ExplosionWatch(UObjectPtr self)
{
    static void* cls[160]; static signed char kind[160]; static int n = 0; static unsigned gen = 0;
    if (gen != UE2_ObjectsGen()) { gen = UE2_ObjectsGen(); n = 0; }      // (classes reloaded at a level change: looked at again)
    void* c = *(void**)((uint8_t*)self + 0x24);
    int k = -1;
    for (int i = 0; i < n; ++i) if (cls[i] == c) { k = kind[i]; break; }
    if (k < 0) {
        char cn[96] = "", lc[96] = "";
        if (!UE2_ClassName(self, cn, sizeof(cn))) return;
        for (int i = 0; cn[i] && i < 95; ++i) lc[i] = (char)tolower((unsigned char)cn[i]);
        k = 0;
        // (an Emitter: not the grenade itself - CTProjExplosive, a projectile - nor an explosive barrel standing there)
        if ((strstr(lc, "explo") || (strstr(lc, "blast") && !strstr(lc, "blaster"))) && IsEmitter(self)) {
            k = 2;
            if (strstr(lc, "lrg") || strstr(lc, "large") || strstr(lc, "bunker") || strstr(lc, "ship") || strstr(lc, "bomb") ||
                strstr(lc, "fuel") || strstr(lc, "bridge") || strstr(lc, "landingpad") || strstr(lc, "fireball")) k = 3;
            else if (strstr(lc, "sml") || strstr(lc, "small") || strstr(lc, "spark") || strstr(lc, "holo") || strstr(lc, "spotlight") ||
                     strstr(lc, "heatlamp") || strstr(lc, "electric") || strstr(lc, "panel")) k = 1;
            if (strstr(lc, "ribbon") || strstr(lc, "glow") || strstr(lc, "trail") || strstr(lc, "debris") || strstr(lc, "dist")) k = 0;
            static int logs = 0;
            if (logs++ < 24) Log("Explosions: %s %s", cn, k ? (k == 3 ? "- a large one, felt in your hands" : k == 1 ? "- a small one, felt in your hands"
                                                                   : "- felt in your hands") : "- left out (a trail, glow, debris or a far-off one)");
        }
        if (n < 160) { cls[n] = c; kind[n] = (signed char)k; ++n; }
    }
    if (k <= 0 || g_offLocation < 0 || IsBadReadPtr((uint8_t*)self + g_offLocation, 12)) return;
    Motion_Explosion(*(const FVector*)((uint8_t*)self + g_offLocation), k);
}

static void __fastcall hkProcessEvent(UObjectPtr self, void* edx, UObjectPtr func, void* parms, void* result)
{
    if (g_nmPreBegin >= 0) {                                       // (every event comes through here: the cheap test first)
        if (func && self && *(int*)((uint8_t*)func + 0x20) == g_nmPreBegin && g_cfg.haptics && g_cfg.hapticExplosions && VR_Ready())
            ExplosionWatch(self);
    } else if (pFNameCtor && g_cfg.hapticExplosions && VR_Ready()) {
        static bool asked = false;                                 // (its name, once the game is up)
        if (!asked) { asked = true; pFNameCtor(&g_nmPreBegin, nullptr, "PreBeginPlay", 1); }
    }
    if (g_tuShotPawn && func && self && *(int*)((uint8_t*)func + 0x20) == g_nmPreBegin &&
        !IsBadReadPtr((uint8_t*)self + g_offInstig, 4) && *(void**)((uint8_t*)self + g_offInstig) == g_tuShotPawn) {
        char cn[96] = "";
        if (UE2_ClassName(self, cn, sizeof(cn)) && strstr(cn, "Proj")) ++g_tuShots;
    }
    if (g_shotPawn && func && self && *(int*)((uint8_t*)func + 0x20) == g_nmPreBegin &&
        !IsBadReadPtr((uint8_t*)self + g_offInstig, 4) && *(void**)((uint8_t*)self + g_offInstig) == g_shotPawn) {
        char cn[96] = "";                                          // (a gun's shot - not its effect, nor a grenade or mine)
        if (IsShotProjectile(self)) {
            if (UE2_ClassName(self, cn, sizeof(cn)) && !strstr(cn, "Grenade") && !strstr(cn, "FlashBang") && !strstr(cn, "Mine") &&
                !strstr(cn, "Detonator"))
                Motion_ShotSpawned(self, cn);
        } else Motion_EffectSpawned(self);                         // (your gun's muzzle flash: at the gun in your hand)
    }
    if (g_capOn && func && !g_capObj && self) {
        int n = *(int*)((uint8_t*)func + 0x20);                   // UObject::Name
        if (n >= 0 && (n == g_capN[0] || n == g_capN[1] || n == g_capN[2])) {
            char cn[96] = "";
            if (UE2_ClassName(self, cn, sizeof(cn)) && strstr(cn, "Proj")) g_capObj = self;
        }
    }
    FnKind kind = (func && VR_Ready()) ? Classify(func) : FN_OTHER;
    if (kind == FN_PLAYERTICK) ActorOffsetsByName(self);
    if (kind == FN_PLAYERTICK && parms) {                             // event PlayerTick(float DeltaTime)
        double t0 = VR_NowMs();
        Motion_PlayerTickPre(self, *(float*)parms);
        VR_FrameTime(FT_TICK, VR_NowMs() - t0);
    }
    if (kind == FN_PLAYERTICK && g_cfg.showBody) BodySkin();          // (the body's armour loaded in the game tick, not in its draw)
    if (kind == FN_MELEEHIT && Motion_OnGameMeleeHit(self)) return;   // our physical strike already landed this one
    if (kind == FN_POSTRENDER && VR_ScopePass()) return;              // the scope's view: no HUD in it
    if (kind == FN_DRAWMENU && parms) MenuMouseBeforeDraw(self, parms);   // (the laser: the menu's arrow under the dot)
    if (kind == FN_KEYEVENT && parms) MenuMouseBeforeKey(parms);          // (...and a click where the dot is)
    oProcessEvent(self, edx, func, parms, result);
    if (kind == FN_OTHER) return;

    switch (kind) {
    case FN_PLAYERTICK: {
        double t0 = VR_NowMs();
        Motion_PlayerTickPost(self);
        VR_FrameTime(FT_TICK, VR_NowMs() - t0);
        break;
    }
    case FN_CALCVIEW: {
        if (!parms) break;
        VR_NoteGameView();
        if (VR_InScreenMode() || !VR_IsActive()) { g_viewPC = nullptr; break; }   // menus / tracking off: leave the camera alone
        auto* p = (PlayerCalcView_Parms*)parms;
        static bool warned = false;
        if (!SaneParms(p)) {
            if (!warned) { Log("WARNING: PlayerCalcView params look wrong - camera hook disabled for this call"); warned = true; }
            break;
        }
        if (g_bodyDrawShiftOn) {                           // (the body's own draw: the camera where it really is)
            p->CameraLocation.X -= g_bodyDrawShift.X; p->CameraLocation.Y -= g_bodyDrawShift.Y; p->CameraLocation.Z -= g_bodyDrawShift.Z;
        }
        Motion_TurretCamera(p->CameraLocation);            // on a turret: the view from your seat on it
        g_bodyLoc = p->CameraLocation; g_bodyRot = p->CameraRotation; g_haveBody = true;
        Motion_SetViewActor(p->ViewActor != self ? p->ViewActor : nullptr);
        Motion_SetBodyEye(g_bodyLoc);
        g_viewPC = self;
        VR_ApplyToCamera(p->CameraLocation, p->CameraRotation);
        if (VR_ScopePass()) break;                         // the scope's view: its own camera and FOV, nothing else
        if (g_cullPatched) {                               // cull as at the game's own view (or its zoom, if narrower)
            float* a = ViewFovPtr();
            float c = g_cfg.cullFov > 0.5f ? g_cfg.cullFov : 85.0f;
            g_cullFov = (a && *a < c) ? *a : c;
        }

        // Hold the game's normal FOV at what the headset needs - including the game's own resets
        // (weapon switch, reload, melee, items, end of zoom all go back to DefaultFOV = 85), which otherwise
        // narrowed the view for a moment and boxed it in with black edges. Zoomed views (< 79) are left alone.
        {
            static int offDef = -2, offDes = -2, offAng = -2;
            float tgt = VR_TargetFov();
            if (tgt > 1.0f) {
                if (offDef == -2) {
                    offDef = UE2_PropOffsetIn("PlayerController", "DefaultFOV");
                    offDes = UE2_PropOffsetIn("PlayerController", "DesiredFOV");
                    offAng = UE2_PropOffsetIn("PlayerController", "FOVAngle");
                    if (offAng < 0) offAng = UE2_PropOffset("FOVAngle");
                    Log("FOV hold: DefaultFOV +0x%X, DesiredFOV +0x%X, FOVAngle +0x%X", offDef, offDes, offAng);
                }
                if (offDef > 0x28 && offDes > 0x28 && offAng > 0x28 && offDef < 0x4000 && offDes < 0x4000 && offAng < 0x4000) {
                    float* def = (float*)((uint8_t*)self + offDef);
                    float* des = (float*)((uint8_t*)self + offDes);
                    float* ang = (float*)((uint8_t*)self + offAng);
                    if (*def > 1.0f && *def < 179.0f && *des > 0.5f && *des < 179.0f && *ang > 0.5f && *ang < 179.0f) {
                        static int held = 0;
                        if (fabsf(*def - tgt) > 0.01f && held++ < 1) Log("FOV hold: the game's default view %.1f -> %.1f, so its own resets no longer narrow the view", *def, tgt);
                        *def = tgt;
                        if (*des >= 79.0f && fabsf(*des - tgt) > 0.01f) *des = tgt;
                        if (*ang >= 79.0f && fabsf(*ang - tgt) > 0.01f && fabsf(*des - tgt) < 0.01f) *ang = tgt;
                    }
                }
            }
        }
        // Widen the game's FOV to cover the headset (re-applied after zooming or level loads).
        static DWORD lastFix = 0;
        float want = VR_FovToApply();
        if (want > 0.0f && GetTickCount() - lastFix > 500) {
            lastFix = GetTickCount();
            Log("Setting game FOV to %.1f", want);
            CallSetFOV(self, want);
        }
        break;
    }
    case FN_HUDPRERENDER: {
        // CTHUD.PreRender places the 3D helmet HUD from a *script* call to PlayerCalcView,
        // which never passes through ProcessEvent, so it follows the body. Snap it to the head - with the game's own
        // helmet visor in VR (GameVisor=1) to the eye being drawn: put at the point between your eyes, a few
        // centimetres in front of them, each eye saw it well off to its side and the HUD on it doubled.
        Motion_SetHudActor(self);
        g_visorHud = self;
        if (VR_InScreenMode() || !VR_IsActive()) break;
        if (g_offLocation < 0) { FindHudOffsets(self); if (g_offLocation < 0) break; }
        FVector loc; FRotator rot;
        if (g_cfg.gameVisor ? VR_GetEyeView(loc, rot) : VR_GetHeadView(loc, rot)) {
            *(FVector*) ((uint8_t*)self + g_offLocation) = loc;
            *(FRotator*)((uint8_t*)self + g_offRotation) = rot;
        }
        break;
    }
    case FN_DRAWMENU: {
        // native event DrawMenu(Canvas C, bool HasFocus) - called every frame for each visible menu.
        if (!parms) break;
        bool hasFocus = (((uint32_t*)parms)[1] & 1) != 0;
        if (hasFocus) {
            VR_NoteMenu();
            g_focusMenuTick = GetTickCount();
            if (self != g_focusMenu) {
                g_focusMenu = self;
                static int logs = 0;
                char buf[512] = "";
                if (logs < 25 && pGetFullName && pGetFullName(self, nullptr, buf)) { ++logs; Log("Menus: %s has the focus", buf); }
            }
        }
        break;
    }
    default: break;
    }
}

void Motion_BoltsBeforeDraw();
void Motion_BoltsAfterDraw();
void Motion_FlashesPlace();
// ---- for the log (v156: low-light vision still showed the gun and the body twice in v155): as it's turned on, the
// frame effects' passes in each eye, in the order the game makes them - and what RCVR does in them (v157: [sharp], or
// Mip(first): see OwnBlur). The first three frames, the first three times it's turned on.
static char g_fxTrace[384];
static int  g_fxTraceLen = 0, g_fxTraceFrames = 0;
static bool g_fxTraceOn = false;
static void FxTrace(const char* fmt, ...)
{
    if (!g_fxTraceOn || g_fxTraceLen >= (int)sizeof(g_fxTrace) - 64) return;
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(g_fxTrace + g_fxTraceLen, sizeof(g_fxTrace) - g_fxTraceLen, fmt, ap);
    va_end(ap);
    if (k > 0) g_fxTraceLen += k;
    if (g_fxTraceLen > (int)sizeof(g_fxTrace) - 1) g_fxTraceLen = (int)sizeof(g_fxTrace) - 1;
}
static void FxTraceEyeBegin()
{
    static bool was = false; static int sessions = 0;
    const bool nv = NightVision_Wanted();
    if (nv && !was) { g_fxTraceFrames = sessions < 3 ? 6 : 0; ++sessions; }
    was = nv;
    g_fxTraceOn = nv && g_fxTraceFrames > 0;
    g_fxTraceLen = 0; g_fxTrace[0] = 0;
}
static void FxTraceEyeEnd(int eye)
{
    if (!g_fxTraceOn) return;
    g_fxTraceOn = false; --g_fxTraceFrames;
    if (eye < 0) Log("Night vision: the scope's view - the frame effects' passes in order:%s", g_fxTraceLen ? g_fxTrace : " none");
    else Log("Night vision: eye %d - the frame effects' passes in order:%s", eye, g_fxTraceLen ? g_fxTrace : " none");
}
// Render the frame twice - once per eye - so both eyes show the same moment.
static void DrawFrame(void* self, void* edx, void* viewport, int blit, void* hitData, int* hitSize);
static void __fastcall hkDraw(void* self, void* edx, void* viewport, int blit, void* hitData, int* hitSize)
{
    if (hitData) { oDraw(self, edx, viewport, blit, hitData, hitSize); return; }   // (a hit test, not a frame)
    VR_FrameMark();                                   // (the hitch log: the frame before is done)
    double ts = VR_NowMs();
    VR_FrameSync();                                   // multi-threaded VR output: this frame's head and controller poses
    double t0 = VR_NowMs();
    VR_FrameTime(FT_SYNC, t0 - ts);
    g_drawViewport = viewport;
    Motion_PumpInput(self, viewport);                 // controllers -> game input, once per frame
    Motion_BoltsBeforeDraw();                         // your newest shots: kept hidden until their streak is out of the barrel,
                                                      // and drawn leaving the gun you hold as you move
    double t1 = VR_NowMs();
    VR_FrameTime(FT_PUMP, t1 - t0);
    DrawFrame(self, edx, viewport, blit, hitData, hitSize);
    Motion_BoltsAfterDraw();                          // (bolts drawn moved with you, to leave the gun you hold: back where
                                                      //  they really are before the game goes on)
    Motion_FlashesPlace();                            // (the game put your gun's flash back on its bone as it drew: back at
                                                      //  the muzzle, so what it makes in the next tick is made there)
    VR_FrameTime(FT_DRAW, VR_NowMs() - t1);
}
static float g_eyeFov = 0.0f;                         // your own FOV, while the scope's view is drawn with its (hkSetupVision)
static void DrawFrame(void* self, void* edx, void* viewport, int blit, void* hitData, int* hitSize)
{
    if (!VR_WantDual()) {
        NightVision_EyeBegin(); Motion_FlashesPlace(); FxTraceEyeBegin();
        oDraw(self, edx, viewport, blit, hitData, hitSize);
        FxTraceEyeEnd(0);
        return;
    }
    VR_DualBegin();
    float tanR = 0.0f;
    if (Motion_ScopeWanted(tanR)) {                      // eye at the sniper scope: first its view, from the scope
        float fov = VR_ScopeBegin(tanR);
        if (fov > 0.0f) {
            float* ang = ViewFovPtr();
            if (ang) {
                float saved = *ang, savedCull = g_cullFov;
                *ang = fov; g_eyeFov = saved;
                g_cullFov = fov;                         // zoomed: things show from further away, as in the game's zoom
                NightVision_EyeBegin(); Motion_FlashesPlace(); FxTraceEyeBegin();
                oDraw(self, edx, viewport, blit, hitData, hitSize);
                FxTraceEyeEnd(-1);
                *ang = saved; g_eyeFov = 0.0f;
                g_cullFov = savedCull;
            }
            VR_ScopeEnd(ang != nullptr);
        }
    }
    for (int eye = 0; eye < 2; ++eye) {
        VR_DualSetEye(eye);
        NightVision_EyeBegin(); Motion_FlashesPlace(); FxTraceEyeBegin();
        oDraw(self, edx, viewport, blit, hitData, hitSize);
        FxTraceEyeEnd(eye);
        VR_DualAfterDraw(eye);
    }
    VR_DualEnd();
}

// void UCanvas::DrawActor(AActor*, UBOOL WireFrame, UBOOL ClearZ, FLOAT DisplayFOV) - used by
// Weapon.RenderOverlays to draw the first-person gun + arms. Move it onto the hand, true size.
typedef void (__fastcall* DrawActor_t)(void* canvas, void* edx, void* actor, int wire, int clearZ, float fov);
static DrawActor_t oDrawActor = nullptr;
int UE2_PropOffset(const char* name);
int UE2_PropOffsetIn(const char* cls, const char* name);
float VR_TargetFov();

// Call any script function by name on an object (parms laid out as the function declares them).
bool Motion_OnGameMeleeHit(void* pawn);
int  UE2_PropOffsetIn(const char* cls, const char* name);
int  UE2_PropOffset(const char* name);
static bool CallFn(void* obj, const char* name, int& nameCache, void* parms);
// Pawn.DoMeleeAttack(name AttackBone, vector BoneOffset): the game's melee hit - everything within the weapon's
// MeleeRange in front of the body. The body is turned to the strike direction for the call, then put back.
bool UE2_DoMeleeAttack(void* pawn, int yaw)
{
    static int nm = -1;
    if (!pawn || g_offRotation < 0) return false;
    FRotator* r = (FRotator*)((uint8_t*)pawn + g_offRotation);
    FRotator s = *r;
    r->Yaw = yaw; r->Pitch = 0;
    struct { int bone; FVector off; uint8_t pad[32]; } p = {};
    bool ok = CallFn(pawn, "DoMeleeAttack", nm, &p);
    *r = s;
    return ok;
}

// FString in this engine: 8 bytes (data pointer, count), ANSI. Made and freed by Core's own FString code so the
// engine owns the memory (a script function could reassign the string).
typedef void* (__fastcall* FStrAssignC_t)(void* self, void* edx, const char* s);
typedef void  (__fastcall* FStrDtor_t)(void* self, void* edx);
static FStrAssignC_t pFStrAssignC = nullptr;
static FStrDtor_t    pFStrDtor = nullptr;
bool UE2_CallFunction(void* obj, const char* name, void* parms);
// A script function whose only parameter is a string (e.g. Pawn.GiveWeapon(string aClassName)).
bool UE2_CallWithString(void* obj, const char* fn, const char* str)
{
    if (!pFStrAssignC || !pFStrDtor || !str) return false;
    struct { uint8_t s[8]; uint8_t pad[64]; } p = {};
    pFStrAssignC(p.s, nullptr, str);
    bool ok = UE2_CallFunction(obj, fn, &p);
    pFStrDtor(p.s, nullptr);
    return ok;
}

bool UE2_CallFunction(void* obj, const char* name, void* parms)
{
    if (!pFNameCtor || !pFindFunction || !obj || !LooksLikeUObject(obj)) return false;   // never on a freed object
    int fname = -1;
    pFNameCtor(&fname, nullptr, name, 1);
    UObjectPtr fn = pFindFunction(obj, nullptr, fname, 0);
    if (!fn) return false;
    oProcessEvent(obj, nullptr, fn, parms, nullptr);
    return true;
}

// A numbered native (GotoState, SetPhysics, SetCollision, SetBase, SetTimer, Destroy, PlayAnim...) called through
// ProcessEvent. This engine's ProcessEvent refuses any function with a native index (UFunction.iNative, the WORD at
// +0x7C) and returns without a word - only script calls reach those, by index. With the index cleared for the call,
// ProcessEvent runs the function's own native (UFunction.Func, +0x88), which reads its parameters from `parms`
// exactly as an unnumbered native does (their script is the same parameter reads: checked in Engine.u). The index is
// put straight back; game thread only (script never looks a numbered native up by its UFunction).
bool UE2_CallNative(void* obj, const char* name, void* parms)
{
    if (!pFNameCtor || !pFindFunction || !obj || !LooksLikeUObject(obj)) return false;   // never on a freed object
    int fname = -1;
    pFNameCtor(&fname, nullptr, name, 1);
    UObjectPtr fn = pFindFunction(obj, nullptr, fname, 0);
    if (!fn || IsBadWritePtr((uint8_t*)fn + 0x78, 0x14)) return false;
    uint16_t* idx = (uint16_t*)((uint8_t*)fn + 0x7C);
    uint32_t flags = *(uint32_t*)((uint8_t*)fn + 0x78);
    uint16_t saved = *idx;
    static int logs = 0;
    if (saved && !(flags & 0x400)) {                                  // a native index on a non-native function: not touched
        if (logs++ < 8) Log("Native call: %s has native index %u but isn't native (flags 0x%X) - not called", name, saved, flags);
        return false;
    }
    if (saved && logs < 8) { ++logs; Log("Native call: %s (native %u) through its native code at %p", name, saved, *(void**)((uint8_t*)fn + 0x88)); }
    *idx = 0;
    oProcessEvent(obj, nullptr, fn, parms, nullptr);
    *idx = saved;
    return true;
}

// Calls a function on an object through ProcessEvent (the engine's own path for script calls).
static bool CallFn(void* obj, const char* name, int& nameCache, void* parms)
{
    if (!pFNameCtor || !pFindFunction || !obj || !LooksLikeUObject(obj)) return false;   // never on a freed object
    if (nameCache < 0) pFNameCtor(&nameCache, nullptr, name, 1);
    UObjectPtr fn = pFindFunction(obj, nullptr, nameCache, 0);
    if (!fn) return false;
    oProcessEvent(obj, nullptr, fn, parms, nullptr);
    return true;
}

// The third-person weapon model is attached to the (hidden) body's hand bone. Writing its
// Location alone is not enough - the engine keeps drawing it where the bone is. So, around our
// draw, detach it from the bone and move it properly (SetLocation / SetRotation), then put
// everything back exactly as it was.
struct TPSaved { FVector loc; FRotator rot; FVector relLoc; FRotator relRot; int bone; bool moved; float scale; };
static int g_offScale = -2;
static int g_nmSetScale = -1;
static int g_offBone = -2, g_offRelLoc = -2, g_offRelRot = -2;
static int g_nmSetLoc = -1, g_nmSetRot = -1;

// scaleOverride > 0: draw at exactly that DrawScale (a holstered weapon's model on this actor) and don't
// learn anything about the held weapon from it.
static void TP_BeginEx(void* a, const FVector& loc, const FRotator& rot, TPSaved& s, float scaleOverride);
static void TP_Begin(void* a, const FVector& loc, const FRotator& rot, TPSaved& s) { TP_BeginEx(a, loc, rot, s, 0.0f); }
int UE2_DrawScaleOffset() { return g_offScale; }
static void TP_BeginEx(void* a, const FVector& loc, const FRotator& rot, TPSaved& s, float scaleOverride)
{
    uint8_t* p = (uint8_t*)a;
    if (g_offBone == -2) {
        g_offBone   = UE2_PropOffset("AttachmentBone");
        g_offRelLoc = UE2_PropOffset("RelativeLocation");
        g_offRelRot = UE2_PropOffset("RelativeRotation");
        if (g_offBone   < 0x40 || g_offBone   > 0x1000) g_offBone   = -1;
        if (g_offRelLoc < 0x40 || g_offRelLoc > 0x1000) g_offRelLoc = -1;
        if (g_offRelRot < 0x40 || g_offRelRot > 0x1000) g_offRelRot = -1;
        // DrawScale: by name it resolves to the wrong thing in this game, so find it by experiment -
        // set a distinctive scale through the game's SetDrawScale and see which float changed.
        g_offScale = -1;
        static float before[0x200];
        memcpy(before, p, sizeof(before));
        struct { float v; uint8_t pad[16]; } ps = {}; ps.v = 1.2345678f;
        if (CallFn(a, "SetDrawScale", g_nmSetScale, &ps)) {
            for (int off = 0x30; off < (int)sizeof(before); off += 4)
                if (*(float*)(p + off) == 1.2345678f) { g_offScale = off; break; }
            if (g_offScale >= 0) {
                ps.v = *(float*)((uint8_t*)before + g_offScale);
                CallFn(a, "SetDrawScale", g_nmSetScale, &ps);            // put the game's value back
                Log("Gun size: DrawScale found at +0x%X (game value %.2f)", g_offScale, ps.v);
            } else Log("Gun size: could not find DrawScale - gun size can't change");
        } else Log("Gun size: SetDrawScale not found - gun size can't change");
    }
    if (scaleOverride <= 0.0f) Motion_NoteGamePose(*(FRotator*)(p + g_offRotation));   // learn the model's axes from how the body holds it
    s.scale = g_offScale >= 0 ? *(float*)(p + g_offScale) : 1.0f;
    if (g_offScale >= 0 && s.scale > 0.001f && s.scale < 1000.0f) {
        // The engine caches the actor's transform, so a plain memory write of DrawScale is ignored when
        // drawing - go through the game's SetDrawScale (and put the original back afterwards).
        float want = scaleOverride > 0.0f ? scaleOverride : s.scale * Motion_WeaponScale(s.scale);
        if (!(want > 1.0e-4f && want < 1000.0f)) want = s.scale;   // never a NaN or zero size
        struct { float v; uint8_t pad[16]; } ps = {}; ps.v = want;
        static bool warned = false;
        if (!CallFn(a, "SetDrawScale", g_nmSetScale, &ps) && !warned) { warned = true; Log("SetDrawScale not found - gun size can't change"); }
        *(float*)(p + g_offScale) = want;
    }
    s.loc = *(FVector*)(p + g_offLocation); s.rot = *(FRotator*)(p + g_offRotation);
    if (g_offRelLoc >= 0) s.relLoc = *(FVector*) (p + g_offRelLoc);
    if (g_offRelRot >= 0) s.relRot = *(FRotator*)(p + g_offRelRot);
    s.bone = g_offBone >= 0 ? *(int*)(p + g_offBone) : 0;
    s.moved = false;

    static int logged = 0;
    if (logged < 3 && scaleOverride <= 0.0f) {
        ++logged;
        float dx = s.loc.X - loc.X, dy = s.loc.Y - loc.Y, dz = s.loc.Z - loc.Z;
        Log("3P weapon: game has it %.0f units from your hand (bone name %d); moving it %s",
            sqrtf(dx * dx + dy * dy + dz * dz), s.bone, g_cfg.thirdPersonMove ? "with SetLocation" : "by writing memory only");
    }
    if (g_offBone >= 0) *(int*)(p + g_offBone) = 0;          // NAME_None: not on a bone while we draw it
    if (g_cfg.thirdPersonMove && SaneV(loc)) {
        struct { FVector v; int ret; uint8_t pad[32]; } pl = {}; pl.v = loc;
        struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = rot;
        s.moved = CallFn(a, "SetLocation", g_nmSetLoc, &pl);
        if (s.moved) CallFn(a, "SetRotation", g_nmSetRot, &pr);
    }
    if (SaneV(loc)) { *(FVector*)(p + g_offLocation) = loc; *(FRotator*)(p + g_offRotation) = rot; }
}

static void TP_End(void* a, const TPSaved& s)
{
    uint8_t* p = (uint8_t*)a;
    if (s.moved) {
        struct { FVector v; int ret; uint8_t pad[32]; } pl = {}; pl.v = s.loc;
        struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = s.rot;
        CallFn(a, "SetLocation", g_nmSetLoc, &pl);
        CallFn(a, "SetRotation", g_nmSetRot, &pr);
    }
    *(FVector*)(p + g_offLocation) = s.loc; *(FRotator*)(p + g_offRotation) = s.rot;
    if (g_offRelLoc >= 0) *(FVector*) (p + g_offRelLoc) = s.relLoc;
    if (g_offRelRot >= 0) *(FRotator*)(p + g_offRelRot) = s.relRot;
    if (g_offBone >= 0) *(int*)(p + g_offBone) = s.bone;
    if (g_offScale >= 0 && s.scale > 0.001f && s.scale < 1000.0f) {
        struct { float v; uint8_t pad[16]; } ps = {}; ps.v = s.scale;
        CallFn(a, "SetDrawScale", g_nmSetScale, &ps);
        *(float*)(p + g_offScale) = s.scale;
    }
}
// ---- your own body: the player pawn drawn under the headset, head bone shrunk away.
void* Motion_BodyPawn();
bool  VR_GetHeadView(FVector& loc, FRotator& rot);
static int g_nmBoneLoc = -1, g_nmBoneScale = -1, g_nmBodyRot = -1;

static int NameOf(const char* s) { int n = -1; if (pFNameCtor) pFNameCtor(&n, nullptr, s, 1); return n; }

bool UE2_GetBoneLocation(void* actor, const char* bone, FVector& out)
{
    struct { int name; uint8_t space; uint8_t pad0[3]; FVector ret; uint8_t pad[32]; } p = {};
    p.name = NameOf(bone);
    if (!CallFn(actor, "GetBoneLocation", g_nmBoneLoc, &p)) return false;
    out = p.ret;
    return out.X == out.X;
}
static void SetBoneScale(void* actor, const char* bone, float scale)
{
    struct { int name; float scale; uint8_t pad[32]; } p = {};
    p.name = NameOf(bone); p.scale = scale;
    CallFn(actor, "SetBoneScale", g_nmBoneScale, &p);
}

static void LogBones(void* pawn)
{
    static void* done = nullptr;
    if (done == pawn) return;
    done = pawn;
    FVector base = *(FVector*)((uint8_t*)pawn + g_offLocation);
    FRotator r = *(FRotator*)((uint8_t*)pawn + g_offRotation);
    float yaw = (float)(int16_t)(r.Yaw & 0xFFFF) * (3.14159265f / 32768.0f);
    float cy = cosf(yaw), sy = sinf(yaw);
    static const char* names[] = { "pelvis", "spine1", "spine2", "spine3", "neck", "head", "Eye",
        "shoulder_L", "elbow_L", "elbow_L2", "forearm_L", "hand_L", "wrist_L", "weaponAttach_L",
        "shoulder_R", "elbow_R", "elbow_R2", "forearm_R", "hand_R", "wrist_R", "weaponAttach_R",
        "clavicle_L", "clavicle_R", "upperarm_L", "upperarm_R", "hip_L", "hip_R", "knee_L", "knee_R" };
    char cls[96] = ""; UE2_ClassName(pawn, cls, sizeof(cls));
    Log("Body: skeleton of %s (units from the body origin: forward, right, up)", cls);
    FVector first = {}; bool haveFirst = false; int found = 0;
    for (const char* n : names) {
        FVector b;
        if (!UE2_GetBoneLocation(pawn, n, b)) { Log("Body: GetBoneLocation not available"); return; }
        float dx = b.X - base.X, dy = b.Y - base.Y, dz = b.Z - base.Z;
        float f = dx * cy + dy * sy, rt = -dx * sy + dy * cy;
        bool same = haveFirst && fabsf(b.X - first.X) < 0.01f && fabsf(b.Y - first.Y) < 0.01f && fabsf(b.Z - first.Z) < 0.01f;
        if (!haveFirst) { first = b; haveFirst = true; }
        Log("Body:   %-15s %7.1f %7.1f %7.1f%s", n, f, rt, dz, same ? "   (same as pelvis - probably no such bone)" : "");
        if (!same) ++found;
    }
    Log("Body: %d bones answered", found);
}

// ---- small vector / rotation helpers for the arm solver (Unreal units and rotators)
struct BV { float x, y, z; };
static BV    bv(float x, float y, float z) { BV r = { x, y, z }; return r; }
static BV    bv(const FVector& v) { return bv(v.X, v.Y, v.Z); }
static BV    badd(BV a, BV b) { return bv(a.x + b.x, a.y + b.y, a.z + b.z); }
static BV    bsub(BV a, BV b) { return bv(a.x - b.x, a.y - b.y, a.z - b.z); }
static BV    bmul(BV a, float s) { return bv(a.x * s, a.y * s, a.z * s); }
static float bdot(BV a, BV b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static BV    bcross(BV a, BV b) { return bv(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static float blen(BV a) { return sqrtf(bdot(a, a)); }
static BV    bnorm(BV a) { float l = blen(a); return l > 1e-5f ? bmul(a, 1.0f / l) : bv(1, 0, 0); }
static const float kU2R = 3.14159265f / 32768.0f;
struct Axes { BV X, Y, Z; };
static Axes RotAxes(const FRotator& r)
{
    float cp = cosf(r.Pitch * kU2R), sp = sinf(r.Pitch * kU2R);
    float cy = cosf(r.Yaw * kU2R),   sy = sinf(r.Yaw * kU2R);
    float cr = cosf(r.Roll * kU2R),  sr = sinf(r.Roll * kU2R);
    Axes a;
    a.X = bv(cp * cy, cp * sy, sp);
    a.Y = bv(sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp);
    a.Z = bv(-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp);
    return a;
}
static int R16(float rad) { return (int)lrintf(rad / kU2R) & 0xFFFF; }
static FRotator AxesRot(const Axes& a)
{
    FRotator r;
    r.Pitch = R16(atan2f(a.X.z, sqrtf(a.X.x * a.X.x + a.X.y * a.X.y)));
    r.Yaw   = R16(atan2f(a.X.y, a.X.x));
    r.Roll  = R16(atan2f(-a.Y.z, a.Z.z));
    return r;
}
// rotate v about unit axis k by angle (Rodrigues)
static BV BRot(BV v, BV k, float ang)
{
    float c = cosf(ang), s = sinf(ang);
    return badd(badd(bmul(v, c), bmul(bcross(k, v), s)), bmul(k, bdot(k, v) * (1 - c)));
}
// shortest rotation taking unit a to unit b, applied to the axes
static Axes ArcRotate(const Axes& in, BV a, BV b)
{
    BV k = bcross(a, b); float s = blen(k), c = bdot(a, b);
    if (s < 1e-5f) return in;
    k = bmul(k, 1.0f / s);
    float ang = atan2f(s, c);
    Axes o = { BRot(in.X, k, ang), BRot(in.Y, k, ang), BRot(in.Z, k, ang) };
    return o;
}
static int g_nmBoneRot = -1, g_nmSetBoneRot = -1;
static bool GetBoneRot(void* actor, const char* bone, FRotator& out)
{
    struct { int name; uint8_t space; uint8_t pad0[3]; FRotator ret; uint8_t pad[32]; } p = {};
    p.name = NameOf(bone);
    if (!CallFn(actor, "GetBoneRotation", g_nmBoneRot, &p)) return false;
    out = p.ret; return true;
}
bool UE2_GetBoneRotation(void* actor, const char* bone, FRotator& out) { return GetBoneRot(actor, bone, out); }   // world space
static void SetBoneRot(void* actor, const char* bone, const FRotator& r, uint8_t space)
{
    struct { int name; FRotator rot; uint8_t space; uint8_t pad[32]; } p = {};
    p.name = NameOf(bone); p.rot = r; p.space = space;
    CallFn(actor, "SetBoneRotation", g_nmSetBoneRot, &p);
}
static int g_nmSetBoneLoc = -1;
static void SetBoneLoc(void* actor, const char* bone, BV v, uint8_t space)
{
    struct { int name; FVector t; uint8_t space; uint8_t pad[32]; } p = {};
    p.name = NameOf(bone); p.t.X = v.x; p.t.Y = v.y; p.t.Z = v.z; p.space = space;
    CallFn(actor, "SetBoneLocation", g_nmSetBoneLoc, &p);
}
static bool BoneB(void* a, const char* n, BV& out) { FVector v; if (!UE2_GetBoneLocation(a, n, v)) return false; out = bv(v); return true; }

// ---- a bone turned AND placed by one bone controller (the full body's arms made longer to reach your hands). The
// script's SetBoneRotation and SetBoneLocation each give a bone a controller of its own, and the second replaces the
// first (one a bone) - but the engine's controller (FBoneDirector) carries both: a matrix, whose axes turn the bone and
// whose origin places it, and a flag for each. It's built here as execSetBoneRotation builds it - the engine's own
// FMatrix from the same rotator, world space, no blend and no turning speed limit (-1, -1) - with the bone's world place
// as that matrix's origin and the place flag set as well, and handed to USkeletalMeshInstance::SetBonePlace as the
// script's functions hand theirs. The engine applies it bone by bone as it builds the skeleton (ApplyAnimation): the
// bone's axes from the matrix, its place from the matrix's origin, both brought from the world into the mesh's space -
// so every bone below it follows. Checked end to end (the bone read back where it was put) the first times it's used.
struct BoneDirector {
    int32_t bone, bone2;              // 0x80000000 | the bone's name (its index in the name table: the engine looks it up); 0
    float   m[16];                    // FMatrix(rotator, origin): the axes as its rows, the origin as its last row
    uint8_t place, turn, scale, pad;  // what it sets
    int32_t meshSpace;                // 0: the matrix is in world space (SPACE_Global)
    float   alpha, rate;              // -1, -1, as the script's functions set them
};
static_assert(sizeof(BoneDirector) == 0x58, "the engine's FBoneDirector is 0x58 bytes");
typedef void*    (__fastcall *FMatrixRotOrg_t)(void* self, void* edx, const FRotator* r, const FVector* origin);
typedef uint32_t (__fastcall *SetBonePlace_t)(void* inst, void* edx, const BoneDirector* d);
struct NameTable { void** data; int num; };      // (this engine's TArray: its data and a 29-bit count)
static FMatrixRotOrg_t pFMatrixRotOrg = nullptr;   // Core: FMatrix::FMatrix(const FRotator&, const FVector&)
static SetBonePlace_t  pSetBonePlace  = nullptr;   // Engine: USkeletalMeshInstance::SetBonePlace(const FBoneDirector&)
static NameTable*      g_names        = nullptr;   // Core: FName::Names
static bool            g_placeBad     = false;     // an arm's bones weren't where they were put (twice running): the arms
                                                   //  keep their own length - until a new mesh or level, or a setting changes
static int             g_placeLatches = 0;         // ...that many times (the third time: for the rest of the session)
static int             g_placeChecked[2] = { 0, 0 };   // each arm's checks since then (the first three made longer)
static bool            g_placeAgain[2] = { false, false };   // ...its last check missed: checked again the next time
static int             g_placeMisses = 0;          // ...misses running (two: placing off)
static const char*     g_noPlace[8];               // bones this mesh can't have placed (their arm keeps its length)
static int             g_nNoPlace = 0;
static bool CanPlaceBones() { return pFMatrixRotOrg && pSetBonePlace && g_names && !g_placeBad; }
static bool BoneNoPlace(const char* bone) { for (int i = 0; i < g_nNoPlace; ++i) if (g_noPlace[i] == bone) return true; return false; }
// A new mesh or level, or a setting that bears on it: placing bones is tried afresh (unless it failed three times).
static void PlaceRetry()
{
    g_nNoPlace = 0; g_placeChecked[0] = g_placeChecked[1] = 0; g_placeAgain[0] = g_placeAgain[1] = false; g_placeMisses = 0;
    if (g_placeBad && g_placeLatches < 3) { g_placeBad = false; Log("Body arms: trying again to make them longer when your hand is out of reach"); }
}
// The actor's skeletal mesh instance (Actor.MeshInstance, a SkeletalMeshInstance) - else null.
static void* SkelMeshInstance(void* actor)
{
    static int off = -2;
    if (off == -2) {
        off = UE2_PropOffsetIn("Actor", "MeshInstance");
        if (off < 0x28 || off > 0x2000) off = -1;
        Log("Body: Actor.MeshInstance %s", off > 0 ? "found" : "NOT found - the full body's arms keep their own length");
    }
    if (off < 0 || !actor || IsBadReadPtr((uint8_t*)actor + off, 4)) return nullptr;
    void* mi = *(void**)((uint8_t*)actor + off);
    if (!mi || !LooksLikeUObject(mi)) return nullptr;
    static void* lastMi = nullptr; static unsigned lastGen = 0; static bool lastOk = false;   // (its class: once per instance)
    if (mi != lastMi || lastGen != UE2_ObjectsGen()) {
        char cls[64] = ""; UE2_ClassName(mi, cls, sizeof(cls));
        lastMi = mi; lastGen = UE2_ObjectsGen(); lastOk = strcmp(cls, "SkeletalMeshInstance") == 0;
        g_nNoPlace = 0;                                           // (a new instance: its bones are tried afresh)
        static int logs = 0;
        if (!lastOk && logs++ < 3) Log("Body: its mesh instance is a %s, not a SkeletalMeshInstance - its arms keep their own length", cls);
    }
    return lastOk ? mi : nullptr;
}
// A bone's name as the engine's controllers carry it: 0x80000000 | its index in the name table (0: not to be had).
static int32_t DirectorBone(const char* bone)
{
    int n = NameOf(bone);
    if (!g_names || n == -1 || n == 0) return 0;
    void* e = (void*)(uintptr_t)(uint32_t)n;                      // (this engine's FName is its FNameEntry)
    if (IsBadReadPtr(e, 4) || IsBadReadPtr(g_names, sizeof(NameTable))) return 0;
    int idx = *(int*)e, num = (int)((uint32_t)g_names->num << 3) >> 3;
    if (idx <= 0 || idx >= num || IsBadReadPtr(g_names->data + idx, 4) || g_names->data[idx] != e) return 0;
    return (int32_t)(0x80000000u | (uint32_t)idx);
}
static bool SetBoneTurnPlace(void* actor, const char* bone, const FRotator& r, BV at)
{
    if (!CanPlaceBones() || BoneNoPlace(bone)) return false;
    void* mi = SkelMeshInstance(actor);
    if (!mi) return false;
    int32_t b = DirectorBone(bone);
    bool ok = false;
    if (b) {
        BoneDirector d; memset(&d, 0, sizeof(d));
        d.bone = b;
        FVector o; o.X = at.x; o.Y = at.y; o.Z = at.z;
        pFMatrixRotOrg(d.m, nullptr, &r, &o);
        d.place = 1; d.turn = 1; d.meshSpace = 0; d.alpha = -1.0f; d.rate = -1.0f;
        ok = (pSetBonePlace(mi, nullptr, &d) & 0xFF) != 0;   // (false: the mesh has no such bone)
    }
    if (!ok) {                                       // (that bone, on this mesh: only turned from now on)
        if (g_nNoPlace < 8) g_noPlace[g_nNoPlace++] = bone;
        static int logs = 0;
        if (logs++ < 6) Log("Body arms: %s can't be turned and placed (%s) - it's only turned%s", bone,
                            !b ? "its name isn't in the engine's name table" : "the mesh doesn't take it",
                            strstr(bone, "forearm") ? "" : ", and its arm keeps its own length");
    }
    return ok;
}

// ---- your whole body (ShowBody): the game's own commando - your pawn's skeletal mesh, playing the game's own
// animations (standing, walking, running, crouching) - drawn under your headset and posed to you through the engine's
// bone controllers (SetBoneRotation in world space, cleared again right after the draw, so the game never sees it):
//   - neck: a fixed point in your head's frame (BodyBack behind and NeckDrop below your eyes); the head shrunk away;
//   - feet: where the game's animation has them, under a point that stays put while you lean or reach and catches up
//     (a step) once your neck is 22 cm away from it, or straight away while you move;
//   - hips: as high as the spine lets them from your neck, and no higher than the legs reach from the feet - crouch
//     for real and the knees bend (two-bone leg solve towards the front, feet as the animation has them);
//   - spine turned to reach your neck, shoulders square to the body's facing, which follows your head with a 40
//     degree dead zone (and at once while you move);
//   - arms: shoulder -> elbow -> wrist to the wrist of the hand RCVR draws (the glove, or the game's own hand round
//     the gun: Hands_WristPose), the forearm ending 1 unit inside its cuff, the elbow on the side the forearm leaves
//     the cuff, the forearm turned with the hand; the body's own hands are shrunk away inside the gloves.
struct GunPose { bool valid; FVector loc; FRotator rot; FVector relLoc; FRotator relRot; };
static void RenderMoved(void* a);
static int g_offSM = -2, g_offSkins = -2, g_offRenderRev = -2, g_nmSetSM = -1;   // (Actor.StaticMesh / Skins / RenderRevision)
static void LearnMeshOffsets();
static BV AxApply(const Axes& from, const Axes& to, BV v)   // rotation taking frame 'from' onto frame 'to'
{
    return badd(badd(bmul(to.X, bdot(v, from.X)), bmul(to.Y, bdot(v, from.Y))), bmul(to.Z, bdot(v, from.Z)));
}
static Axes AxesXform(const Axes& f0, const Axes& f1, const Axes& a) { Axes o = { AxApply(f0, f1, a.X), AxApply(f0, f1, a.Y), AxApply(f0, f1, a.Z) }; return o; }
// An orthonormal frame from an up and a right direction (up kept as it is).
static Axes FrameUR(BV up, BV right)
{
    Axes f; f.Z = bnorm(up);
    BV r = bsub(right, bmul(f.Z, bdot(right, f.Z)));
    if (blen(r) < 1e-4f) { r = bcross(f.Z, bv(1, 0, 0)); if (blen(r) < 1e-4f) r = bv(0, 1, 0); }
    f.Y = bnorm(r); f.X = bcross(f.Y, f.Z);
    return f;
}
// The middle joint (elbow, knee) of a two-bone chain from S towards T (T pulled into reach), bent towards 'pole'.
static BV TwoBone(BV S, BV& T, float a, float b, BV pole)
{
    BV d = bsub(T, S); float dl = blen(d);
    float maxR = (a + b) * 0.999f, minR = fabsf(a - b) + 1.0f;
    if (dl < 1e-3f) { d = bv(0, 0, -1); dl = 1e-3f; }
    if (dl > maxR) { T = badd(S, bmul(bnorm(d), maxR)); dl = maxR; }
    if (dl < minR) { T = badd(S, bmul(bnorm(d), minR)); dl = minR; }
    BV n = bnorm(bsub(T, S));
    BV pl = bsub(pole, bmul(n, bdot(pole, n)));
    if (blen(pl) < 1e-3f) { pl = bcross(n, bv(0, 0, 1)); if (blen(pl) < 1e-3f) pl = bv(1, 0, 0); }
    pl = bnorm(pl);
    float along = (a * a - b * b + dl * dl) / (2 * dl), h = sqrtf(fmaxf(0.0f, a * a - along * along));
    return badd(badd(S, bmul(n, along)), bmul(pl, h));
}
static bool BoneAx(void* a, const char* n, Axes& out) { FRotator r; if (!GetBoneRot(a, n, r)) return false; out = RotAxes(r); return true; }
// The bones posed for this draw (cleared after it) - and what each was given, so the second eye's draw repeats the
// first eye's pose exactly (it's solved once a frame). The engine keeps one controller per bone (a scale replaces a
// rotation set on the same bone; a bone turned and placed has both in one) and SPACE_Clear removes it, whatever it is.
static const int kBodyMaxSet = 64;           // (the spine, arms, legs and head, and each hand's wrist and 15 finger bones)
static const char* g_bodySet[kBodyMaxSet];
static FRotator    g_bodyRotV[kBodyMaxSet];
static float       g_bodySclV[kBodyMaxSet];
static BV          g_bodyAtV[kBodyMaxSet];
static uint8_t     g_bodyKind[kBodyMaxSet];  // 0 turned, 1 scaled, 2 turned and placed
static int g_nBodySet = 0;
static int BodySlot(const char* bone)
{
    for (int i = 0; i < g_nBodySet; ++i) if (g_bodySet[i] == bone) return i;
    if (g_nBodySet >= kBodyMaxSet) return -1;
    g_bodySet[g_nBodySet] = bone;
    return g_nBodySet++;
}
static void BodySetRot(void* pawn, const char* bone, const FRotator& r)
{
    int i = BodySlot(bone);
    if (i < 0) return;
    SetBoneRot(pawn, bone, r, 0);
    g_bodyRotV[i] = r; g_bodyKind[i] = 0;
}
static void BodySet(void* pawn, const char* bone, const Axes& a) { BodySetRot(pawn, bone, AxesRot(a)); }
// Turned and placed (an arm made longer): false if it can't be - then it's only turned.
static bool BodySetRotAt(void* pawn, const char* bone, const FRotator& r, BV at)
{
    int i = BodySlot(bone);
    if (i < 0) return false;
    if (!SetBoneTurnPlace(pawn, bone, r, at)) { SetBoneRot(pawn, bone, r, 0); g_bodyRotV[i] = r; g_bodyKind[i] = 0; return false; }
    g_bodyRotV[i] = r; g_bodyAtV[i] = at; g_bodyKind[i] = 2;
    return true;
}
static bool BodySetAt(void* pawn, const char* bone, const Axes& a, BV at) { return BodySetRotAt(pawn, bone, AxesRot(a), at); }
static void BodyScale(void* pawn, const char* bone, float scale)        // (the head, the body's own hands: shrunk away)
{
    int i = BodySlot(bone);
    if (i < 0) return;
    SetBoneScale(pawn, bone, scale);
    g_bodySclV[i] = scale; g_bodyKind[i] = 1;
}
static void BodyClearAll(void* pawn)
{
    FRotator z = { 0, 0, 0 };
    for (int i = 0; i < g_nBodySet; ++i) SetBoneRot(pawn, g_bodySet[i], z, 2);   // SPACE_Clear
    g_nBodySet = 0;
}
static const char* const kArmBones[2][8] = {
    { "shoulder_L", "elbow_L", "forearm_L", "wrist_L", "middle_L1", "index_L1", "pinky_L1", "clavicle_L" },
    { "shoulder_R", "elbow_R", "forearm_R", "wrist_R", "middle_R1", "index_R1", "pinky_R1", "clavicle_R" } };
static const char* const kLegBones[2][3] = { { "hip_L", "knee_L", "ankle_L" }, { "hip_R", "knee_R", "ankle_R" } };
static Axes AxRot(const Axes& a, BV k, float ang) { Axes o = { BRot(a.X, k, ang), BRot(a.Y, k, ang), BRot(a.Z, k, ang) }; return o; }
// The forearm armour turns with your hand as the commando's own rig turns it: its twist bone (half way down the
// forearm) 0.6 of the hand's turn from 'thumb up', never more than 45 degrees (as far as the game's own animations take
// it). Your hand's turn is measured at the elbow's hinge as the arm is posed (the back of a thumb-up hand faces out along
// it), and the twist bone is set that far round from the elbow bone. (It was the turn from the animation's own hand, 0.6
// of the way: but the game's left hand is turned some 150 degrees from thumb up - round under the gun's barrel - so the
// half-way-round point, where that measure went the other way round and the forearm armour flipped over, was your left
// hand just past thumb up.) Past what a wrist turns - your thumb pointing down, as the arm is posed - it eases back to
// none, so there's no jump even there; and so it does as the back of your hand comes round to lie along the forearm as
// posed (the hand bent right back or down at the wrist - or the elbow still swinging across, see BodyArm), where its turn
// can't be read. And it turns no faster than the elbow may swing round the arm (maxStep degrees a frame, from 'last' if
// haveLast), so even those quick changes are a turn, not a jump. u: the upper arm's way, d: the forearm's (shoulder ->
// elbow -> wrist); Ae, Af: the elbow and twist bones' axes as they now are; back: the back of your hand. tw: the twist
// bone's turn about d (radians) from where it is; phi: your hand's turn from thumb up (degrees), if 'read'; last: the
// twist bone's turn from the elbow bone (degrees), last frame's in, this frame's out.
static bool ForearmTwist(int side, BV u, BV d, const Axes& Ae, const Axes& Af, BV back, float& tw, float& phi, bool& read,
                         float& last, bool haveLast, float maxStep)
{
    BV h = bcross(u, d);
    BV c = bsub(back, bmul(d, bdot(back, d)));
    float across = blen(c) / fmaxf(blen(back), 1e-6f);          // (1: your hand's back square across the forearm)
    float want = 0.0f;
    phi = 0.0f;
    // (no hinge - the arm straight or folded flat - or the turn unreadable: the twist bone lies as the elbow bone does)
    read = blen(h) > 1e-3f && across > 0.2f;
    if (read) {
        BV ref = bnorm(side ? bmul(h, -1.0f) : h);               // (the back of a thumb-up hand: the right's the other way)
        phi = atan2f(bdot(bcross(ref, c), d), bdot(ref, c)) * 57.29578f;
        float a = fabsf(phi);
        want = fminf(0.6f * a, 45.0f);
        if (a > 135.0f) want *= (180.0f - a) / 45.0f;            // (past a wrist's turn: back to none at thumb down)
        if (across < 0.5f) want *= (across - 0.2f) / 0.3f;       // (the back coming round along the forearm: to none)
        if (phi < 0.0f) want = -want;
    }
    if (haveLast) want = fminf(fmaxf(want, last - maxStep), last + maxStep);
    last = want;
    // the twist bone's own turn from the elbow bone's, about the forearm - on the axis after the one the bone lies along,
    // always the same one (the rig has the twist bone lying as the elbow bone does, untwisted)
    const BV* e[3] = { &Ae.X, &Ae.Y, &Ae.Z };
    const BV* f[3] = { &Af.X, &Af.Y, &Af.Z };
    int along = 0;
    for (int i = 1; i < 3; ++i) if (fabsf(bdot(*e[i], d)) > fabsf(bdot(*e[along], d))) along = i;
    int best = (along + 1) % 3;
    BV pe = bsub(*e[best], bmul(d, bdot(*e[best], d))), pf = bsub(*f[best], bmul(d, bdot(*f[best], d)));
    if (blen(pe) < 1e-3f || blen(pf) < 1e-3f) return false;
    float psi = atan2f(bdot(bcross(pe, pf), d), bdot(pe, pf)) * 57.29578f;
    tw = (want - psi) * 0.0174533f;
    return true;
}
// The elbow's swing round the arm (BodyArm): its way out from the shoulder-wrist line last frame, in the chest's axes
// (forward, right, up), and how often it was held to its swing (for the log).
static bool     g_swingOk[2] = { false, false };
static BV       g_swing[2];
static double   g_swingT[2] = { 0.0, 0.0 };                     // (when it was kept)
static bool     g_swingHolding[2] = { false, false };
static unsigned g_swingHeld[2] = { 0, 0 };
// ...and the forearm's twist bone's turn from the elbow bone (ForearmTwist's 'want', degrees) last frame, and when.
static float    g_twistLast[2] = { 0.0f, 0.0f };
static double   g_twistT[2] = { -1.0, -1.0 };
// How far your hands turned from thumb up, and how often an elbow swung across - each minute, a line to check them by.
static double BodyNow();
static void ForearmNote(int side, float phi, bool read)
{
    static double since = 0.0; static unsigned n[2], nr[2], past[2]; static float lo[2], hi[2]; static int logs = 0;
    double now = BodyNow();
    if (since == 0.0 || now - since > 120.0) {                   // (the first, or after a long while without the body)
        since = now; n[0] = n[1] = nr[0] = nr[1] = past[0] = past[1] = 0; g_swingHeld[0] = g_swingHeld[1] = 0;
    }
    ++n[side];
    if (read) {
        if (nr[side] == 0) lo[side] = hi[side] = phi;
        ++nr[side];
        lo[side] = fminf(lo[side], phi); hi[side] = fmaxf(hi[side], phi);
        if (fabsf(phi) > 135.0f) ++past[side];
    }
    if (now - since < 60.0) return;
    if (logs < 30 && n[0] + n[1] > 0) {
        ++logs;
        char sd[2][96];
        for (int s = 0; s < 2; ++s) {
            if (nr[s]) snprintf(sd[s], sizeof(sd[s]), "%+.0f..%+.0f deg (%.0f%% past a wrist's turn, %.0f%% unreadable)", lo[s], hi[s],
                                100.0f * (float)past[s] / (float)n[s], 100.0f * (float)(n[s] - nr[s]) / (float)n[s]);
            else snprintf(sd[s], sizeof(sd[s]), n[s] ? "unreadable" : "not posed");
        }
        Log("Body arms, the last minute: your hands' turn from thumb up at the elbow (the forearm armour 0.6 of it, at most 45 deg) - left %s, right %s; "
            "an elbow swung across round its arm (held to 600 deg/s) - left %u times, right %u", sd[0], sd[1], g_swingHeld[0], g_swingHeld[1]);
    }
    since = now; n[0] = n[1] = nr[0] = nr[1] = past[0] = past[1] = 0; g_swingHeld[0] = g_swingHeld[1] = 0;
}
// An arm made longer to reach your hand: by how much (k: times its own length), and where its elbow and wrist were put.
struct ArmStretch { bool on; float k, by; BV elbow, wrist; };   // (by: units longer)
// One arm to the wrist T of your hand (fore: from there towards the elbow; back: the back of your hand). clav: the
// collarbone's swing towards the hand (degrees, eased towards what's needed by 'ease' a frame). stretchMax: how much
// longer than its own the arm may be made when your hand is further than it reaches (1: never) - both its bones alike,
// the elbow and the forearm's twist bone placed along it (each turned and placed); the wrist's place then comes back in
// 'st' (its turn is the hand's: set with it - by BodyHandSet, or here for a hand of its own with the gloves off).
// swingMax: how far the elbow may swing round the arm this frame (radians; pi or more: anywhere).
static bool g_armHingeOk[2] = { false, false };     // the elbow's hinge, in the upper arm's and the elbow's own axes
static BV   g_armHingeU[2], g_armHingeE[2];
static bool BodyArm(void* pawn, int side, BV T, BV fore, BV back, BV bodyF, BV bodyR, float& clav, float ease, bool ownHand,
                    float* shortOut = nullptr, float stretchMax = 1.0f, ArmStretch* st = nullptr, float swingMax = 10.0f)
{
    if (st) st->on = false;
    const char* const* n = kArmBones[side];
    BV S, E0, W0;
    if (!BoneB(pawn, n[0], S) || !BoneB(pawn, n[1], E0) || !BoneB(pawn, n[3], W0)) return false;
    float a = blen(bsub(E0, S)), b = blen(bsub(W0, E0));
    if (a < 5 || b < 5 || a > 150 || b > 150) return false;
    // reaching further than the arm: the collarbone swings the shoulder towards the hand (up to 20 degrees)
    {
        BV C; Axes Ac;
        if (BoneB(pawn, n[7], C) && BoneAx(pawn, n[7], Ac)) {
            BV cs = bsub(S, C), ct = bsub(T, C), k = bcross(cs, ct);
            if (blen(k) > 1e-3f && blen(cs) > 2.0f) {
                k = bnorm(k);
                float need = 0.0f;
                if (blen(bsub(T, S)) > (a + b) * 0.97f) {
                    float bestD = blen(bsub(T, S));
                    for (float ph = 1.0f; ph <= 20.01f; ph += 1.0f) {
                        float d = blen(bsub(T, badd(C, BRot(cs, k, ph * 0.0174533f))));
                        if (d < bestD - 0.02f) { bestD = d; need = ph; }
                    }
                }
                clav += (need - clav) * ease;
                if (clav > 0.2f) {
                    BodySet(pawn, n[7], AxRot(Ac, k, clav * 0.0174533f));
                    if (!BoneB(pawn, n[0], S) || !BoneB(pawn, n[1], E0) || !BoneB(pawn, n[3], W0)) return false;
                }
            } else clav = 0.0f;
        }
    }
    Axes As0, Ae0;
    if (!BoneAx(pawn, n[0], As0) || !BoneAx(pawn, n[1], Ae0)) return false;
    float reach = blen(bsub(T, S));
    // further than the arm reaches (the collarbone's swing too): made that much longer, up to stretchMax times its length
    float k = 1.0f;
    if (BoneNoPlace(n[1]) || BoneNoPlace(n[3])) stretchMax = 1.0f;   // (its elbow or wrist can't be placed on this mesh)
    if (stretchMax > 1.0f && reach > (a + b) * 0.999f) k = fminf(reach / ((a + b) * 0.999f), stretchMax);
    bool stretched = k > 1.0005f;
    float a2 = a * k, b2 = b * k;
    // the elbow: on the side the forearm leaves your hand's cuff (a little down and out as well, for a straight arm)
    float out = side ? 1.0f : -1.0f;
    BV Ep = badd(T, bmul(fore, b2));
    BV pole = badd(bnorm(bsub(Ep, S)), bmul(bnorm(badd(badd(bv(0, 0, -1.0f), bmul(bodyR, 0.6f * out)), bmul(bodyF, -0.3f))), 0.35f));
    // ...swinging round the arm (about the line from the shoulder to your wrist) no faster than swingMax this frame, and
    // pulled a little towards where it was. Where the forearm's way and that lean down and out pull opposite ways - your
    // elbow up or in a little - the side it goes to changes over all at once, and the whole arm turned over in a frame
    // there; now it changes sides less often (not over a hair) and swings across when it does (in a third of a second at
    // most). The last frame's way is kept in the chest's axes, so the body turning takes it along - and only from the
    // frame before (not after a gap: then it goes straight where it's pulled).
    double now = BodyNow();
    {
        BV nn = bsub(T, S);
        float nl = blen(nn);
        if (nl > 1e-3f) {
            nn = bmul(nn, 1.0f / nl);
            BV pp = bv(0, 0, 0);                                 // (last frame's way, across the line as it is now)
            bool prev = false;
            if (g_swingOk[side] && swingMax < 3.14f && now - g_swingT[side] < 0.2) {
                pp = badd(badd(bmul(bodyF, g_swing[side].x), bmul(bodyR, g_swing[side].y)), bv(0, 0, g_swing[side].z));
                pp = bsub(pp, bmul(nn, bdot(pp, nn)));
                if (blen(pp) > 1e-3f) { pp = bnorm(pp); prev = true; }
            }
            BV pw = prev ? badd(pole, bmul(pp, 0.3f)) : pole;
            BV pl = bsub(pw, bmul(nn, bdot(pw, nn)));
            bool got = blen(pl) > 1e-4f;
            if (got) pl = bnorm(pl);
            else if (prev) { pl = pp; got = true; }              // (pulled nowhere across the line: last frame's way)
            if (got) {
                bool held = false;
                if (prev) {
                    float ang = atan2f(bdot(bcross(pp, pl), nn), bdot(pp, pl));
                    if (fabsf(ang) > swingMax) { pl = BRot(pp, nn, ang > 0.0f ? swingMax : -swingMax); held = true; }
                }
                if (held && !g_swingHolding[side]) ++g_swingHeld[side];
                g_swingHolding[side] = held;
                g_swing[side] = bv(bdot(pl, bodyF), bdot(pl, bodyR), pl.z);
                g_swingOk[side] = true; g_swingT[side] = now;
                pole = pl;
            }
        }
    }
    BV T2 = T;                                   // (still out of reach: pulled in - the arm straight, pointing at your hand)
    BV E = TwoBone(S, T2, a2, b2, pole);
    if (shortOut) *shortOut = blen(bsub(T, T2));
    // the upper arm and the forearm (the elbow bone) turned to their new directions - and, the elbow being a hinge, the
    // plane the arm bends in taken from the animation's arm onto yours (each bone keeps the animation's roll about that
    // plane). The shortest turn from the animation's arm alone left the roll to chance a long way from that pose - the arm
    // raised, a punch, the hand turned - and twisted the bones round the arm: the armour on the back of the elbow (the
    // elbow bone's pad) swung round inside the arm and out again. The animation's hinge comes from its arm when it's bent
    // more than 15 degrees (kept in each bone's own axes for when it's nearly straight); yours from where the elbow went.
    BV u0 = bnorm(bsub(E0, S)), d0 = bnorm(bsub(W0, E0)), u1 = bnorm(bsub(E, S)), d1 = bnorm(bsub(T2, E));
    Axes As1 = ArcRotate(As0, u0, u1), Ae = ArcRotate(Ae0, d0, d1);
    if (g_cfg.bodyArmHinge) {
        BV h0 = bcross(u0, d0), h1 = bcross(u1, d1), h0U, h0E;
        bool known = false;
        if (blen(h0) > 0.26f) {
            h0 = bnorm(h0); h0U = h0E = h0; known = true;
            g_armHingeU[side] = bv(bdot(h0, As0.X), bdot(h0, As0.Y), bdot(h0, As0.Z));
            g_armHingeE[side] = bv(bdot(h0, Ae0.X), bdot(h0, Ae0.Y), bdot(h0, Ae0.Z));
            g_armHingeOk[side] = true;
        } else if (g_armHingeOk[side]) {
            BV l = g_armHingeU[side], m = g_armHingeE[side];
            h0U = badd(badd(bmul(As0.X, l.x), bmul(As0.Y, l.y)), bmul(As0.Z, l.z));
            h0E = badd(badd(bmul(Ae0.X, m.x), bmul(Ae0.Y, m.y)), bmul(Ae0.Z, m.z));
            known = blen(bcross(h0U, u0)) > 0.5f && blen(bcross(h0E, d0)) > 0.5f;   // (across each bone, as a hinge is)
        }
        if (known && blen(h1) > 0.02f) {
            h1 = bnorm(h1);
            As1 = AxesXform(FrameUR(u0, h0U), FrameUR(u1, h1), As0);
            Ae = AxesXform(FrameUR(d0, h0E), FrameUR(d1, h1), Ae0);
            static bool said[2];
            if (!said[side]) { said[side] = true; Log("Body arm %s: turned keeping the elbow's hinge (the animation's arm bent %.0f deg)", side ? "R" : "L",
                                                       asinf(fminf(1.0f, blen(bcross(u0, d0)))) * 57.2958f); }
        }
    }
    BodySet(pawn, n[0], As1);
    if (stretched) stretched = BodySetAt(pawn, n[1], Ae, E);    // (the elbow turned and placed: the upper arm longer -
    else BodySet(pawn, n[1], Ae);                                //  or, if it can't be, only turned)
    // the hand itself is shrunk away inside your glove - or, with the gloves off, it's your hand: lined up with it
    BV W1, M1, I1, P1; Axes Af1, Aw1;
    if (ownHand && BoneB(pawn, n[3], W1) && BoneB(pawn, n[4], M1) && BoneB(pawn, n[5], I1) && BoneB(pawn, n[6], P1)) {
        BV fing = bsub(M1, W1), across = bsub(I1, P1);
        BV bk = side ? bcross(across, fing) : bcross(fing, across);    // (engine axes: the back of the hand)
        if (blen(fing) > 1e-3f && blen(bk) > 1e-3f && BoneAx(pawn, n[3], Aw1)) {
            Axes Aw = AxesXform(FrameUR(fing, bk), FrameUR(bmul(fore, -1.0f), back), Aw1);
            if (stretched) BodySetAt(pawn, n[3], Aw, T2);        // (if it can't be placed: only turned)
            else BodySet(pawn, n[3], Aw);
        }
    }
    // the forearm armour turns with your hand (ForearmTwist: the twist bone between elbow and wrist)
    float tw, phi; bool read;
    bool twLast = swingMax < 3.14f && g_twistT[side] >= 0.0 && now - g_twistT[side] < 0.2;
    if (BoneAx(pawn, n[2], Af1) && ForearmTwist(side, u1, d1, Ae, Af1, back, tw, phi, read, g_twistLast[side], twLast, swingMax * 57.29578f)) {
        g_twistT[side] = now;
        Axes At = AxRot(Af1, d1, tw);
        BV F1;                                                   // (longer: the twist bone that much further from the elbow)
        if (stretched && BoneB(pawn, n[2], F1)) BodySetAt(pawn, n[2], At, badd(E, bmul(bsub(F1, E), k)));
        else BodySet(pawn, n[2], At);
        ForearmNote(side, phi, read);
    }
    if (st && stretched) { st->on = true; st->k = k; st->by = (k - 1.0f) * (a + b); st->elbow = E; st->wrist = T2; }
    static int logs[2];
    if (logs[side] < 2) {
        ++logs[side];
        BV W2; bool ok = BoneB(pawn, n[3], W2);
        char extra[48] = "";
        if (stretched) snprintf(extra, sizeof(extra), " (out of reach: the arm %.0f%% longer)", (k - 1.0f) * 100.0f);
        else if (reach > (a + b) * 0.999f) snprintf(extra, sizeof(extra), " (out of reach)");
        Log("Body arm %s: upper %.0f, forearm %.0f units; your wrist %.0f units from the shoulder%s; the body's wrist %.1f units from yours%s (collarbone %.0f deg)",
            side ? "R" : "L", a, b, reach, extra, ok ? blen(bsub(W2, T)) : -1.0f, stretched && st && !ownHand ? " before its hand is placed" : "", clav);
    }
    return true;
}

// ---- the body's own hands (BodyHands 1, 2): with the full body, its own hands at the ends of its arms instead of
// RCVR's gloves, posed as the gloves are - the free hand opening and closing from the controller's touch sensors, the
// gun hand in the game's own grip round each gun (from the same first-person poses as the gloves' grip meshes). The
// commando's hand is the very hand the first-person arms (so the gloves) are made of - the same bones, the same
// lengths, the same open and closed poses and grips (art.cpp reads them from the game's own files as it starts: until
// then, the gloves) - only at the body's size: it's posed in the glove's (or the grip mesh's) own frame, scaled about
// the glove's middle (your grip) or the gun's own frame.
// The engine is given each bone's world rotation. How a bone's axes carry its children - the exported skeleton's axes
// against the engine's - is worked out once from where the wrists' children are (a signed permutation M, children at
// bone + scale * axes * M * their place in the bone; the engine's axes as it reports them, or transposed), then checked
// end to end on the first hands posed. Any doubt and the gloves stay (or come back), with a line in the log.
struct BM { float m[9]; };                       // 3x3, row-major: a bone's axes are its columns X, Y, Z
static BM BmOf(const Axes& a) { BM r = { { a.X.x, a.Y.x, a.Z.x, a.X.y, a.Y.y, a.Z.y, a.X.z, a.Y.z, a.Z.z } }; return r; }
static Axes AxOf(const BM& r) { Axes a; a.X = bv(r.m[0], r.m[3], r.m[6]); a.Y = bv(r.m[1], r.m[4], r.m[7]); a.Z = bv(r.m[2], r.m[5], r.m[8]); return a; }
static BM BmCols(BV x, BV y, BV z) { BM r = { { x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z } }; return r; }
static BM BmRows(const float* m9) { BM r; memcpy(r.m, m9, sizeof(r.m)); return r; }
static BM BmMul(const BM& a, const BM& b)
{
    BM o;
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c)
        o.m[r * 3 + c] = a.m[r * 3] * b.m[c] + a.m[r * 3 + 1] * b.m[3 + c] + a.m[r * 3 + 2] * b.m[6 + c];
    return o;
}
static BM BmT(const BM& a) { BM o; for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) o.m[r * 3 + c] = a.m[c * 3 + r]; return o; }
static BM BmNeg(const BM& a) { BM o; for (int i = 0; i < 9; ++i) o.m[i] = -a.m[i]; return o; }
static BV BmV(const BM& a, BV v) { return bv(a.m[0] * v.x + a.m[1] * v.y + a.m[2] * v.z, a.m[3] * v.x + a.m[4] * v.y + a.m[5] * v.z, a.m[6] * v.x + a.m[7] * v.y + a.m[8] * v.z); }
static BM BmQ(const float q[4])                  // (x, y, z, w) quaternion -> matrix (as hands.cpp's QMat)
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    BM m = { { 1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
               2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
               2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y) } };
    return m;
}
static void QSlerpB(const float a[4], const float b0[4], float t, float o[4])
{
    float b[4] = { b0[0], b0[1], b0[2], b0[3] };
    float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (d < 0) { d = -d; for (int i = 0; i < 4; ++i) b[i] = -b[i]; }
    float ka, kb;
    if (d > 0.9995f) { ka = 1 - t; kb = t; }
    else { float th = acosf(d), sn = sinf(th); ka = sinf((1 - t) * th) / sn; kb = sinf(t * th) / sn; }
    float l = 0;
    for (int i = 0; i < 4; ++i) { o[i] = ka * a[i] + kb * b[i]; l += o[i] * o[i]; }
    l = 1.0f / sqrtf(l); for (int i = 0; i < 4; ++i) o[i] *= l;
}
// A rotator for any axes (AxesRot's roll goes wrong as the X axis nears straight up or down - a finger can point
// anywhere): pitch and yaw from X, the roll that then takes the unrolled Y onto this Y.
static FRotator AxesRotAny(const Axes& a)
{
    float pitch = atan2f(a.X.z, sqrtf(a.X.x * a.X.x + a.X.y * a.X.y)), yaw = atan2f(a.X.y, a.X.x);
    float sp = sinf(pitch), cp = cosf(pitch), sy = sinf(yaw), cy = cosf(yaw);
    BV Y0 = bv(-sy, cy, 0.0f), Z0 = bv(-sp * cy, -sp * sy, cp);
    FRotator r; r.Pitch = R16(pitch); r.Yaw = R16(yaw); r.Roll = R16(atan2f(-bdot(a.Y, Z0), bdot(a.Y, Y0)));
    return r;
}
// The finger bones of each hand (the glove's order: g_art.handBone 1 - 15), and each one's place in its parent - the left
// hand's as the game's model has it (art.cpp), the right hand's the same negated.
static const char* const kBHFinger[2][15] = {
  { "thumb_L1", "thumb_L2", "thumb_L3", "index_L1", "index_L2", "index_L3", "middle_L1", "middle_L2", "middle_L3", "ring_L1", "ring_L2", "ring_L3", "pinky_L1", "pinky_L2", "pinky_L3" },
  { "thumb_R1", "thumb_R2", "thumb_R3", "index_R1", "index_R2", "index_R3", "middle_R1", "middle_R2", "middle_R3", "ring_R1", "ring_R2", "ring_R3", "pinky_R1", "pinky_R2", "pinky_R3" },
};
static bool BhReady() { return (Art_Ready() & ART_GLOVE) != 0; }   // (the hand's bones and poses read from the game's files)
static BV BhLp(int side, int bone) { const float* p = g_art.handBone[1 + bone].lp; float k = side ? -1.0f : 1.0f; return bv(p[0] * k, p[1] * k, p[2] * k); }
static float BhForearm()                                 // the wrist's distance from the elbow, in model units (0: not read yet)
{
    if (!BhReady()) return 0.0f;
    const float* p = g_art.handBone[0].lp;
    return sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
}
struct BHConv { void* mesh; bool tried, ok, tr; BM M; };
static BHConv g_bhc = {};
static bool     g_bhBad = false;                 // the end-to-end check failed: the gloves again (until a setting changes)
static int      g_bhChecked = 0;                 // the cases checked end to end: bit (side * 2 + mirrored)
static bool     g_bhGrip[2] = { false, false };  // each hand's last pose was a gun grip (no knife drawn on it)
static uint64_t g_bhSizeFrame[2] = { 0, 0 };     // the frame each hand was last drawn at the body's size (its own hand),
static float    g_bhSize[2] = { 0, 0 };          //  and that size
static uint64_t g_bhFrame[2] = { 0, 0 };         // the frame each hand of the body's own was last posed in...
static float    g_bhScale = 0.0f;                // ...at this size (world units per model unit)...
static DWORD    g_bhMs = 0;                      // ...and when
static void* PawnMesh(void* pawn)
{
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetIn("Actor", "Mesh"); if (off < 0x28 || off > 0x2000) off = -1; }
    return (off > 0 && pawn && !IsBadReadPtr((uint8_t*)pawn + off, 4)) ? *(void**)((uint8_t*)pawn + off) : nullptr;
}
// A wrist's axes as the engine reports them, and where its five knuckles are from it (with their places in it).
static bool BhChildren(void* pawn, int side, BM& A, BV d[5], BV lp[5], float& s)
{
    Axes Aw; BV W;
    if (!BoneAx(pawn, kArmBones[side][3], Aw) || !BoneB(pawn, kArmBones[side][3], W)) return false;
    float sd = 0, sl = 0;
    for (int f = 0; f < 5; ++f) {
        BV c;
        if (!BoneB(pawn, kBHFinger[side][f * 3], c)) return false;
        d[f] = bsub(c, W); lp[f] = BhLp(side, f * 3); sd += blen(d[f]); sl += blen(lp[f]);
    }
    if (sd < 1.0f || sl < 1.0f) return false;
    s = sd / sl; A = BmOf(Aw);
    return true;
}
static float BhConvErr(const BM& Arep, bool tr, const BM& M, float s, const BV d[5], const BV lp[5])
{
    BM A = tr ? BmT(Arep) : Arep;
    float e = 0;
    for (int f = 0; f < 5; ++f) { BV r = bsub(bmul(BmV(A, BmV(M, lp[f])), s), d[f]); e += bdot(r, r); }
    return sqrtf(e / 5.0f);
}
static bool BhConvFind(void* pawn)
{
    void* mesh = PawnMesh(pawn);
    if (g_bhc.tried && g_bhc.mesh == mesh) return g_bhc.ok;
    memset(&g_bhc, 0, sizeof(g_bhc)); g_bhc.tried = true; g_bhc.mesh = mesh; g_bhChecked = 0;
    BM A[2]; BV d[2][5], lp[2][5]; float s[2];
    if (!BhChildren(pawn, 0, A[0], d[0], lp[0], s[0]) || !BhChildren(pawn, 1, A[1], d[1], lp[1], s[1])) {
        Log("Body hands: the hands' bones can't be read - your gloves stay"); return false;
    }
    static const int kPerm[6][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 } };
    float best = 1e30f; BM bestM = {}; bool bestT = false;
    for (int t = 0; t < 2; ++t) for (int p = 0; p < 6; ++p) for (int sg = 0; sg < 8; ++sg) {
        BM M = {};
        for (int i = 0; i < 3; ++i) M.m[i * 3 + kPerm[p][i]] = ((sg >> i) & 1) ? -1.0f : 1.0f;
        float e = BhConvErr(A[0], t != 0, M, s[0], d[0], lp[0]);
        if (e < best) { best = e; bestM = M; bestT = t != 0; }
    }
    float eR = BhConvErr(A[1], bestT, bestM, s[1], d[1], lp[1]);
    // and a knuckle's own child, from the knuckle's axes (the index finger's middle bone, left hand)
    float eK = 1e30f;
    {
        Axes Ak; BV K, K2;
        if (BoneAx(pawn, kBHFinger[0][3], Ak) && BoneB(pawn, kBHFinger[0][3], K) && BoneB(pawn, kBHFinger[0][4], K2)) {
            BM Ar = BmOf(Ak); if (bestT) Ar = BmT(Ar);
            eK = blen(bsub(bmul(BmV(Ar, BmV(bestM, BhLp(0, 4))), s[0]), bsub(K2, K)));
        }
    }
    float tol = 0.5f * s[0];                      // (half a model unit, at the body's size)
    g_bhc.ok = best < tol && eR < tol && eK < tol && fabsf(s[1] - s[0]) < 0.03f * s[0];
    g_bhc.tr = bestT; g_bhc.M = bestM;
    const float* m = bestM.m;
    Log("Body hands: the skeleton carries its bones as [%+.0f %+.0f %+.0f / %+.0f %+.0f %+.0f / %+.0f %+.0f %+.0f]%s - the wrists' "
        "knuckles within %.2f and %.2f units, a knuckle's child within %.2f (size %.3f / %.3f): %s",
        m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], bestT ? " (axes transposed)" : "", best, eR, eK, s[0], s[1],
        g_bhc.ok ? "the body's own hands are yours" : "NOT sure enough - your gloves stay");
    return g_bhc.ok;
}
// One hand of the body's own, posed: its wrist (place o, axes A), each finger bone's axes, and for the arm the way
// the forearm leaves the wrist and the back of the hand. s: the body's size (world units per model unit).
struct BHPose { BV o, fore, back; BM A; BM fing[15]; bool grip, mirrored; };
static float BmDet(const BM& a)
{
    const float* m = a.m;
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
}
static bool BodyHandPose(const HandFrame& h, int side, float s, BHPose& out)
{
    const BM& M = g_bhc.M; BM MT = BmT(M);
    BM W, Rw; BV O, tw; int D; float q[15][4];
    // the game's own grip round the gun (as the gloves: with GunGripHand) - mirrored for the other hand, as the dual
    // pistols' left one and left-handed play hold the gun; but a left hand's hold on a side handle can't be: mirrored,
    // it would be on the gun's other side (that hand is a curled free hand there instead)
    const BodyGrip* g = (h.gun && g_cfg.gunGripHand && h.gunKind >= 0 && h.gunKind < kNumGripMeshes && (Art_Ready() & ART_GRIPS) && g_art.grip[h.gunKind].nv > 0) ? &g_art.bodyGrip[h.gunKind] : nullptr;
    bool mir = g && g->side != side;
    if (mir && h.gunSupport) g = nullptr;
    out.grip = g != nullptr;
    if (g) {                                     // in the gun's frame, as hands.cpp's BuildGripHand draws the grip
        BV F = bv(h.gunF[0], h.gunF[1], h.gunF[2]), R = bv(h.gunR[0], h.gunR[1], h.gunR[2]), U = bv(h.gunU[0], h.gunU[1], h.gunU[2]);
        W = BmCols(F, mir ? R : bmul(R, -1.0f), U);
        O = bv(h.gunPalm[0], h.gunPalm[1], h.gunPalm[2]);
        if (!(h.gunScale > 0.0f))                // (not the gun's own frame yet: the handle's bottom in the fist on the
            O = bsub(O, bmul(BmV(W, bv(g->bottom[0], g->bottom[1], g->bottom[2])), s));   //  bottom of your gun's handle)
        if (!h.gunSupport)
            O = badd(O, bmul(badd(badd(bmul(F, g_cfg.hgFwd), bmul(U, g_cfg.hgUp)), bmul(R, mir ? -g_cfg.hgSide : g_cfg.hgSide)), g_cfg.worldScale));
        Rw = BmRows(g->wR); tw = bv(g->wT[0], g->wT[1], g->wT[2]); D = g->side;
        memcpy(q, g->q, sizeof(q));
    } else {                                     // the glove: its frame, its fingers curled by the touch sensors
        BV X = bv(h.X[0], h.X[1], h.X[2]), Y = bv(h.Y[0], h.Y[1], h.Y[2]), Z = bv(h.Z[0], h.Z[1], h.Z[2]);
        W = BmCols(X, h.left ? bmul(Y, -1.0f) : Y, Z);
        O = bv(h.pos[0], h.pos[1], h.pos[2]);
        const HBone* hb = g_art.handBone;
        Rw = BmRows(hb[0].bR); tw = bv(hb[0].bP[0], hb[0].bP[1], hb[0].bP[2]); D = 0;
        float curl[3] = { h.curlThumb, h.curlIndex, h.curlGrip };
        for (int b = 0; b < 15; ++b) {
            int gr = hb[1 + b].group;
            float c = curl[gr < 0 || gr > 2 ? 2 : gr];
            QSlerpB(hb[1 + b].qOpen, hb[1 + b].qClose, 0.12f + 0.88f * (c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c), q[b]);
        }
    }
    // the wrist: the pose's hand (made for hand D) put on this hand - mirrored through the wrist if it's the other one
    out.A = BmMul(BmMul(W, Rw), MT);
    out.mirrored = D != side;
    if (out.mirrored) out.A = BmNeg(out.A);
    if (!(BmDet(out.A) > 0.5f)) {               // (a mirror image, not a turn: no such pose for this hand - its glove)
        static int logs = 0;
        if (logs++ < 4) Log("Body hands: no %s hand pose for that (%s) - its glove there", side ? "right" : "left", out.grip ? "a grip" : "the free hand");
        return false;
    }
    out.o = badd(O, bmul(BmV(W, tw), s));
    for (int f = 0; f < 5; ++f) {
        BM P = out.A;
        for (int j = 0; j < 3; ++j) { int b = f * 3 + j; P = BmMul(P, BmMul(BmMul(M, BmQ(q[b])), MT)); out.fing[b] = P; }
    }
    BV ay = BmV(out.A, BmV(M, bv(0, 1, 0))), ax = BmV(out.A, BmV(M, bv(1, 0, 0)));   // (left hand: fingers along +y, back +x)
    out.fore = side ? ay : bmul(ay, -1.0f);
    out.back = side ? bmul(ax, -1.0f) : ax;
    return true;
}
static void BodyHandSet(void* pawn, int side, const BHPose& p, const BV* wristAt)   // (wristAt: its arm made longer - placed too)
{
    auto rot = [&](const BM& A) { return AxesRotAny(AxOf(g_bhc.tr ? BmT(A) : A)); };
    if (wristAt) BodySetRotAt(pawn, kArmBones[side][3], rot(p.A), *wristAt);      // (if it can't be placed: only turned)
    else BodySetRot(pawn, kArmBones[side][3], rot(p.A));
    for (int b = 0; b < 15; ++b) BodySetRot(pawn, kBHFinger[side][b], rot(p.fing[b]));
}
// End to end, the first hands posed: the index fingertip's bone where the pose puts it from the wrist, and the wrist
// turned as asked. Anything off and the gloves come back.
static void BodyHandCheck(void* pawn, int side, const BHPose& p, float s)
{
    int bit = 1 << (side * 2 + (p.mirrored ? 1 : 0));
    if ((g_bhChecked & bit) || g_bhBad) return;
    BV W, I3; Axes Aw;
    if (!BoneB(pawn, kArmBones[side][3], W) || !BoneB(pawn, kBHFinger[side][5], I3) || !BoneAx(pawn, kArmBones[side][3], Aw)) return;
    g_bhChecked |= bit;
    const BM& M = g_bhc.M;
    BV pred = bmul(badd(badd(BmV(p.A, BmV(M, BhLp(side, 3))), BmV(p.fing[3], BmV(M, BhLp(side, 4)))), BmV(p.fing[4], BmV(M, BhLp(side, 5)))), s);
    float err = blen(bsub(bsub(I3, W), pred));
    Axes want = AxOf(g_bhc.tr ? BmT(p.A) : p.A);
    float ang = acosf(fminf(1.0f, fmaxf(-1.0f, 0.5f * (bdot(Aw.X, want.X) + bdot(Aw.Y, want.Y))))) * 57.2958f;
    bool ok = err < 0.08f * blen(pred) + 0.5f * s && ang < 4.0f;
    if (!ok) g_bhBad = true;
    Log("Body hands: %s hand posed%s - its index fingertip %.2f units from where the pose puts it, the wrist %.1f deg off%s",
        side ? "right" : "left", p.mirrored ? " (mirrored)" : "", err, ang, ok ? "" : " - NOT as worked out: your gloves come back");
}
// (hands.cpp / motion.cpp) The body drew this hand of its own in the last frame, at this size: no glove there.
float UE2_BodyHand(int side, bool* grip)
{
    uint64_t f = VR_FrameIndex(), g = g_bhFrame[side & 1];
    bool on = g && f >= g && f - g <= 1 && !g_bhBad;
    if (grip) *grip = on && g_bhGrip[side & 1];
    return on ? g_bhScale : 0.0f;
}
// The size a hand is drawn at, when it's the body's own: world units per model unit, 0 = the glove at your hand's size.
float UE2_BodyHandSize(int side)
{
    uint64_t f = VR_FrameIndex(), g = g_bhSizeFrame[side & 1];
    return (g && f >= g && f - g <= 1 && !g_bhBad) ? g_bhSize[side & 1] : 0.0f;
}
// The guns drawn at the size that fits the body's own hands (BodyHands 1): world units per model unit, 0 = not now.
float UE2_BodyGunScale()
{
    return (g_cfg.showBody && g_cfg.bodyHands == 1 && !g_bhBad && g_bhScale > 0.0f && GetTickCount() - g_bhMs < 300) ? g_bhScale : 0.0f;
}

struct BodyFrame { uint64_t frame; bool init, stepping; float yaw; BV anchor; double t; float dt; FVector lastPawn; float scale; void* pawn;
                   float maxCH; float twist; float clav[2]; float fit; float yawT; BV anchorT; float walk;
                   float standT, walkT; float pawnYawPrev; double steadyT; };
static BodyFrame g_bf = { ~0ull, false, false, 0.0f, { 0, 0, 0 }, 0.0, 0.0f, { 0, 0, 0 }, 1.0f, nullptr, 0.0f, 0.0f, { 0.0f, 0.0f }, 0.0f,
                          0.0f, { 0, 0, 0 }, 0.0f, 0.0f, 0.0f, 0.0f, 0.0 };
// The pose solved for this frame (the first eye), repeated for the second.
struct BodyPose { bool valid; uint64_t frame; void* pawn; FVector gameLoc; FRotator gameRot; float gameScale;
                  FVector loc; FRotator rot; float scale; int n; const char* bone[kBodyMaxSet]; FRotator r[kBodyMaxSet];
                  float s[kBodyMaxSet]; BV at[kBodyMaxSet]; uint8_t kind[kBodyMaxSet]; };
static BodyPose g_bp = {};
static bool g_bodyScaleOk = true;            // the body's bones follow its DrawScale (checked)
static bool g_bodyTurnChecked = false;       // its bones turn with a Rotation written for the draw (checked once)...
static bool g_bodyTurnByCall = false;        // ...or not: then it's turned through the engine's SetRotation
static float WrapPi(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }
static double BodyNow() { static LARGE_INTEGER f = {}; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }
float Motion_StandEyeHeight();
static int g_nmBodyScale = -1;

// An arm made longer: the first times (and now and then after), its elbow and wrist read back where they were put. Off
// by more than a little and the arms keep their own length from then on, with a line in the log.
static void BodyStretchCheck(void* pawn, int side, const ArmStretch& st)
{
    static unsigned seen[2] = { 0, 0 };
    ++seen[side];
    if (BoneNoPlace(kArmBones[side][1]) || BoneNoPlace(kArmBones[side][3])) return;   // (not placed: its own line in the log)
    if (g_placeBad || !(g_placeChecked[side] < 3 || g_placeAgain[side] || seen[side] % 600 == 0)) return;
    BV E, W;
    if (!BoneB(pawn, kArmBones[side][1], E) || !BoneB(pawn, kArmBones[side][3], W)) return;
    ++g_placeChecked[side];
    float eE = blen(bsub(E, st.elbow)), eW = blen(bsub(W, st.wrist));
    float tol = 0.5f + 0.01f * blen(bsub(st.wrist, st.elbow));
    bool ok = eE < tol && eW < tol;
    g_placeAgain[side] = !ok;                        // (a miss: checked again the next time; two running and it's off)
    g_placeMisses = ok ? 0 : g_placeMisses + 1;
    if (g_placeMisses >= 2) { g_placeBad = true; ++g_placeLatches; g_placeMisses = 0; g_placeAgain[0] = g_placeAgain[1] = false; }
    static int logs = 0, missLogs = 0;
    if (ok ? logs < 4 : missLogs < 12) {
        if (ok) ++logs; else ++missLogs;
        Log("Body arms: the %s arm made %.0f%% longer to reach your hand - its elbow %.2f and its wrist %.2f units from where they were put%s",
            side ? "right" : "left", (st.k - 1.0f) * 100.0f, eE, eW,
            ok ? "" : !g_placeBad ? " - NOT where they were put: checking again"
                    : g_placeLatches < 3 ? " - NOT where they were put, twice: the arms keep their own length (tried again with a new level or a changed setting)"
                                         : " - NOT where they were put, twice: the arms keep their own length for the rest of this session");
    }
}
// How often, and how far, the arms were made longer to reach your hands (or still fell short): a line a minute while
// it happens (the first half hour).
static void BodyReachNote(int side, const ArmStretch& st, float shortBy)
{
    static double since = 0.0; static unsigned n[2], nSt[2], nShort[2]; static float maxSt[2], maxShort[2]; static int logs = 0;
    double now = BodyNow();
    if (since == 0.0 || now - since > 120.0) {               // (the first, or after a long while without the body)
        since = now; memset(n, 0, sizeof(n)); memset(nSt, 0, sizeof(nSt)); memset(nShort, 0, sizeof(nShort));
        memset(maxSt, 0, sizeof(maxSt)); memset(maxShort, 0, sizeof(maxShort));
    }
    float cm = 100.0f / g_cfg.worldScale;
    ++n[side];
    if (st.on) { ++nSt[side]; maxSt[side] = fmaxf(maxSt[side], st.by * cm); }
    if (shortBy * cm > 0.5f) { ++nShort[side]; maxShort[side] = fmaxf(maxShort[side], shortBy * cm); }
    if (now - since < 60.0) return;
    if (nSt[0] + nSt[1] + nShort[0] + nShort[1] > 0 && logs < 30) {
        ++logs;
        auto pc = [&](unsigned a, int s) { return n[s] ? 100.0f * (float)a / (float)n[s] : 0.0f; };
        Log("Body arms, the last minute: made longer to reach your hand - left %.0f%% of the time (at most %.1f cm), right %.0f%% "
            "(at most %.1f cm); still short of it - left %.0f%% (at most %.1f cm), right %.0f%% (at most %.1f cm)%s",
            pc(nSt[0], 0), maxSt[0], pc(nSt[1], 1), maxSt[1], pc(nShort[0], 0), maxShort[0], pc(nShort[1], 1), maxShort[1],
            g_placeBad ? " [arms kept to their own length]" : "");
    }
    since = now; memset(n, 0, sizeof(n)); memset(nSt, 0, sizeof(nSt)); memset(nShort, 0, sizeof(nShort));
    memset(maxSt, 0, sizeof(maxSt)); memset(maxShort, 0, sizeof(maxShort));
}

// The view's pawn has the commando's skeleton (not a turret or a droid you're looking through): checked once per
// pawn and mesh. A bone a skeleton doesn't have answers with its root's place.
static bool BodyBonesOk(void* pawn)
{
    static void* lastPawn = nullptr; static void* lastMesh = nullptr; static bool lastOk = false;
    static int offMesh = -2;
    if (offMesh == -2) { offMesh = UE2_PropOffsetIn("Actor", "Mesh"); if (offMesh < 0x28 || offMesh > 0x2000) offMesh = -1; }
    void* mesh = offMesh > 0 ? *(void**)((uint8_t*)pawn + offMesh) : nullptr;
    if (pawn == lastPawn && mesh == lastMesh) return lastOk;
    lastPawn = pawn; lastMesh = mesh;
    static const char* req[] = { "pelvis", "spine1", "neck", "shoulder_L", "shoulder_R", "elbow_L", "elbow_R", "wrist_L", "wrist_R",
                                 "hip_L", "hip_R", "knee_L", "knee_R", "ankle_L", "ankle_R" };
    BV none; const char* missing = nullptr;
    lastOk = mesh != nullptr && BoneB(pawn, "RCVR_NoSuchBone", none);
    for (const char* n : req) {
        if (!lastOk) break;
        BV b;
        if (!BoneB(pawn, n, b) || blen(bsub(b, none)) < 0.01f) { lastOk = false; missing = n; }
    }
    char cls[96] = ""; UE2_ClassName(pawn, cls, sizeof(cls));
    if (lastOk) Log("Body: %s has the commando's skeleton - it's drawn as your body", cls);
    else Log("Body: %s isn't a commando (%s %s) - no body drawn for it", cls, missing ? "no bone" : "no skeleton", missing ? missing : "");
    return lastOk;
}

// ---- the body's armour: Boss's (RC-1138) - or one of the squad's, or plain white - put on as its Skins for the draw.
// The game leaves your own commando's skin to the model's low-detail stand-in (you never see yourself); these are the
// squad's full shaders from CloneTextures (found if loaded, else loaded; looked up again after a level change frees it).
static const char* const kBodySkinPath[6] = { nullptr,
    "CloneTextures.CloneTextures.CloneCommando38_Shader", "CloneTextures.CloneTextures.CloneCommando40_Shader",
    "CloneTextures.CloneTextures.CloneCommando62_Shader", "CloneTextures.CloneTextures.CloneCommando07_Shader",
    "CloneTextures.CloneTextures.CloneCommandoWhite_Shader" };

// ---- the shoulder pads. The commando's sit high - their tops only a few cm below your eyes, well above your own
// shoulders - and holding a gun in both hands turns its chest (the support shoulder forward: step 3 of DrawBody), which
// swings the support side's pad in front of your face: aiming, 9 to 13 units from your eye (the game draws nothing
// nearer than 10 - the pad was cut open there, showing its dark inside) and some 55 degrees from where you look. They
// used to be shrunk away while one was in front of your face as you held the gun in both hands, then brought back: the
// left arm's armour kept vanishing and coming back as you took hold of the gun and let go, and turned or punched.
// "Full body's shoulder pads" (BodyShoulderPads): 1 (to start) - each pad is always drawn, but sits kPadDown lower,
// kPadOut further out and kPadBack further back on the chest than the commando's own (in the skeleton's units, at the
// body's size: its two pad bones 35.08 apart). In a model of your head and chest while you aim (looking along the gun,
// cheek to it or aiming low, the chest turned 15 to 30 degrees) the support side's pad then comes no nearer than 12 to 15
// units to an eye and stays 58 to 76 degrees from where you look - at the lower edge of your view (the commando's own:
// 6 to 8 units, 20 to 50 degrees) - and it never vanishes. 0 - where the commando has them; 2 - never drawn. A pad
// hangs from the chest bone (spine3) and its mesh is its own bone's alone, so moving or shrinking it takes nothing else
// with it: it's turned and placed with the chest's turn (the bone director's turn and place, as the arms).
static const char* const kPadBones[2] = { "shoulderPad_L", "shoulderPad_R" };
static const float kPadDown = 6.0f, kPadOut = 5.0f, kPadBack = 5.0f;
static void BodyPads(void* pawn, const BV pad[2], const bool ok[2], const Axes padA[2], const bool okA[2], const Axes& f0, const Axes& f1,
                     BV sp)
{
    if (g_cfg.bodyPads == 2) { for (int s = 0; s < 2; ++s) if (ok[s]) BodyScale(pawn, kPadBones[s], 0.0f); return; }
    if (g_cfg.bodyPads != 1 || !ok[0] || !ok[1]) return;
    float k = blen(bsub(pad[1], pad[0])) / 35.08f;               // (the body's size, as its pads have it)
    if (!(k > 0.2f && k < 5.0f)) return;
    bool placed = true;
    for (int s = 0; s < 2; ++s) {
        if (!okA[s]) { placed = false; continue; }
        BV out = bmul(f0.Y, s ? 1.0f : -1.0f);                    // (f0: the chest as animated - X forward, Y right, Z up)
        BV off = badd(badd(bmul(f0.Z, -kPadDown * k), bmul(out, kPadOut * k)), bmul(f0.X, -kPadBack * k));
        BV at = badd(sp, AxApply(f0, f1, bsub(badd(pad[s], off), sp)));   // (with the chest turned, as the spine is)
        if (!BodySetRotAt(pawn, kPadBones[s], AxesRotAny(AxesXform(f0, f1, padA[s])), at)) placed = false;   // (any way up)
    }
    static int logs = 0;
    if (logs < 1) {
        ++logs;
        Log(placed ? "Body: the shoulder pads sit %.0f units lower, %.0f further out and %.0f further back than the commando's - out of your face, never hidden"
                   : "Body: the shoulder pads can't be moved on this body (%.0f, %.0f, %.0f units) - drawn where the commando has them", kPadDown * k, kPadOut * k, kPadBack * k);
    }
}
static void DrawBody(void* canvas, void* edx, int wire, float fov, const GunPose*)
{
    {   // the body's own hands: a failed check holds until a setting that bears on it changes (then it's all tried afresh)
        static int key = -1;
        int k = g_cfg.bodyHands | (g_cfg.showBody ? 4 : 0) | (g_cfg.leftHanded ? 8 : 0) | (g_cfg.gunGripHand ? 16 : 0) | (g_cfg.hands ? 32 : 0) |
                (g_cfg.bodyArmStretch << 8);
        if (k != key) { key = k; g_bhBad = false; g_bhChecked = 0; PlaceRetry(); }
    }
    void* pawn = Motion_BodyPawn();
    if (!pawn || g_offLocation < 0 || g_offRotation < 0 || !LooksLikeUObject(pawn)) return;
    if (Motion_BriefingArmsShown()) return;                   // (the prologue: a baby, a boy, or hands full of helmet)
    FVector head; FRotator hrot;
    if (!VR_GetHeadView(head, hrot)) return;
    if (!BodyBonesOk(pawn)) return;
    LogBones(pawn);
    uint8_t* p = (uint8_t*)pawn;
    FVector  saveLoc = *(FVector*)(p + g_offLocation);
    FRotator saveRot = *(FRotator*)(p + g_offRotation);
    float ds0 = g_offScale > 0 ? *(float*)(p + g_offScale) : 1.0f;
    // Moving it for the draw: its Location and Rotation are written for the draw (the engine's "it moved" - RenderMoved -
    // makes the renderer take them), as for the scavenger droid on your visor: nothing that's based on it or touching it
    // is moved or told. Its size goes through the engine's SetDrawScale, made only where the game has it (that re-files
    // it in the level's collision grid, where it must stay filed where it really is).
    bool scaled = false;
    auto setScale = [&](float v) {
        struct { float v; uint8_t pad[16]; } ps = {}; ps.v = v;
        CallFn(pawn, "SetDrawScale", g_nmBodyScale, &ps);
        *(float*)(p + g_offScale) = v;
    };
    auto turn = [&](const FRotator& r) {
        if (g_bodyTurnByCall) { struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = r; CallFn(pawn, "SetRotation", g_nmBodyRot, &pr); }
        *(FRotator*)(p + g_offRotation) = r;
    };
    auto restore = [&]() {
        BodyClearAll(pawn);
        *(FVector*)(p + g_offLocation) = saveLoc;
        turn(saveRot);
        if (scaled) setScale(ds0);
        RenderMoved(pawn);
    };
    auto draw = [&]() {
        RenderMoved(pawn);
        FVector now = *(FVector*)(p + g_offLocation);
        g_bodyDrawShift.X = now.X - saveLoc.X; g_bodyDrawShift.Y = now.Y - saveLoc.Y; g_bodyDrawShift.Z = now.Z - saveLoc.Z;
        // the armour: its Skins pointed at the chosen material for the draw (put back straight after)
        static void* skinArr[2];
        uint8_t skins0[8]; bool skinned = false;         // (this engine's arrays: data and a 29-bit count - 8 bytes)
        LearnMeshOffsets();
        if (void* m = BodySkin()) {
            if (g_offSkins > 0 && !IsBadReadPtr(p + g_offSkins, 8)) {
                memcpy(skins0, p + g_offSkins, 8);
                skinArr[0] = m; skinArr[1] = nullptr;
                struct { void* data; int num; } arr = { skinArr, 1 | 0x20000000 };   // (bit 29: not the engine's memory)
                memcpy(p + g_offSkins, &arr, 8);
                skinned = true;
                static int sl = 0;
                if (sl++ < 1) {
                    int n0 = *(int*)(skins0 + 4) & 0x1FFFFFFF;
                    void* old0 = (n0 > 0 && *(void**)skins0 && !IsBadReadPtr(*(void**)skins0, 4)) ? **(void***)skins0 : nullptr;
                    char on[256] = ""; if (old0 && pGetFullName && LooksLikeUObject(old0)) pGetFullName(old0, nullptr, on);
                    Log("Body: wearing that armour (its own skins: %d, the first %s)", n0, on[0] ? on : "none");
                }
            }
        }
        g_bodyDrawShiftOn = true;
        oDrawActor(canvas, edx, pawn, wire, 0, fov);
        g_bodyDrawShiftOn = false;
        if (skinned) memcpy(p + g_offSkins, skins0, 8);
        restore();
        static int cl = 0;
        if (cl < 2 && (fabsf(g_bodyDrawShift.X) + fabsf(g_bodyDrawShift.Y) + fabsf(g_bodyDrawShift.Z)) > 1.0f) {
            ++cl; Log("Body: drawn %.0f units from where the game has you (the draw's camera taken back by as much)",
                      sqrtf(g_bodyDrawShift.X * g_bodyDrawShift.X + g_bodyDrawShift.Y * g_bodyDrawShift.Y + g_bodyDrawShift.Z * g_bodyDrawShift.Z));
        }
    };
    uint64_t fr = VR_FrameIndex();
    {                                                        // once an eye (from the first overlay the game draws in it)
        static uint64_t drawnIn[2] = { ~0ull, ~0ull };
        int eye = VR_CurrentEye() & 1;
        if (drawnIn[eye] == fr) return;
        drawnIn[eye] = fr;
    }
    // the second eye: the same pose again
    if (g_bp.valid && g_bp.frame == fr && g_bp.pawn == pawn && !memcmp(&g_bp.gameLoc, &saveLoc, sizeof(FVector)) &&
        !memcmp(&g_bp.gameRot, &saveRot, sizeof(FRotator)) && g_bp.gameScale == ds0) {
        scaled = g_bp.scale != ds0;
        if (scaled) setScale(g_bp.scale);
        turn(g_bp.rot);
        *(FVector*)(p + g_offLocation) = g_bp.loc;
        for (int i = 0; i < g_bp.n; ++i) {
            if (g_bp.kind[i] == 1) BodyScale(pawn, g_bp.bone[i], g_bp.s[i]);
            else if (g_bp.kind[i] == 2) BodySetRotAt(pawn, g_bp.bone[i], g_bp.r[i], g_bp.at[i]);
            else BodySetRot(pawn, g_bp.bone[i], g_bp.r[i]);
        }
        draw();
        return;
    }
    g_bp.valid = false;
    float ws = g_cfg.worldScale;
    static int offCH = -2, offVel = -2;
    if (offCH == -2) { offCH = UE2_PropOffsetIn("Actor", "CollisionHeight"); if (offCH < 0x28 || offCH > 0x2000) offCH = -1; }
    if (offVel == -2) { offVel = UE2_PropOffsetIn("Actor", "Velocity"); if (offVel < 0x28 || offVel > 0x2000) offVel = -1; }
    float ch = offCH > 0 ? *(float*)(p + offCH) : 0.0f;
    if (!(ch > 5.0f && ch < 300.0f)) ch = 0.9f * ws;
    float floorZ = saveLoc.Z - ch;
    if (pawn != g_bf.pawn) { g_bf.pawn = pawn; g_bf.maxCH = 0.0f; g_swingOk[0] = g_swingOk[1] = false; }
    if (ch > g_bf.maxCH) g_bf.maxCH = ch;
    bool gameStanding = ch > 0.95f * g_bf.maxCH;                          // (not the game's crouch: its shorter collision)
    BV vel = offVel > 0 ? bv(*(FVector*)(p + offVel)) : bv(0, 0, 0);
    float hspeed = sqrtf(vel.x * vel.x + vel.y * vel.y);
    // as the game draws the body: where its animation has the feet above the floor, and how long its spine is
    float footH[2] = { -1.0f, -1.0f }, spine0 = 0.0f;
    BV shL0, shR0; bool sh0 = false;
    {
        BV a0, pl0, nk0;
        for (int s = 0; s < 2; ++s) if (BoneB(pawn, kLegBones[s][2], a0)) footH[s] = a0.z - floorZ;
        if (BoneB(pawn, "pelvis", pl0) && BoneB(pawn, "neck", nk0)) spine0 = blen(bsub(nk0, pl0));
        sh0 = BoneB(pawn, "shoulder_L", shL0) && BoneB(pawn, "shoulder_R", shR0);
    }
    // your neck: your head turns about a point a little behind and below your eyes; the rest of the way down to the
    // neck (BodyBack behind and NeckDrop below your eyes, looking ahead) belongs to the body, not the head
    Axes Hd = RotAxes(hrot);
    BV E = bv(head);
    BV hf = bv(Hd.X.x, Hd.X.y, 0);
    if (blen(hf) < 0.35f)                                   // looking (nearly) straight down / up: the top of your head
        hf = Hd.X.z < 0.0f ? badd(hf, bv(Hd.Z.x, Hd.Z.y, 0)) : bsub(hf, bv(Hd.Z.x, Hd.Z.y, 0));   // points the way you face / the back of it does
    hf = bnorm(hf);
    // (World size: a bigger world is a smaller you - your neck that much nearer your eyes, and the body that much smaller)
    float kWS = 100.0f / (g_cfg.worldSize > 1.0f ? g_cfg.worldSize : 100.0f);
    const float pivX = 0.06f * kWS, pivZ = 0.08f * kWS;
    BV N = bsub(bsub(bsub(E, bmul(Hd.X, pivX * ws)), bmul(Hd.Z, pivZ * ws)),
                badd(bmul(hf, (g_cfg.bodyBack * kWS - pivX) * ws), bv(0, 0, (g_cfg.neckDrop * kWS - pivZ) * ws)));
    // once a frame: which way the body faces, and where its feet are. Both are kept in your room as the game carries it -
    // your pawn's place, and the stick's turning (as vr.cpp turns your room) - so walking and turning with the sticks
    // carry the body along exactly, with no catching up; only what you do in your room (a step, a turn of your head) is
    // followed. While you walk or run with the stick, the legs face the way the game animates them for: the way you walk,
    // or away from it walking backwards (motion.cpp's BodySteer has the game walk them that way), the chest turned back
    // towards where you look.
    bool moving;
    {
        float ty = Motion_BodyYaw();                         // (the body is only drawn with motion controls active)
        float cy = cosf(ty), sy = sinf(ty);
        auto toRoom   = [&](float x, float y) { return bv(cy * x + sy * y, -sy * x + cy * y, 0); };
        auto fromRoom = [&](BV v) { return bv(cy * v.x - sy * v.y, sy * v.x + cy * v.y, 0); };
        float hyT = WrapPi(atan2f(hf.y, hf.x) - ty);                                       // your head's way, in your room
        float pyT = WrapPi((float)(int16_t)(saveRot.Yaw & 0xFFFF) * kU2R - ty);            // your pawn's way
        BV NT = toRoom(N.x - saveLoc.X, N.y - saveLoc.Y);                                   // your neck, in your room
        float dx = saveLoc.X - g_bf.lastPawn.X, dy = saveLoc.Y - g_bf.lastPawn.Y;
        moving = hspeed > 0.3f * ws || dx * dx + dy * dy > 1.0f;
        if (fr != g_bf.frame) {
            double now = BodyNow(); float dt = (float)(now - g_bf.t);
            float pawnYaw = (float)(int16_t)(saveRot.Yaw & 0xFFFF) * kU2R;
            if (!g_bf.init || dt > 1.0f || dt < 0.0f) {
                g_bf.init = true; g_bf.yawT = g_bf.standT = g_bf.walkT = hyT; g_bf.anchorT = NT; g_bf.stepping = false; g_bf.dt = 1.0f;
                g_bf.walk = 0.0f; g_bf.pawnYawPrev = pawnYaw; g_bf.steadyT = now;
            } else {
                // standing: your head turns 40 degrees either way before the body follows (and then slowly lines up)
                float d = WrapPi(hyT - g_bf.standT), dz = 40.0f * 3.14159265f / 180.0f;
                if (fabsf(d) > dz) g_bf.standT += d - (d > 0 ? dz : -dz);
                g_bf.standT = WrapPi(g_bf.standT + WrapPi(hyT - g_bf.standT) * fminf(1.0f, dt * 0.5f));
                // walking or running with the stick: the way the game animates its legs for. With the body on, RCVR
                // has it walk them by the way you walk (Motion_BodySteered: forwards facing it, or backwards facing away
                // from it once you walk more backwards than sideways - within a quarter turn of where you look), and
                // they face that way (not turning as the pawn does); else the game goes by your gun - its pawn's way
                // when the gun is out and held fairly level, where you look when it's holstered or pointed up or down
                bool steered = Motion_BodySteered();
                float wt = steered ? WrapPi(Motion_BodySteerYaw() - ty) : WrapPi(hyT + WrapPi(pyT - hyT) * Motion_AimFacing());
                if (steered) {   // (eased from where you look: a change between walking forwards and backwards turns the
                    // legs round through the front, never behind you - so the chest's turn back towards your head stays
                    // smooth. Steered, they're never more than a quarter turn or so from your head; not steered, the
                    // pawn's way can be right behind you, so that's eased the short way, as before)
                    float wa = WrapPi(g_bf.walkT - hyT), wb = WrapPi(wt - hyT);
                    g_bf.walkT = WrapPi(hyT + wa + (wb - wa) * fminf(1.0f, dt * 12.0f));
                } else g_bf.walkT = WrapPi(g_bf.walkT + WrapPi(wt - g_bf.walkT) * fminf(1.0f, dt * 12.0f));
                g_bf.walk += ((hspeed > 0.5f * ws ? 1.0f : 0.0f) - g_bf.walk) * fminf(1.0f, dt * 5.0f);   // (eased in and out over ~0.2 s)
                if (g_bf.walk < 0.01f) g_bf.walkT = g_bf.standT;                                     // (starts from the standing way)
                g_bf.yawT = WrapPi(g_bf.standT + WrapPi(g_bf.walkT - g_bf.standT) * g_bf.walk);
                // (the pawn turning - aiming round, a smooth turn - plays the game's turning-on-the-spot steps)
                if (fabsf(WrapPi(pawnYaw - g_bf.pawnYawPrev)) > 0.01f) g_bf.steadyT = now;
                g_bf.pawnYawPrev = pawnYaw;
                // the feet: a step once your neck is 22 cm from over them in your room
                BV cur = g_bf.anchorT;
                if (blen(bsub(NT, cur)) > 0.22f * ws) g_bf.stepping = true;
                if (g_bf.stepping) {
                    cur = badd(cur, bmul(bsub(NT, cur), fminf(1.0f, dt * 9.0f)));
                    if (blen(bsub(NT, cur)) < 0.02f * ws) g_bf.stepping = false;
                }
                g_bf.anchorT = cur;
                g_bf.dt = dt;
            }
            g_bf.frame = fr; g_bf.t = now; g_bf.lastPawn = saveLoc;
        }
        g_bf.yaw = WrapPi(ty + g_bf.yawT);                                                 // (where that is in the world now)
        BV aw = fromRoom(g_bf.anchorT);
        g_bf.anchor = bv(saveLoc.X + aw.x, saveLoc.Y + aw.y, 0);
    }
    float ease = fminf(1.0f, g_bf.dt * 10.0f);                            // (the chest's turn and the collarbones settle in ~0.1 s)
    BV bodyF = bv(cosf(g_bf.yaw), sinf(g_bf.yaw), 0), bodyR = bv(-sinf(g_bf.yaw), cosf(g_bf.yaw), 0);
    // the chest: the body's way - but walking, turned back towards where you look (the legs face the way you walk, or
    // away from it, up to a quarter turn off) by up to 75 degrees
    float chestYaw = g_bf.yaw + g_bf.walk * fmaxf(-1.309f, fminf(1.309f, WrapPi(atan2f(hf.y, hf.x) - g_bf.yaw)));
    BV chestF = bv(cosf(chestYaw), sinf(chestYaw), 0), chestR = bv(-sinf(chestYaw), cosf(chestYaw), 0);
    // 1. your size, facing your way, over the feet's place (at the game's height for now) - the animated pose there
    scaled = g_bodyScaleOk && g_offScale > 0 && ds0 > 0.01f && ds0 < 100.0f && fabsf(g_bf.scale - 1.0f) > 0.002f;
    if (scaled) setScale(ds0 * g_bf.scale);
    FRotator rot = { 0, R16(g_bf.yaw), 0 };
    turn(rot);
    FVector loc0 = saveLoc; loc0.X = g_bf.anchor.x; loc0.Y = g_bf.anchor.y;
    *(FVector*)(p + g_offLocation) = loc0;
    RenderMoved(pawn);
    BV pel, nk, sp, shL, shR; Axes spA;
    if (!BoneB(pawn, "pelvis", pel) || !BoneB(pawn, "neck", nk) || !BoneB(pawn, "spine1", sp) || !BoneB(pawn, "shoulder_L", shL) ||
        !BoneB(pawn, "shoulder_R", shR) || !BoneAx(pawn, "spine1", spA)) { restore(); return; }
    BV padB[2]; bool padOk[2], padAOk[2]; Axes padA[2];      // (the shoulder pads: BodyPads)
    for (int s = 0; s < 2; ++s) { padOk[s] = BoneB(pawn, kPadBones[s], padB[s]); padAOk[s] = padOk[s] && BoneAx(pawn, kPadBones[s], padA[s]); }
    if (!g_bodyTurnChecked && sh0) {                         // did the skeleton turn with the written Rotation?
        float want = WrapPi((float)(int16_t)((rot.Yaw - saveRot.Yaw) & 0xFFFF) * kU2R);
        if (fabsf(want) > 0.25f) {
            BV v0 = bsub(shR0, shL0), v1 = bsub(shR, shL);
            float err = WrapPi(atan2f(v1.y, v1.x) - atan2f(v0.y, v0.x) - want);
            g_bodyTurnChecked = true;
            if (fabsf(err) > 0.05f) {
                restore();                                   // (put back the way it was turned: by writing)
                g_bodyTurnByCall = true;
                Log("Body: its skeleton didn't turn with the Rotation written for the draw (%.0f deg off) - turned through SetRotation instead", err * 57.2958f);
                return;
            }
            Log("Body: turned for the draw by its Rotation alone (%.1f deg off)", err * 57.2958f);
        }
    }
    float Ls = blen(bsub(nk, pel));
    if (scaled && spine0 > 1.0f) {                          // the bones really did grow with it? (else: no sizing)
        float r = Ls / spine0;
        if (fabsf(r - g_bf.scale) > 0.03f * g_bf.scale) {
            g_bodyScaleOk = false;
            Log("Body: can't size the body here (scaled %.2f, its spine came out %.2f times as long) - drawn at the game's size", g_bf.scale, r);
            restore(); return;
        }
    }
    float useScale = scaled ? g_bf.scale : 1.0f;
    // the body's T, wrist to wrist (shoulder to shoulder and both arms) - for sizing it to yours
    float bodySpan = blen(bsub(shR, shL));
    bool spanOk = true;
    for (int s = 0; s < 2; ++s) {
        BV S = s ? shR : shL, e, w;
        if (BoneB(pawn, kArmBones[s][1], e) && BoneB(pawn, kArmBones[s][3], w)) bodySpan += blen(bsub(e, S)) + blen(bsub(w, e));
        else spanOk = false;
    }
    if (!spanOk) bodySpan = 0.0f;
    BV hip[2], knee[2], ank[2]; Axes hipA[2], kneeA[2], ankA[2]; bool legs = footH[0] >= 0.0f && footH[1] >= 0.0f;
    for (int s = 0; s < 2; ++s)
        legs = legs && BoneB(pawn, kLegBones[s][0], hip[s]) && BoneB(pawn, kLegBones[s][1], knee[s]) && BoneB(pawn, kLegBones[s][2], ank[s]) &&
               BoneAx(pawn, kLegBones[s][0], hipA[s]) && BoneAx(pawn, kLegBones[s][1], kneeA[s]) && BoneAx(pawn, kLegBones[s][2], ankA[s]);
    // the feet where the game's animation has them, standing on the floor (a bigger body: bigger feet)
    BV ankT[2];
    if (legs) for (int s = 0; s < 2; ++s) { ankT[s] = ank[s]; ankT[s].z = floorZ + footH[s] * useScale; }
    // the arms' lengths and your hands' wrists - the body's own hands (BodyHands): the wrist where the pose puts it
    HandFrame hands[2];
    if (g_bhBad && g_bhc.tried && PawnMesh(pawn) != g_bhc.mesh) { g_bhBad = false; g_bhChecked = 0; }   // (a new mesh: tried afresh)
    {   // (a new mesh or level: placing bones tried afresh too)
        static void* placeMesh = nullptr; static unsigned placeGen = 0;
        void* m = PawnMesh(pawn);
        if (m != placeMesh || placeGen != UE2_ObjectsGen()) { placeMesh = m; placeGen = UE2_ObjectsGen(); PlaceRetry(); }
    }
    bool ownHands = g_cfg.bodyHands > 0 && !g_bhBad && BhReady() && BhConvFind(pawn);   // (the hand's bones read from the game first)
    Motion_GetHands(hands, ownHands || !g_cfg.hands);        // (gloves off: the body's own hands are yours)
    bool want[2] = { false, false }, bh[2] = { false, false }; BV Tw[2], Fw[2], Bw[2]; float armLen[2] = { 0, 0 }, hs[2] = { 0, 0 };
    BHPose bho[2];
    for (int i = 0; i < 2; ++i) {
        if (!hands[i].valid) continue;
        int side = hands[i].left ? 0 : 1;
        BV e, w;
        if (!BoneB(pawn, kArmBones[side][1], e) || !BoneB(pawn, kArmBones[side][3], w)) continue;
        float fa = BhForearm();
        hs[side] = fa > 0.0f ? blen(bsub(w, e)) / fa : 0.0f;  // (its size: the forearm)
        if (ownHands && hs[side] > 0.05f && hs[side] < 20.0f && BodyHandPose(hands[i], side, hs[side], bho[side])) {
            bh[side] = true; Tw[side] = bho[side].o; Fw[side] = bho[side].fore; Bw[side] = bho[side].back;
        } else {
            float wp[3], wf[3], wb[3];
            if (!Hands_WristPose(hands[i], wp, wf, wb)) continue;
            Tw[side] = bv(wp[0], wp[1], wp[2]); Fw[side] = bv(wf[0], wf[1], wf[2]); Bw[side] = bv(wb[0], wb[1], wb[2]);
        }
        want[side] = true;
        armLen[side] = blen(bsub(e, side ? shR : shL)) + blen(bsub(w, e));
    }
    // 2. the hips: down the spine from your neck - no higher than the legs reach from the feet, no lower than a squat
    float dxy = sqrtf((N.x - g_bf.anchor.x) * (N.x - g_bf.anchor.x) + (N.y - g_bf.anchor.y) * (N.y - g_bf.anchor.y));
    if (dxy > 0.8f * Ls) dxy = 0.8f * Ls;
    float Pz = N.z - sqrtf(Ls * Ls - dxy * dxy), wantPz = Pz, reachPz = 1e30f;
    float legLen = 0.0f;
    if (legs) {
        for (int s = 0; s < 2; ++s) {
            float a = blen(bsub(knee[s], hip[s])), b = blen(bsub(ank[s], knee[s]));
            legLen = fmaxf(legLen, a + b);
            float hx = hip[s].x - ank[s].x, hy2 = hip[s].y - ank[s].y;        // (the hip moves with the pelvis, the foot with the anchor)
            float dh2 = fminf(hx * hx + hy2 * hy2, 0.9f * (a + b) * (a + b));
            float reach = sqrtf(0.995f * 0.995f * (a + b) * (a + b) - dh2);
            reachPz = fminf(reachPz, ankT[s].z + reach - (hip[s].z - pel.z));
        }
        Pz = fminf(Pz, reachPz);
        Pz = fmaxf(Pz, floorZ + 0.3f * legLen);
        // the size that fits your height: standing still (the game standing too), the body's neck just under your eyes
        // with its legs straight - your own eyes once you've calibrated (T-pose) and see from your own height, else the
        // game's eye height (where your view is when you stand as you recentred)
        float standEye = Motion_StandEyeHeight();
        if (g_bodyScaleOk && g_offScale > 0 && standEye > 10.0f && !moving && gameStanding && BodyNow() - g_bf.steadyT > 0.5) {
            float neckReach = reachPz + Ls - floorZ;
            float wantNeck = VR_RealHeightOn() ? (g_cfg.bodyCalEye - g_cfg.neckDrop) * kWS * ws
                                               : standEye + (VR_HeightOffsetM() - g_cfg.neckDrop * kWS) * ws;
            if (neckReach > 10.0f && wantNeck > 10.0f) {
                float fit = useScale * wantNeck / neckReach;
                // the median of the last 8 s of samples (4 a second): one animation's stance doesn't move it
                static float samp[32]; static int nS = 0, iS = 0; static double nextS = 0.0; static float lastWant = 0.0f;
                if (fabsf(wantNeck - lastWant) > 0.02f * wantNeck) { nS = 0; iS = 0; lastWant = wantNeck; }   // (a new height to fit)
                if (BodyNow() >= nextS || nS == 0) {
                    nextS = BodyNow() + 0.25;
                    samp[iS] = fit; iS = (iS + 1) % 32; if (nS < 32) ++nS;
                    float tmp[32]; memcpy(tmp, samp, sizeof(float) * nS);
                    for (int i = 1; i < nS; ++i) { float v = tmp[i]; int j = i - 1; while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; } tmp[j + 1] = v; }
                    g_bf.fit = tmp[nS / 2];
                }
                static int sl = 0; static double nextLog = 0;
                if (sl < 6 && BodyNow() > nextLog) { ++sl; nextLog = BodyNow() + 5.0;
                    Log("Body: your height - eyes %.0f units above the floor (%s); the body's neck reaches %.0f (wanted %.0f) at size %.3f: it fits at %.3f",
                        VR_RealHeightOn() ? g_cfg.bodyCalEye * kWS * ws : standEye + VR_HeightOffsetM() * ws,
                        VR_RealHeightOn() ? "yours, from the T-pose" : "the game's", neckReach, wantNeck, useScale, fit); }
            }
        }
    }
    // your size: the size that fits your height (above) - your own height once you've calibrated (T-pose). Your arms then
    // nudge it: the commando's T is much wider for its height than anyone's (its armoured shoulders), so your span is
    // compared with a person's for your height (wrist span ~0.805 x eye height); arms short for your height make the body
    // up to 4% smaller (never bigger than fits: its knees would bend)
    if (g_bodyScaleOk && g_offScale > 0 && g_bf.fit > 0.0f) {
        float target = g_bf.fit, armFactor = 0.0f;
        if (g_cfg.bodyCalSpan > 0.5f && g_cfg.bodyCalEye > 0.9f && VR_RealHeightOn()) {
            armFactor = (g_cfg.bodyCalSpan / g_cfg.bodyCalEye) / 0.805f;
            target *= fminf(fmaxf(armFactor, 0.96f), 1.0f);
            if (target < 0.75f * kWS) target = 0.75f * kWS;
        } else if (target < 0.92f * kWS) target = 0.92f * kWS;      // (the game's height: not much smaller - its arms reach your hands)
        if (target > 1.35f * kWS) target = 1.35f * kWS;
        g_bf.scale += (target - g_bf.scale) * fminf(1.0f, g_bf.dt * 0.5f);
        static float lastT = -1.0f; static double nextLog = 0; static int logs = 0;
        if (logs < 8 && fabsf(target - lastT) > 0.02f && BodyNow() > nextLog) {
            ++logs; lastT = target; nextLog = BodyNow() + 5.0;
            if (armFactor > 0.0f)
                Log("Body: your size - fits your height at %.3f; your arms (wrists %.2f m apart, eyes %.2f m up: %.2f of a typical span) make it %.3f (the body's T %.2f m at its size %.3f)",
                    g_bf.fit, g_cfg.bodyCalSpan, g_cfg.bodyCalEye, armFactor, target, bodySpan / ws, useScale);
            else Log("Body: your size - %.3f (fits %s)", target, VR_RealHeightOn() ? "your height" : "the game's eye height");
        }
    }
    BV shift = bv(g_bf.anchor.x - pel.x, g_bf.anchor.y - pel.y, Pz - pel.z);
    FVector loc = loc0; loc.X += shift.x; loc.Y += shift.y; loc.Z += shift.z;
    *(FVector*)(p + g_offLocation) = loc;
    sp = badd(sp, shift); nk = badd(nk, shift); shL = badd(shL, shift); shR = badd(shR, shift);
    for (int s = 0; s < 2; ++s) padB[s] = badd(padB[s], shift);
    // 3. the spine reaches your neck, the shoulders square to the facing - and the chest turns (up to 40 degrees)
    //    when that brings your hands within the arms' reach (a rifle held out in front: the support shoulder forward)
    {
        BV up = bsub(N, sp);                                 // (your head down at the floor: the spine leans, never points down)
        float hl = sqrtf(up.x * up.x + up.y * up.y);
        if (up.z < 0.4f * hl || up.z < 1.0f) up.z = fmaxf(fmaxf(0.4f * hl, 1.0f), up.z);
        Axes f0 = FrameUR(bsub(nk, sp), bsub(shR, shL)), f1 = FrameUR(up, chestR);
        float bestCost = 1e30f, best = 0.0f;
        for (float th = -40.0f; th <= 40.01f; th += 2.0f) {
            Axes f1t = AxRot(f1, f1.Z, th * 0.0174533f);
            float cost = 0.05f * th * th;
            for (int s = 0; s < 2; ++s) {
                if (!want[s]) continue;
                BV S1 = badd(sp, AxApply(f0, f1t, bsub(s ? shR : shL, sp)));
                float over = blen(bsub(Tw[s], S1)) - armLen[s] * 0.97f;
                if (over > 0.0f) cost += over * over;
            }
            if (cost < bestCost - 0.01f) { bestCost = cost; best = th; }
        }
        g_bf.twist += (best - g_bf.twist) * ease;
        Axes f1t = AxRot(f1, f1.Z, g_bf.twist * 0.0174533f);
        BodySet(pawn, "spine1", AxesXform(f0, f1t, spA));
        BodyPads(pawn, padB, padOk, padA, padAOk, f0, f1t, sp);   // (out of your face)
    }
    // 4. the arms to your hands' wrists. Its own hands stay at the ends of its arms: your hand further than an arm
    //    reaches (with the collarbone's swing), that arm is made longer to get there - up to BodyArmStretch longer, then
    //    it points at your hand, its hand that much short of it. (Inside a glove, as before: the arm reaches the glove's
    //    cuff when it can.)
    bool armed[2] = { false, false };
    ArmStretch ast[2] = {};
    float stretchMax = 1.0f + 0.01f * (float)g_cfg.bodyArmStretch;
    bool canPlace = stretchMax > 1.0005f && CanPlaceBones() && SkelMeshInstance(pawn) != nullptr;
    float swingMax = g_bf.dt > 0.2f ? 10.0f : 10.47f * g_bf.dt;  // (the elbow round the arm: 600 degrees a second at most)
    for (int s = 0; s < 2; ++s) {
        float shortBy = 0.0f;
        bool own = !g_cfg.hands && !bh[s];                       // (the gloves off: its hand is yours, turned with yours)
        float sm = (canPlace && (bh[s] || own)) ? stretchMax : 1.0f;
        if (want[s]) armed[s] = BodyArm(pawn, s, Tw[s], Fw[s], Bw[s], chestF, chestR, g_bf.clav[s], ease, own, &shortBy, sm, &ast[s], swingMax);
        else { g_bf.clav[s] = 0.0f; g_swingOk[s] = false; }
        if (armed[s] && bh[s]) {                                 // its own hand: the wrist (placed, on a longer arm) and every finger as posed
            BodyHandSet(pawn, s, bho[s], ast[s].on ? &ast[s].wrist : nullptr);
            g_bhFrame[s] = fr; g_bhScale = hs[s]; g_bhMs = GetTickCount(); g_bhGrip[s] = bho[s].grip;
        } else g_bhFrame[s] = 0;                                 // (not this frame: its glove, drawn after the body, at once)
        bool bodySize = armed[s] && bh[s];
        g_bhSizeFrame[s] = bodySize ? fr : 0; g_bhSize[s] = bodySize ? hs[s] : 0.0f;
        if (armed[s] && (bh[s] || own)) BodyReachNote(s, ast[s], shortBy);
    }
    for (int s = 0; s < 2; ++s) if (armed[s] && bh[s]) BodyHandCheck(pawn, s, bho[s], hs[s]);
    for (int s = 0; s < 2; ++s) if (armed[s] && ast[s].on) BodyStretchCheck(pawn, s, ast[s]);
    // 5. the legs: the feet stay where the animation put them on the floor, the knees bend forward to fit
    if (legs) {
        for (int s = 0; s < 2; ++s) {
            BV H = badd(hip[s], shift), K0 = badd(knee[s], shift), A1 = badd(ank[s], shift);   // (as the body now stands)
            BV AT = badd(ankT[s], bv(shift.x, shift.y, 0));                                  // (where the foot goes)
            float a = blen(bsub(K0, H)), b = blen(bsub(A1, K0));
            BV mid = bmul(badd(H, A1), 0.5f), bend = bsub(K0, mid);
            BV pole = badd(bodyF, bmul(bodyR, s ? 0.12f : -0.12f));
            if (blen(bend) > 2.0f) pole = badd(bnorm(bend), bmul(pole, 0.5f));     // the stride's own knee, when it has one
            BV K = TwoBone(H, AT, a, b, pole);
            BodySet(pawn, kLegBones[s][0], ArcRotate(hipA[s], bnorm(bsub(K0, H)), bnorm(bsub(K, H))));
            BodySet(pawn, kLegBones[s][1], ArcRotate(kneeA[s], bnorm(bsub(A1, K0)), bnorm(bsub(AT, K))));
            BodySet(pawn, kLegBones[s][2], ankA[s]);
        }
    }
    // 6. no head, and the body's own hands shrunk away inside your gloves (unless they're yours: BodyHands)
    BodyScale(pawn, "neck", 0.0f);
    if (g_cfg.hands) for (int s = 0; s < 2; ++s) if (armed[s] && !bh[s]) BodyScale(pawn, kArmBones[s][3], 0.02f);
    // (kept for the other eye)
    g_bp.valid = true; g_bp.frame = fr; g_bp.pawn = pawn; g_bp.gameLoc = saveLoc; g_bp.gameRot = saveRot; g_bp.gameScale = ds0;
    g_bp.loc = loc; g_bp.rot = rot; g_bp.scale = ds0 * useScale; g_bp.n = g_nBodySet;
    for (int i = 0; i < g_nBodySet; ++i) {
        g_bp.bone[i] = g_bodySet[i]; g_bp.r[i] = g_bodyRotV[i]; g_bp.s[i] = g_bodySclV[i]; g_bp.at[i] = g_bodyAtV[i]; g_bp.kind[i] = g_bodyKind[i];
    }
    draw();
    static int logs = 0;
    if (logs < 3) {
        ++logs;
        Log("Body: drawn under your headset - neck %.0f units below your eyes, hips %.0f units above the floor (the spine "
            "alone would put them at %.0f; legs %.0f long), chest turned %.0f deg, size %.2f, arms: left %s, right %s",
            E.z - N.z, Pz - floorZ, wantPz - floorZ, legLen, g_bf.twist, useScale,
            armed[0] ? "to your hand" : "the game's", armed[1] ? "to your hand" : "the game's");
    }
}

// ---- holsters: the guns you aren't holding, drawn on your body with the game's own models. Each is
// drawn by putting its StaticMesh (and skins) on the held weapon's third-person actor for one draw,
// through the game's own SetStaticMesh, then putting the actor back exactly as it was.
static void LearnMeshOffsets()
{
    if (g_offSM == -2) {
        g_offSM = UE2_PropOffsetIn("Actor", "StaticMesh");
        g_offSkins = UE2_PropOffsetIn("Actor", "Skins");
        g_offRenderRev = UE2_PropOffsetIn("Actor", "RenderRevision");
        if (g_offSM < 0x28 || g_offSM > 0x400) g_offSM = -1;
        if (g_offSkins < 0x28 || g_offSkins > 0x1000) g_offSkins = -1;
        if (g_offRenderRev < 0x28 || g_offRenderRev > 0x400) g_offRenderRev = -1;
        Log("Holsters: StaticMesh at +0x%X, Skins at +0x%X, RenderRevision at +0x%X", g_offSM, g_offSkins, g_offRenderRev);
    }
}
static bool SetActorMesh(void* a, void* sm)
{
    uint8_t* p = (uint8_t*)a;
    LearnMeshOffsets();
    if (g_offSM < 0) return false;
    struct { void* sm; uint8_t pad[16]; } ps = {}; ps.sm = sm;
    if (CallFn(a, "SetStaticMesh", g_nmSetSM, &ps) && *(void**)(p + g_offSM) == sm) return true;
    static bool warned = false;
    if (!warned) { warned = true; Log("Holsters: SetStaticMesh didn't take - writing the mesh directly"); }
    *(void**)(p + g_offSM) = sm;
    if (g_offRenderRev > 0) ++*(int*)(p + g_offRenderRev);      // the renderer rebuilds its cached data for the actor
    return true;
}
static void DrawHolstered(void* canvas, void* edx, void* a, const HolsterDraw& hd, int wire, int clearZ, float fov)
{
    uint8_t* p = (uint8_t*)a;
    if (!hd.sm || !LooksLikeUObject(hd.sm)) return;
    LearnMeshOffsets();
    if (g_offSM < 0) return;
    void* oldSM = *(void**)(p + g_offSM);
    if (!SetActorMesh(a, hd.sm)) return;
    uint8_t skins[8];
    if (g_offSkins > 0) {
        memcpy(skins, p + g_offSkins, 8);
        if (hd.skinsFrom && (LooksLikeUObject(hd.skinsFrom) || LooksLikeDefaults(hd.skinsFrom)) && !IsBadReadPtr((uint8_t*)hd.skinsFrom + g_offSkins, 8)) memcpy(p + g_offSkins, (uint8_t*)hd.skinsFrom + g_offSkins, 8);
        else memset(p + g_offSkins, 0, 8);
    }
    TPSaved s;
    TP_BeginEx(a, hd.loc, hd.rot, s, hd.scale);
    RCVR_SetMeshFilter(hd.filter);
    oDrawActor(canvas, edx, a, wire, clearZ, fov);
    RCVR_SetMeshFilter(0);
    TP_End(a, s);
    if (g_offSkins > 0) memcpy(p + g_offSkins, skins, 8);
    SetActorMesh(a, oldSM);
    static int logs = 0;
    if (logs < 6) { ++logs; Log("Holsters: drew a holstered weapon (mesh %p, size %.2f)", hd.sm, hd.scale); }
}
// The gun in your hand drawn with another model of the same gun (physical attachments: the bare blaster while
// its module is off), skins from that model's defaults; everything put back afterwards.
struct MeshSwap { void* a; void* oldSM; uint8_t skins[8]; bool on; };
static void SwapMeshBegin(void* a, void* sm, void* skinsFrom, MeshSwap& ms)
{
    ms.a = a; ms.on = false;
    uint8_t* p = (uint8_t*)a;
    if (!sm || !LooksLikeUObject(sm)) return;
    LearnMeshOffsets();
    if (g_offSM < 0) return;
    ms.oldSM = *(void**)(p + g_offSM);
    if (ms.oldSM == sm || !SetActorMesh(a, sm)) return;
    if (g_offSkins > 0) {
        memcpy(ms.skins, p + g_offSkins, 8);
        if (skinsFrom && (LooksLikeUObject(skinsFrom) || LooksLikeDefaults(skinsFrom)) && !IsBadReadPtr((uint8_t*)skinsFrom + g_offSkins, 8)) memcpy(p + g_offSkins, (uint8_t*)skinsFrom + g_offSkins, 8);
        else memset(p + g_offSkins, 0, 8);
    }
    ms.on = true;
}
static void SwapMeshEnd(MeshSwap& ms)
{
    if (!ms.on) return;
    uint8_t* p = (uint8_t*)ms.a;
    if (g_offSkins > 0) memcpy(p + g_offSkins, ms.skins, 8);
    SetActorMesh(ms.a, ms.oldSM);
    ms.on = false;
}

// ---- a live actor drawn somewhere else for one draw (a scavenger droid clamped on your visor). It is NOT moved the
// way the held gun's model is: SetLocation (ULevel::FarMoveActor) takes an actor off whatever it's based on, and the
// droid is based on your body - the game's own throw-off and its death both go through that. So, as for your body
// (DrawBody), only its Location / Rotation are written for the draw, off its bone, and the engine's own "it moved"
// (AActor::ClearRenderData - what FarMoveActor calls) makes the renderer take the new place. Its collision, base and
// touching are never touched; everything is put back afterwards. Canvas.DrawActor draws hidden actors (the game's
// first-person weapons are hidden too), so its world copy can stay hidden.
typedef void (__fastcall* ClearRenderData_t)(void* actor, void* edx);
static ClearRenderData_t pClearRenderData = nullptr;
static void RenderMoved(void* a)
{
    if (pClearRenderData) { pClearRenderData(a, nullptr); return; }
    LearnMeshOffsets();
    if (g_offRenderRev > 0) ++*(int*)((uint8_t*)a + g_offRenderRev);
}
static void DrawPuppet(void* canvas, void* edx, void* a, const FVector& loc, const FRotator& rot, int wire, int clearZ, float fov)
{
    uint8_t* p = (uint8_t*)a;
    if (g_offLocation < 0 || g_offRotation < 0 || !SaneV(loc) || IsBadReadPtr(p, 0x200)) return;
    static int offBone = -2;                   // (its own lookup: TP_BeginEx learns more than this on its first call)
    if (offBone == -2) { offBone = UE2_PropOffsetIn("Actor", "AttachmentBone"); if (offBone < 0x40 || offBone > 0x1000) offBone = -1; }
    FVector sl = *(FVector*)(p + g_offLocation); FRotator sr = *(FRotator*)(p + g_offRotation);
    int bone = offBone > 0 ? *(int*)(p + offBone) : 0;
    if (offBone > 0) *(int*)(p + offBone) = 0;                 // NAME_None: not drawn where its bone is
    *(FVector*)(p + g_offLocation) = loc; *(FRotator*)(p + g_offRotation) = rot;
    RenderMoved(a);
    oDrawActor(canvas, edx, a, wire, clearZ, fov);
    if (Motion_ScavWantsEye()) {                                // where its head really is as it clings (its eye bone)
        float ds = g_offScale > 0 ? *(float*)(p + g_offScale) : 1.0f;
        FVector b;
        if (ds > 0.01f && ds < 20.0f && UE2_GetBoneLocation(a, "eyeYaw", b)) {
            Axes ax = RotAxes(rot);                                 // (as the engine turned it)
            BV d = bsub(bv(b), bv(loc));
            Motion_ScavEyeSeen(bdot(d, ax.X) / ds, bdot(d, ax.Y) / ds, bdot(d, ax.Z) / ds);
        }
    }
    *(FVector*)(p + g_offLocation) = sl; *(FRotator*)(p + g_offRotation) = sr;
    if (offBone > 0) *(int*)(p + offBone) = bone;
    RenderMoved(a);
    static int logs = 0;
    if (logs < 3) { ++logs; Log("Scav droid: drawn on your visor, %.0f units from where the game has it (%s)",
                                sqrtf((loc.X - sl.X) * (loc.X - sl.X) + (loc.Y - sl.Y) * (loc.Y - sl.Y) + (loc.Z - sl.Z) * (loc.Z - sl.Z)),
                                pClearRenderData ? "ClearRenderData" : "RenderRevision"); }
}

// ---- animated first-person guns (the Geonosian elite beam). Its third-person model is a single static mesh, but
// the first-person one (arms and gun, a skeletal mesh) is alive: four needles on its side twitch all the time and
// the barrel spins up when it charges and fires. The game keeps animating that model (it's the weapon itself), so
// it is drawn in your hand in place of the third-person one:
//  - where the gun is in the game's own animated pose is read off three of its bones: the grip bone, the muzzle and
//    the barrel (the barrel only slides along the gun's own plane when it recoils, so the plane stays exact);
//  - the actor is then moved, turned and scaled so that frame lands exactly where the third-person model would be
//    drawn (the two models were lined up offline: same axes, the first-person one 2 units back, 5 left, 0.5 up);
//  - the arms and hands (their own material section, with their own texture) are left out of the draw (main.cpp),
//    and the actor is put back the way the game had it.
// Anything unexpected (bones missing, the pose not landing, the arms not found) and it falls back to the plain
// third-person model for good, with the reason in the log.
struct FPGun { const char* mesh; float scale; float tx, ty, tz; int armTris; float top; };
static const FPGun kFPGuns[] = {
    //  mesh                scale  offset (third-person model units)  arms   top of the gun above the handle
    { "HudArmsEliteBeam", 1.0f, -2.0f, -5.0f, 0.5f,                  1670,  22.6f },   // (top: 1.4 lower with the game's hold)
};
static DWORD g_fpDrawnMs = 0; static float g_fpTop = 0.0f;
// The held gun's top (third-person model units) while its first-person model is the one in your hand, else -1:
// the ammo counter sits on it.
float UE2_HeldGunTop() { return (g_fpDrawnMs && GetTickCount() - g_fpDrawnMs < 300) ? g_fpTop : -1.0f; }
static int  g_offMesh = -2;
static bool g_fpBroken = false;
static int  g_fpNameGrip = 0, g_fpNameMuzzle = 0, g_fpNameBarrel = 0, g_fpNameNeedle = 0;
static const FPGun* FP_GunFor(void* a)
{
    static bool wasOn = true;
    if (g_cfg.animatedGuns && !wasOn) g_fpBroken = false;       // switched back on in the menu: try again
    wasOn = g_cfg.animatedGuns;
    if (!g_cfg.animatedGuns || g_fpBroken || !a) return nullptr;
    if (g_offMesh == -2) { g_offMesh = UE2_PropOffsetIn("Actor", "Mesh"); if (g_offMesh < 0x28 || g_offMesh > 0x1000) g_offMesh = -1; }
    if (g_offMesh < 0 || IsBadReadPtr((uint8_t*)a + g_offMesh, 4)) return nullptr;
    void* mesh = *(void**)((uint8_t*)a + g_offMesh);
    const char* nm = mesh ? UE2_ObjName(mesh) : nullptr;
    if (!nm) return nullptr;
    for (const FPGun& g : kFPGuns) if (_stricmp(nm, g.mesh) == 0) return &g;
    static int unk = 0;
    if (unk < 2 && strstr(nm, "EliteBeam")) { ++unk; Log("Animated gun: first-person model '%s' isn't one RCVR knows - third-person model", nm); }
    return nullptr;
}
// 0 read, 1 the engine has no such function (give up), 2 not posed yet (a NaN)
static int FP_Bone(void* a, int nm, BV& out)
{
    struct { int name; uint8_t space; uint8_t pad0[3]; FVector ret; uint8_t pad[32]; } p = {};
    p.name = nm;
    if (!CallFn(a, "GetBoneLocation", g_nmBoneLoc, &p)) return 1;
    out = bv(p.ret);
    return (p.ret.X == p.ret.X && p.ret.Y == p.ret.Y && p.ret.Z == p.ret.Z) ? 0 : 2;
}
static void FP_Fail(const char* why)
{
    g_fpBroken = true;
    Log("Animated gun: %s - holding the third-person model instead", why);
}
// Telling the arms from the gun: the gun's own texture is learned from one hidden draw of its third-person model
// (both models use the same one); the first-person model's arms are then the biggest part drawn with another
// texture, about the size of its arms section. Failing that, the arms section's own triangle count.
static void*    g_fpGunTex = nullptr;      // (void*)1: couldn't be learned
static int      g_fpArmsMode = 0;          // 0 not yet, 3 by texture, 2 by triangle count
static void*    g_fpArmsTex = nullptr;
static unsigned g_fpArmsTris = 0;          // triangles left out when it worked
static void FP_Forget() { g_fpGunTex = nullptr; g_fpArmsMode = 0; g_fpArmsTex = nullptr; g_fpArmsTris = 0; }
static void FP_LogDraws(const char* what, const DrawSeen* d, int n)
{
    char buf[512]; int o = 0; buf[0] = 0;
    for (int i = 0; i < n && o < (int)sizeof(buf) - 48; ++i)
        o += snprintf(buf + o, sizeof(buf) - o, "%s%u tris (tex %p%s%s)", i ? ", " : "", d[i].n, d[i].tex,
                      d[i].tex && d[i].tex == g_fpGunTex ? " = gun" : "", d[i].left ? ", left out" : "");
    Log("Animated gun: %s: %d draws - %s", what, n, buf);
}
static unsigned TexTris(const DrawSeen* d, int n, void* tex) { unsigned s = 0; for (int j = 0; j < n; ++j) if (d[j].tex == tex) s += d[j].n; return s; }
static void FP_LearnGunTexture(void* canvas, void* edx, void* tp, int wire, int clearZ, float fov)
{
    DrawSeen d[24]; int left = 0;
    RCVR_WatchDraws(1, 0, nullptr);
    oDrawActor(canvas, edx, tp, wire, clearZ, fov);
    int n = RCVR_WatchDrawsEnd(d, 24, &left);
    if (n <= 0) return;                                       // nothing drawn this time: try again next frame
    void* best = nullptr; unsigned bestN = 0;
    for (int i = 0; i < n; ++i) { unsigned s = d[i].tex ? TexTris(d, n, d[i].tex) : 0; if (s > bestN) { bestN = s; best = d[i].tex; } }
    g_fpGunTex = best ? best : (void*)1;
    FP_LogDraws("third-person model (to learn the gun's texture)", d, n);
}
// 1 learned, 0 try again later, -1 can't be done
static int FP_LearnArms(const DrawSeen* d, int n, int armTris)
{
    if (n <= 0) return 0;
    FP_LogDraws("first-person model", d, n);
    void* best = nullptr; unsigned bestN = 0; bool gunSeen = false;
    for (int i = 0; i < n; ++i) {
        if (d[i].tex && d[i].tex == g_fpGunTex) gunSeen = true;
        if (!d[i].tex || d[i].tex == g_fpGunTex || g_fpGunTex == (void*)1) continue;
        unsigned s = TexTris(d, n, d[i].tex);
        if (s > bestN) { bestN = s; best = d[i].tex; }
    }
    if (best && gunSeen && bestN * 2 >= (unsigned)armTris && bestN <= (unsigned)armTris * 3 / 2) {
        g_fpArmsMode = 3; g_fpArmsTex = best; g_fpArmsTris = bestN;
        Log("Animated gun: its arms are the %u triangles drawn with texture %p - left out", bestN, best);
        return 1;
    }
    for (int i = 0; i < n; ++i)
        if ((int)d[i].n == armTris) {
            g_fpArmsMode = 2; g_fpArmsTris = (unsigned)armTris;
            Log("Animated gun: its arms are the %d-triangle section - left out", armTris);
            return 1;
        }
    return -1;
}
static void FP_Put(void* a, const FVector& loc, const FRotator& rot, float scale)
{
    uint8_t* p = (uint8_t*)a;
    struct { float v; uint8_t pad[16]; } ps = {}; ps.v = scale;
    CallFn(a, "SetDrawScale", g_nmSetScale, &ps);
    *(float*)(p + g_offScale) = scale;
    struct { FVector v; int ret; uint8_t pad[32]; } pl = {}; pl.v = loc;
    struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = rot;
    CallFn(a, "SetLocation", g_nmSetLoc, &pl);
    CallFn(a, "SetRotation", g_nmSetRot, &pr);
    *(FVector*)(p + g_offLocation) = loc; *(FRotator*)(p + g_offRotation) = rot;
}
// Into your hand - refused (false) for a NaN or absurd place or size, which would wreck the actor.
static bool FP_Place(void* a, const FVector& loc, const FRotator& rot, float scale)
{
    if (!SaneV(loc) || !SaneScale(scale)) return false;
    FP_Put(a, loc, rot, scale);
    return true;
}

// The game's own close-up of a scavenger droid drilling at your visor (the AttachedScavDroid "weapon", mesh
// HudArmsScav: the droid clamped over the visor, its drill bit spinning at the glass, and the commando's arm with a
// knife), animated by the game itself (landing, drilling, the final push). motion.cpp says where: locked to your
// headset and shrunk so its drill is at your visor. Drawn without the arm and knife (its elbow_L bone carries both:
// scaled to nothing). It's really put there, not just drawn there, so the sparks the game hangs on its drill bit
// drill at your visor too (the game moves it back in front of its own camera each frame before drawing it).
static void* g_dvActor = nullptr;            // the close-up last put on your visor (shrunk, arm hidden), and its own
static float g_dvScale0 = 1.0f;              // DrawScale before that
// Any other way it's drawn (screen mode, the setting off, VR paused, the droid torn off...): as the game had it.
static void DrillViewRestore(void* a)
{
    if (!g_dvActor || a != g_dvActor) return;
    g_dvActor = nullptr;
    if (!LooksLikeUObject(a)) return;
    SetBoneScale(a, "elbow_L", 1.0f);
    struct { float v; uint8_t pad[16]; } ps = {}; ps.v = g_dvScale0;
    CallFn(a, "SetDrawScale", g_nmSetScale, &ps);
    if (g_offScale > 0) *(float*)((uint8_t*)a + g_offScale) = g_dvScale0;
    static int logs = 0;
    if (logs++ < 3) Log("Scav droid: the game's close-up is back as the game had it (DrawScale %.2f, arm shown)", g_dvScale0);
}
static void DrawDrillView(void* canvas, void* edx, void* a, const FVector& loc, const FRotator& rot, float scale, int wire, int clearZ, float fov)
{
    uint8_t* p = (uint8_t*)a;
    if (!SaneV(loc) || !SaneScale(scale) || IsBadReadPtr(p, 0x200)) return;
    if (a != g_dvActor) {
        g_dvActor = a;
        g_dvScale0 = g_offScale > 0 ? *(float*)(p + g_offScale) : 1.0f;
        if (!SaneScale(g_dvScale0)) g_dvScale0 = 1.0f;
    }
    SetBoneScale(a, "elbow_L", 0.0f);
    struct { float v; uint8_t pad[16]; } ps = {}; ps.v = scale;
    struct { FVector v; int noCheck; int ret; uint8_t pad[32]; } pl = {}; pl.v = loc;
    struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = rot;
    CallFn(a, "SetDrawScale", g_nmSetScale, &ps);
    CallFn(a, "SetLocation", g_nmSetLoc, &pl);
    CallFn(a, "SetRotation", g_nmSetRot, &pr);
    if (g_offScale > 0) *(float*)(p + g_offScale) = scale;            // (as the engine draws it, whatever those did)
    if (g_offLocation > 0) *(FVector*)(p + g_offLocation) = loc;
    if (g_offRotation > 0) *(FRotator*)(p + g_offRotation) = rot;
    RenderMoved(a);
    oDrawActor(canvas, edx, a, wire, clearZ, fov);
    static int draws = 0, logs = 0;
    if (++draws % 240 == 120 && logs < 3) {                // (a couple of seconds in: drilling, not landing)
        FVector b;
        if (UE2_GetBoneLocation(a, "drill_R", b)) {
            ++logs;
            Axes ax = RotAxes(rot);
            BV d = bsub(bv(b), bv(loc));
            Log("Scav droid: the game's close-up of it on your visor - its drill bit %.1f %.1f %.1f model units from its origin "
                "(mesh data: 22.8 0 -3.3 as it drills), %.1f cm from your eyes (DrawScale %.3f)",
                bdot(d, ax.X) / scale, bdot(d, ax.Y) / scale, bdot(d, ax.Z) / scale, blen(d) * 100.0f / g_cfg.worldScale, scale);
        }
    }
}
// a: the first-person weapon; loc3/rot3/k3: where (and how big) the third-person model is drawn in your hand.
// Returns true if it drew the gun (else the caller draws the third-person model).
static bool FP_DrawInHand(void* canvas, void* edx, void* a, void* tp, const FPGun& g, const FVector& loc3, const FRotator& rot3, float k3,
                          int wire, int clearZ, float fov)
{
    uint8_t* p = (uint8_t*)a;
    if (g_offScale < 0 || g_offLocation < 0 || g_offRotation < 0) return false;
    if (!g_fpNameGrip) {
        g_fpNameGrip = NameOf("weaponAttach_R"); g_fpNameMuzzle = NameOf("muzzle");
        g_fpNameBarrel = NameOf("barrel"); g_fpNameNeedle = NameOf("needleB2");
    }
    // the bones' places on the gun (grip bone frame, model units)
    static const BV kM = bv(33.5826f, 0.0f, 11.7063f);       // muzzle (fixed)
    static const BV kB = bv(11.1955f, 0.26197f, 11.9719f);   // barrel at rest (firing, it slides back to x 6..8, z 11.1)
    static const float kMElev = 19.22f;                      // the muzzle's angle above the grip bone's X axis (degrees)
    static int notReady = 0;                                 // frames in a row the model couldn't be used yet
    // The model can't be used yet (not posed, or the barrel out of its plane before any good frame): draw it hidden
    // (every triangle left out) so the engine poses it, and hold the third-person model meanwhile.
    auto warmUp = [&](const char* why) -> bool {
        if (notReady < 3) Log("Animated gun: %s - posing the model, hidden", why);
        if (++notReady > 600) { FP_Fail(why); return false; }
        RCVR_WatchDraws(1, 0, nullptr);
        oDrawActor(canvas, edx, a, wire, clearZ, fov);
        RCVR_WatchDrawsEnd(nullptr, 0, nullptr);
        return false;
    };
    static void* lastActor = nullptr;
    static Axes Grel; static bool haveGrel = false;          // the last good frame, relative to the actor
    if (a != lastActor || !g_fpDrawnMs || GetTickCount() - g_fpDrawnMs > 500) haveGrel = false;   // a new weapon, or a break
    lastActor = a;
    // 1. the gun's frame as the game has it now
    BV Pb, Pm, Pr;
    int r1 = FP_Bone(a, g_fpNameGrip, Pb), r2 = r1 ? r1 : FP_Bone(a, g_fpNameMuzzle, Pm);
    if (r1 == 1 || r2 == 1) { FP_Fail("its bones can't be read"); return false; }
    if (r1 || r2) return warmUp("its bones aren't posed yet");
    BV Mw = bsub(Pm, Pb);
    float Sc = blen(Mw) / blen(kM);                          // world units per model unit, as drawn now
    if (!(Sc > 1e-3f && Sc < 1e3f)) return warmUp("its muzzle bone isn't where expected");
    FRotator R0 = *(FRotator*)(p + g_offRotation);
    FVector  L0 = *(FVector*)(p + g_offLocation);
    float    d0 = *(float*)(p + g_offScale);
    Axes Aa = RotAxes(R0);
    Axes G; bool fresh = false;
    if (FP_Bone(a, g_fpNameBarrel, Pr) == 0) {
        // The barrel lies in the gun's own plane at rest and while it recoils; only the melee thrust takes it out.
        BV Bw = bsub(Pr, Pb);
        float bl = blen(Bw) / Sc;
        BV n = bcross(Mw, Bw);
        float c = bdot(Mw, Bw) / (blen(Mw) * blen(Bw) + 1e-9f);
        float ang = acosf(fmaxf(-1.0f, fminf(1.0f, c))) * 57.29578f;
        bool rest = fabsf(bl - 16.42f) < 0.5f && fabsf(ang - 27.7f) < 2.5f;
        bool fire = bl > 12.3f && bl < 14.2f && fabsf(bl * sinf((ang + kMElev) / 57.29578f) - 11.12f) < 0.5f;
        if ((rest || fire) && blen(n) > 1e-6f) {
            BV e1 = bnorm(kM), e3 = bnorm(bcross(kM, kB)), e2 = bcross(e3, e1);
            BV E1 = bnorm(Mw), E3 = bmul(n, 1.0f / blen(n)), E2 = bcross(E3, E1);
            G.X = badd(badd(bmul(E1, e1.x), bmul(E2, e2.x)), bmul(E3, e3.x));
            G.Y = badd(badd(bmul(E1, e1.y), bmul(E2, e2.y)), bmul(E3, e3.y));
            G.Z = badd(badd(bmul(E1, e1.z), bmul(E2, e2.z)), bmul(E3, e3.z));
            fresh = true;
        } else {
            static int jl = 0;
            if (jl < 3) { ++jl; Log("Animated gun: barrel %.1f units from the grip bone at %.0f degrees - out of the gun's plane (melee?), holding the last frame", bl, ang); }
        }
    }
    if (fresh) {
        Grel.X = bv(bdot(G.X, Aa.X), bdot(G.X, Aa.Y), bdot(G.X, Aa.Z));
        Grel.Y = bv(bdot(G.Y, Aa.X), bdot(G.Y, Aa.Y), bdot(G.Y, Aa.Z));
        Grel.Z = bv(bdot(G.Z, Aa.X), bdot(G.Z, Aa.Y), bdot(G.Z, Aa.Z));
        haveGrel = true;
    } else if (haveGrel) {
        G.X = badd(badd(bmul(Aa.X, Grel.X.x), bmul(Aa.Y, Grel.X.y)), bmul(Aa.Z, Grel.X.z));
        G.Y = badd(badd(bmul(Aa.X, Grel.Y.x), bmul(Aa.Y, Grel.Y.y)), bmul(Aa.Z, Grel.Y.z));
        G.Z = badd(badd(bmul(Aa.X, Grel.Z.x), bmul(Aa.Y, Grel.Z.y)), bmul(Aa.Z, Grel.Z.z));
    } else return warmUp("its barrel bone isn't where expected");
    // 2. where it should be: on the third-person model's place in your hand
    Axes At = RotAxes(rot3);
    float St = k3 * g.scale;
    BV Pt = badd(bv(loc3), bmul(badd(badd(bmul(At.X, g.tx), bmul(At.Y, g.ty)), bmul(At.Z, g.tz)), k3));
    // 3. move the actor by the transform taking the one onto the other
    float r = St / Sc;
    Axes An = { AxApply(G, At, Aa.X), AxApply(G, At, Aa.Y), AxApply(G, At, Aa.Z) };
    BV Ln = badd(Pt, bmul(AxApply(G, At, bsub(bv(L0), Pb)), r));
    FVector locN = { Ln.x, Ln.y, Ln.z };
    if (!FP_Place(a, locN, AxesRot(An), d0 * r)) return false;      // a bad pose this frame: the third-person model instead
    // 4. check it landed (often at first, then now and then; only on a fresh frame - a held one is off by design)
    static int checks = 0, bad = 0;
    if (fresh && (checks < 30 || (checks % 90) == 0)) {
        BV Pb2, Pm2;
        BV wantM = badd(Pt, bmul(badd(badd(bmul(At.X, kM.x), bmul(At.Y, kM.y)), bmul(At.Z, kM.z)), St));
        bool ok = FP_Bone(a, g_fpNameGrip, Pb2) == 0 && FP_Bone(a, g_fpNameMuzzle, Pm2) == 0;
        float e1 = ok ? blen(bsub(Pb2, Pt)) : -1, e2 = ok ? blen(bsub(Pm2, wantM)) : -1;
        float tol = 1.0f + 0.03f * St * blen(kM);
        bool good = ok && e1 < tol && e2 < tol;
        bad = good ? 0 : bad + 1;
        if (checks < 3 || !good) {
            BV Pn; float side = 0;
            if (FP_Bone(a, g_fpNameNeedle, Pn) == 0) side = bdot(bsub(Pn, Pt), At.Y) / St;
            Log("Animated gun: placed in your hand - grip bone %.2f, muzzle %.2f units off (scale %.3f -> %.3f, needles at %+.1f across)%s",
                e1, e2, d0, d0 * r, side, good ? "" : " - NOT where it should be");
        }
        if (bad >= 3) { FP_Put(a, L0, R0, d0); FP_Fail("it didn't land in your hand"); return false; }
    }
    if (fresh) ++checks;
    notReady = 0;
    // 5. the first time: a hidden draw, to tell its arms from the gun
    DrawSeen seen[24]; int left = 0;
    if (!g_fpArmsMode) {
        RCVR_WatchDraws(1, 0, nullptr);
        oDrawActor(canvas, edx, a, wire, clearZ, fov);
        int n = RCVR_WatchDrawsEnd(seen, 24, &left);
        int lr = FP_LearnArms(seen, n, g.armTris);
        if (lr < 0) { FP_Put(a, L0, R0, d0); FP_Fail("its arms couldn't be told apart from the gun"); return false; }
        if (lr == 0) { FP_Put(a, L0, R0, d0); return false; }
    }
    // 6. the lights the engine gives a gun at this spot: the third-person model, drawn hidden right here (the first-
    //    person model alone comes out nearly black at this size and place)
    if (tp) {
        RCVR_WatchDraws(4, 0, nullptr);
        oDrawActor(canvas, edx, tp, wire, clearZ, fov);
        RCVR_WatchDrawsEnd(nullptr, 0, nullptr);
    }
    // 7. draw it without the arms, then put it back the way the game had it. If its lighting is done in a shader (the
    //    lights can't be handed over), it gets some ambient glow instead.
    static int offGlow = -2;
    if (offGlow == -2) { offGlow = UE2_PropOffsetIn("Actor", "AmbientGlow"); if (offGlow < 0x28 || offGlow > 0x1000) offGlow = -1; }
    uint8_t glow0 = offGlow > 0 ? *(p + offGlow) : 0;
    bool glow = offGlow > 0 && RCVR_GunLightsCopied() == 0 && glow0 < 64;
    if (glow) {
        *(p + offGlow) = 64;
        static bool gl = false;
        if (!gl) { gl = true; Log("Animated gun: its lighting is done in a shader - given some ambient glow instead"); }
    }
    RCVR_WatchDraws(g_fpArmsMode, g.armTris, g_fpArmsTex);
    oDrawActor(canvas, edx, a, wire, clearZ, fov);
    int n = RCVR_WatchDrawsEnd(seen, 24, &left);
    if (glow) *(p + offGlow) = glow0;
    FP_Put(a, L0, R0, d0);
    g_fpDrawnMs = GetTickCount(); g_fpTop = g.top;
    static int draws = 0, wrong = 0, relearn = 0, good = 0;
    if (draws++ < 2) FP_LogDraws("drawn in your hand", seen, n);
    if (n > 0) {
        unsigned leftTris = 0;
        for (int i = 0; i < n && i < 24; ++i) if (seen[i].left) leftTris += seen[i].n;
        bool ok = leftTris * 2 >= g_fpArmsTris && leftTris <= g_fpArmsTris * 3 / 2;   // about the arms, not the gun
        if (!ok) {
            ++wrong; good = 0;
            if (wrong <= 3) { Log("Animated gun: %u triangles left out of that draw, expected about %u (the arms)", leftTris, g_fpArmsTris); FP_LogDraws("that draw", seen, n); }
            if (wrong >= 2) {                 // textures re-made (screen mode change, level change...): learn them again
                wrong = 0;
                if (++relearn <= 8) FP_Forget();
                else FP_Fail("its arms couldn't be told apart from the gun");
            }
        } else { wrong = 0; if (++good > 3000) { good = 0; relearn = 0; } }
    }
    return true;
}

// ---- the prologue's briefing "weapons" (CTInventory.Baby, Boy and BriefingHelmet: the baby's arms in the growth tank, the
// boy's training helmet in the classroom, the commando's arms putting his helmet on). The game places them for its own
// camera - your pawn's eyes, turned as the game turns you - so in VR they stayed put as your head turned (and were left
// out altogether while it briefs you, like any first-person arms in a scripted scene). Now, while it briefs you, they're
// drawn moved with your head: where they'd be in front of the game's camera, in front of yours, with no gloves or body
// of your own (motion.cpp: Motion_BriefingArmsShown). Any other time - outside a briefing, or one whose scene is over
// (the game brings the baby's arms back on the way into the battle simulator) - not at all.
static bool BriefingArmsClass(const char* c) { return c && (!strcmp(c, "Baby") || !strcmp(c, "Boy") || !strcmp(c, "BriefingHelmet")); }
static void DrawHeadLocked(void* canvas, void* edx, void* a, const char* cls, int wire, int clearZ, float fov)
{
    uint8_t* p = (uint8_t*)a;
    FVector head; FRotator hrot;
    if (!g_haveBody || g_offLocation < 0 || g_offRotation < 0 || IsBadReadPtr(p, 0x200) || !VR_GetHeadView(head, hrot)) return;
    FVector sl = *(FVector*)(p + g_offLocation); FRotator sr = *(FRotator*)(p + g_offRotation);
    Axes B = RotAxes(g_bodyRot), H = RotAxes(hrot);             // the game's camera, and your head
    BV d = AxApply(B, H, bsub(bv(sl), bv(g_bodyLoc)));
    FVector loc = { head.X + d.x, head.Y + d.y, head.Z + d.z };
    if (!SaneV(loc) || blen(d) > 500.0f) return;                // (placed for some other camera: not drawn)
    FRotator rot = AxesRotAny(AxesXform(B, H, RotAxes(sr)));
    *(FVector*)(p + g_offLocation) = loc; *(FRotator*)(p + g_offRotation) = rot;
    RenderMoved(a);
    oDrawActor(canvas, edx, a, wire, clearZ, fov);
    *(FVector*)(p + g_offLocation) = sl; *(FRotator*)(p + g_offRotation) = sr;
    RenderMoved(a);
    static char said[64] = "";
    if (strcmp(said, cls)) { snprintf(said, sizeof(said), "%s", cls); Log("Briefing: '%s' drawn in front of your eyes, moved with your head (%.0f units ahead)", cls, blen(d)); }
}
static void __fastcall hkDrawActor(void* canvas, void* edx, void* actor, int wire, int clearZ, float fov)
{
    if (VR_ScopePass()) return;                                  // the scope's view: no gun, hands or overlays in it
    NightVision_NoteOverlay();                                   // (night vision's log: what's drawn before and after it)
    FxTrace(" gun/body");
    if (actor && g_offLocation >= 0) {
        FVector loc; FRotator rot;
        char cls[96] = "Weapon";
        UE2_ClassName(actor, cls, sizeof(cls));
        {   // diagnostics: which actors the game draws as overlays (first-person arms, helmet HUD parts...)
            static char seen[24][64]; static int nSeen = 0;
            bool known = false;
            for (int i = 0; i < nSeen; ++i) if (strcmp(seen[i], cls) == 0) { known = true; break; }
            if (!known && nSeen < 24) { snprintf(seen[nSeen++], 64, "%s", cls); Log("Overlay actor drawn: %s (fov %.0f)", cls, fov); }
        }
        void* draw = actor;
        if (BriefingArmsClass(cls) && Motion_Active() && !VR_InScreenMode()) {   // the prologue's arms or helmet (above)
            if (Motion_BriefingArmsShown()) DrawHeadLocked(canvas, edx, actor, cls, wire, clearZ, fov);
            Hands_Draw(VR_Device(), VR_CurrentEye(), true);      // (none while they're shown)
            return;
        }
        if (Motion_HideOverlayActor(actor)) {                    // scripted scene: no floating first-person arms
            Hands_Draw(VR_Device(), VR_CurrentEye(), true);
            return;
        }
        {   // on a turret: its first-person gun (arms and all) isn't drawn - the turret itself is in view (motion.cpp shows
            // it), with your body and hands. In its own first-person view (the AT-TE's cannon): that gun and arms are the
            // view - drawn where the game puts them (in front of its eye, along the gun), at the view's true size, with
            // no gloves or body of your own
            void* tu = nullptr; void* tb = nullptr;
            int tov = Motion_TurretOverlay(actor, &tu, &tb);
            if (tov == 2) {
                float gf = VR_GameFov();
                oDrawActor(canvas, edx, actor, wire, clearZ, gf > 1.0f ? gf : fov);
                static int logged = 0;
                if (!logged++) Log("Turret: its own first-person view (%s) drawn where the game puts it - in front of its eye, along the gun", cls);
                return;
            }
            if (tov == 1) {
                GunPose gp = {};
                float gf = VR_GameFov(), tf = gf > 1.0f ? gf : fov;
                DrawBody(canvas, edx, wire, tf, &gp);
                Hands_Draw(VR_Device(), VR_CurrentEye(), true);
                static int logged = 0;
                if (!logged++) Log("Turret: its first-person view (%s) not drawn - the turret itself is in view", cls);
                return;
            }
        }
        // a scavenger droid on your visor: the game's first-person view of it (arms and droid) is replaced by the droid
        // itself, clamped to your face (or in the hand tearing it off); with any other overlay it's drawn as well
        void* sd = nullptr; FVector sl = {}; FRotator sr = {}; float sf = fov;
        float ss = 0.0f;
        int scav = Motion_ScavOverlay(actor, cls, &sd, sl, sr, sf, ss);
        if (scav != 3) DrillViewRestore(actor);
        if (sd && !LooksLikeUObject(sd)) sd = nullptr;
        if (scav == 3) {                                           // the game's close-up, on your visor
            GunPose gp = {};
            DrawBody(canvas, edx, wire, sf, &gp);
            DrawDrillView(canvas, edx, actor, sl, sr, ss, wire, clearZ, sf);
            Hands_Draw(VR_Device(), VR_CurrentEye(), true);
            return;
        }
        if (scav == 1) {
            GunPose gp = {};
            DrawBody(canvas, edx, wire, sf, &gp);
            if (sd) DrawPuppet(canvas, edx, sd, sl, sr, wire, clearZ, sf);
            Hands_Draw(VR_Device(), VR_CurrentEye(), true);
            return;
        }
        if (scav != 2) sd = nullptr;
        if (Motion_WeaponDraw(actor, cls, &draw, loc, rot, fov)) {
            {
                GunPose gp = {};
                if (draw != actor && g_offRelLoc >= 0 && g_offRelRot >= 0) {
                    gp.valid = true; gp.loc = loc; gp.rot = rot;
                    gp.relLoc = *(FVector*)((uint8_t*)draw + g_offRelLoc);
                    gp.relRot = *(FRotator*)((uint8_t*)draw + g_offRelRot);
                }
                DrawBody(canvas, edx, wire, fov, &gp);
            }
            if (draw != actor) {                                // third-person model: also used by the game, so put it back after
                TPSaved s;
                MeshSwap msw = {};
                void* altSM = nullptr; void* altSkins = nullptr;
                if (Motion_HeldGunMesh(&altSM, &altSkins)) SwapMeshBegin(draw, altSM, altSkins, msw);   // module off: the bare blaster
                TP_Begin(draw, loc, rot, s);
                bool drewFP = false;
                if (const FPGun* fg = FP_GunFor(actor)) {      // elite beam: its animated first-person model instead
                    float k3 = g_offScale >= 0 ? *(float*)((uint8_t*)draw + g_offScale) : 0.0f;
                    if (k3 > 0.001f && k3 < 1000.0f) {
                        if (!g_fpGunTex) FP_LearnGunTexture(canvas, edx, draw, wire, clearZ, fov);
                        drewFP = FP_DrawInHand(canvas, edx, actor, draw, *fg, loc, rot, k3, wire, clearZ, fov);
                    }
                    static bool said = false;
                    if (drewFP && !said) { said = true; Log("Animated gun: holding the elite beam's first-person model, animated by the game"); }
                }
                if (!drewFP) {
                    g_fpDrawnMs = 0;
                    RCVR_SetMeshFilter(Motion_HideGunMag());    // physical reload: no built-in cell / magazine while yours is out
                    oDrawActor(canvas, edx, draw, wire, clearZ, fov);
                    RCVR_SetMeshFilter(0);
                }
                TP_End(draw, s);
                SwapMeshEnd(msw);
                FVector loc2; FRotator rot2;
                if (Motion_LeftGunPose(loc2, rot2)) {           // dual pistols: the same model again, in your left hand
                    TPSaved s2;
                    TP_Begin(draw, loc2, rot2, s2);
                    oDrawActor(canvas, edx, draw, wire, clearZ, fov);
                    TP_End(draw, s2);
                }
                HolsterDraw hd[32];
                int nh = Motion_HolsterDraws(hd, 32);             // the guns on your body, the DC-17m's modules, grenades,
                                                                  // the SMG's clip and latch
                for (int i = 0; i < nh; ++i) DrawHolstered(canvas, edx, draw, hd[i], wire, clearZ, fov);
            } else {
                *(FVector*) ((uint8_t*)draw + g_offLocation) = loc;
                *(FRotator*)((uint8_t*)draw + g_offRotation) = rot;
                oDrawActor(canvas, edx, draw, wire, clearZ, fov);
            }
            if (sd) DrawPuppet(canvas, edx, sd, sl, sr, wire, clearZ, sf);   // a droid landing on your visor
            Hands_Draw(VR_Device(), VR_CurrentEye(), true);    // gloves, depth-tested against the scene and the gun
            return;
        }
        {   // any other overlay (the hand signals...): your body under it all the same, at the view's true size
            GunPose gp = {};
            float gf = VR_GameFov();
            DrawBody(canvas, edx, wire, gf > 1.0f ? gf : fov, &gp);
        }
        if (Motion_HideActionArms(actor, cls)) {                 // the game's arms doing an action (an order, a panel, a
            if (sd) DrawPuppet(canvas, edx, sd, sl, sr, wire, clearZ, sf);   // charge...): not drawn, your own hands instead
            Hands_Draw(VR_Device(), VR_CurrentEye(), true);
            return;
        }
        if (sd) {
            oDrawActor(canvas, edx, actor, wire, clearZ, fov);
            DrawPuppet(canvas, edx, sd, sl, sr, wire, clearZ, sf);
            return;
        }
    }
    oDrawActor(canvas, edx, actor, wire, clearZ, fov);
}

// ---- Helmet HUD placement
// The game draws its helmet HUD (squad status, health/shield, ammo, grenades, prompts, the
// incapacitated menu) natively in UHelmet::DrawHUD through an FCanvasUtil, in screen pixels
// spread over the whole frame. On the 112-degree VR view that puts it in the far corners of the
// lenses, partly outside them. Every canvas call made inside DrawHUD has the vertices it adds
// moved into a centred area (HudFov wide). The canvas keeps its vertices in a TArray at +0xA0
// (24 bytes each: x, y, z, colour, u, v; count in the low 29 bits of +0xA4) and its screen
// matrix at +0x60 (2/W ... -2/H, centre in the translation row). World-anchored labels (squad
// names over their heads, target brackets, marker icons) are drawn elsewhere and stay put.
extern bool     g_rcvrOwnDraw;         // (vr.cpp: RCVR drawing its own pixels - nothing of the game's to move)
static int      g_hudScope = 0;        // inside UHelmet::DrawHUD (or the subtitles)
static bool     g_visorPass = false;   // this view's HUD goes onto the game's own 3D visor (GameVisor=1, its option on): as
                                       // the game lays it out - the visor is drawn at its own size (hkActorScene)
static int      g_hudFxScope = 0;      // inside the visor effects (rain, splats): leave alone
static int      g_genDepth = 0;        // nesting of canvas calls (only the outermost moves vertices)
static unsigned g_canvasFlushes = 0;   // FCanvasUtil::Flush calls (the vertex list restarts at 0)
static inline int      CanvasNum(void* cu)  { int raw = *(int*)((uint8_t*)cu + 0xA4); return (int)((unsigned)raw << 3) >> 3; }
static inline uint8_t* CanvasData(void* cu) { return *(uint8_t**)((uint8_t*)cu + 0xA0); }

float VR_HudEyeShift();
bool  VR_HudCameraShift(float depth, float size, float dist, FVector& d);
void  RCVR_SetVisorPart(int part);                    // main.cpp: the 3D visor's next draws: 1 its glass only, 2 its frame only, 0 all

static bool IsVisorIconMaterial(void* mat)
{
    if (!mat) return false;
    static void* cacheMat[64]; static bool cacheHit[64]; static unsigned gen = 0;
    if (gen != UE2_ObjectsGen()) { gen = UE2_ObjectsGen(); memset(cacheMat, 0, sizeof(cacheMat)); }   // (freed ones' addresses get reused)
    size_t slot = ((uintptr_t)mat >> 4) & 63;
    if (cacheMat[slot] != mat) {
        cacheMat[slot] = mat; cacheHit[slot] = false;
        const char* nm = (pGetName && LooksLikeUObject(mat)) ? pGetName(mat, nullptr) : nullptr;
        // Only world-anchored / center marker atlases — NOT CloneVisorIcons (which carries the perimeter HUD & squad panel)
        if (nm && (strstr(nm, "LargeVisorIcons") || strstr(nm, "MPVisorIcons") || strstr(nm, "MarkerArrows") || strstr(nm, "HUD_Use")))
            cacheHit[slot] = true;
    }
    return cacheHit[slot];
}

static void* FindPlainTexture(bool& isHD);

// Replace RCR's mis-drawn CloneVisorIcons squad position / stance tiles (e.g. (0,8) Sniper accidentally drawn with
// Anti-Armor's thick inner ring, and horizontally squashed cells) with the crisp plain Texture LargeVisorIcons_HD
// (or stock LargeVisorIcons), avoiding RCR's TexReticleScaler wrapper.
static bool TryRemapSquadIcon(void*& mat, float& u1, float& v1, float& u2, float& v2)
{
    if (!g_cfg.fixVisorIcons || g_hudScope <= 0 || !mat || !pGetName || !LooksLikeUObject(mat)) return false;

    static unsigned s_gen = 0;
    static void* s_cvi = nullptr;
    static void* s_notCvi[16] = {};
    static int   s_notCviN = 0;
    static bool  s_targetSearched = false;
    static void* s_targetTex = nullptr;
    static bool  s_targetIsHD = false;

    unsigned gen = UE2_ObjectsGen();
    if (gen != s_gen) {
        s_gen = gen;
        s_cvi = nullptr;
        s_notCviN = 0;
        s_targetSearched = false;
        s_targetTex = nullptr;
        s_targetIsHD = false;
    }

    if (mat != s_cvi) {
        for (int i = 0; i < s_notCviN; ++i)
            if (s_notCvi[i] == mat) return false;
        const char* nm = pGetName((UObjectPtr)mat, nullptr);
        if (nm && strcmp(nm, "CloneVisorIcons") == 0) {
            s_cvi = mat;
        } else {
            if (s_notCviN < 16) s_notCvi[s_notCviN++] = mat;
            return false;
        }
    }

    // CloneVisorIcons icon grid in UHelmet::DrawHUD uses 256x512 virtual divisors, 25x25 tiles spaced by 27 px:
    //   u1 = (229 - ix * 27) / 256,  u2 = (254 - ix * 27) / 256
    //   v1 = (485 - iy * 27) / 512,  v2 = (510 - iy * 27) / 512
    const float uPx1 = u1 * 256.0f, uPx2 = u2 * 256.0f;
    const float vPx1 = v1 * 512.0f, vPx2 = v2 * 512.0f;
    if (fabsf((uPx2 - uPx1) - 25.0f) >= 1.5f || fabsf((vPx2 - vPx1) - 25.0f) >= 1.5f) return false;

    const int ix = (int)floorf((229.0f - uPx1) / 27.0f + 0.5f);
    const int iy = (int)floorf((485.0f - vPx1) / 27.0f + 0.5f);
    if (fabsf(uPx1 - (229.0f - ix * 27.0f)) >= 1.5f || fabsf(vPx1 - (485.0f - iy * 27.0f)) >= 1.5f) return false;
    if (!((ix == 0 && iy >= 0 && iy <= 9) || (ix == 1 && iy >= 0 && iy <= 7))) return false;

    if (!s_targetSearched) {
        s_targetSearched = true;
        s_targetTex = FindPlainTexture(s_targetIsHD);
        Log("Squad icons: CloneVisorIcons remap target = %s",
            s_targetTex ? (s_targetIsHD ? "Texture LargeVisorIcons_HD (square HD)" : "none (the original game's icons: left as they are)")
                        : "not found (CloneVisorIcons left as they are)");
    }
    // (v171) Only onto the Remaster's HD sheet: the original game's own icons are right as they are. And looked for once a
    // level: looking again at every icon went through every object in the game each time.
    if (!s_targetTex || !s_targetIsHD) return false;
    if (!UE2_IsLive(s_targetTex)) {
        s_targetTex = nullptr;
        s_targetSearched = false;
        return false;
    }

    const int r = 9 - iy;
    v1 = (r * 40.0f) / 512.0f;
    v2 = ((r + 1) * 40.0f) / 512.0f;
    if (s_targetIsHD) {
        u1 = (ix == 0 ? 113.0f : 60.0f) / 512.0f;
        u2 = (ix == 0 ? 153.0f : 100.0f) / 512.0f;
    } else {
        u1 = (ix == 0 ? 80.0f : 40.0f) / 128.0f;
        u2 = (ix == 0 ? 120.0f : 80.0f) / 128.0f;
    }
    mat = s_targetTex;

    static int logs = 0;
    if (logs < 12) {
        ++logs;
        Log("Squad icons: remapped CloneVisorIcons cell (%d,%d) -> %s (uv %.3f..%.3f, %.3f..%.3f)",
            ix, iy, s_targetIsHD ? "LargeVisorIcons_HD" : "LargeVisorIcons", u1, u2, v1, v2);
    }
    return true;
}

// Patch RCHDEngine.dll's USER32 imports (GetActiveWindow / GetWindowRect) so UTexReticleScaler,
// UTexResScaler and UTexObjectiveScaler always see the game's own client aspect ratio in VR
// (avoiding identity/4:3 fallback matrices when SteamVR takes focus or the window has borders).
typedef HWND (WINAPI* GetActiveWindow_t)();
typedef BOOL (WINAPI* GetWindowRect_t)(HWND, LPRECT);
static GetActiveWindow_t oRchdGetActive = nullptr;
static GetWindowRect_t   oRchdGetRect   = nullptr;
static bool              g_rchdPatched  = false;

static HWND WINAPI hkRchdGetActiveWindow()
{
    HWND w = oRchdGetActive ? oRchdGetActive() : GetActiveWindow();
    if (!g_cfg.fixVisorIcons) return w;
    HWND gw = RCVR_GameWindow();
    if (gw && IsWindow(gw)) {
        DWORD pid = 0;
        if (!w) return gw;
        GetWindowThreadProcessId(w, &pid);
        if (pid != GetCurrentProcessId()) return gw;
    }
    return w;
}
static BOOL WINAPI hkRchdGetWindowRect(HWND hWnd, LPRECT lpRect)
{
    BOOL ok = oRchdGetRect ? oRchdGetRect(hWnd, lpRect) : GetWindowRect(hWnd, lpRect);
    if (!g_cfg.fixVisorIcons || !lpRect) return ok;
    HWND gw = RCVR_GameWindow();
    if (gw && hWnd == gw && IsWindow(gw)) {
        RECT cr = {};
        if (GetClientRect(gw, &cr) && cr.right - cr.left >= 320 && cr.bottom - cr.top >= 200) {
            *lpRect = cr;
            ok = TRUE;
        }
    }
    if (!ok || (lpRect->right - lpRect->left) < 320 || (lpRect->bottom - lpRect->top) < 200) {
        // Fallback to 16:9 (matching RCR's LargeVisorIcons_HD authoring aspect) instead of identity matrix
        lpRect->left = 0; lpRect->top = 0; lpRect->right = 1920; lpRect->bottom = 1080;
        ok = TRUE;
    }
    static int logs = 0;
    if (logs < 4) {
        ++logs;
        int w = lpRect->right - lpRect->left, h = lpRect->bottom - lpRect->top;
        Log("RCHDEngine scaler rect: %dx%d (aspect %.4f, hwnd %p, game %p)", w, h, h > 0 ? (float)w / (float)h : 0.0f, hWnd, gw);
    }
    return ok;
}
static void PatchRCHDEngineIAT()
{
    if (g_rchdPatched) return;
    HMODULE mod = GetModuleHandleA("RCHDEngine.dll");
    if (!mod) return;
    uint8_t* base = (uint8_t*)mod;
    auto* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return;
    int patched = 0;
    for (auto* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (_stricmp(dll, "USER32.dll") != 0) continue;
        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;
        auto* oft = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        auto* ft  = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData && ft->u1.Function; ++oft, ++ft) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            auto* ibn = (IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData);
            void** slot = (void**)&ft->u1.Function;
            void* target = nullptr;
            void** orig = nullptr;
            if (strcmp((const char*)ibn->Name, "GetActiveWindow") == 0) { target = (void*)hkRchdGetActiveWindow; orig = (void**)&oRchdGetActive; }
            else if (strcmp((const char*)ibn->Name, "GetWindowRect") == 0) { target = (void*)hkRchdGetWindowRect; orig = (void**)&oRchdGetRect; }
            if (!target) continue;
            DWORD oldP = 0;
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldP)) {
                *orig = *slot;
                *slot = target;
                VirtualProtect(slot, sizeof(void*), oldP, &oldP);
                ++patched;
            }
        }
    }
    g_rchdPatched = true;
    Log("RCHDEngine: IAT patched %d/2 USER32 scaler calls (FixVisorIcons=%d)", patched, g_cfg.fixVisorIcons ? 1 : 0);
}

static void HudMoveVerts(void* cu, int start, void* mat = nullptr)
{
    int n = CanvasNum(cu); uint8_t* d = CanvasData(cu);
    if (!d || start < 0 || n <= start || n > 200000) return;
    const float* M = (const float*)((uint8_t*)cu + 0x60);
    float m00 = M[0], m11 = M[5];
    if (!(m00 > 1e-5f) || !(m11 < -1e-5f)) return;
    float W = 2.0f / m00, H = -2.0f / m11;
    float cx = -M[12] / m00, cy = -M[13] / m11;            // pixel that lands on the screen centre
    if (!(cx > 0.2f * W && cx < 0.8f * W)) cx = 0.5f * W;
    if (!(cy > 0.2f * H && cy < 0.8f * H)) cy = 0.5f * H;
    // HUD width (v155): its left and right sides brought in towards the middle (or out), its height as it is
    const float wk = g_cfg.hudWidth > 1.0f && VR_IsActive() && !VR_InScreenMode() && !VR_ScopePass() ? g_cfg.hudWidth * 0.01f : 1.0f;
    // (v169) On the game's visor its readouts are drawn smaller, towards the middle (Visor readouts' size): with the visor
    // big enough for its frame to be out of the way, they reached 50 degrees to the sides and 42 up and down - the edge of
    // a Quest 3's view and past it. HUD width under that size is taken as it is, not on top of it.
    const float vk = VR_IsActive() && !VR_InScreenMode() && !VR_ScopePass() ? g_cfg.visorHud * 0.01f : 1.0f;
    const float vw = wk < 0.995f ? fminf(wk, vk) : wk * vk;
    const float sqShift = (VR_IsActive() && !VR_InScreenMode() && !VR_ScopePass()) ? g_cfg.squadHudInset * 0.01f : 0.0f;
    bool onVisor = false;
    if (g_visorPass) {                                       // the HUD drawn onto the game's visor: its own layout
        IDirect3DDevice9* dev = VR_Device();                 // (into the frame effects' texture - not the screen: a level
        IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* bb = nullptr;   //  or a moment without the visor draws it flat)
        bool offscreen = false;
        if (dev && SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt) {
            if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) { offscreen = rt != bb; bb->Release(); }
            rt->Release();
        }
        if (offscreen && fabsf(vw - 1.0f) < 0.005f && fabsf(vk - 1.0f) < 0.005f && fabsf(sqShift) < 0.0005f) return;   // (as the game lays it out)
        onVisor = offscreen;
    }
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int i = start; i < n; ++i) {
        const float* p = (const float*)(d + (size_t)i * 24);
        x0 = fminf(x0, p[0]); x1 = fmaxf(x1, p[0]); y0 = fminf(y0, p[1]); y1 = fmaxf(y1, p[1]);
    }
    // layers over the whole view (fades, damage/incap tints, visor overlays) stay as they are
    static int nFull = 0;
    if (x1 - x0 >= 0.9f * W && y1 - y0 >= 0.9f * H) {
        if (nFull++ == 0) Log("Helmet HUD: full-view layer left in place (%.0fx%.0f)", x1 - x0, y1 - y0);
        return;
    }
    const bool isSquadPanel = (fabsf(sqShift) >= 0.0005f) &&
                              (x0 >= -0.02f * W) && (x1 <= 0.36f * W) &&
                              (y0 >= 0.56f * H) && (y1 <= 0.96f * H) &&
                              ((x1 - x0) <= 0.32f * W) && ((y1 - y0) <= 0.35f * H);
    if (onVisor) {                                           // on the visor: only brought in (or out) across it
        if (g_cfg.fixVisorIcons && mat && IsVisorIconMaterial(mat)) {
            static int vlogs = 0;
            if (vlogs < 8) {
                ++vlogs;
                const char* nm = (pGetName && LooksLikeUObject(mat)) ? pGetName(mat, nullptr) : "?";
                Log("Helmet HUD: visor icon '%s' kept un-squashed (%.1f..%.1f, %.1f..%.1f; canvas %.0fx%.0f cx=%.1f cy=%.1f)",
                    nm ? nm : "?", x0, x1, y0, y1, W, H, cx, cy);
            }
            return;
        }
        static int logs = 0; static float lastW = -1.0f, lastH = -1.0f;
        if ((vw != lastW || vk != lastH) && logs++ < 6) {
            lastW = vw; lastH = vk;
            Log("Helmet HUD: its readouts on the game's visor at %.0f%% of their width, %.0f%% of their height (Visor readouts' size, HUD width)", vw * 100.0f, vk * 100.0f);
        }
        const float addX = isSquadPanel ? (W * sqShift) : 0.0f;
        if (isSquadPanel) {
            static int sqLogs = 0; static float lastSq = -1.0f;
            if (fabsf(sqShift - lastSq) > 0.001f && sqLogs++ < 6) {
                lastSq = sqShift;
                Log("Helmet HUD: bottom-left squad panel shifted inward by %.1f%% (%.1f px on %.0fx%.0f canvas)", sqShift * 100.0f, addX, W, H);
            }
        }
        for (int i = start; i < n; ++i) { float* p = (float*)(d + (size_t)i * 24); p[0] = cx + (p[0] - cx) * vw + addX; p[1] = cy + (p[1] - cy) * vk; }
        return;
    }
    float sx, sy, dy;
    if (!VR_HudCanvasMap(W, H, sx, sy, dy)) {                // (HUD size 0: as the game lays it out - HUD width still)
        if ((fabsf(wk - 1.0f) < 0.005f && fabsf(sqShift) < 0.0005f && VR_HudEyeShift() == 0.0f) || g_cfg.hudFov > 1.0f || g_rcvrOwnDraw) return;
        sx = wk; sy = 1.0f; dy = 0.0f;
    } else sx *= wk;
    const float ex = VR_HudEyeShift() * 0.5f * W;            // ("3D HUD": each eye its own, the HUD at its distance)
    static int nLog = 0;
    if (nLog == 0) Log("Helmet HUD: fitted into the centre of the view (canvas %.0fx%.0f, scale %.2f x %.2f, raised %.0f px)",
                       W, H, sx, sy, -dy);
    if (nLog < 60) {   // the layout, once, for tuning (game pixels before moving)
        ++nLog;
        Log("  HUD element %2d: x %4.0f..%4.0f  y %4.0f..%4.0f  (%d verts)", nLog, x0, x1, y0, y1, n - start);
    }
    const float addX = isSquadPanel ? (W * sqShift * sx) : 0.0f;
    for (int i = start; i < n; ++i) {
        float* p = (float*)(d + (size_t)i * 24);
        p[0] = cx + (p[0] - cx) * sx + ex + addX;
        p[1] = cy + (p[1] - cy) * sy + dy;
    }
}

// RAII around each hooked canvas call: note where the vertex list was, move what was added.
struct HudGen {
    void* cu; void* mat; int start; unsigned fl; bool on;
    explicit HudGen(void* c, void* m = nullptr) : cu(c), mat(m), start(0), fl(g_canvasFlushes), on(false)
    {
        if (g_genDepth++ == 0 && g_hudScope > 0 && g_hudFxScope == 0 && cu) { on = true; start = CanvasNum(cu); }
    }
    ~HudGen()
    {
        --g_genDepth;
        if (on) HudMoveVerts(cu, g_canvasFlushes != fl ? 0 : start, mat);
    }
};

typedef void (__fastcall* HelmetDraw_t)(void* self, void* edx, void* vp, void* ri);
static HelmetDraw_t oDrawHUD = nullptr, oHelmetFX = nullptr;
void Motion_NoteHelmet(void* helmet);
static void __fastcall hkDrawHUD(void* self, void* edx, void* vp, void* ri)
{
    if (VR_ScopePass()) return;                                    // no HUD in the scope's view
    if (!g_rchdPatched) PatchRCHDEngineIAT();
    Motion_NoteHelmet(self);                                       // its own crosshairs (sniper...) to hide
    NightVision_NoteHelmet(self);                                  // (also from DrawHelmet, which calls this)
    ++g_hudScope;
    oDrawHUD(self, edx, vp, ri);
    --g_hudScope;
}
static void __fastcall hkHelmetFX(void* self, void* edx, void* vp, void* ri)
{
    if (VR_ScopePass()) return;
    ++g_hudFxScope;
    oHelmetFX(self, edx, vp, ri);
    --g_hudFxScope;
}
// ---- night vision (nightvision.cpp). UHelmet::DrawHelmet draws the helmet over the finished picture - its 3D visor
// (with the HUD on it, the game's Visor option on: the HUD was drawn into the frame effects' texture just before) or
// the HUD: the low-light look goes in just before it, as the game's frame effects put it in before the helmet.
// UFrameFX: SetWorkingTarget sends the world - or, with the Visor option, the HUD - into the frame effects' texture;
// AccumulateWorkingTarget (only after the world) / MipWorkingTarget / DrawAccumulator put the world back on the screen
// through the vision mode's shader. Did the world really go off-screen (the frame effects work: night vision is
// theirs)? Asked as AccumulateWorkingTarget comes. Those passes are left out while RCVR draws the low-light look
// (with nothing drawn off-screen they'd only draw their empty textures over it).
// A flickering lamp (Actor.LightType: LT_Blink 3, LT_Flicker 4, LT_Strobe 5, LT_Flame 11) gets its brightness in
// FDynamicLight::Update: LT_Flicker a throw of rand() every time it's asked, so each eye's picture had its own, at the
// headset's rate: a strobe that differs between your eyes. (LT_Blink and LT_Strobe change every frame too.) It's worked
// out as a steady light here, and its colour then scaled by a slow swing around the brightness it has on average, which
// goes by the level's clock: the same for both eyes. (v165; found and written by dan4astr on GitHub, issue #6)
typedef void (__fastcall* LightUpdate_t)(void* self, void* edx);
static LightUpdate_t oLightUpdate = nullptr;
static float LampNoise(uint32_t seed, int i)                        // -1..1, the same for the same lamp and moment
{
    uint32_t h = seed * 2654435761u ^ (uint32_t)i * 2246822519u;
    h ^= h >> 15; h *= 3266489917u; h ^= h >> 13; h *= 668265263u; h ^= h >> 16;
    return (float)(h & 0xFFFF) / 32767.5f - 1.0f;
}
static float LampLevel(int type, uint32_t seed, float t, float swing)   // its brightness, a share of its full one
{
    const float mean = type == 4 ? 0.375f : type == 11 ? 0.9f : 0.5f;
    const float at = (t > 0.0f && t < 1.0e7f ? t : 0.0f) * 2.5f;     // (two and a half changes a second, eased)
    const int   i = (int)at;
    float f = at - (float)i; f = f * f * (3.0f - 2.0f * f);
    const float n = LampNoise(seed, i) * (1.0f - f) + LampNoise(seed, i + 1) * f;
    if (type == 11) swing *= 0.15f;
    return mean * (1.0f + swing * n);
}
static void __fastcall hkLightUpdate(void* self, void* edx)
{
    static int oType = -2, oLevel = -1, oTime = -1;                  // Actor.LightType, Actor.Level, LevelInfo.TimeSeconds
    if (oType < 0 && VR_IsActive()) {
        static int tries = 0; static DWORD at = 0; const DWORD now = GetTickCount();
        if (tries < 10 && (!at || now - at > 2000)) {
            at = now | 1; ++tries;
            const int a = UE2_PropOffsetIn("Actor", "LightType"), b = UE2_PropOffsetIn("Actor", "Level"), c = UE2_PropOffsetIn("LevelInfo", "TimeSeconds");
            if (a >= 0x28 && a < 0x400 && b >= 0x28 && b < 0x400 && c >= 0x28 && c < 0x1000) { oLevel = b; oTime = c; oType = a; }
            if (oType >= 0 || tries >= 10) Log("Lights: LightType +0x%X, Level +0x%X, TimeSeconds +0x%X - flickering lamps %s", a, b, c, oType >= 0 ? "calmed" : "left as the game has them");
        }
    }
    uint8_t* a = self ? *(uint8_t**)self : nullptr;                   // FDynamicLight: its actor first, its colour at +8
    const uint8_t type = a && oType >= 0 ? a[oType] : 0;
    if ((type != 3 && type != 4 && type != 5 && type != 11) || !VR_IsActive()) { oLightUpdate(self, edx); return; }
    uint8_t* level = *(uint8_t**)(a + oLevel);
    const float t = level ? *(float*)(level + oTime) : 0.0f;
    a[oType] = 1;                                                    // LT_Steady
    oLightUpdate(self, edx);
    a[oType] = type;
    float* c = (float*)((uint8_t*)self + 8);
    for (int j = 0; j < 3; ++j) if (!(c[j] >= 0.0f && c[j] <= 64.0f)) return;   // (not a colour: left alone)
    const float k = LampLevel(type, (uint32_t)(uintptr_t)a >> 4, t, g_cfg.flickerLights * 0.01f);
    for (int j = 0; j < 4; ++j) c[j] *= k;
    static int logs = 0;
    if (logs++ < 3) Log("Lights: a flickering lamp (the game's light type %d) calmed - the same in both eyes, a %.0f%% swing", type, g_cfg.flickerLights);
}
// UHelmet::SetupVisionMode picks the vision mode for the NEXT picture: zoomed in (the controller's FOV under 85), the
// sniper's - blue, with its white ring over the whole view. The scope's own pass has a narrow FOV, so the picture after
// it, your left eye's, got that. It's asked with your own FOV instead. (v165; dan4astr's too)
typedef void (__fastcall* SetupVision_t)(void* self, void* edx, void* vp);
static SetupVision_t oSetupVision = nullptr;
static void __fastcall hkSetupVision(void* self, void* edx, void* vp)
{
    float* a = VR_ScopePass() && g_eyeFov > 0.0f ? ViewFovPtr() : nullptr;
    const float was = a ? *a : 0.0f;
    if (a) *a = g_eyeFov;
    oSetupVision(self, edx, vp);
    if (a) *a = was;
}
static HelmetDraw_t oDrawHelmet = nullptr, oSetWorkingTarget = nullptr, oAccumulateWT = nullptr, oMipWT = nullptr, oDrawAccum = nullptr;
static void VisorPutBack();
static int     g_offScale3D = -2;
static int     g_nmSetScale3D = -1;
static bool    g_visorScaled = false;
static FVector g_visorOrigScale3D = { 1.0f, 1.0f, 1.0f };
static void*   g_visorScaledActor = nullptr;
static void __fastcall hkDrawHelmet(void* self, void* edx, void* vp, void* ri)
{
    FxTrace(" helmet");
    if (!VR_ScopePass()) { NightVision_NoteHelmet(self); NightVision_BeforeHelmet(VR_Device()); }
    oDrawHelmet(self, edx, vp, ri);
    if (g_visorScaled) {
        if (g_visorScaledActor && UE2_IsLive(g_visorScaledActor) && g_offScale3D >= 0) {
            struct { FVector v; uint8_t pad[16]; } ps = {};
            ps.v = g_visorOrigScale3D;
            CallFn(g_visorScaledActor, "SetDrawScale3D", g_nmSetScale3D, &ps);
            *(FVector*)((uint8_t*)g_visorScaledActor + g_offScale3D) = g_visorOrigScale3D;
        }
        g_visorScaled = false;
        g_visorScaledActor = nullptr;
    }
    VisorPutBack();                                                // (the menus drawn after it see the player's own setting)
}

// ---- the game's Visor option (PlayerController.bVisor). With it on, the game draws its HUD into a texture and shows it
// on a 3D helmet visor a few centimetres in front of the camera - placed for one point between your eyes, so each eye
// sees it well off to its side: the HUD doubled ("USE BACTA TO HEAL" twice). GameVisor=1 (the default since v147) keeps
// the option and puts that visor in front of each eye instead (FN_HUDPRERENDER, hkActorScene). With GameVisor=0 the option
// is set aside while the game draws its view (FPlayerSceneNode::Render, which decides there whether to draw the HUD into
// that texture) until its helmet is drawn (UHelmet::DrawHelmet, which picks the 3D visor or the plain HUD): the game
// takes the path it takes with the option off - the HUD drawn flat, which RCVR fits into the middle of the view. It's
// put back straight after, so the menus drawn after the helmet, the game's scripts and its saved settings all keep the
// player's own choice.
static UObjectPtr FindClassObj(const char* cls);
static bool IsA(void* obj, void* cls);
bool UE2_BoolProp(const char* cls, const char* name, int& off, uint32_t& mask);
static int       g_visorOff = -2;          // the bool's dword: -2 not looked for yet, -1 not found
static uint32_t  g_visorMask = 0;
static uint32_t* g_visorSet[2] = {};       // the bools set aside for this view (the controller, its HUD's owner)
static void VisorSetAside(void* viewport)
{
    g_visorPass = false;
    if (!VR_Ready() || !viewport || IsBadReadPtr(viewport, 0x34)) return;
    if (g_visorOff == -2) {
        static int tries = 0; static DWORD at = 0;
        DWORD now = GetTickCount();
        if (at && now - at < 3000) return;                         // (reflection not ready yet: again in a while)
        at = now | 1;
        int off = -1; uint32_t m = 0;
        if (UE2_BoolProp("PlayerController", "bVisor", off, m)) { g_visorOff = off; g_visorMask = m; }
        else if (++tries >= 10) { g_visorOff = -1; Log("Visor: PlayerController.bVisor not found - the game's Visor option is left as it is"); }
        if (g_visorOff < 0) return;
    }
    if (g_visorOff < 0) return;
    static UObjectPtr pcCls = nullptr;
    static int offHud = -2, offOwner = -2;
    if (!pcCls) pcCls = FindClassObj("PlayerController");
    if (offHud == -2) offHud = UE2_PropOffsetIn("PlayerController", "myHUD");
    if (offOwner == -2) offOwner = UE2_PropOffsetIn("HUD", "PlayerOwner");
    void* who[2] = { *(void**)((uint8_t*)viewport + 0x30), nullptr };   // UViewport::Actor: the player's controller
    if (who[0] && LooksLikeUObject(who[0]) && offHud > 0 && offOwner > 0) {
        void* hud = *(void**)((uint8_t*)who[0] + offHud);           // ...and the one its HUD draws for (DrawHelmet asks that one)
        if (hud && LooksLikeUObject(hud)) { void* o = *(void**)((uint8_t*)hud + offOwner); if (o != who[0]) who[1] = o; }
    }
    for (int i = 0; i < 2; ++i) {
        void* o = who[i];
        if (!o || !LooksLikeUObject(o) || (pcCls && !IsA(o, pcCls))) continue;
        uint32_t* p = (uint32_t*)((uint8_t*)o + g_visorOff);
        if (!(*p & g_visorMask)) continue;
        if (g_cfg.gameVisor) {                                     // kept: the game's own visor, in front of each eye
            if (!g_visorPass) {
                static bool said = false;
                if (!said) { said = true; Log("Visor: the game's Visor option is on and kept (GameVisor=1) - its 3D visor is put in front "
                                              "of each eye, drawn at the headset view's own field, its HUD as the game lays it out"); }
            }
            g_visorPass = true;
            continue;
        }
        *p &= ~g_visorMask;
        g_visorSet[i] = p;
        static bool said = false;
        if (!said) { said = true; Log("Visor: the game's Visor option is on, but \"Game's helmet visor\" is off in the RCVR menu (GameVisor=0) - "
                                      "its HUD is drawn flat in the middle of your view instead of on its 3D visor; the option itself is "
                                      "left as you set it"); }
    }
}
static void VisorPutBack()
{
    for (auto& p : g_visorSet) if (p) { *p |= g_visorMask; p = nullptr; }
}
typedef void (__fastcall* SceneRender_t)(void* self, void* edx, void* ri);
static SceneRender_t oPlayerScene = nullptr;
static int g_sceneDepth = 0;
static void __fastcall hkPlayerScene(void* self, void* edx, void* ri)
{
    bool outer = g_sceneDepth++ == 0;
    if (outer && self && !IsBadReadPtr(self, 8)) VisorSetAside(*(void**)((uint8_t*)self + 4));   // (FSceneNode::Viewport)
    oPlayerScene(self, edx, ri);
    if (outer) { VisorPutBack(); g_visorPass = false; }            // (no helmet drawn this time: put back here)
    --g_sceneDepth;
}

// ---- the game's 3D helmet visor's own view. UHelmet::DrawHelmet draws the visor (the HUD actor, its HUD on it) through
// an FActorSceneNode of its own: the camera from PlayerCalcView (in VR the eye's), and a field of view of its own - the
// game's, for a 4:3 screen (84 degrees: its HUD spread across it). The headset shows every picture the game draws as if
// at the normal view's field (124 degrees or so): drawn at its own narrower one the visor came out twice its size, its
// HUD pushed out to the edges of your view. Drawn at the normal view's field it shows at its own size, as the world round
// it does. "Visor size" and "HUD height" size and raise it as "HUD size" and "HUD height" do the flat HUD: drawn at a wider
// field the visor shows smaller, at a narrower one bigger - its HUD spread over Visor size degrees - and seen by a camera
// turned down by as much it shows higher. (The HUD on it is left as the game lays it out: the visor and its HUD move as
// one.) Visor size is VisorFov (v160; 100 to start). Before v160 "HUD size" sized it too - 55 to start, the flat HUD's
// size, which drew the whole visor at about half its own size, its rim round the middle of the view.
typedef void* (__fastcall* ActorScene_t)(void* self, void* edx, void* vp, void* rt, void* actor, void* camActor,
                                         const FVector* loc, const FRotator* rot, float fov, int flag);
static ActorScene_t oActorScene = nullptr;
static float g_visorGameFov = 84.0f;          // the game's own field for its visor's view (its HUD spread across it)
float VR_NormalFov();
// "3D HUD": the visor's scene, drawn twice - its glass with the readouts as seen at HUD distance, then its frame at
// Helmet distance (the scene's camera is put where the frame wants it; for the glass its view is moved on by the
// difference). (v166; by dan4astr on GitHub, issue #6)
static void*   g_visorNode = nullptr;
static FVector g_visorGlassBy;
typedef void (__fastcall* ActorSceneRender_t)(void* self, void* edx, void* ri);
static ActorSceneRender_t oActorSceneRender = nullptr;
static bool VisorViewOK(const float* M)                           // is that the world-to-camera matrix (a turn and a move)?
{
    for (int j = 0; j < 3; ++j) {
        const float n = M[j] * M[j] + M[4 + j] * M[4 + j] + M[8 + j] * M[8 + j];
        if (!(n > 0.98f && n < 1.02f) || !(fabsf(M[12 + j]) < 1.0e7f) || !(fabsf(M[4 * j + 3]) < 1e-3f)) return false;
    }
    return fabsf(M[15] - 1.0f) < 1e-3f;
}
static void __fastcall hkActorSceneRender(void* self, void* edx, void* ri)
{
    const bool visor = self && self == g_visorNode;
    g_visorNode = nullptr;
    float* M = visor ? (float*)((uint8_t*)self + 0x14) : nullptr; // FSceneNode: the world to the camera (row vectors)
    if (!M || !VisorViewOK(M)) {
        static bool said = false;
        if (M && !said) { said = true; Log("Visor: its view isn't where it's expected - the helmet's frame and its readouts at one distance"); }
        oActorSceneRender(self, edx, ri);
        return;
    }
    const float keep[3] = { M[12], M[13], M[14] };
    const FVector& d = g_visorGlassBy;
    for (int j = 0; j < 3; ++j) M[12 + j] = keep[j] - (d.X * M[j] + d.Y * M[4 + j] + d.Z * M[8 + j]);
    RCVR_SetVisorPart(1);
    oActorSceneRender(self, edx, ri);
    for (int j = 0; j < 3; ++j) M[12 + j] = keep[j];
    RCVR_SetVisorPart(2);
    oActorSceneRender(self, edx, ri);
    RCVR_SetVisorPart(0);
}
static int FindScale3DOffset(void* actor)
{
    if (!actor || !LooksLikeUObject(actor)) return -1;
    int off = UE2_PropOffsetIn("Actor", "DrawScale3D");
    if (off >= 0x28 && off < 0x2000 && !IsBadReadPtr((uint8_t*)actor + off, sizeof(FVector))) {
        FVector v = *(FVector*)((uint8_t*)actor + off);
        if (v.X > 0.05f && v.Y > 0.05f && v.Z > 0.05f && v.X < 20.0f && v.Y < 20.0f && v.Z < 20.0f) {
            Log("Visor height: Actor.DrawScale3D found at +0x%X (%.3f, %.3f, %.3f)", off, v.X, v.Y, v.Z);
            return off;
        }
    }
    // Probe fallback using SetDrawScale3D
    static uint8_t before[0x800];
    if (IsBadReadPtr(actor, sizeof(before))) { Log("Visor height: Actor.DrawScale3D not found - the visor keeps its height"); return -1; }
    memcpy(before, actor, sizeof(before));
    struct { FVector v; uint8_t pad[16]; } ps = {};
    ps.v = { 1.23456f, 1.34567f, 1.45678f };
    if (CallFn(actor, "SetDrawScale3D", g_nmSetScale3D, &ps)) {
        for (int o = 0x30; o + (int)sizeof(FVector) <= (int)sizeof(before); o += 4) {
            FVector c = *(FVector*)((uint8_t*)actor + o);
            if (c.X == ps.v.X && c.Y == ps.v.Y && c.Z == ps.v.Z) {
                FVector orig = *(FVector*)(before + o);
                ps.v = orig;
                CallFn(actor, "SetDrawScale3D", g_nmSetScale3D, &ps);
                *(FVector*)((uint8_t*)actor + o) = orig;
                Log("Visor height: DrawScale3D found by probe at +0x%X (%.3f, %.3f, %.3f)", o, orig.X, orig.Y, orig.Z);
                return o;
            }
        }
    }
    Log("Visor height: could not locate Actor.DrawScale3D - vertical visor stretch disabled");
    return -1;
}
static void* __fastcall hkActorScene(void* self, void* edx, void* vp, void* rt, void* actor, void* camActor,
                                     const FVector* loc, const FRotator* rot, float fov, int flag)
{
    FRotator turned;
    FVector aside;
    g_visorNode = nullptr;
    if (g_visorPass && actor && actor == g_visorHud && g_cfg.gameVisor && VR_IsActive() && !VR_InScreenMode() && !VR_ScopePass()) {
        const float kD2R = 3.14159265f / 180.0f;
        float n = VR_NormalFov();
        if (n > 30.0f && n < 170.0f && fov > 10.0f && fov < 170.0f) {
            g_visorGameFov = fov;
            // its size: s times its own (its HUD over Visor size degrees, against the game's own field's)
            float s = 1.0f, want = g_cfg.visorFov;                     // (Visor size 0: as the game lays it out - its own size)
            if (want > 1.0f) {
                if (want < 20.0f) want = 20.0f;
                if (want > 150.0f) want = 150.0f;
                s = tanf(want * 0.5f * kD2R) / tanf(fov * 0.5f * kD2R);
            }
            float f = 2.0f * atanf(tanf(n * 0.5f * kD2R) / s) / kD2R;
            if (f < 20.0f) f = 20.0f;
            if (f > 175.0f) f = 175.0f;
            s = tanf(n * 0.5f * kD2R) / tanf(f * 0.5f * kD2R);            // (as drawn, after the limits)
            // its height: the camera turned down about its own right axis, by what shows as HUD height at that size
            float up = 0.0f;
            if (rot && want > 1.0f && fabsf(g_cfg.hudUp) > 0.05f) {
                float a = atanf(tanf(g_cfg.hudUp * kD2R) / s), c = cosf(a), sn = sinf(a);
                Axes ax = RotAxes(*rot), t;
                t.X = bsub(bmul(ax.X, c), bmul(ax.Z, sn));                 // (looking down by a: the visor shows higher)
                t.Y = ax.Y;
                t.Z = badd(bmul(ax.Z, c), bmul(ax.X, sn));
                turned = AxesRotAny(t);
                rot = &turned;
                up = g_cfg.hudUp;
            }
            float vh = g_cfg.visorHeight;
            if (!(vh >= 0.70f && vh <= 2.00f)) vh = 1.0f;
            if (fabsf(vh - 1.0f) > 0.005f) {
                if (g_offScale3D == -2) g_offScale3D = FindScale3DOffset(actor);
                if (g_offScale3D >= 0) {
                    FVector cur = *(FVector*)((uint8_t*)actor + g_offScale3D);
                    if (cur.X > 0.01f && cur.Y > 0.01f && cur.Z > 0.01f && cur.X < 50.0f && cur.Y < 50.0f && cur.Z < 50.0f) {
                        if (!g_visorScaled) {
                            g_visorOrigScale3D = cur;
                            g_visorScaledActor = actor;
                            g_visorScaled = true;
                        }
                        struct { FVector v; uint8_t pad[16]; } ps = {};
                        ps.v = { g_visorOrigScale3D.X, g_visorOrigScale3D.Y, g_visorOrigScale3D.Z * vh };
                        if (CallFn(actor, "SetDrawScale3D", g_nmSetScale3D, &ps)) {
                            *(FVector*)((uint8_t*)actor + g_offScale3D) = ps.v;
                        } else {
                            g_visorScaled = false;
                            g_visorScaledActor = nullptr;
                        }
                    }
                }
            }
            static float lastF = -1.0f, lastUp = 1e9f, lastVh = -1.0f;
            static int logs = 0;
            if ((fabsf(f - lastF) > 0.05f || fabsf(up - lastUp) > 0.05f || fabsf(vh - lastVh) > 0.01f) && logs < 24) {
                ++logs; lastF = f; lastUp = up; lastVh = vh;
                if (want > 1.0f)
                    Log("Visor: the game's 3D visor drawn at %.1f degrees - its HUD spread over %.0f degrees (Visor size; %.2f of its own size, "
                        "which the headset view's %.1f gives - the game's own field %.1f), height x%.2f (Visor height), raised %+.0f degrees (HUD height)",
                        f, want, s, n, fov, vh, up);
                else Log("Visor: the game's 3D visor drawn at the headset view's %.1f degrees (the game's own: %.1f) - at its own size "
                         "(Visor size 0), height x%.2f (Visor height)", f, fov, vh);
            }
            fov = f;
            // "3D HUD": each eye its own view of it - the visor's glass, 13 units in front of the camera, as at HUD distance
            FVector fr, gl;
            const bool a = VR_HudCameraShift(13.0f, s, g_cfg.helmetDistance, fr), b = VR_HudCameraShift(13.0f, s, g_cfg.hudDistance, gl);
            if (loc && a && b) {
                if (oActorSceneRender && fabsf(g_cfg.helmetDistance - g_cfg.hudDistance) > 0.01f) {
                    g_visorNode = self;
                    g_visorGlassBy.X = gl.X - fr.X; g_visorGlassBy.Y = gl.Y - fr.Y; g_visorGlassBy.Z = gl.Z - fr.Z;
                } else fr = gl;                                          // (one distance for both: the readouts')
                aside = *loc; aside.X += fr.X; aside.Y += fr.Y; aside.Z += fr.Z;
                loc = &aside;
                static int said = 0;
                if (said++ < 2) Log("Visor: 3D HUD - eye %d sees it from its own side: its frame %.2f m off, its readouts %.2f m (camera moved %.2f units)",
                                    VR_CurrentEye(), g_cfg.helmetDistance, g_cfg.hudDistance, sqrtf(fr.X * fr.X + fr.Y * fr.Y + fr.Z * fr.Z));
            }
        }
    }
    return oActorScene(self, edx, vp, rt, actor, camActor, loc, rot, fov, flag);
}
// (v160) The degrees the HUD on the game's 3D visor spans in this view - Visor size, or the game's own field for it at
// Visor size 0 (its own size) - while this view's HUD goes onto that visor; 0 when it doesn't (the flat HUD: HUD size).
// For what's laid out on the HUD's canvas to match the visor: the night vision's window (vr.cpp VR_HudEyeMap).
float UE2_VisorHudFov()
{
    if (!g_visorPass || !g_cfg.gameVisor) return 0.0f;
    float w = g_cfg.visorFov;
    if (w <= 1.0f) return g_visorGameFov;
    return w < 20.0f ? 20.0f : (w > 150.0f ? 150.0f : w);
}

// ---- the frame effects' motion blur. They keep an accumulator: each picture is blended over the one before it
// (UFrameFX::AccumulateWorkingTarget: by 255 less FrameFX.Blur, the controller's Blur and the vision mode's MotionBlur -
// the low-light mode has some). In VR the picture before is the other eye's (or the scope's view), so anything near - the
// gun in your hand - showed twice, a ghost of it beside it. In VR each picture replaces the one before: those three are
// 0 for that pass, and put back after it. The passes that make the blurred copies (UFrameFX::BlurTarget, from
// MipWorkingTarget) blend each over the one before by FrameFX.Blur too - a hit's blur: left out of that pass as well
// (v156). SetWorkingTarget and DrawAccumulator read none of the three (the engine's code, read in v157).
struct AccumNoBlur {
    uint8_t* b1 = nullptr; uint8_t v1 = 0;     // FrameFX.Blur
    uint8_t* b2 = nullptr; uint8_t v2 = 0;     // its VisionMode's MotionBlur
    int*     b3 = nullptr; int     v3 = 0;     // PlayerController.Blur
    AccumNoBlur(void* ffx, void* viewport)
    {
        if (!VR_Ready() || !ffx || !LooksLikeUObject(ffx)) return;
        static int oBlur = -2, oVM = -2, oMB = -2, oPcBlur = -2;
        static UObjectPtr pcCls = nullptr;
        if (oBlur == -2) {
            oBlur = UE2_PropOffsetIn("FrameFX", "Blur");       oVM = UE2_PropOffsetIn("FrameFX", "VisionMode");
            oMB = UE2_PropOffsetIn("VisionMode", "MotionBlur"); oPcBlur = UE2_PropOffsetIn("PlayerController", "Blur");
            pcCls = FindClassObj("PlayerController");
        }
        if (oBlur > 0) { b1 = (uint8_t*)ffx + oBlur; v1 = *b1; *b1 = 0; }
        if (oVM > 0 && oMB > 0) {
            void* vm = *(void**)((uint8_t*)ffx + oVM);
            if (vm && LooksLikeUObject(vm)) { b2 = (uint8_t*)vm + oMB; v2 = *b2; *b2 = 0; }
        }
        if (oPcBlur > 0 && viewport && !IsBadReadPtr(viewport, 0x34)) {
            void* pc = *(void**)((uint8_t*)viewport + 0x30);
            if (pc && LooksLikeUObject(pc) && (!pcCls || IsA(pc, pcCls))) { b3 = (int*)((uint8_t*)pc + oPcBlur); v3 = *b3; *b3 = 0; }
        }
        static int logs = 0, l1 = 0, l2 = 0, l3 = 0;
        if ((v1 || v2 || (v3 & 0xFF)) && (v1 != l1 || v2 != l2 || v3 != l3) && logs < 6) {
            ++logs; l1 = v1; l2 = v2; l3 = v3;
            Log("Frame effects: their motion blur left out in VR (FrameFX.Blur %d, the vision mode's MotionBlur %d, the controller's "
                "Blur %d) - it blended each eye's picture with the other eye's", v1, v2, v3);
        }
    }
    ~AccumNoBlur() { if (b1) *b1 = v1; if (b2) *b2 = v2; if (b3) *b3 = v3; }
};
// ---- the vision modes' blurred picture (v157). A vision mode's shader can take a blurred copy of the picture beside the
// sharp one (the frame effects' first half-size mip, or a later one: VisionMode.BlurPasses says which). The low-light mode
// shows nothing else: its shader makes its black and white from the blurred copy alone. But the game makes those copies
// AFTER it has used them - FPlayerSceneNode::Render calls AccumulateWorkingTarget (the vision mode's shader), then
// MipWorkingTarget (the copies), then DrawAccumulator - so each picture gets the copy made for the one before it. On a
// monitor that's the frame before, and nobody can tell. In VR the one before is the OTHER EYE'S: in low-light vision
// each eye was shown the other eye's view. Far things look much the same from both eyes; the gun, your hands and the
// body don't - they sat at the wrong depth and showed twice ("night vision 3D is slightly off", v154 - v156 looked for
// it in the motion blur, which had long been left out). And the copy is a 4-sample blur whose samples sit a pixel of the
// GAME's picture apart: with Headset resolution above 100% that's several of the real pixels, so the blur came out as
// four separate copies of everything, some 0.4 degrees apart.
// VisionBlur=0 (as it starts): BlurPasses is 0 for the vision mode's pass, so the engine hands its shader the sharp
// picture - this eye's own - in the blurred one's place (what it does itself with the game's Blur and Bloom off).
// VisionBlur=1: the game's blur, but made first - MipWorkingTarget is run before AccumulateWorkingTarget (and not again
// after), so each picture uses its own copy. (Bloom, drawn by DrawAccumulator, always had this picture's own.)
float RCVR_RenderScaleNow();                    // (main.cpp: how many times the game's own size each eye is drawn at)
static bool g_mipEarly = false;                 // this picture's copies are made already (VisionBlur=1)
struct OwnBlur {
    int* bp = nullptr; int was = 0;
    OwnBlur(void* ffx, void* edx, void* vp, void* ri)
    {
        if (!VR_Ready() || !ffx || !LooksLikeUObject(ffx)) return;
        static int oVM = -2, oBP = -2;
        if (oVM == -2) { oVM = UE2_PropOffsetIn("FrameFX", "VisionMode"); oBP = UE2_PropOffsetIn("VisionMode", "BlurPasses"); }
        if (oVM <= 0 || oBP <= 0) return;
        void* vm = *(void**)((uint8_t*)ffx + oVM);
        if (!vm || !LooksLikeUObject(vm)) return;
        int* p = (int*)((uint8_t*)vm + oBP);
        const int passes = *p;
        if (passes <= 0 || passes > 8) return;                     // (this mode's shader isn't given a blurred copy)
        static void* said[8]; static int nSaid = 0;                 // (each such vision mode, the first time)
        bool known = false;
        for (int i = 0; i < nSaid; ++i) known = known || said[i] == vm;
        if (!known && nSaid < 8) {
            said[nSaid++] = vm;
            const char* n = UE2_ObjName(vm);
            const float rs = RCVR_RenderScaleNow();
            if (!g_cfg.visionBlur)
                Log("Vision mode '%s': its blurred picture (%d pass%s) left out in VR - the game makes it after it's used, so each eye "
                    "got the other eye's (the gun and the body showed twice), and its four samples sit a pixel of the game's picture "
                    "apart (%.1f of the headset picture's, at Headset resolution %.0f%%). The sharp picture, this eye's own, in its "
                    "place (VisionBlur=0)", n ? n : "?", passes, passes == 1 ? "" : "es", rs, rs * 100.0f);
            else
                Log("Vision mode '%s': its blurred picture (%d pass%s) made before it's used (VisionBlur=1) - in the game's own order "
                    "each eye got the other eye's%s", n ? n : "?", passes, passes == 1 ? "" : "es",
                    rs > 1.2f ? "; at this Headset resolution its four samples are far apart, so it shows everything four times over" : "");
        }
        if (!g_cfg.visionBlur) { bp = p; was = passes; *p = 0; FxTrace(" [sharp]"); return; }
        if (!g_mipEarly) {                                         // the copies of THIS picture, now
            g_mipEarly = true;
            FxTrace(" Mip(first)");
            oMipWT(ffx, edx, vp, ri);
        }
    }
    ~OwnBlur() { if (bp) *bp = was; }
};
void UE2_LogProps(void* obj, const char* what);
static void __fastcall hkSetWorkingTarget(void* self, void* edx, void* vp, void* ri)
{
    oSetWorkingTarget(self, edx, vp, ri);
    IDirect3DDevice9* dev = VR_Device();
    if (!dev || VR_ScopePass()) { FxTrace(" SetWorkingTarget"); return; }
    IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* bb = nullptr;
    bool off = false;
    if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt) {
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) { off = rt != bb; bb->Release(); }
        rt->Release();
    }
    FxTrace(" SetWorkingTarget(%s)", off ? "off-screen" : "screen");
    NightVision_WorkingTarget(off);
}
static void __fastcall hkAccumulateWT(void* self, void* edx, void* vp, void* ri)
{
    g_mipEarly = false;                                            // (a new picture: its blurred copies aren't made yet)
    if (!VR_ScopePass()) NightVision_FrameFxWorld();
    if (NightVision_SkipFrameFx()) { FxTrace(" Accumulate(left out)"); return; }
    static bool dumped = false;                                    // (the low-light mode's frame effects, once: what they have)
    if (!dumped && NightVision_Wanted() && VR_Ready()) {
        dumped = true;
        UE2_LogProps(self, "the frame effects (FrameFX)");
        static int oVM = -2; if (oVM == -2) oVM = UE2_PropOffsetIn("FrameFX", "VisionMode");
        void* vm = oVM > 0 ? *(void**)((uint8_t*)self + oVM) : nullptr;
        if (vm && LooksLikeUObject(vm)) UE2_LogProps(vm, "their vision mode");
    }
    FxTrace(" Accumulate");
    AccumNoBlur nb(self, vp);                                      // (each eye's picture on its own: see AccumNoBlur)
    OwnBlur ob(self, edx, vp, ri);                                 // (...and the vision mode's blurred copy its own: see OwnBlur)
    oAccumulateWT(self, edx, vp, ri);
}
static void __fastcall hkMipWT(void* self, void* edx, void* vp, void* ri)
{
    if (NightVision_SkipFrameFx()) { FxTrace(" Mip(left out)"); return; }
    if (g_mipEarly) { g_mipEarly = false; FxTrace(" Mip(made already)"); return; }   // (VisionBlur=1: before this picture's Accumulate)
    FxTrace(" Mip");
    AccumNoBlur nb(self, vp);
    oMipWT(self, edx, vp, ri);
}
static void __fastcall hkDrawAccum(void* self, void* edx, void* vp, void* ri)
{
    if (NightVision_SkipFrameFx()) { FxTrace(" DrawAccumulator(left out)"); return; }
    g_mipEarly = false;                                            // (the picture's done: the next one makes its own)
    FxTrace(" DrawAccumulator");
    oDrawAccum(self, edx, vp, ri);
}
typedef int (__fastcall* SubText_t)(void* self, void* edx, void* vp, void* pc, float a, float b, int c);
static SubText_t oSubText = nullptr;
static int __fastcall hkSubText(void* self, void* edx, void* vp, void* pc, float a, float b, int c)
{
    if (VR_ScopePass()) return 0;
    ++g_hudScope;
    int r = oSubText(self, edx, vp, pc, a, b, c);
    --g_hudScope;
    return r;
}

// ---- the laser pointer's diagnostics (laser.cpp): the tiles the game draws in its menus, the last of them its mouse
// cursor most likely - logged against where the laser points, a few frames a session.
struct TileRec { void* mat; float x1, y1, x2, y2; };
static TileRec g_tiles[192];
static int     g_nTiles = 0, g_tileArm = 0;
static inline void TileNote(void* mat, float x1, float y1, float x2, float y2)
{
    if (g_tileArm <= 0) return;
    if (g_nTiles >= 192) { memmove(g_tiles, g_tiles + 96, 96 * sizeof(TileRec)); g_nTiles = 96; }   // (the last ones matter)
    TileRec& t = g_tiles[g_nTiles++];
    t.mat = mat; t.x1 = x1; t.y1 = y1; t.x2 = x2; t.y2 = y2;
}
void UE2_TileLogArm(int frames) { g_tileArm = frames; g_nTiles = 0; }   // (from the start of a frame: that frame on)
void UE2_TileLogFlush(float tx, float ty)              // the start of a frame: the frame before's last tiles
{
    if (g_tileArm <= 0) return;
    --g_tileArm;
    if (!g_nTiles) { Log("Laser: the laser at %.0f, %.0f - the game drew no tiles the frame before", tx, ty); return; }
    Log("Laser: the laser at %.0f, %.0f - the last tiles the game drew (its cursor likely among them):", tx, ty);
    for (int i = g_nTiles > 6 ? g_nTiles - 6 : 0; i < g_nTiles; ++i) {
        char full[512] = "?";
        if (g_tiles[i].mat && LooksLikeUObject(g_tiles[i].mat) && pGetFullName) pGetFullName(g_tiles[i].mat, nullptr, full);
        Log("  %s  at %.0f, %.0f .. %.0f, %.0f", full, g_tiles[i].x1, g_tiles[i].y1, g_tiles[i].x2, g_tiles[i].y2);
    }
    g_nTiles = 0;
}

// FCanvasUtil calls that add vertices
struct FColorRaw { uint8_t b, g, r, a; };
typedef void (__fastcall* CUFlush_t)(void* self, void* edx);
typedef void (__fastcall* DrawIcon_t)(void* self, void* edx, void* mat, float a, float b, float c, float d, float e, float f, float g, float h);
typedef void (__fastcall* DrawTile_t)(void* self, void* edx, float x1, float y1, float x2, float y2, float u1, float v1, float u2, float v2, float z, void* mat, FColorRaw col);
typedef int  (__fastcall* CUString_t)(void* self, void* edx, int x, int y, const char* text, void* font, FColorRaw col, float sx, float sy, int flag);
typedef void (__fastcall* CURotIcon_t)(void* self, void* edx, float r, void* mat, float, float, float, float, float, float, float, float, float, float);
typedef void (__fastcall* CURotTile12_t)(void* self, void* edx, float, float, float, float, float, float, float, float, float, float, float, float, void* mat, FColorRaw col);
typedef void (__fastcall* CURotTile10_t)(void* self, void* edx, float, float, float, float, float, float, float, float, float, float, void* mat, FColorRaw col);
typedef void (__fastcall* CUQuad_t)(void* self, void* edx, void* verts, void* mat);
typedef void (__fastcall* CULine_t)(void* self, void* edx, float, float, float, float, FColorRaw col);
typedef void (__fastcall* CUPoint_t)(void* self, void* edx, float, float, float, float, float, FColorRaw col);
static CUFlush_t oCUFlush = nullptr;
static DrawIcon_t oDrawIcon = nullptr, oDrawIconC = nullptr;
static DrawTile_t oDrawTile = nullptr, oDrawTileTri = nullptr;
static CUString_t oCUString = nullptr;
static CURotIcon_t oCURotIcon = nullptr;
static CURotTile12_t oCURotTile12 = nullptr;
static CURotTile10_t oCURotTile10 = nullptr;
static CUQuad_t oCUQuad = nullptr;
static CULine_t oCULine = nullptr;
static CUPoint_t oCUPoint = nullptr;

static void __fastcall hkCUFlush(void* self, void* edx) { ++g_canvasFlushes; oCUFlush(self, edx); }
// Helmet HUD icon drawing: also skips the game's crosshair textures in VR.
static void __fastcall hkDrawIcon(void* self, void* edx, void* mat, float a, float b, float c, float d, float e, float f, float g, float h)
{
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, a, b, c, d);
    void* origMat = mat;
    TryRemapSquadIcon(mat, e, f, g, h);
    HudGen gen(self, origMat);
    oDrawIcon(self, edx, mat, a, b, c, d, e, f, g, h);
}
static void __fastcall hkDrawIconC(void* self, void* edx, void* mat, float a, float b, float c, float d, float e, float f, float g, float h)
{
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, a, b, c, d);
    HudGen gen(self, mat);
    oDrawIconC(self, edx, mat, a, b, c, d, e, f, g, h);
}
static void __fastcall hkDrawTile(void* self, void* edx, float x1, float y1, float x2, float y2, float u1, float v1, float u2, float v2, float z, void* mat, FColorRaw col)
{
    TileNote(mat, x1, y1, x2, y2);
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, x1, y1, x2, y2);
    HudGen gen(self, mat);
    oDrawTile(self, edx, x1, y1, x2, y2, u1, v1, u2, v2, z, mat, col);
}
static void __fastcall hkDrawTileTri(void* self, void* edx, float x1, float y1, float x2, float y2, float u1, float v1, float u2, float v2, float z, void* mat, FColorRaw col)
{
    TileNote(mat, x1, y1, x2, y2);
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, x1, y1, x2, y2);
    HudGen gen(self, mat);
    oDrawTileTri(self, edx, x1, y1, x2, y2, u1, v1, u2, v2, z, mat, col);
}
static int __fastcall hkCUString(void* self, void* edx, int x, int y, const char* text, void* font, FColorRaw col, float sx, float sy, int flag)
{
    HudGen gen(self);
    return oCUString(self, edx, x, y, text, font, col, sx, sy, flag);
}
static void __fastcall hkCURotIcon(void* self, void* edx, float r, void* mat, float a, float b, float c, float d, float e, float f, float g, float h, float i, float j)
{
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, a, b, c, d);
    HudGen gen(self, mat);
    oCURotIcon(self, edx, r, mat, a, b, c, d, e, f, g, h, i, j);
}
static void __fastcall hkCURotTile12(void* self, void* edx, float a, float b, float c, float d, float e, float f, float g, float h, float i, float j, float k, float l, void* mat, FColorRaw col)
{
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, a, b, c, d);
    HudGen gen(self, mat);
    oCURotTile12(self, edx, a, b, c, d, e, f, g, h, i, j, k, l, mat, col);
}
static void __fastcall hkCURotTile10(void* self, void* edx, float a, float b, float c, float d, float e, float f, float g, float h, float i, float j, void* mat, FColorRaw col)
{
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, a, b, c, d);
    HudGen gen(self, mat);
    oCURotTile10(self, edx, a, b, c, d, e, f, g, h, i, j, mat, col);
}
static void __fastcall hkCUQuad(void* self, void* edx, void* verts, void* mat)
{
    if (Motion_HideMaterial(mat)) return;
    Motion_NoteHudMaterial(mat, 0, 0, 0, 0);
    HudGen gen(self, mat);
    oCUQuad(self, edx, verts, mat);
}
static void __fastcall hkCULine(void* self, void* edx, float a, float b, float c, float d, FColorRaw col)
{
    HudGen gen(self);
    oCULine(self, edx, a, b, c, d, col);
}
static void __fastcall hkCUPoint(void* self, void* edx, float a, float b, float c, float d, float e, FColorRaw col)
{
    HudGen gen(self);
    oCUPoint(self, edx, a, b, c, d, e, col);
}

// UCanvas-level draws (the script Canvas.DrawTile / DrawIcon / ... path the CTHUD uses).
typedef void (__fastcall* CTile_t)(void*, void*, void* mat, float, float, float, float, float, float, float, float, float, const void*, const void*);
typedef void (__fastcall* CIcon_t)(void*, void*, void* mat, float, float, float, float, float, const void*, const void*);
typedef void (__fastcall* C4_t)(void*, void*, void* mat, float, float, float, float);
typedef void (__fastcall* CRot_t)(void*, void*, float, void* mat, float, float, float, float, float, float, float, float, float, const void*, const void*);
static CTile_t oCTile = nullptr; static CIcon_t oCIcon = nullptr; static C4_t oCScaled = nullptr, oCStretched = nullptr; static CRot_t oCRot = nullptr;
static void __fastcall hkCTile(void* s, void* e, void* m, float a, float b, float c, float d, float f, float g, float h, float i, float z, const void* col, const void* fog)
{ if (Motion_HideMaterial(m)) return; Motion_NoteHudMaterial(m, a, b, c, d); oCTile(s, e, m, a, b, c, d, f, g, h, i, z, col, fog); }
static void __fastcall hkCIcon(void* s, void* e, void* m, float a, float b, float c, float d, float f, const void* col, const void* fog)
{ if (Motion_HideMaterial(m)) return; Motion_NoteHudMaterial(m, a, b, c, d); oCIcon(s, e, m, a, b, c, d, f, col, fog); }
static void __fastcall hkCScaled(void* s, void* e, void* m, float a, float b, float c, float d)
{ if (Motion_HideMaterial(m)) return; Motion_NoteHudMaterial(m, a, b, c, d); oCScaled(s, e, m, a, b, c, d); }
static void __fastcall hkCStretched(void* s, void* e, void* m, float a, float b, float c, float d)
{ if (Motion_HideMaterial(m)) return; Motion_NoteHudMaterial(m, a, b, c, d); oCStretched(s, e, m, a, b, c, d); }
static void __fastcall hkCRot(void* s, void* e, float r, void* m, float a, float b, float c, float d, float f, float g, float h, float i, float z, const void* col, const void* fog)
{ if (Motion_HideMaterial(m)) return; Motion_NoteHudMaterial(m, a, b, c, d); oCRot(s, e, r, m, a, b, c, d, f, g, h, i, z, col, fog); }

bool UE2_ActorOffsets(int& loc, int& rot) { loc = g_offLocation; rot = g_offRotation; return g_offLocation >= 0; }

// PlayerController input axes (var input float aBaseX, aBaseY, aBaseZ, aMouseX, aMouseY, aForward, aTurn, aStrafe, aUp, aLookUp)
static UObjectPtr FindProp(const char* name)
{
    if (!pStaticFindObject) return nullptr;
    char full[128];
    UObjectPtr o = pStaticFindObject(nullptr, (UObjectPtr)-1, name, 0);
    if (!o) { snprintf(full, sizeof(full), "Engine.PlayerController.%s", name); o = pStaticFindObject(nullptr, (UObjectPtr)-1, full, 0); }
    if (!o) {
        UObjectPtr cls = pStaticFindObject(nullptr, (UObjectPtr)-1, "PlayerController", 0);
        if (cls) o = pStaticFindObject(nullptr, cls, name, 0);
    }
    return o;
}
// UProperty::Offset location inside a property object, learned from three PlayerController
// input floats whose relative offsets are known (aBaseY, aBaseZ = +4, aStrafe = +24).
static int  g_propSlot = -1;     // byte position of Offset inside a UProperty
static int  g_propWidth = 0;     // 4 or 2 bytes

static void HexDump(const char* label, const uint8_t* p, int from, int to)
{
    char line[256];
    for (int o = from; o < to; o += 16) {
        int n = snprintf(line, sizeof(line), "  %s +%02X:", label, o);
        for (int i = 0; i < 16 && o + i < to; ++i) n += snprintf(line + n, sizeof(line) - n, " %02X", p[o + i]);
        Log("%s", line);
    }
}

static int ReadSlot(const uint8_t* p) { return g_propWidth == 2 ? *(const uint16_t*)(p + g_propSlot) : *(const int*)(p + g_propSlot); }

static bool LearnPropSlot()
{
    if (g_propSlot >= 0) return true;
    auto* pY = (uint8_t*)FindProp("aBaseY");
    auto* pZ = (uint8_t*)FindProp("aBaseZ");
    auto* pS = (uint8_t*)FindProp("aStrafe");
    Log("Reflection: aBaseY=%p aBaseZ=%p aStrafe=%p", pY, pZ, pS);
    if (!pY || !pZ || !pS || IsBadReadPtr(pY, 0x60) || IsBadReadPtr(pZ, 0x60) || IsBadReadPtr(pS, 0x60)) return false;
    for (int width = 4; width >= 2; width -= 2)
        for (int off = 0x10; off + width <= 0x60; off += width) {
            int y = width == 4 ? *(int*)(pY + off) : *(uint16_t*)(pY + off);
            int z = width == 4 ? *(int*)(pZ + off) : *(uint16_t*)(pZ + off);
            int s = width == 4 ? *(int*)(pS + off) : *(uint16_t*)(pS + off);
            if (y >= 0x28 && y < 0x4000 && z == y + 4 && s == y + 24) {
                g_propSlot = off; g_propWidth = width;
                Log("Reflection: property offsets stored at +0x%X (%d bytes)", off, width);
                return true;
            }
        }
    Log("Reflection: could not locate the property offset field - raw data for the developer:");
    HexDump("aBaseY ", pY, 0, 0x60);
    HexDump("aBaseZ ", pZ, 0, 0x60);
    HexDump("aStrafe", pS, 0, 0x60);
    return false;
}

bool UE2_FindInputAxes(int& aBaseY, int& aStrafe)
{
    if (!LearnPropSlot()) return false;
    aBaseY  = ReadSlot((uint8_t*)FindProp("aBaseY"));
    aStrafe = ReadSlot((uint8_t*)FindProp("aStrafe"));
    return true;
}

// Byte offset of property `name` declared in class `cls` (e.g. "Weapon", "Reticle"). -1 if unknown.
// Byte offset of property `name` on this object, searched in its own class and then each parent
// class (UObject::Class at +0x24, UField::SuperField at +0x28). -1 if unknown.
// Class objects: every UObject's class is at +0x24, and the class of a class is Class'Core.Class'
// (whose own class is itself). Searching by name with that as the filter finds the class even when a
// property has the same name (Pawn.Weapon, Pawn.Controller...).
static UObjectPtr g_classClass = nullptr;
static int        g_offSuper = -2;          // UStruct's parent-class pointer (learned)
void UE2_LearnClassClass(void* anyObj)
{
    if (g_classClass || !anyObj || IsBadReadPtr(anyObj, 0x28)) return;
    void* c = *(void**)((uint8_t*)anyObj + 0x24);
    if (!c || IsBadReadPtr(c, 0x28)) return;
    void* cc = *(void**)((uint8_t*)c + 0x24);
    if (cc && !IsBadReadPtr(cc, 0x28) && *(void**)((uint8_t*)cc + 0x24) == cc) g_classClass = (UObjectPtr)cc;
}
static bool IsClassObj(void* p) { return p && !((uintptr_t)p & 3) && !IsBadReadPtr(p, 0x40) && *(void**)((uint8_t*)p + 0x24) == g_classClass; }
// The parent-class pointer: the one field of a class that leads, class by class, to Core.Object.
static void LearnSuper(void* cls)
{
    if (g_offSuper != -2 || !g_classClass || !IsClassObj(cls)) return;
    g_offSuper = -1;
    for (int off = 0x28; off < 0x80; off += 4) {
        void* c = cls; int depth = 0; bool ok = false;
        while (depth < 24) {
            void* sup = *(void**)((uint8_t*)c + off);
            if (!sup) { char n[96] = ""; UE2_ClassName(c, n, sizeof(n)); ok = depth >= 2; break; }
            if (!IsClassObj(sup) || sup == c) break;
            c = sup; ++depth;
        }
        if (ok) {
            char n[128] = ""; if (pGetFullName) pGetFullName(c, nullptr, n);
            if (strstr(n, "Core.Object")) { g_offSuper = off; Log("Reflection: parent class pointer at +0x%X", off); return; }
        }
    }
    Log("Reflection: parent class pointer not found");
}

int UE2_PropOffsetOf(void* obj, const char* name)
{
    if (!obj || !LearnPropSlot() || !pStaticFindObject) return -1;
    UE2_LearnClassClass(obj);
    void* cls = *(void**)((uint8_t*)obj + 0x24);
    LearnSuper(cls);
    for (int depth = 0; cls && depth < 24; ++depth) {
        if (IsBadReadPtr(cls, 0x40)) break;
        auto* p = (uint8_t*)pStaticFindObject(nullptr, cls, name, 0);
        if (p && !IsBadReadPtr(p, 0x60)) {
            int off = ReadSlot(p);
            Log("Reflection: %s at +0x%X (searched from the object's class)", name, off);
            return off;
        }
        if (g_offSuper < 0) break;
        cls = *(void**)((uint8_t*)cls + g_offSuper);
    }
    Log("Reflection: %s not found on the object's classes", name);
    return -1;
}

int UE2_PropOffsetIn(const char* cls, const char* name)
{
    if (!LearnPropSlot() || !pStaticFindObject) return -1;
    UObjectPtr c = g_classClass ? pStaticFindObject(g_classClass, (UObjectPtr)-1, cls, 0) : nullptr;
    if (!c) c = pStaticFindObject(nullptr, (UObjectPtr)-1, cls, 0);
    auto* p = c ? (uint8_t*)pStaticFindObject(nullptr, c, name, 0) : nullptr;
    if (!p) {   // another object with the class's name came first (e.g. a property called "Helmet"): the full paths
        static const char* const pkgs[] = { "Engine", "CTGame", "CTInventory", "Core" };
        for (const char* pk : pkgs) {
            char full[160];
            snprintf(full, sizeof(full), "%s.%s.%s", pk, cls, name);
            p = (uint8_t*)pStaticFindObject(nullptr, (UObjectPtr)-1, full, 0);
            if (p) break;
        }
    }
    if (!p || IsBadReadPtr(p, 0x60)) { Log("Reflection: %s.%s not found", cls, name); return -1; }
    int off = ReadSlot(p);
    Log("Reflection: %s.%s at +0x%X", cls, name, off);
    return off;
}

// ---- bool properties: a bool is one bit of the dword at its Offset. Which bit is kept in the property object - in this
// game's engine as the bit's number (a byte: UBoolProperty::Identical does 1 << byte[+0x40]); in other UE2 builds as a
// 32-bit mask (UBoolProperty::BitMask). Where, and which form, is learnt from four bools Actor declares one after
// another (bCollideActors, bCollideWorld, bBlockActors, bBlockPlayers): they share a dword, in consecutive bits.
static int  g_boolMaskSlot = -2;
static bool g_boolIndexForm = false;       // the slot holds the bit's number (a byte), not its mask
static UObjectPtr FindClassObj(const char* cls)
{
    UObjectPtr c = g_classClass ? pStaticFindObject(g_classClass, (UObjectPtr)-1, cls, 0) : nullptr;
    if (!c) c = pStaticFindObject(nullptr, (UObjectPtr)-1, cls, 0);
    return c;
}
static bool LearnBoolMaskSlot()
{
    if (g_boolMaskSlot != -2) return g_boolMaskSlot >= 0;
    if (!pStaticFindObject || !g_classClass || !LearnPropSlot()) return false;      // (not yet: tried again later)
    g_boolMaskSlot = -1;
    UObjectPtr c = FindClassObj("Actor");
    static const char* const nm[4] = { "bCollideActors", "bCollideWorld", "bBlockActors", "bBlockPlayers" };
    uint8_t* q[4];
    for (int i = 0; i < 4; ++i) {
        q[i] = c ? (uint8_t*)pStaticFindObject(nullptr, c, nm[i], 0) : nullptr;
        if (!q[i] || IsBadReadPtr(q[i], 0x80)) { Log("Reflection: Actor.%s not found - bool properties can't be read", nm[i]); return false; }
    }
    if (ReadSlot(q[0]) != ReadSlot(q[1]) || ReadSlot(q[1]) != ReadSlot(q[2]) || ReadSlot(q[2]) != ReadSlot(q[3])) {
        Log("Reflection: Actor's four collision bools aren't in one dword (+0x%X +0x%X +0x%X +0x%X)", ReadSlot(q[0]), ReadSlot(q[1]), ReadSlot(q[2]), ReadSlot(q[3]));
        return false;
    }
    auto propSlotByte = [](int s) { return g_propSlot >= 0 && s >= g_propSlot && s < g_propSlot + g_propWidth; };
    // the bit's number: one byte, 0..31, going up by one from each bool to the next (this game: +0x40)
    for (int pass = 0; pass < 2 && g_boolMaskSlot < 0; ++pass)
        for (int s = 0x20; s < 0x80; ++s) {
            if (pass == 0 && s != 0x40) continue;                // (the known place first)
            if (propSlotByte(s)) continue;
            int k = q[0][s];
            if (k < 31 - 3 && q[1][s] == k + 1 && q[2][s] == k + 2 && q[3][s] == k + 3) { g_boolMaskSlot = s; g_boolIndexForm = true; break; }
        }
    // ...or its mask: a dword, each one the one before shifted left by one
    if (g_boolMaskSlot < 0)
        for (int s = 0x20; s + 4 <= 0x80; s += 4) {
            if (propSlotByte(s)) continue;
            uint32_t m0 = *(uint32_t*)(q[0] + s);
            if (m0 && !(m0 & (m0 - 1)) && m0 < 0x10000000u && *(uint32_t*)(q[1] + s) == m0 << 1 &&
                *(uint32_t*)(q[2] + s) == m0 << 2 && *(uint32_t*)(q[3] + s) == m0 << 3) { g_boolMaskSlot = s; g_boolIndexForm = false; break; }
        }
    if (g_boolMaskSlot < 0) { Log("Reflection: where bool properties keep their bit wasn't found"); return false; }
    uint32_t m = g_boolIndexForm ? (1u << q[0][g_boolMaskSlot]) : *(uint32_t*)(q[0] + g_boolMaskSlot);
    Log("Reflection: bool bits kept at +0x%X as %s (bCollideActors: bit 0x%X of +0x%X)", g_boolMaskSlot,
        g_boolIndexForm ? "the bit's number" : "a mask", m, ReadSlot(q[0]));
    return true;
}
bool UE2_BoolProp(const char* cls, const char* name, int& off, uint32_t& mask)
{
    off = -1; mask = 0;
    if (!LearnBoolMaskSlot()) return false;
    UObjectPtr c = FindClassObj(cls);
    uint8_t* p = c ? (uint8_t*)pStaticFindObject(nullptr, c, name, 0) : nullptr;
    if (!p || IsBadReadPtr(p, g_boolMaskSlot + 4)) { Log("Reflection: bool %s.%s not found", cls, name); return false; }
    int o = ReadSlot(p);
    uint32_t m = g_boolIndexForm ? (p[g_boolMaskSlot] < 32 ? 1u << p[g_boolMaskSlot] : 0u) : *(uint32_t*)(p + g_boolMaskSlot);
    if (o < 0x28 || o > 0x2000 || !m || (m & (m - 1))) { Log("Reflection: bool %s.%s doesn't look right (+0x%X bit 0x%X)", cls, name, o, m); return false; }
    off = o; mask = m;
    Log("Reflection: %s.%s is bit 0x%X of +0x%X", cls, name, m, o);
    return true;
}

// CTPlayer.TargetLocation(Ammunition) - the game's own trace from the eye along the player's
// aim (which RCVR sets to the gun barrel). Returns what the gun is pointing at.
bool UE2_TargetLocation(void* pc, FVector& out)
{
    if (!pFNameCtor || !pFindFunction || !pc) return false;
    static int fnName = -1;
    static bool missing = false;
    if (missing) return false;
    if (fnName < 0) pFNameCtor(&fnName, nullptr, "TargetLocation", 1);
    {   // no pawn (in multiplayer while you wait to spawn, say): its script reads Pawn.Location off None - a warning in the
        // game's log every call - so it isn't asked
        static int offPawn = -2;
        if (offPawn == -2) { offPawn = UE2_PropOffsetIn("Controller", "Pawn"); if (offPawn < 0x28 || offPawn > 0x2000) offPawn = -1; }
        if (offPawn > 0) {
            void* pw = IsBadReadPtr((uint8_t*)pc + offPawn, 4) ? nullptr : *(void**)((uint8_t*)pc + offPawn);
            if (!pw || !UE2_IsLive(pw)) return false;
        }
    }
    UObjectPtr fn = pFindFunction(pc, nullptr, fnName, 0);
    if (!fn) { Log("TargetLocation not found - crosshair uses a fixed distance"); missing = true; return false; }
    struct { void* ammo; FVector ret; uint8_t pad[64]; } parms = {};
    oProcessEvent(pc, nullptr, fn, &parms, nullptr);
    out = parms.ret;
    return out.X == out.X && out.Y == out.Y && out.Z == out.Z;
}

// ---- sounds and traces for the physical reload
// static UObject* UObject::StaticLoadObject(UClass*, UObject* Outer, const char* Name, const char* Filename,
// DWORD LoadFlags, UPackageMap* Sandbox) - __fastcall like StaticFindObject (Core.dll export).
typedef UObjectPtr (__fastcall* StaticLoadObject_t)(UObjectPtr cls, UObjectPtr outer, const char* name, const char* file, DWORD flags, void* sandbox);
static StaticLoadObject_t pStaticLoadObject = nullptr;
static char g_soundMiss[16][96];            // sounds that could not be loaded (not retried until the next level)
static int  g_numSoundMiss = 0;
void UE2_ForgetSoundMisses() { g_numSoundMiss = 0; }

// A sound by its full name ("GEN_Sound.Foley_Movement.fol_GEN_wepGrab_01"). Looked up every time (never
// cached: a level change can unload it); loaded from its package if nothing has loaded it yet.
void* UE2_FindSound(const char* path)
{
    if (!pStaticFindObject || !path || !*path) return nullptr;
    static UObjectPtr soundClass = nullptr;
    if (!soundClass && g_classClass) soundClass = pStaticFindObject(g_classClass, (UObjectPtr)-1, "Sound", 0);
    if (!soundClass) return nullptr;
    const char* nm = strrchr(path, '.'); nm = nm ? nm + 1 : path;
    UObjectPtr s = pStaticFindObject(soundClass, (UObjectPtr)-1, nm, 0);
    if (s || !pStaticLoadObject || !strchr(path, '.')) return s;
    for (int i = 0; i < g_numSoundMiss; ++i) if (strcmp(g_soundMiss[i], path) == 0) return nullptr;
    s = pStaticLoadObject(soundClass, nullptr, path, nullptr, 0x2 /*LOAD_NoWarn*/, nullptr);
    if (!s && g_numSoundMiss < 16) snprintf(g_soundMiss[g_numSoundMiss++], 96, "%s", path);
    static int logs = 0;
    if (logs++ < 12) Log("Sound %s: %s", path, s ? "loaded from its package" : "NOT found");
    return s;
}

// ---- spawning, destroying and listing actors, names and strings (the dev test level and its menu entry)
// A class by its full name ("CTInventory.DC15Pickup"): found if loaded, else loaded from its package.
// the full body's armour (DrawBody)
static void* BodySkin()
{
    int k = g_cfg.bodySkin;
    if (k <= 0 || k > 5 || !pStaticFindObject || !g_classClass) return nullptr;
    static void* mat = nullptr; static int matFor = -1; static unsigned matGen = 0; static bool failed[6];
    if (mat && matFor == k && matGen == UE2_ObjectsGen() && LooksLikeUObject(mat)) return mat;
    mat = nullptr; matFor = k; matGen = UE2_ObjectsGen();
    if (failed[k]) return nullptr;
    static UObjectPtr matClass = nullptr;
    if (!matClass) matClass = pStaticFindObject(g_classClass, (UObjectPtr)-1, "Material", 0);
    if (!matClass) return nullptr;
    const char* path = kBodySkinPath[k];
    const char* nm = strrchr(path, '.') + 1;
    UObjectPtr m = pStaticFindObject(matClass, (UObjectPtr)-1, nm, 0);
    bool loaded = false;
    if (!m && pStaticLoadObject) { m = pStaticLoadObject(matClass, nullptr, path, nullptr, 0x2002 /*NoWarn|Quiet*/, nullptr); loaded = m != nullptr; }
    if (!m) failed[k] = true;
    static int logs = 0;
    if (logs++ < 6) Log("Body: armour %s %s", path, m ? (loaded ? "loaded from its package" : "found") : "NOT found - the body keeps the game's skin");
    mat = m;
    return mat;
}

// A static mesh by name ("TrandoshanUziClip"): found if loaded, else loaded by its full path.
void* UE2_FindStaticMesh(const char* name, const char* path)
{
    if (!pStaticFindObject || !g_classClass || !name || !*name) return nullptr;
    static UObjectPtr smClass = nullptr;
    if (!smClass) smClass = pStaticFindObject(g_classClass, (UObjectPtr)-1, "StaticMesh", 0);
    if (!smClass) return nullptr;
    UObjectPtr m = pStaticFindObject(smClass, (UObjectPtr)-1, name, 0);
    if (!m && path && pStaticLoadObject) m = pStaticLoadObject(smClass, nullptr, path, nullptr, 0x2002 /*NoWarn|Quiet*/, nullptr);
    return m;
}
void* UE2_LoadClass(const char* path)
{
    if (!pStaticFindObject || !g_classClass || !path || !*path) return nullptr;
    const char* nm = strrchr(path, '.'); nm = nm ? nm + 1 : path;
    UObjectPtr c = pStaticFindObject(g_classClass, (UObjectPtr)-1, nm, 0);
    if (!c && pStaticLoadObject && strchr(path, '.')) c = pStaticLoadObject(g_classClass, nullptr, path, nullptr, 0x2002 /*NoWarn|Quiet*/, nullptr);
    return c;
}
// Actor.Spawn(class, owner, tag, location, rotation) on `spawner`. All the optional parameters are passed (owner: none,
// unless one is given).
void* UE2_Spawn(void* spawner, void* cls, const FVector& loc, const FRotator& rot, void* owner)
{
    // Actor.Spawn(class, optional owner, optional name tag, optional vector location, optional rotator rotation): native
    // 278, so through UE2_CallNative - plain ProcessEvent refuses numbered natives without a word (nothing spawned).
    struct { void* cls; void* owner; int tag; FVector loc; FRotator rot; void* ret; uint8_t pad[32]; } p = {};
    p.cls = cls; p.loc = loc; p.rot = rot;
    p.owner = (owner && LooksLikeUObject(owner)) ? owner : nullptr;
    if (!spawner || !cls || !LooksLikeUObject(cls) || !LooksLikeUObject(spawner)) {   // (a class or actor that's been freed:
        static int logs = 0;                                                             //  spawning through it would crash)
        if (cls && logs++ < 6) Log("UE2: Spawn skipped - %s is no longer a live object", LooksLikeUObject(cls) ? "the spawner" : "the class");
        return nullptr;
    }
    if (!UE2_CallNative(spawner, "Spawn", &p)) return nullptr;
    return p.ret;
}
bool UE2_Destroy(void* actor)
{
    struct { int ret; uint8_t pad[16]; } p = {};
    return actor && UE2_CallNative(actor, "Destroy", &p) && p.ret;   // (native 279: refused by plain ProcessEvent)
}
int UE2_MakeName(const char* s) { int n = 0; if (pFNameCtor && s) pFNameCtor(&n, nullptr, s, 1); return n; }
// The level's actor list (ULevel::Actors: data at +0x30, count at +0x34), through any actor's XLevel.
int UE2_LevelActors(void* anyActor, void*** out)
{
    static int offX = -2;
    if (offX == -2) { offX = UE2_PropOffsetIn("Actor", "XLevel"); if (offX < 0x28 || offX > 0x2000) offX = -1; }
    if (offX < 0 || !anyActor || IsBadReadPtr((uint8_t*)anyActor + offX, 4)) return 0;
    uint8_t* lvl = *(uint8_t**)((uint8_t*)anyActor + offX);
    if (!lvl || IsBadReadPtr(lvl + 0x30, 8)) return 0;
    void** data = *(void***)(lvl + 0x30);
    int n = (int)((unsigned)*(int*)(lvl + 0x34) << 3) >> 3;
    if (!data || n <= 0 || n > 200000 || IsBadReadPtr(data, (size_t)n * 4)) return 0;
    *out = data;
    return n;
}
// Actor.PlaySound(Sound, ...). In this game the sound carries its own volume, radius and pitch: the native
// only uses the sound and 'Attenuate' (off = heard at full volume wherever the actor is).
// UAudioSubsystem::CheckHearSound(AActor*, USound*) - engine.dll, __thiscall. The game's first-person reload foley
// (AnimNotify_Sound on the arms) goes through it: for anything you own it plays the sound at once, full volume.
typedef void (__fastcall* CheckHearSound_t)(void* audio, void* edx, void* actor, void* sound);
static CheckHearSound_t pCheckHearSound = nullptr;   // the game's own (the original, once hooked)
// Hooked: the swing sounds of your physical strikes are RCVR's (motion.cpp MeleeWatch*); the melee animation's own
// copies of them are let go here, so each is heard once.
bool Motion_MeleeSoundFilter(void* actor, void* sound);
static void __fastcall hkCheckHearSound(void* audio, void* edx, void* actor, void* sound)
{
    if (actor && sound && Motion_MeleeSoundFilter(actor, sound)) return;
    pCheckHearSound(audio, edx, actor, sound);
}
// UAnimNotify_Effect::Notify(UMeshInstance*, AActor* Owner) - engine.dll, __thiscall: an animation's effect (the
// shotgun's fire animation throws its spent case out with one). Motion_EffectFilter lets go of the ones RCVR does itself.
typedef void (__fastcall* NotifyEffect_t)(void* self, void* edx, void* inst, void* owner);
static NotifyEffect_t oNotifyEffect = nullptr;
static int g_offEffectClass = -2;
static void __fastcall hkNotifyEffect(void* self, void* edx, void* inst, void* owner)
{
    if (g_offEffectClass == -2) {
        g_offEffectClass = UE2_PropOffsetIn("AnimNotify_Effect", "EffectClass");
        if (g_offEffectClass < 0x28 || g_offEffectClass > 0x400) g_offEffectClass = -1;
        Log("UE2: AnimNotify_Effect.EffectClass at +0x%X", g_offEffectClass);
    }
    if (self && owner && g_offEffectClass > 0 && !IsBadReadPtr((uint8_t*)self + g_offEffectClass, 4)) {
        void* cls = *(void**)((uint8_t*)self + g_offEffectClass);
        if (cls && Motion_EffectFilter(owner, cls)) return;
    }
    oNotifyEffect(self, edx, inst, owner);
}
// UClass::GetDefaultObject() - core.dll, __thiscall: the class's defaults (Default.X in UnrealScript).
typedef void* (__fastcall* GetDefaultObject_t)(void* cls, void* edx);
static GetDefaultObject_t pGetDefaultObject = nullptr;
static bool LooksLikeUObject(void* p);

bool UE2_PlaySound(void* actor, const char* path, bool attenuate)
{
    if (!actor || !LooksLikeUObject(actor)) return false;
    void* snd = UE2_FindSound(path);
    if (!snd) return false;
    static int logs = 0;
    if (pCheckHearSound && !IsBadReadPtr(actor, 0x9C)) {
        // actor -> XLevel (+0x98) -> Engine (+0x40) -> Audio (+0x4C), as AnimNotify_Sound::Notify reads them
        void* lvl = *(void**)((uint8_t*)actor + 0x98);
        void* eng = (lvl && !IsBadReadPtr(lvl, 0x44)) ? *(void**)((uint8_t*)lvl + 0x40) : nullptr;
        void* audio = (eng && !IsBadReadPtr(eng, 0x50)) ? *(void**)((uint8_t*)eng + 0x4C) : nullptr;
        if (audio && LooksLikeUObject(audio)) {
            pCheckHearSound(audio, nullptr, actor, snd);
            if (logs < 3) { ++logs; Log("Sound %s played through the game's audio (like its own reload sounds)", path); }
            return true;
        }
        if (logs < 3) { ++logs; Log("Sound %s: the game's audio subsystem not found - trying Actor.PlaySound", path); }
    }
    struct { void* s; uint8_t slot; uint8_t pad0[3]; float vol; int noOverride; float radius; float pitch; int atten; uint8_t pad[32]; } p = {};
    p.s = snd; p.slot = 0; p.vol = 1.0f; p.radius = 1600.0f; p.pitch = 1.0f; p.atten = attenuate ? 1 : 0;
    static int nm = -1;
    return CallFn(actor, "PlaySound", nm, &p);
}

// World traces go straight to ULevel::SingleLineCheck (engine.dll, __thiscall): calling Actor.Trace through
// ProcessEvent never returned a hit in this game. Arguments as the game's own execTrace passes them:
// (FCheckResult& Hit, AActor* Source, const FVector& End, const FVector& Start, DWORD TraceFlags, const FVector& Extent).
// FCheckResult (52 bytes): +4 Actor, +8 Location, +20 Normal, +36 Time (1 = no hit), +40 Item.
// TraceFlags 0x86 = movers, level and level geometry (static meshes): what Trace uses without bTraceActors.
typedef int (__fastcall* SingleLineCheck_t)(void* level, void* edx, void* hit, void* source, const FVector* end, const FVector* start,
                                            DWORD flags, const FVector* extent);
static SingleLineCheck_t pSingleLineCheck = nullptr;
// 1 hit, 0 clear, -1 couldn't trace
static int WorldTrace(void* actor, const FVector& start, const FVector& end, FVector& hitLoc, FVector& hitNorm)
{
    if (!actor || !pSingleLineCheck || !LooksLikeUObject(actor)) return -1;
    static int offX = -2;
    if (offX == -2) { offX = UE2_PropOffsetIn("Actor", "XLevel"); if (offX < 0x28 || offX > 0x2000) offX = 0x98; }
    if (IsBadReadPtr((uint8_t*)actor + offX, 4)) return -1;
    void* level = *(void**)((uint8_t*)actor + offX);
    if (!level || !LooksLikeUObject(level)) return -1;
    alignas(16) uint8_t hit[256] = {};
    *(float*)(hit + 36) = 1.0f; *(int*)(hit + 40) = -1;
    FVector ext = { 0, 0, 0 };
    pSingleLineCheck(level, nullptr, hit, actor, &end, &start, 0x86, &ext);
    void* hitActor = *(void**)(hit + 4);
    hitLoc = *(FVector*)(hit + 8); hitNorm = *(FVector*)(hit + 20);
    return hitActor ? 1 : 0;
}

// Straight-down world trace (level geometry and static meshes) from `start`; returns the floor height.
bool UE2_TraceDown(void* actor, const FVector& start, float depth, float& floorZ)
{
    FVector end = start; end.Z -= depth;
    FVector hl = {}, hn = {};
    int r = WorldTrace(actor, start, end, hl, hn);
    bool ok = r == 1 && hn.Z > 0.3f && hl.Z <= start.Z + 1.0f && hl.Z >= end.Z - 1.0f;
    static int logs = 0;
    if (logs < 4) {
        ++logs;
        Log("Floor trace from %.0f %.0f %.0f: %s - hit %.0f %.0f %.0f normal %.2f %.2f %.2f", start.X, start.Y, start.Z,
            r < 0 ? "can't trace" : ok ? "floor" : r ? "not a floor" : "nothing below", hl.X, hl.Y, hl.Z, hn.X, hn.Y, hn.Z);
    }
    if (!ok) return false;
    floorZ = hl.Z;
    return true;
}

// World trace from start to end: true if something is in the way.
bool UE2_TraceLine(void* actor, const FVector& start, const FVector& end, FVector* hitLoc)
{
    FVector hl = {}, hn = {};
    int r = WorldTrace(actor, start, end, hl, hn);
    if (r == 1 && hitLoc) *hitLoc = hl;
    return r == 1;
}

// The weapon class's default ReloadCount (a full clip): an int on the class's default object (UClass::GetDefaultObject,
// what UnrealScript's Default.X reads). Checked: the defaults carry the same AmmoName as the weapon.
void* UE2_DefaultObject(void* cls)
{
    if (!pGetDefaultObject || !cls || !LooksLikeUObject(cls)) return nullptr;
    void* d = pGetDefaultObject(cls, nullptr);
    return (d && !((uintptr_t)d & 3) && !IsBadReadPtr(d, 0x80)) ? d : nullptr;
}
const char* UE2_ObjName(void* obj)
{
    if (!obj || !pGetName || !LooksLikeUObject(obj)) return nullptr;
    return pGetName(obj, nullptr);
}

// The engine's own allocator: GMalloc (core.dll), an FMalloc whose vtable has Malloc(size) at slot 1 and Free(p) at
// slot 3 - as the engine's own operator new / delete and its arrays call them (engine.dll). Memory from it is the
// engine's: it frees or grows it as its own.
typedef void* (__fastcall* FMallocMalloc_t)(void* self, void* edx, uint32_t size);
static void** g_gmalloc = nullptr;
static void* EngineMalloc(uint32_t size)
{
    if (!g_gmalloc || IsBadReadPtr(g_gmalloc, 4)) return nullptr;
    void* m = *g_gmalloc;
    if (!m || IsBadReadPtr(m, 4)) return nullptr;
    void** vt = *(void***)m;
    if (!vt || IsBadReadPtr(vt, 16) || !vt[1]) return nullptr;
    return ((FMallocMalloc_t)vt[1])(m, nullptr, size);
}
// An empty TArray<UObject*> property (at `off` in `obj`) given `n` items. This engine's TArray is 8 bytes: its data,
// then a count in the low 29 bits (the top three are flags - 0x20000000: the data isn't the array's own, never freed).
// Its data is the engine's memory, in the 32-byte steps the engine sizes arrays by, so the engine frees it with the
// object (or grows it) as its own. Only an empty array is filled: there's nothing of the engine's to let go of.
bool UE2_FillEmptyObjArray(void* obj, int off, void* const* items, int n)
{
    if (!obj || !LooksLikeUObject(obj) || off < 0x28 || n <= 0 || n > 8 || IsBadWritePtr((uint8_t*)obj + off, 8)) return false;
    void** data = (void**)((uint8_t*)obj + off);
    uint32_t* num = (uint32_t*)((uint8_t*)obj + off + 4);
    if (*data || (*num & 0x1FFFFFFFu)) return false;
    uint32_t bytes = ((uint32_t)n * 4u + 31u) & ~31u;
    void** mem = (void**)EngineMalloc(bytes);
    if (!mem || IsBadWritePtr(mem, bytes)) return false;
    memset(mem, 0, bytes);
    for (int i = 0; i < n; ++i) mem[i] = items[i];
    *data = mem;
    *num = (*num & 0xC0000000u) | (uint32_t)n;           // (its own data now: the "not its own" flag cleared)
    return true;
}

int UE2_DefaultInt(void* obj, int offInt, int offCheckPtr)
{
    if (!obj || !pGetDefaultObject || IsBadReadPtr(obj, offInt + 4)) return -1;
    void* cls = *(void**)((uint8_t*)obj + 0x24);
    if (!cls || !LooksLikeUObject(cls)) return -1;
    void* def = pGetDefaultObject(cls, nullptr);
    int need = (offInt > offCheckPtr ? offInt : offCheckPtr) + 4;
    if (!def || ((uintptr_t)def & 3) || IsBadReadPtr(def, need)) return -1;
    void* check = *(void**)((uint8_t*)obj + offCheckPtr);
    void* dcheck = *(void**)((uint8_t*)def + offCheckPtr);
    if (check && dcheck && check != dcheck) { Log("Defaults of %p don't match the weapon (AmmoName %p vs %p)", cls, dcheck, check); return -1; }
    return *(int*)((uint8_t*)def + offInt);
}

// Byte offset of any (uniquely named) property, e.g. "FPFireOffset". -1 if unknown.
int UE2_PropOffset(const char* name)
{
    if (!LearnPropSlot()) return -1;
    auto* p = (uint8_t*)FindProp(name);
    if (!p || IsBadReadPtr(p, 0x60)) { Log("Reflection: property %s not found", name); return -1; }
    int off = ReadSlot(p);
    Log("Reflection: %s at +0x%X", name, off);
    return off;
}

// "Class Package.Object" -> "Class"
// True if p looks like a live UObject: its Class (at +0x24) is a class whose own class is 'Class',
// and 'Class' is its own class. Guards every name lookup on pointers found by scanning memory.
static bool InObjTable(void* p);
static bool LooksLikeUObject(void* p)
{
    if (!p || ((uintptr_t)p & 3) || IsBadReadPtr(p, 0x28)) return false;
    void* c = *(void**)((uint8_t*)p + 0x24);
    if (!c || ((uintptr_t)c & 3) || IsBadReadPtr(c, 0x28)) return false;
    void* cc = *(void**)((uint8_t*)c + 0x24);
    if (!cc || ((uintptr_t)cc & 3) || IsBadReadPtr(cc, 0x28)) return false;
    return *(void**)((uint8_t*)cc + 0x24) == cc && InObjTable(p);
}

// ---- the engine's object table (UObject::GObjObjects): every live object sits at its own Index (UObject +0x04).
// Memory freed by garbage collection can stay mapped and still look like an object; the table can't be fooled.
struct ObjTable { void** data; int num; };              // TArray<UObject*> - 8 bytes in this engine (29-bit count)
static ObjTable* g_objTable = nullptr;
static bool InObjTable(void* p)
{
    if (!g_objTable) return true;                        // not found: the structural checks alone
    void** d = g_objTable->data; int n = g_objTable->num & 0x1FFFFFFF;
    int i = *(int*)((uint8_t*)p + 4);
    return d && i >= 0 && i < n && !IsBadReadPtr(d + i, 4) && d[i] == p;
}
bool UE2_IsLive(void* obj) { return obj && LooksLikeUObject(obj); }

static void* FindPlainTexture(bool& isHD)
{
    isHD = false;
    if (!g_objTable || !g_objTable->data || !pGetName) return nullptr;
    void* hdTex = nullptr;
    void* stockTex = nullptr;
    void** d = g_objTable->data;
    const int cnt = g_objTable->num & 0x1FFFFFFF;
    for (int i = 0; i < cnt; ++i) {
        void* o = d[i];
        if (!o || !LooksLikeUObject(o)) continue;
        const char* nm = pGetName((UObjectPtr)o, nullptr);
        if (!nm) continue;
        const bool matchHD = strcmp(nm, "LargeVisorIcons_HD") == 0;
        const bool matchStock = !matchHD && strcmp(nm, "LargeVisorIcons") == 0;
        if (!matchHD && !matchStock) continue;
        void* cls = *(void**)((uint8_t*)o + 0x24);
        const char* cn = (cls && LooksLikeUObject(cls)) ? pGetName((UObjectPtr)cls, nullptr) : nullptr;
        if (!cn || strcmp(cn, "Texture") != 0) continue;   // skip TexReticleScaler wrappers
        if (matchHD) { hdTex = o; break; }
        if (matchStock && !stockTex) stockTex = o;
    }
    if (hdTex) { isHD = true; return hdTex; }
    return stockTex;
}
// A class's default object (UE2_DefaultObject): not in the table - it lives in its (live) class's Defaults bytes.
static bool LooksLikeDefaults(void* p)
{
    if (!p || ((uintptr_t)p & 3) || IsBadReadPtr(p, 0x28) || !pGetDefaultObject) return false;
    void* c = *(void**)((uint8_t*)p + 0x24);
    return c && LooksLikeUObject(c) && pGetDefaultObject(c, nullptr) == p;
}

// ---- garbage collection: UObject::CollectGarbage frees every unreferenced object - the whole old level when a map
// unloads (UGameEngine::UnloadCurrentMap calls it). Straight after it returns, every pointer RCVR holds is checked
// against the object table and let go if its object is gone (nothing is allocated in between, so the check is exact).
// (Actors destroyed during play are freed too, by the level's own clean-up: the table check catches those, which is
// why script calls and name lookups go through it; caches that only compare pointers expire on their own timers.)
typedef void (__fastcall* CollectGarbage_t)(DWORD keepFlags, int fullPurge);   // static, __fastcall (K, bool)
static CollectGarbage_t oCollectGarbage = nullptr;
static volatile unsigned g_objGen = 1;
unsigned UE2_ObjectsGen() { return g_objGen; }
static void FP_Forget();
static void __fastcall hkCollectGarbage(DWORD keepFlags, int fullPurge)
{
    ++g_objGen;
    oCollectGarbage(keepFlags, fullPurge);
    ++g_objGen;
    static int logs = 0;
    if (logs++ < 20) Log("Engine: unused objects freed - RCVR lets go of whatever went with them");
    if (g_viewPC && !LooksLikeUObject(g_viewPC)) g_viewPC = nullptr;
    if (g_capObj && !LooksLikeUObject(g_capObj)) g_capObj = nullptr;
    FP_Forget();
    Motion_OnObjectsFreed();
}

bool UE2_ClassName(void* obj, char* out, int outLen)
{
    if (!obj || !pGetFullName || !LooksLikeUObject(obj)) return false;
    char buf[512] = {};
    const char* full = pGetFullName(obj, nullptr, buf);
    if (!full) return false;
    int n = 0;
    while (full[n] && full[n] != ' ' && n < outLen - 1) { out[n] = full[n]; ++n; }
    out[n] = 0;
    return n > 0;
}

// Name of the UnrealScript state an object is in ("" when none, nullptr if unreadable).
// UObject::StateFrame (+0x0C) points at an FStateFrame whose StateNode is a UState; find the
// first pointer in it whose class is 'State'.
const char* UE2_StateName(void* obj)
{
    if (!obj || !pGetName || !LooksLikeUObject(obj)) return nullptr;
    void* sf = *(void**)((uint8_t*)obj + 0x0C);
    if (!sf || ((uintptr_t)sf & 3) || IsBadReadPtr(sf, 0x30)) return nullptr;
    for (int off = 0; off < 0x30; off += 4) {
        void* p = *(void**)((uint8_t*)sf + off);
        if (p == obj || !LooksLikeUObject(p)) continue;
        void* cls = *(void**)((uint8_t*)p + 0x24);
        const char* cn = pGetName(cls, nullptr);
        if (cn && strcmp(cn, "State") == 0) { const char* n = pGetName(p, nullptr); return n ? n : ""; }
    }
    return "";
}

// ---- the game's menus' own mouse cursor (the laser pointer, laser.cpp). How the menus (XInterface, native code) keep it
// isn't known here, so RCVR looks once: every property with "mouse" or "cursor" in its name is logged (with the menu
// code's exports of that kind), and each pair called MouseX / MouseY one class declares is written - on the menu that
// has the focus, or the other objects of that class - in the game's picture's pixels, as is the engine's copy of the
// Windows cursor (WindowsMouseX / WindowsMouseY, on the viewport) in the window's. The Windows cursor itself is moved
// too (laser.cpp): whichever of these the menus go by, their cursor ends up under the laser's dot.
static bool NameHas(const char* s, const char* sub)
{
    if (!s || !sub) return false;
    size_t n = strlen(sub);
    for (; *s; ++s) if (_strnicmp(s, sub, n) == 0) return true;
    return false;
}
static bool IsA(void* obj, void* cls)                  // (obj a live object: its classes are too)
{
    if (!obj || !cls) return false;
    void* c = *(void**)((uint8_t*)obj + 0x24);
    if (g_offSuper < 0) return c == cls;
    for (int k = 0; c && k < 32; ++k) {
        if (c == cls) return true;
        c = *(void**)((uint8_t*)c + g_offSuper);
    }
    return false;
}
// An Emitter (Engine.Emitter or one of its subclasses): the game's explosion effects are (ExplosionWatch).
// A gun's shot: an Engine.Projectile, but not one of CTGame's explosive ones (grenades, mines, the DC-17m's anti-armour
// charge). Before v152 any actor your pawn spawned with "Proj" in its class's name counted - the DC-17m's bolt effect,
// DC_17_Bolt_Proj (an Emitter), among them.
static bool IsShotProjectile(void* obj)
{
    static UObjectPtr pj = nullptr, ex = nullptr; static bool exLooked = false;
    if (!obj || !LooksLikeUObject(obj)) return false;
    if (!pj) pj = FindClassObj("Projectile");
    if (!pj || !IsClassObj(pj)) { pj = nullptr; return false; }
    if (!exLooked) { exLooked = true; ex = FindClassObj("CTProjExplosive"); if (ex && !IsClassObj(ex)) ex = nullptr; }
    if (g_offSuper == -2) { UE2_LearnClassClass(obj); LearnSuper(*(void**)((uint8_t*)obj + 0x24)); }
    return g_offSuper >= 0 && IsA(obj, pj) && !(ex && IsA(obj, ex));
}
static bool IsEmitter(void* obj)
{
    static UObjectPtr em = nullptr;
    if (!obj || !LooksLikeUObject(obj)) return false;
    if (!em) em = FindClassObj("Emitter");
    if (!em || !IsClassObj(em)) { em = nullptr; return false; }
    if (g_offSuper == -2) { UE2_LearnClassClass(obj); LearnSuper(*(void**)((uint8_t*)obj + 0x24)); }
    return g_offSuper >= 0 && IsA(obj, em);
}
struct MouseVar {
    void* cls; int offX, offY; bool isInt, windows;
    int norm;                       // -1 not yet looked, 0 pixels, 1 0..1 of the picture
    void* inst[4]; int nInst; unsigned gen; DWORD scanned;
    char what[96];
};
static MouseVar g_mv[6];
static int g_nmv = -1;
static void LogExportsLike(const char* dll, int maxLines)
{
    HMODULE m = GetModuleHandleA(dll);
    if (!m) { Log("Menus' mouse: %s isn't loaded", dll); return; }
    auto* base = (uint8_t*)m;
    auto* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return;
    auto* ex = (IMAGE_EXPORT_DIRECTORY*)(base + dir.VirtualAddress);
    auto* names = (DWORD*)(base + ex->AddressOfNames);
    int shown = 0, total = 0;
    for (DWORD i = 0; i < ex->NumberOfNames; ++i) {
        const char* nm = (const char*)(base + names[i]);
        if (!NameHas(nm, "mouse") && !NameHas(nm, "cursor")) continue;
        ++total;
        if (shown < maxLines) { ++shown; Log("Menus' mouse: %s exports %s", dll, nm); }
    }
    Log("Menus' mouse: %s has %d exports with mouse or cursor in their names%s", dll, total, total > shown ? " (the first of them above)" : "");
}
static void FindMouseVars()
{
    g_nmv = 0;
    LogExportsLike("XInterface.dll", 40);
    LogExportsLike("WinDrv.dll", 25);
    if (!g_objTable || !pGetName || !LearnPropSlot()) { Log("Menus' mouse: no object table - only the Windows cursor is moved"); return; }
    if (g_focusMenu && LooksLikeUObject(g_focusMenu)) { UE2_LearnClassClass(g_focusMenu); LearnSuper(*(void**)((uint8_t*)g_focusMenu + 0x24)); }
    struct Found { void* outer; const char* name; int off, type; };     // type: 1 float, 2 int, 0 another kind
    static Found f[96];
    int nf = 0, logged = 0, total = 0;
    void** d = g_objTable->data;
    int n = g_objTable->num & 0x1FFFFFFF;
    for (int i = 0; i < n; ++i) {
        uint8_t* o = (uint8_t*)d[i];
        if (!o || IsBadReadPtr(o, 0x40)) continue;
        void* c = *(void**)(o + 0x24);
        if (!c || IsBadReadPtr(c, 0x28)) continue;
        const char* cn = pGetName((UObjectPtr)c, nullptr);
        if (!cn) continue;
        size_t cl = strlen(cn);
        if (cl < 8 || strcmp(cn + cl - 8, "Property") != 0) continue;
        const char* nm = pGetName((UObjectPtr)o, nullptr);
        if (!nm || (!NameHas(nm, "mouse") && !NameHas(nm, "cursor"))) continue;
        ++total;
        int off = ReadSlot(o);
        if (logged < 50 && pGetFullName) {
            char full[512] = "";
            if (pGetFullName((UObjectPtr)o, nullptr, full)) { ++logged; Log("Menus' mouse: %s at +0x%X", full, off); }
        }
        if (nf < 96) {
            f[nf].outer = *(void**)(o + 0x18); f[nf].name = nm; f[nf].off = off;
            f[nf].type = !strcmp(cn, "FloatProperty") ? 1 : !strcmp(cn, "IntProperty") ? 2 : 0;
            ++nf;
        }
    }
    Log("Menus' mouse: %d properties with mouse or cursor in their names", total);
    for (int a = 0; a < nf && g_nmv < 6; ++a) {
        if (!f[a].type || !f[a].outer || !LooksLikeUObject(f[a].outer)) continue;
        bool win = !_stricmp(f[a].name, "WindowsMouseX");
        if (!win && _stricmp(f[a].name, "MouseX")) continue;
        for (int b = 0; b < nf; ++b) {
            if (b == a || f[b].outer != f[a].outer || f[b].type != f[a].type) continue;
            if (_stricmp(f[b].name, win ? "WindowsMouseY" : "MouseY")) continue;
            MouseVar& m = g_mv[g_nmv++];
            memset(&m, 0, sizeof(m));
            m.cls = f[a].outer; m.offX = f[a].off; m.offY = f[b].off; m.isInt = f[a].type == 2; m.windows = win; m.norm = -1;
            char full[512] = "?";
            if (m.cls && pGetFullName) pGetFullName((UObjectPtr)m.cls, nullptr, full);
            snprintf(m.what, sizeof(m.what), "%s.%s", full, f[a].name);
            Log("Menus' mouse: %s / %s (%s, +0x%X / +0x%X) - the laser's spot is written there", m.what, f[b].name,
                m.isInt ? "int" : "float", m.offX, m.offY);
            break;
        }
    }
    if (!g_nmv) Log("Menus' mouse: no MouseX / MouseY pair - only the Windows cursor is moved");
}
// ---- for the log: an object's properties - each one its class and its parents declare (not Object's), by where it sits
// in the object, with what it holds now. To see what else a native pass of the game's could be reading (v156: the
// low-light mode's frame effects). Walks the object table once for the properties (their Outer: the class).
void UE2_LogProps(void* obj, const char* what)
{
    if (!obj || !LooksLikeUObject(obj) || !g_objTable || !pGetName || !LearnPropSlot()) return;
    UE2_LearnClassClass(obj);
    void* cls = *(void**)((uint8_t*)obj + 0x24);
    LearnSuper(cls);
    void* chain[16]; int nc = 0;
    for (void* c = cls; c && nc < 16 && LooksLikeUObject(c); ) {
        const char* cn = pGetName((UObjectPtr)c, nullptr);
        if (cn && !strcmp(cn, "Object")) break;
        chain[nc++] = c;
        if (g_offSuper < 0) break;
        c = *(void**)((uint8_t*)c + g_offSuper);
    }
    const bool bools = LearnBoolMaskSlot();
    struct P { int off; uint8_t* p; };
    static P ps[200];
    int np = 0;
    void** d = g_objTable->data;
    const int n = g_objTable->num & 0x1FFFFFFF;
    for (int i = 0; i < n && np < 200; ++i) {
        uint8_t* o = (uint8_t*)d[i];
        if (!o || IsBadReadPtr(o, 0x60)) continue;
        void* outer = *(void**)(o + 0x18);
        bool mine = false;
        for (int k = 0; k < nc && !mine; ++k) mine = outer == chain[k];
        if (!mine) continue;
        void* oc = *(void**)(o + 0x24);
        const char* ocn = oc && !IsBadReadPtr(oc, 0x28) ? pGetName((UObjectPtr)oc, nullptr) : nullptr;
        if (!ocn) continue;
        const size_t l = strlen(ocn);
        if (l < 8 || strcmp(ocn + l - 8, "Property") != 0) continue;
        int j = np++;
        const int off = ReadSlot(o);
        while (j > 0 && ps[j - 1].off > off) { ps[j] = ps[j - 1]; --j; }       // (by where each sits)
        ps[j].off = off; ps[j].p = o;
    }
    const char* cname = pGetName((UObjectPtr)cls, nullptr);
    Log("Properties of %s ('%s', a %s): %d", what, UE2_ObjName(obj) ? UE2_ObjName(obj) : "?", cname ? cname : "?", np);
    char line[600]; int ll = 0;
    for (int i = 0; i < np; ++i) {
        uint8_t* pr = ps[i].p;
        const int off = ps[i].off;
        const char* pn = pGetName((UObjectPtr)pr, nullptr);
        const char* kind = pGetName((UObjectPtr)*(void**)(pr + 0x24), nullptr);
        char val[96] = "?";
        uint8_t* at = (uint8_t*)obj + off;
        if (off < 0x24 || off > 0x4000 || IsBadReadPtr(at, 4)) snprintf(val, sizeof(val), "(unreadable)");
        else if (!strcmp(kind, "ByteProperty")) snprintf(val, sizeof(val), "%u", at[0]);
        else if (!strcmp(kind, "IntProperty")) snprintf(val, sizeof(val), "%d", *(int*)at);
        else if (!strcmp(kind, "FloatProperty")) snprintf(val, sizeof(val), "%g", *(float*)at);
        else if (!strcmp(kind, "BoolProperty")) {
            if (bools) {
                const uint32_t m = g_boolIndexForm ? (1u << (pr[g_boolMaskSlot] & 31)) : *(uint32_t*)(pr + g_boolMaskSlot);
                snprintf(val, sizeof(val), "%s", (*(uint32_t*)at & m) ? "true" : "false");
            } else snprintf(val, sizeof(val), "dword %08X", *(uint32_t*)at);
        } else if (!strcmp(kind, "ObjectProperty") || !strcmp(kind, "ClassProperty")) {
            void* v = *(void**)at;
            const char* vn = v && LooksLikeUObject(v) ? pGetName((UObjectPtr)v, nullptr) : nullptr;
            snprintf(val, sizeof(val), "%s", v ? (vn ? vn : "(not an object)") : "none");
        } else if (!strcmp(kind, "ArrayProperty")) snprintf(val, sizeof(val), "[%d]", IsBadReadPtr(at, 8) ? -1 : *(int*)(at + 4));
        else if (!strcmp(kind, "StructProperty") && !IsBadReadPtr(at, 16)) {
            const uint32_t* w = (const uint32_t*)at; const float* f = (const float*)at;
            snprintf(val, sizeof(val), "{%08X %08X %08X %08X | %g %g %g}", w[0], w[1], w[2], w[3], f[0], f[1], f[2]);
        } else snprintf(val, sizeof(val), "(%s)", kind ? kind : "?");
        int k = snprintf(line + ll, sizeof(line) - ll, "%s%s +0x%X = %s", ll ? ", " : "", pn ? pn : "?", off, val);
        if (k > 0) ll += k;
        if (ll > (int)sizeof(line) - 1) ll = (int)sizeof(line) - 1;
        if (ll > 420 || i == np - 1) { Log("  %s", line); ll = 0; line[0] = 0; }
    }
}
// The objects a pair is written on: the focused menu, the viewport, or (scanned now and then) whatever objects of its class.
static int MouseTargets(MouseVar& m, void** out)
{
    int n = 0;
    if (m.windows) {
        if (g_drawViewport && LooksLikeUObject(g_drawViewport) && IsA(g_drawViewport, m.cls)) out[n++] = g_drawViewport;
        return n;
    }
    if (g_focusMenu && LooksLikeUObject(g_focusMenu) && IsA(g_focusMenu, m.cls)) out[n++] = g_focusMenu;
    if (n) return n;
    DWORD now = GetTickCount();
    if (!IsClassObj(m.cls)) return 0;                      // (declared in a struct: nothing to write it on by itself)
    if (m.gen != UE2_ObjectsGen() || (!m.nInst && now - m.scanned > 3000) || m.scanned == 0) {
        m.gen = UE2_ObjectsGen(); m.scanned = now | 1; m.nInst = 0;
        void** d = g_objTable ? g_objTable->data : nullptr;
        int cnt = g_objTable ? (g_objTable->num & 0x1FFFFFFF) : 0;
        for (int i = 0; i < cnt && m.nInst < 4; ++i) {
            void* o = d[i];
            if (o && o != m.cls && IsA(o, m.cls)) m.inst[m.nInst++] = o;
        }
        static int logs = 0;
        if (logs++ < 6) Log("Menus' mouse: %d object(s) of %s about", m.nInst, m.what);
    }
    for (int k = 0; k < m.nInst && n < 4; ++k) if (LooksLikeUObject(m.inst[k])) out[n++] = m.inst[k];
    return n;
}
int UE2_SetMenuMouse(float bx, float by, float cx, float cy, unsigned bw, unsigned bh)
{
    if (g_nmv < 0) FindMouseVars();
    g_lzX = bx; g_lzY = by; g_lzMs = GetTickCount() | 1;
    int written = 0;
    for (int k = 0; k < g_nmv; ++k) {
        MouseVar& m = g_mv[k];
        void* objs[4];
        int n = MouseTargets(m, objs);
        for (int j = 0; j < n; ++j) {
            uint8_t* o = (uint8_t*)objs[j];
            if (IsBadWritePtr(o + m.offX, 4) || IsBadWritePtr(o + m.offY, 4)) continue;
            if (m.norm < 0) {                                  // once: pixels, or 0..1 of the picture?
                float x0 = m.isInt ? (float)*(int*)(o + m.offX) : *(float*)(o + m.offX);
                float y0 = m.isInt ? (float)*(int*)(o + m.offY) : *(float*)(o + m.offY);
                m.norm = (!m.isInt && !m.windows && x0 > 0.0f && x0 < 1.0f && y0 > 0.0f && y0 < 1.0f) ? 1 : 0;
                Log("Menus' mouse: %s was %.3f, %.3f - taken as %s", m.what, x0, y0,
                    m.windows ? "the window's pixels" : m.norm ? "0..1 of the picture" : "the picture's pixels");
            }
            float x = m.windows ? cx : m.norm == 1 ? bx / (float)bw : bx;
            float y = m.windows ? cy : m.norm == 1 ? by / (float)bh : by;
            if (!m.windows && m.norm != 1 && objs[j] == g_focusMenu) {          // (from its canvas's start, and on it)
                x -= g_cvOrg[0]; y -= g_cvOrg[1];
                if (g_cvClip[0] > 1.0f) { if (x < 0.0f) x = 0.0f; if (x > g_cvClip[0] - 1.0f) x = g_cvClip[0] - 1.0f; }
                if (g_cvClip[1] > 1.0f) { if (y < 0.0f) y = 0.0f; if (y > g_cvClip[1] - 1.0f) y = g_cvClip[1] - 1.0f; }
            }
            if (m.isInt) { *(int*)(o + m.offX) = (int)(x + 0.5f); *(int*)(o + m.offY) = (int)(y + 0.5f); }
            else { *(float*)(o + m.offX) = x; *(float*)(o + m.offY) = y; }
            ++written;
        }
    }
    return written;
}

// ---- the game's key bindings as it has them now (bindings.cpp). The input object (Engine.Input) keeps one string per
// key - the command that key runs - one after another in the keys' order (its properties are named after the keys:
// LeftMouse, RightMouse...), loaded from System\User.ini with the player's profile's own User.ini over it, and changed
// there by the game's Controls menu.
static void*    g_inCls = nullptr;
static void*    g_inObj = nullptr;
static int      g_inBase = -2;                 // offset of key 0's string: -2 not looked for yet, -1 unknown
static unsigned g_inGen = 0;
static DWORD    g_inScanAt = 0;
static bool ReadAnsiFString(const uint8_t* p, char* out, int outLen)   // (8 bytes: data, count with the terminator)
{
    out[0] = 0;
    if (IsBadReadPtr(p, 8)) return false;
    const char* d = *(const char* const*)p;
    int n = *(const int*)(p + 4) & 0x1FFFFFFF;
    if (!d || n <= 0) return true;                                     // (an empty one)
    if (n > 8192 || IsBadReadPtr(d, n)) return false;
    int k = 0;
    for (; k < n - 1 && k < outLen - 1 && d[k]; ++k) out[k] = d[k];
    out[k] = 0;
    return true;
}
static bool FindInputObj()
{
    if (g_inBase == -2) {
        static int tries = 0; static DWORD at = 0;
        if (!LearnPropSlot() || !pStaticFindObject || !g_objTable) {   // (the engine's reflection not ready: again in a while)
            DWORD now = GetTickCount();
            if (at && now - at < 5000) return false;
            at = now | 1;
            if (++tries >= 6) { g_inBase = -1; Log("Key bindings: no object table - the game's bindings can't be read"); }
            return false;
        }
        g_inBase = -1;
        int l = UE2_PropOffsetIn("Input", "LeftMouse"), r = UE2_PropOffsetIn("Input", "RightMouse"), m4 = UE2_PropOffsetIn("Input", "Mouse4");
        if (l > 8 && r == l + 8 && m4 == l + (0xC1 - 1) * 8) g_inBase = l - 8;   // (8 bytes a string; Mouse4 is key 0xC1)
        else { Log("Key bindings: the game's input object isn't laid out as expected (LeftMouse +0x%X, RightMouse +0x%X, Mouse4 +0x%X) - "
                   "RCVR presses its own keys", l, r, m4); return false; }
        for (int i = 0, n = g_objTable->num & 0x1FFFFFFF; !g_classClass && g_objTable->data && i < n && i < 4096; ++i)
            UE2_LearnClassClass(g_objTable->data[i]);                  // (any live object: its class's class is Class)
        g_inCls = g_classClass ? pStaticFindObject(g_classClass, (UObjectPtr)-1, "Input", 0) : nullptr;
        if (!g_inCls || !IsClassObj(g_inCls)) { g_inCls = nullptr; g_inBase = -1; Log("Key bindings: the game's Input class not found"); return false; }
        LearnSuper(g_inCls);
    }
    if (g_inBase < 0) return false;
    if (g_inObj && (g_inGen != UE2_ObjectsGen()) && !LooksLikeUObject(g_inObj)) g_inObj = nullptr;
    g_inGen = UE2_ObjectsGen();
    if (g_inObj) return true;
    DWORD now = GetTickCount();
    if (g_inScanAt && now - g_inScanAt < 5000) return false;           // (not made yet: looked for again now and then)
    g_inScanAt = now | 1;
    void** d = g_objTable->data;
    int n = g_objTable->num & 0x1FFFFFFF, found = 0;
    for (int i = 0; i < n; ++i) {
        void* o = d[i];
        if (!o || o == g_inCls || !IsA(o, g_inCls)) continue;              // (the table's objects are live: no read checks)
        if (IsBadReadPtr((uint8_t*)o + g_inBase, 0xFF * 8)) continue;
        char b[64];
        if (!ReadAnsiFString((uint8_t*)o + g_inBase + 8, b, sizeof(b))) continue;   // (its LeftMouse string must read)
        if (!found++) g_inObj = o;
    }
    static int logs = 0;
    if (g_inObj && logs++ < 4) {
        char full[256] = "?";
        if (pGetFullName) pGetFullName((UObjectPtr)g_inObj, nullptr, full);
        Log("Key bindings: the game's input object %s (%d about), its keys' commands from +0x%X", full, found, g_inBase);
    }
    return g_inObj != nullptr;
}
// The command the game runs for key `ik` now ("" when the key has none). False while the game's input can't be read.
bool UE2_KeyBinding(int ik, char* out, int outLen)
{
    if (outLen > 0) out[0] = 0;
    if (ik <= 0 || ik > 0xFE || outLen < 2 || !FindInputObj()) return false;
    return ReadAnsiFString((uint8_t*)g_inObj + g_inBase + ik * 8, out, outLen);
}
// (v158) Key `ik`'s command emptied in the game's input object, as an empty line in User.ini would leave it: the
// string's length set to nothing (its memory stays the engine's, to reuse or free). In the running game: RCVR doesn't
// write User.ini (should the game save its bindings meanwhile - its Controls menu - that key is saved empty too).
// False while the game's input can't be reached.
bool UE2_ClearKeyBinding(int ik)
{
    if (ik <= 0 || ik > 0xFE || !FindInputObj()) return false;
    uint8_t* p = (uint8_t*)g_inObj + g_inBase + ik * 8;
    if (IsBadWritePtr(p, 8)) return false;
    volatile int* num = (volatile int*)(p + 4);
    *num = *num & ~0x1FFFFFFF;                                   // (the count's top bits, the engine's own, kept)
    return true;
}

// ---- the laser as the game's mouse (laser.cpp). MouseX / MouseY under the dot put a click in the right place (a press
// looks for the button under them: AMenuBase's mouse-down calls HandleMouseMove(false)), but a menu only draws its
// arrow there, and only lights up the button under it as it moves, while it believes a mouse is in use: bShowMouseCursor
// set and bHideMousecursor clear (AMenuBase::DrawMenu, XInterface). Driven by the controller as keys, the menus hide
// it - so the arrow didn't follow the laser and nothing lit up under it. While the laser has the game's mouse, the menu
// with the focus is told a mouse is in use (LastInputSource = IS_Mouse), its arrow is shown (where it has one: a menu
// with bShowMouseCursor off has none, and one without its arrow's picture is left as it is - the game draws it without
// a check), and the game's own AMenuBase::HandleMouseMove(true) - what a moved mouse calls - finds the button under the
// dot whenever the dot moves. The stick on the menus hands them back to the keys: what RCVR changed is put back.
typedef void (__fastcall* MenuMouseMove_t)(void* self, void* edx, int over);   // AMenuBase::HandleMouseMove(bool)
static MenuMouseMove_t pMenuMouseMove = nullptr;
static int      g_mmState = 0;                 // 0 not looked yet, 1 ready, -1 not available
static void*    g_clsMenuBase = nullptr;
static int      g_mmSrc = -1, g_mmBits = -1, g_mmAccept = -1, g_mmTex = -1, g_mmDel = -1;
static uint32_t g_mmShow = 0, g_mmHide = 0, g_mmAcceptBit = 0, g_mmDelBit = 0;
static void*    g_mmMenu = nullptr;            // the menu RCVR changed, and what it had before
static int      g_mmSrcWas = -1;
static bool     g_mmHid = false;
static float    g_mmLastX = -1e9f, g_mmLastY = -1e9f;
static DWORD    g_mmLastT = 0;
static bool MenuGone(void* m)              // not a live menu of XInterface's kind, or closed (destroyed, not yet freed)
{
    if (!m || !LooksLikeUObject(m) || !IsA(m, g_clsMenuBase)) return true;
    return g_mmDel > 0 && (*(uint32_t*)((uint8_t*)m + g_mmDel) & g_mmDelBit) != 0;
}
static bool MenuMouseReady()
{
    if (g_mmState) return g_mmState > 0;
    if (!pStaticFindObject || !LearnPropSlot()) return false;                     // (not yet: tried again)
    if (g_focusMenu && LooksLikeUObject(g_focusMenu)) { UE2_LearnClassClass(g_focusMenu); LearnSuper(*(void**)((uint8_t*)g_focusMenu + 0x24)); }
    if (!g_classClass || g_offSuper == -2) return false;
    g_mmState = -1;
    if (g_offSuper < 0) { Log("Menus' mouse: the menus' classes can't be told apart - their buttons can't follow the laser (clicks still work)"); return false; }
    HMODULE xi = GetModuleHandleA("XInterface.dll");
    pMenuMouseMove = xi ? (MenuMouseMove_t)GetProcAddress(xi, "?HandleMouseMove@AMenuBase@@QAEX_N@Z") : nullptr;
    g_clsMenuBase = FindClassObj("MenuBase");
    auto in = [](int o) { return o >= 0x28 && o < 0x2000; };
    g_mmSrc = UE2_PropOffsetIn("Menu", "LastInputSource");
    if (!in(g_mmSrc)) g_mmSrc = -1;
    int offShow = -1, offHide = -1;
    if (UE2_BoolProp("Menu", "bShowMouseCursor", offShow, g_mmShow) && UE2_BoolProp("Menu", "bHideMousecursor", offHide, g_mmHide) &&
        offShow == offHide && g_mmShow != g_mmHide) g_mmBits = offShow;
    if (!UE2_BoolProp("MenuBase", "bAcceptInput", g_mmAccept, g_mmAcceptBit)) g_mmAccept = -1;
    if (!UE2_BoolProp("Actor", "bDeleteMe", g_mmDel, g_mmDelBit)) g_mmDel = -1;     // (a menu closed this moment)
    g_mmTex = UE2_PropOffsetIn("MenuBase", "MouseCursorTexture");
    if (!in(g_mmTex)) g_mmTex = -1;
    char full[512] = "?";
    if (g_clsMenuBase && pGetFullName) pGetFullName(g_clsMenuBase, nullptr, full);
    Log("Menus' mouse: the laser as the game's mouse - %s, its HandleMouseMove %s; LastInputSource %s, the arrow's switches %s, "
        "bAcceptInput %s, its picture %s", g_clsMenuBase ? full : "MenuBase not found", pMenuMouseMove ? "found" : "NOT found",
        g_mmSrc > 0 ? "found" : "not found", g_mmBits > 0 ? "found" : "not found", g_mmAccept > 0 ? "found" : "not found",
        g_mmTex > 0 ? "found" : "not found");
    if (!g_clsMenuBase || (!pMenuMouseMove && g_mmBits < 0)) { Log("Menus' mouse: their buttons can't follow the laser - clicks still work"); return false; }
    g_mmState = 1;
    return true;
}
// What RCVR changed on a menu put back - when the keys take the menus back, and on the menu before when another one
// takes the focus (it's changed again if it gets the focus back while the laser still has the mouse).
void UE2_MenuMouseRelease()
{
    void* m = g_mmMenu;
    g_mmMenu = nullptr;
    g_mmLastT = 0;
    if (g_mmState > 0 && !MenuGone(m)) {
        uint8_t* o = (uint8_t*)m;
        if (g_mmHid && g_mmBits > 0) *(uint32_t*)(o + g_mmBits) |= g_mmHide;
        if (g_mmSrcWas >= 0 && g_mmSrc > 0 && o[g_mmSrc] == 1) o[g_mmSrc] = (uint8_t)g_mmSrcWas;
    }
    g_mmHid = false; g_mmSrcWas = -1;
}
// Each frame the laser has the game's mouse, with the dot at x, y of the game's picture (MouseX / MouseY written just
// before, UE2_SetMenuMouse). Returns MM_* bits (common.h) for the log.
int UE2_MenuMouseOwn(float x, float y)
{
    if (!MenuMouseReady()) return 0;
    void* m = g_focusMenu;
    if (GetTickCount() - g_focusMenuTick > 300 || MenuGone(m)) return 0;
    uint8_t* o = (uint8_t*)m;
    int r = MM_MENU;
    if (g_mmAccept > 0 && !(*(uint32_t*)(o + g_mmAccept) & g_mmAcceptBit)) return r | MM_BUSY;      // (not taking input now)
    bool fresh = m != g_mmMenu;
    if (fresh) { UE2_MenuMouseRelease(); g_mmMenu = m; }
    if (g_mmSrc > 0 && o[g_mmSrc] != 1) {
        if (g_mmSrcWas < 0) g_mmSrcWas = o[g_mmSrc];
        o[g_mmSrc] = 1;                                                          // IS_Mouse
        r |= MM_SOURCE;
    }
    if (g_mmBits > 0) {
        uint32_t& b = *(uint32_t*)(o + g_mmBits);
        if (!(b & g_mmShow)) r |= MM_NOARROW;
        else if (b & g_mmHide) {
            void* tex = g_mmTex > 0 ? *(void**)(o + g_mmTex) : nullptr;
            if (tex && LooksLikeUObject(tex)) { b &= ~g_mmHide; g_mmHid = true; r |= MM_SHOWN; }
            else r |= MM_NOARROW;
        }
    }
    DWORD now = GetTickCount();
    if (pMenuMouseMove && (fresh || fabsf(x - g_mmLastX) >= 0.5f || fabsf(y - g_mmLastY) >= 0.5f || now - g_mmLastT >= 250)) {
        g_mmLastX = x; g_mmLastY = y; g_mmLastT = now | 1;
        pMenuMouseMove(m, nullptr, 1);
        r |= MM_HOVER;
    }
    if (fresh) {
        static int logs = 0;
        if (logs < 16) {
            ++logs;
            const char* cn = UE2_ObjName(*(void**)(o + 0x24));
            Log("Menus' mouse: %s follows the laser - %s%s", cn ? cn : "the menu",
                (r & MM_NOARROW) ? "it has no arrow of its own, so only its buttons light up under the dot" :
                (r & MM_SHOWN) ? "its arrow shown (it was hidden)" : "its arrow already showing",
                (r & MM_SOURCE) ? (g_mmSrcWas == 3 ? ", told the mouse is in use (it had the controller)" :
                                   g_mmSrcWas == 2 ? ", told the mouse is in use (it had the keyboard)" : ", told the mouse is in use") : "");
        }
    }
    return r;
}

// (v159) The game's menus press a held button again and again: AMenuBase's mouse-down arms MouseRepeatDelayCurrent with
// MouseRepeatDelayInitial, and its tick, as that runs out, presses the widget under the mouse again and re-arms it with
// MouseRepeatDelaySubsequent - until the mouse button is let go, the focus moves or the menu changes (XInterface). Made
// for a mouse held on a scroll arrow. The laser holds the game's button as long as the trigger is held, and a trigger is
// held longer than a mouse click: a save slot was saved ten times in a row. While the laser holds the button, the menu
// with the focus is kept with no repeat waiting (MouseRepeatDelayCurrent 0): one pull, one press. A slider still drags
// (that's the mouse moving with the button down, not the repeat). True when a repeat was waiting and was taken away.
bool UE2_MenuNoRepeat()
{
    static int off = -2;
    if (off == -2) {
        off = UE2_PropOffsetIn("MenuBase", "MouseRepeatDelayCurrent");
        if (off < 0x28 || off > 0x2000) { off = -1; Log("Menus' mouse: MenuBase.MouseRepeatDelayCurrent not found - a held trigger may press a menu's button again"); }
    }
    MenuMouseReady();                                          // (MenuBase found, once - as when the laser takes the mouse)
    if (off < 0 || !g_clsMenuBase) return false;
    void* m = g_focusMenu;
    if (GetTickCount() - g_focusMenuTick > 300 || MenuGone(m)) return false;
    float* cur = (float*)((uint8_t*)m + off);
    if (*cur == 0.0f) return false;
    *cur = 0.0f;
    return true;
}

// Just before the menu with the focus draws (DrawMenu): where its canvas starts on the picture and its size are noted -
// its MouseX / MouseY count from that start, the laser's dot is on the picture - and while the laser has the game's
// mouse, its MouseX / MouseY are put under the dot, so its arrow is drawn there and a click lands there. The game moves
// them too, from the Windows cursor RCVR puts on its window; and RCVR wrote the dot's spot on the picture, not from the
// canvas's start. Either way the arrow could sit away from the dot: its spot the game had then is logged (a few times).
static int g_menuMX = -2, g_menuMY = -2;
static bool MenuMouseOffsets()
{
    if (g_menuMX == -2) {
        g_menuMX = UE2_PropOffsetIn("Menu", "MouseX"); g_menuMY = UE2_PropOffsetIn("Menu", "MouseY");
        if (g_menuMX < 0x28 || g_menuMX > 0x2000 || g_menuMY != g_menuMX + 4) { g_menuMX = g_menuMY = -1; Log("Menus' mouse: Menu.MouseX / MouseY not found"); }
    }
    return g_menuMX > 0;
}
static bool MenuMouseLaser(void* menu)     // the laser has the game's mouse, on this menu, just now
{
    return g_lzMs && GetTickCount() - g_lzMs < 250 && g_mmState > 0 && menu && menu == g_mmMenu && !MenuGone(menu);
}
static void MenuMousePut(void* menu, const char* when)
{
    if (!MenuMouseOffsets()) return;
    float* mx = (float*)((uint8_t*)menu + g_menuMX);
    float* my = (float*)((uint8_t*)menu + g_menuMY);
    float x = g_lzX - g_cvOrg[0], y = g_lzY - g_cvOrg[1];
    if (g_cvClip[0] > 1.0f) { if (x < 0.0f) x = 0.0f; if (x > g_cvClip[0] - 1.0f) x = g_cvClip[0] - 1.0f; }
    if (g_cvClip[1] > 1.0f) { if (y < 0.0f) y = 0.0f; if (y > g_cvClip[1] - 1.0f) y = g_cvClip[1] - 1.0f; }
    const float dx = *mx - x, dy = *my - y;
    if (dx * dx + dy * dy > 16.0f) {
        static int logs = 0;
        if (logs < 10) {
            ++logs;
            Log("Menus' mouse: %s the game had its arrow at %.0f, %.0f - put under the laser's dot, at %.0f, %.0f (its canvas from "
                "%.0f, %.0f of the picture, %.0fx%.0f)", when, *mx, *my, x, y, g_cvOrg[0], g_cvOrg[1], g_cvClip[0], g_cvClip[1]);
        }
    }
    *mx = x; *my = y;
}
static void MenuMouseBeforeDraw(void* menu, void* parms)
{
    if (!(((uint32_t*)parms)[1] & 1)) return;                        // (only the menu with the focus)
    void* C = ((void**)parms)[0];
    if (!C || IsBadReadPtr((uint8_t*)C + 52, 16)) return;
    const float* cv = (const float*)((uint8_t*)C + 52);              // UCanvas: OrgX, OrgY, ClipX, ClipY
    if (!(fabsf(cv[0]) < 20000.0f && fabsf(cv[1]) < 20000.0f && cv[2] > 1.0f && cv[2] < 20000.0f && cv[3] > 1.0f && cv[3] < 20000.0f)) return;
    if (cv[0] != g_cvOrg[0] || cv[1] != g_cvOrg[1] || cv[2] != g_cvClip[0] || cv[3] != g_cvClip[1]) {
        static int logs = 0;
        if (logs < 6) { ++logs; Log("Menus: drawn on a canvas from %.0f, %.0f of the picture, %.0fx%.0f", cv[0], cv[1], cv[2], cv[3]); }
        g_cvOrg[0] = cv[0]; g_cvOrg[1] = cv[1]; g_cvClip[0] = cv[2]; g_cvClip[1] = cv[3];
    }
    if (MenuMouseLaser(menu)) MenuMousePut(menu, "as it drew,");
}
// A key or click on its way to the console (KeyEvent - its Key and Action the first two bytes): a click of the left
// button while the laser has the game's mouse lands where the dot is.
static void MenuMouseBeforeKey(void* parms)
{
    const uint8_t* p = (const uint8_t*)parms;
    if (p[0] != 0x01 || (p[1] != 1 && p[1] != 3)) return;            // IK_LeftMouse; IST_Press, IST_Release
    void* m = g_focusMenu;
    if (GetTickCount() - g_focusMenuTick > 300 || !MenuMouseLaser(m)) return;
    MenuMousePut(m, "at a click,");
}

// Find an export by exact name, falling back to the first export whose name starts with `prefix`
// (decorations can differ slightly between engine builds).
// Core's NEAR_CLIPPING_PLANE (10 units in this game; Direct3D's "NEARCLIP" command changes it): nothing nearer to the
// eye than that is drawn.
static float* g_nearClip = nullptr;
float UE2_NearClip() { float v = g_nearClip ? *g_nearClip : 10.0f; return (v > 0.01f && v < 100.0f) ? v : 10.0f; }
static void* FindExport(HMODULE mod, const char* exact, const char* prefix)
{
    if (void* p = (void*)GetProcAddress(mod, exact)) return p;

    auto* base = (uint8_t*)mod;
    auto* dos  = (IMAGE_DOS_HEADER*)base;
    auto* nt   = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto& dir  = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return nullptr;
    auto* ex    = (IMAGE_EXPORT_DIRECTORY*)(base + dir.VirtualAddress);
    auto* names = (DWORD*)(base + ex->AddressOfNames);
    auto* ords  = (WORD*) (base + ex->AddressOfNameOrdinals);
    auto* funcs = (DWORD*)(base + ex->AddressOfFunctions);
    size_t plen = strlen(prefix);
    for (DWORD i = 0; i < ex->NumberOfNames; ++i) {
        const char* n = (const char*)(base + names[i]);
        if (strncmp(n, prefix, plen) == 0) {
            Log("  using export %s", n);
            return base + funcs[ords[i]];
        }
    }
    return nullptr;
}

// ---- Actor cull distances. The engine hides an actor (crates, props, decorations) once its distance times
// tan(FOVAngle / 2) passes the actor's CullDistance - a wider view culls nearer, so that zooming in shows further.
// The levels were made for the game's 85 degree view; in the headset's ~112 degree view every cull distance was
// pulled in to about 60% and things popped in right in front of you. The nine checks (all alike: FOVAngle at
// +0x294 of the viewing controller, then fmul, fptan, and the actor's CullDistance at +0x1DC) read this instead.
void UE2_SetCullFov(float deg) { if (deg > 0.5f && deg < 179.0f) g_cullFov = deg; }
bool UE2_CullPatched() { return g_cullPatched; }
static int PatchCullDistance(HMODULE mod)
{
    auto* base = (uint8_t*)mod;
    auto* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    int n = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        uint8_t* p = base + sec[s].VirtualAddress;
        size_t len = sec[s].Misc.VirtualSize;
        for (size_t i = 0; i + 48 < len; ++i) {
            uint8_t* q = p + i;
            if (q[0] != 0xD9 || (q[1] & 0xF8) != 0x80 || (q[1] & 7) == 4) continue;          // fld dword [reg+disp32]
            if (q[2] != 0x94 || q[3] != 0x02 || q[4] != 0 || q[5] != 0) continue;            // ...+0x294 (FOVAngle)
            bool mul = false, tan = false, cull = false;
            for (int k = 6; k < 44; ++k) {
                if (q[k] == 0xD8 && q[k + 1] == 0x0D) mul = true;                                // fmul dword [abs]
                if (q[k] == 0xD9 && q[k + 1] == 0xF2) tan = true;                                // fptan
                if (q[k] == 0xDC && q[k + 1] == 0x01 && q[k + 2] == 0 && q[k + 3] == 0) cull = true;   // +0x1DC
            }
            if (!(mul && tan && cull)) continue;
            DWORD old;
            if (!VirtualProtect(q, 6, PAGE_EXECUTE_READWRITE, &old)) continue;
            uint32_t a = (uint32_t)(uintptr_t)&g_cullFov;
            q[0] = 0xD9; q[1] = 0x05; memcpy(q + 2, &a, 4);                                    // fld dword [g_cullFov]
            VirtualProtect(q, 6, old, &old);
            FlushInstructionCache(GetCurrentProcess(), q, 6);
            ++n; i += 5;
        }
    }
    return n;
}

bool UE2_InstallHooks()
{
    HMODULE core = GetModuleHandleA("Core.dll");
    if (!core) { Log("UE2: Core.dll not loaded yet - camera hook NOT installed"); return false; }

    void* pe = FindExport(core, "?ProcessEvent@UObject@@UAEXPAVUFunction@@PAX1@Z", "?ProcessEvent@UObject@@");
    void* gn = FindExport(core, "?GetName@UObject@@QBEPBDXZ",                    "?GetName@UObject@@");
    Log("UE2: ProcessEvent=%p GetName=%p", pe, gn);
    if (!pe || !gn) { Log("UE2: required Core.dll exports missing - camera hook NOT installed"); return false; }
    pGetName = (GetName_t)gn;
    pFNameCtor    = (FNameCtor_t)   FindExport(core, "??0FName@@QAE@PBDW4EFindName@@@Z", "??0FName@@QAE@PBD");
    pFindFunction = (FindFunction_t)FindExport(core, "?FindFunction@UObject@@QAEPAVUFunction@@VFName@@H@Z", "?FindFunction@UObject@@");
    Log("UE2: FName=%p FindFunction=%p", (void*)pFNameCtor, (void*)pFindFunction);
    pGetFullName      = (GetFullName_t)     FindExport(core, "?GetFullName@UObject@@QBEPBDPAD@Z", "?GetFullName@UObject@@");
    pStaticFindObject = (StaticFindObject_t)FindExport(core, "?StaticFindObject@UObject@@SIPAV1@PAVUClass@@PAV1@PBDH@Z", "?StaticFindObject@UObject@@SIPAV1@PAVUClass@@PAV1@PBD");
    Log("UE2: GetFullName=%p StaticFindObject=%p", (void*)pGetFullName, (void*)pStaticFindObject);
    pStaticLoadObject = (StaticLoadObject_t)FindExport(core, "?StaticLoadObject@UObject@@SIPAV1@PAVUClass@@PAV1@PBD2KPAVUPackageMap@@@Z", "?StaticLoadObject@UObject@@SIPAV1@PAVUClass@@");
    pGetDefaultObject = (GetDefaultObject_t)FindExport(core, "?GetDefaultObject@UClass@@QBEPAVUObject@@XZ", "?GetDefaultObject@UClass@@");
    pFStrAssignC = (FStrAssignC_t)GetProcAddress(core, "??4FString@@QAEAAV0@PBD@Z");
    pFStrDtor    = (FStrDtor_t)   GetProcAddress(core, "??1FString@@QAE@XZ");
    pFMatrixRotOrg = (FMatrixRotOrg_t)GetProcAddress(core, "??0FMatrix@@QAE@ABVFRotator@@ABVFVector@@@Z");
    g_names = (NameTable*)GetProcAddress(core, "?Names@FName@@0V?$TArray@PAUFNameEntry@@@@A");
    if (g_names && IsBadReadPtr(g_names, sizeof(NameTable))) g_names = nullptr;
    g_nearClip = (float*)GetProcAddress(core, "?NEAR_CLIPPING_PLANE@@3MA");
    if (g_nearClip && IsBadReadPtr(g_nearClip, 4)) g_nearClip = nullptr;
    Log("UE2: the engine's near clipping plane: %s", g_nearClip ? "found" : "NOT found (assuming 10 units)");
    if (g_nearClip) Log("UE2: nothing nearer than %.1f units (%.1f cm) to the eye is drawn", *g_nearClip, *g_nearClip * 100.0f / g_cfg.worldScale);
    g_objTable = (ObjTable*)FindExport(core, "?GObjObjects@UObject@@0V?$TArray@PAVUObject@@@@A", "?GObjObjects@UObject@@");
    if (g_objTable && IsBadReadPtr(g_objTable, sizeof(ObjTable))) g_objTable = nullptr;
    g_gmalloc = (void**)GetProcAddress(core, "?GMalloc@@3PAVFMalloc@@A");
    if (g_gmalloc && IsBadReadPtr(g_gmalloc, 4)) g_gmalloc = nullptr;
    Log("UE2: the engine's allocator (GMalloc) %s", g_gmalloc ? "found" : "NOT found (the turret spawner can't set where you get off)");
    Log("UE2: object table %s", g_objTable ? "found - script calls and name lookups only touch live objects" : "NOT found");
    Log("UE2: StaticLoadObject=%p GetDefaultObject=%p", (void*)pStaticLoadObject, (void*)pGetDefaultObject);
    g_offLocation = ReadPropOffsets("Engine.Actor.Location", "Engine.Actor.Rotation", 12, &g_offRotation);
    if (g_offLocation < 0) Log("UE2: Actor offsets not found by name - will detect them from the HUD in game");

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) { Log("UE2: MH_Initialize failed (%d)", st); return false; }
    if ((st = MH_CreateHook(pe, (void*)hkProcessEvent, (void**)&oProcessEvent)) != MH_OK) { Log("UE2: MH_CreateHook failed (%d)", st); return false; }
    if ((st = MH_EnableHook(pe)) != MH_OK) { Log("UE2: MH_EnableHook failed (%d)", st); return false; }
    Log("UE2: ProcessEvent hooked - waiting for PlayerCalcView");
    {
        void* cg = FindExport(core, "?CollectGarbage@UObject@@SIXK_N@Z", "?CollectGarbage@UObject@@");
        bool ok = cg && MH_CreateHook(cg, (void*)hkCollectGarbage, (void**)&oCollectGarbage) == MH_OK && MH_EnableHook(cg) == MH_OK;
        Log("UE2: garbage collection %s", ok ? "hooked (level changes let go of engine objects first)" : "NOT hooked");
    }

    HMODULE engine = GetModuleHandleA("Engine.dll");
    if (engine && g_cfg.cullFov > 0.5f) {
        g_cullFov = g_cfg.cullFov;
        int n = PatchCullDistance(engine);
        g_cullPatched = n > 0;
        Log("UE2: actor cull distances %s (%d checks) - objects show up as far away as at the game's %.0f degree view",
            n == 9 ? "kept" : n ? "kept (unexpected count)" : "NOT found", n, g_cfg.cullFov);
    }
    if (engine) {
        pCheckHearSound = (CheckHearSound_t)FindExport(engine, "?CheckHearSound@UAudioSubsystem@@QAEXPAVAActor@@PAVUSound@@@Z", "?CheckHearSound@UAudioSubsystem@@");
        pSingleLineCheck = (SingleLineCheck_t)FindExport(engine, "?SingleLineCheck@ULevel@@UAEHAAUFCheckResult@@PAVAActor@@ABVFVector@@2K2@Z", "?SingleLineCheck@ULevel@@");
        Log("UE2: ULevel::SingleLineCheck at %p (world traces)", (void*)pSingleLineCheck);
        pClearRenderData = (ClearRenderData_t)FindExport(engine, "?ClearRenderData@AActor@@QAEXXZ", "?ClearRenderData@AActor@@");
        Log("UE2: AActor::ClearRenderData at %p (a scavenger droid drawn on your visor)", (void*)pClearRenderData);
        pSetBonePlace = (SetBonePlace_t)GetProcAddress(engine, "?SetBonePlace@USkeletalMeshInstance@@QAE_NABUFBoneDirector@@@Z");
        Log("UE2: bone controllers that turn and place a bone at once (SetBonePlace %p, FMatrix %p, names %p): %s", (void*)pSetBonePlace,
            (void*)pFMatrixRotOrg, (void*)g_names, (pSetBonePlace && pFMatrixRotOrg && g_names) ? "the full body's arms can be made longer to reach your hands"
                                                                                        : "NOT all found - the full body's arms keep their own length");
        {
            void* chs = (void*)pCheckHearSound; void* orig = nullptr;
            bool hooked = chs && MH_CreateHook(chs, (void*)hkCheckHearSound, &orig) == MH_OK && MH_EnableHook(chs) == MH_OK;
            if (hooked) pCheckHearSound = (CheckHearSound_t)orig;
            Log("UE2: UAudioSubsystem::CheckHearSound at %p (physical reload sounds; melee swing sounds %s)", chs,
                hooked ? "hooked" : "NOT hooked - a strike's swing may be heard twice");
        }
        {
            void* ne = FindExport(engine, "?Notify@UAnimNotify_Effect@@UAEXPAVUMeshInstance@@PAVAActor@@@Z", "?Notify@UAnimNotify_Effect@@");
            bool ok = ne && MH_CreateHook(ne, (void*)hkNotifyEffect, (void**)&oNotifyEffect) == MH_OK && MH_EnableHook(ne) == MH_OK;
            Log("UE2: UAnimNotify_Effect::Notify at %p %s", ne, ok ? "hooked (the shotgun's own spent case, while you pump it yourself)"
                                                                  : "NOT hooked - the game's own spent case flies out after each shotgun shot too");
        }
        void* ie = FindExport(engine, "?InputEvent@UGameEngine@@UAEHPAVUViewport@@W4EInputKey@@W4EInputAction@@M@Z", "?InputEvent@UGameEngine@@");
        Motion_SetInputEvent(ie);
        Log("UE2: UGameEngine::InputEvent at %p (controller buttons)", ie);
        void* di = FindExport(engine, "?DrawIcon@FCanvasUtil@@QAEXPAVUMaterial@@MMMMMMMM@Z", "?DrawIcon@FCanvasUtil@@");
        void* dt = FindExport(engine, "?DrawTile@FCanvasUtil@@QAEXMMMMMMMMMPAVUMaterial@@VFColor@@@Z", "?DrawTile@FCanvasUtil@@");
        bool okI = di && MH_CreateHook(di, (void*)hkDrawIcon, (void**)&oDrawIcon) == MH_OK && MH_EnableHook(di) == MH_OK;
        bool okT = dt && MH_CreateHook(dt, (void*)hkDrawTile, (void**)&oDrawTile) == MH_OK && MH_EnableHook(dt) == MH_OK;
        Log("UE2: HUD icon hooks %s / %s (game crosshair hiding)", okI ? "ok" : "FAILED", okT ? "ok" : "FAILED");
        struct { const char* name; void* hk; void** orig; } ch[] = {
            { "?DrawTile@UCanvas@@UAEXPAVUMaterial@@MMMMMMMMMABVFPlane@@1@Z", (void*)hkCTile, (void**)&oCTile },
            { "?DrawIcon@UCanvas@@UAEXPAVUMaterial@@MMMMMABVFPlane@@1@Z", (void*)hkCIcon, (void**)&oCIcon },
            { "?DrawTileScaled@UCanvas@@UAEXPAVUMaterial@@MMMM@Z", (void*)hkCScaled, (void**)&oCScaled },
            { "?DrawTileStretched@UCanvas@@UAEXPAVUMaterial@@MMMM@Z", (void*)hkCStretched, (void**)&oCStretched },
            { "?DrawRotatedTile@UCanvas@@UAEXMPAVUMaterial@@MMMMMMMMMABVFPlane@@1@Z", (void*)hkCRot, (void**)&oCRot },
        };
        int nok = 0;
        for (auto& c : ch) {
            void* f = (void*)GetProcAddress(engine, c.name);
            if (f && MH_CreateHook(f, c.hk, c.orig) == MH_OK && MH_EnableHook(f) == MH_OK) ++nok;
        }
        Log("UE2: canvas draw hooks %d/5", nok);
        // helmet HUD placement (see HudMoveVerts)
        struct { const char* name; void* hk; void** orig; } hh[] = {
            { "?DrawHUD@UHelmet@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkDrawHUD, (void**)&oDrawHUD },
            { "?DoHelmetFX@UHelmet@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkHelmetFX, (void**)&oHelmetFX },
            { "?DrawSubtitleText@UHelmet@@QAE_NPAVUViewport@@PAVAPlayerController@@MM_N@Z", (void*)hkSubText, (void**)&oSubText },
            { "?Flush@FCanvasUtil@@QAEXXZ", (void*)hkCUFlush, (void**)&oCUFlush },
            { "?DrawIconCenter@FCanvasUtil@@QAEXPAVUMaterial@@MMMMMMMM@Z", (void*)hkDrawIconC, (void**)&oDrawIconC },
            { "?DrawTile_TriHack@FCanvasUtil@@QAEXMMMMMMMMMPAVUMaterial@@VFColor@@@Z", (void*)hkDrawTileTri, (void**)&oDrawTileTri },
            { "?DrawString@FCanvasUtil@@QAEHHHPBDPAVUFont@@VFColor@@MM_N@Z", (void*)hkCUString, (void**)&oCUString },
            { "?DrawRotatedIcon@FCanvasUtil@@QAEXMPAVUMaterial@@MMMMMMMMMM@Z", (void*)hkCURotIcon, (void**)&oCURotIcon },
            { "?DrawRotatedTile@FCanvasUtil@@QAEXMMMMMMMMMMMMPAVUMaterial@@VFColor@@@Z", (void*)hkCURotTile12, (void**)&oCURotTile12 },
            { "?DrawRotatedTile@FCanvasUtil@@QAEXMMMMMMMMMMPAVUMaterial@@VFColor@@@Z", (void*)hkCURotTile10, (void**)&oCURotTile10 },
            { "?DrawQuad@FCanvasUtil@@QAEXPAVFCanvasVertex@@PAVUMaterial@@@Z", (void*)hkCUQuad, (void**)&oCUQuad },
            { "?DrawLine@FCanvasUtil@@QAEXMMMMVFColor@@@Z", (void*)hkCULine, (void**)&oCULine },
            { "?DrawPoint@FCanvasUtil@@QAEXMMMMMVFColor@@@Z", (void*)hkCUPoint, (void**)&oCUPoint },
        };
        int nh = 0, nhAll = (int)(sizeof(hh) / sizeof(hh[0]));
        bool core = true;
        for (int i = 0; i < nhAll; ++i) {
            void* f = (void*)GetProcAddress(engine, hh[i].name);
            bool ok = f && MH_CreateHook(f, hh[i].hk, hh[i].orig) == MH_OK && MH_EnableHook(f) == MH_OK;
            if (ok) ++nh; else { Log("UE2: helmet HUD hook missing: %s", hh[i].name); if (i == 0 || i == 3) core = false; }
        }
        Log("UE2: helmet HUD hooks %d/%d%s", nh, nhAll, core ? "" : " - the HUD stays where the game puts it");
        if (!core) g_hudScope = -1000000;   // never move anything without DrawHUD + Flush
        {   // night vision (see hkDrawHelmet)
            struct { const char* name; void* hk; void** orig; } nv[] = {
                { "?SetupVisionMode@UHelmet@@QAEXPAVUViewport@@@Z", (void*)hkSetupVision, (void**)&oSetupVision },
                { "?DrawHelmet@UHelmet@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkDrawHelmet, (void**)&oDrawHelmet },
                { "?SetWorkingTarget@UFrameFX@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkSetWorkingTarget, (void**)&oSetWorkingTarget },
                { "?AccumulateWorkingTarget@UFrameFX@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkAccumulateWT, (void**)&oAccumulateWT },
                { "?MipWorkingTarget@UFrameFX@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkMipWT, (void**)&oMipWT },
                { "?DrawAccumulator@UFrameFX@@QAEXPAVUViewport@@PAVFRenderInterface@@@Z", (void*)hkDrawAccum, (void**)&oDrawAccum },
            };
            int nn = 0, nAll = (int)(sizeof(nv) / sizeof(nv[0]));
            for (auto& h : nv) {
                void* f = (void*)GetProcAddress(engine, h.name);
                if (f && MH_CreateHook(f, h.hk, h.orig) == MH_OK && MH_EnableHook(f) == MH_OK) ++nn;
                else Log("UE2: night vision hook missing: %s", h.name);
            }
            Log("UE2: night vision hooks %d/%d", nn, nAll);
        }
        {   // flickering lamps (see hkLightUpdate)
            void* lu = (void*)GetProcAddress(engine, "?Update@FDynamicLight@@QAEXXZ");
            if (lu && MH_CreateHook(lu, (void*)hkLightUpdate, (void**)&oLightUpdate) == MH_OK && MH_EnableHook(lu) == MH_OK)
                Log("UE2: FDynamicLight::Update hooked at %p (flickering lamps the same for both eyes)", lu);
            else
                Log("UE2: FDynamicLight::Update not hooked (%p) - flickering lamps stay as the game has them", lu);
        }
        {   // the game's Visor option set aside while it draws its view (see VisorSetAside)
            void* ps = (void*)GetProcAddress(engine, "?Render@FPlayerSceneNode@@UAEXPAVFRenderInterface@@@Z");
            if (ps && MH_CreateHook(ps, (void*)hkPlayerScene, (void**)&oPlayerScene) == MH_OK && MH_EnableHook(ps) == MH_OK)
                Log("UE2: FPlayerSceneNode::Render hooked at %p (with the game's Visor option on, its HUD is drawn flat in VR)", ps);
            else
                Log("UE2: FPlayerSceneNode::Render not hooked (%p) - with the game's Visor option on, its 3D visor is drawn as it is", ps);
            void* as = FindExport(engine, "??0FActorSceneNode@@QAE@PAVUViewport@@PAVFRenderTarget@@PAVAActor@@2ABVFVector@@ABVFRotator@@MH@Z",
                                  "??0FActorSceneNode@@QAE@PAV");
            void* ar = (void*)GetProcAddress(engine, "?Render@FActorSceneNode@@UAEXPAVFRenderInterface@@@Z");
            if (!(ar && MH_CreateHook(ar, (void*)hkActorSceneRender, (void**)&oActorSceneRender) == MH_OK && MH_EnableHook(ar) == MH_OK)) {
                oActorSceneRender = nullptr;
                Log("Visor: its scene's Render not hooked - with 3D HUD the helmet's frame and its readouts are at one distance");
            }
            if (as && MH_CreateHook(as, (void*)hkActorScene, (void**)&oActorScene) == MH_OK && MH_EnableHook(as) == MH_OK)
                Log("UE2: FActorSceneNode hooked at %p (the game's 3D visor drawn at the headset view's field)", as);
            else
                Log("UE2: FActorSceneNode not hooked (%p) - the game's 3D visor is drawn at its own field (bigger in VR)", as);
        }
        void* da = FindExport(engine, "?DrawActor@UCanvas@@QAEXPAVAActor@@HHM@Z", "?DrawActor@UCanvas@@");
        if (da && MH_CreateHook(da, (void*)hkDrawActor, (void**)&oDrawActor) == MH_OK && MH_EnableHook(da) == MH_OK)
            Log("UE2: UCanvas::DrawActor hooked at %p (weapon in hand)", da);
        else
            Log("UE2: could not hook UCanvas::DrawActor (%p) - weapon stays on screen", da);
    }
    void* draw = engine ? FindExport(engine, "?Draw@UGameEngine@@UAEXPAVUViewport@@HPAEPAH@Z", "?Draw@UGameEngine@@") : nullptr;
    if (draw && MH_CreateHook(draw, (void*)hkDraw, (void**)&oDraw) == MH_OK && MH_EnableHook(draw) == MH_OK)
        Log("UE2: UGameEngine::Draw hooked at %p - both eyes rendered every frame", draw);
    else
        Log("UE2: could not hook UGameEngine::Draw (%p) - stereo falls back to alternating eyes", draw);
    return true;
}
